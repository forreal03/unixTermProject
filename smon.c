/*
 * smon.c - Solaris 실습 서버 상태 모니터
 *
 *   ./smon      2초마다 갱신하는 상태판 (q 종료, r 갱신, z 좀비 정리, x 폭주 정리)
 *   ./smon -1   한 번만 출력하고 종료 (스크립트·테스트용)
 *
 * 빌드: gcc -std=gnu99 -Wall -Wextra -o smon smon.c -lkstat
 *
 * 모든 사용자의 프로세스를 보여 주지만, 정리(z, x)는 내 프로세스에만 한다.
 * 정리는 확인 문구에 보여 준 프로세스에만, y를 받은 뒤에 시그널을 보낸다.
 * SIGTERM을 무시하고 살아남은 프로세스에는 다음 정리 때 SIGKILL을 보낸다.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <termios.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <time.h>
#include <pwd.h>
#include <utmpx.h>
#include <kstat.h>
#include <procfs.h>
#include <sys/ioctl.h>
#include <sys/loadavg.h>
#include <sys/statvfs.h>
#include <sys/sysinfo.h>
#include <sys/time.h>
#include <sys/utsname.h>

#define INTERVAL_MS 2000    /* 갱신 간격 */
#define RECHECK_MS  500     /* 시그널을 보낸 뒤 결과를 다시 재는 시점 */
#define HOG_PCT     80.0    /* 이 이상 CPU를 쓰는 상태가 */
#define HOG_SEC     10.0    /* 이 시간(초) 넘게 이어지면 폭주로 표시 */
#define MIN_GAP_NS  500000000LL  /* CPU%는 적어도 이만큼 떨어진 두 측정으로 계산 */
#define WATCH_NS    1500000000LL /* SIGTERM 뒤 이만큼 지나도 살아 있으면 무시한 것으로 봄 */
#define MAXP        4096    /* 프로세스 최대 개수 */
#define MAXCPU      64
#define MAXNET      8       /* 네트워크 인터페이스 최대 개수 */
#define MAXT        64      /* 한 번에 정리하는 최대 개수 */

struct proc {
    pid_t pid, ppid;
    uid_t uid;
    char name[PRFNSZ];
    int zombie;
    int mine;
    int protect;        /* smon 자신과 그 조상(셸, sshd): 정리 대상에서 제외 */
    double cpu;         /* 비교 기준 측정 이후 CPU 사용률 (한 코어 = 100%) */
    double hog_sec;     /* HOG_PCT 이상이 이어진 시간(초) */
    long long cpu_ns;   /* 누적 CPU 시간 */
    long long start_ns; /* 시작 시각: 재사용된 pid와 구분하는 데 쓴다 */
    size_t rss_kb;
};

/* 정리 대상. pid는 재사용되므로 시작 시각까지 같아야 같은 프로세스다 */
struct target {
    pid_t pid;
    long long start_ns;
    int sig;            /* SIGTERM, 또는 SIGTERM을 무시했던 프로세스면 SIGKILL */
    char name[PRFNSZ];
};

struct cpu {
    int id;
    unsigned long long busy, total;
    double pct;
    double mhz;
};

struct link {
    char name[KSTAT_STRLEN];
    unsigned long long rx, tx;
    double rx_kbs, tx_kbs;
};

static struct proc cur[MAXP], prev[MAXP];
static int ncur, nprev, nmine, nzombie, nhog, nusers_running;
static int order[MAXP];
static hrtime_t cur_hr, prev_hr;

static struct cpu cpus[MAXCPU];
static int ncpu;
static double cpu_all = -1;

static struct link links[MAXNET];
static int nlink;
static hrtime_t link_hr;

static double load[3], mem_used, mem_total, disk_pct;
static int logins;
static uid_t me;
static const char *home = ".";
static struct utsname un;
static kstat_ctl_t *kc;

static volatile sig_atomic_t g_tick, g_quit, g_winch, g_tstp;
static sigset_t sigs;   /* 평소에는 막아 두고, 키 입력을 기다리는 동안에만 받는 시그널 */
static struct termios saved_tio;
static int raw_on;
static int rows = 24;

static char msg[256];

static char ask_what;               /* y를 기다리는 동작: 'z' 또는 'x' (없으면 0) */
static struct target ask[MAXT];     /* 확인 문구에 보여 준 대상 */
static int nask;

static char sent_what;
static struct target sent[MAXT];    /* 시그널을 보내고 끝나는지 지켜보는 대상 */
static int nsent, nsent_total;
static hrtime_t sent_hr;

static struct target stubborn[MAXT]; /* SIGTERM을 받고도 살아남은 대상: 다음엔 SIGKILL */
static int nstubborn;

static void on_alarm(int s) { (void)s; g_tick = 1; }
static void on_quit(int s)  { (void)s; g_quit = 1; }
static void on_winch(int s) { (void)s; g_winch = 1; }
static void on_tstp(int s)  { (void)s; g_tstp = 1; }

static void set_handler(int sig, void (*fn)(int))
{
    struct sigaction sa;

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = fn;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;    /* SA_RESTART 없음: 기다리던 read()가 EINTR로 깨어난다 */
    sigaction(sig, &sa, NULL);
}

/* ---------- 타이머: ITIMER_REAL이 SIGALRM을 주기적으로 보낸다 ---------- */

/* first_ms 뒤에 첫 SIGALRM, 그다음부터는 INTERVAL_MS마다 */
static void timer_start(long first_ms)
{
    struct itimerval it;

    it.it_value.tv_sec = first_ms / 1000;
    it.it_value.tv_usec = first_ms % 1000 * 1000;
    it.it_interval.tv_sec = INTERVAL_MS / 1000;
    it.it_interval.tv_usec = INTERVAL_MS % 1000 * 1000;
    setitimer(ITIMER_REAL, &it, NULL);
}

static void timer_stop(void)
{
    struct itimerval it;

    memset(&it, 0, sizeof it);
    setitimer(ITIMER_REAL, &it, NULL);
}

/* ---------- 터미널 ---------- */

static void term_restore(void)
{
    if (raw_on) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved_tio);
        fputs("\033[?7h\033[?25h\n", stdout); /* 자동 줄바꿈, 커서 되돌리기 */
        fflush(stdout);
        raw_on = 0;
    }
}

static void term_raw(void)
{
    struct termios t;
    if (tcgetattr(STDIN_FILENO, &saved_tio) < 0)
        return;
    t = saved_tio;
    t.c_lflag &= ~(ICANON | ECHO);  /* 한 글자씩, 화면에 안 찍히게 */
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &t);
    raw_on = 1;
    /* 커서 숨기기, 자동 줄바꿈 끄기: 창보다 긴 줄은 잘려서 화면이 밀리지 않는다 */
    fputs("\033[?25l\033[?7l", stdout);
}

static void term_size(void)
{
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0)
        rows = ws.ws_row;
}

/*
 * Ctrl+Z: 터미널을 원래대로 돌려놓고 진짜로 멈춘다.
 * SIGTSTP는 막혀 있으므로 raise로 보류해 두었다가 막음을 푸는 순간 멈추고,
 * fg(SIGCONT)로 이어지면 그다음 줄부터 다시 설정한다.
 */
static void suspend(void)
{
    sigset_t tstp;

    timer_stop();
    term_restore();
    set_handler(SIGTSTP, SIG_DFL);
    sigemptyset(&tstp);
    sigaddset(&tstp, SIGTSTP);
    raise(SIGTSTP);
    sigprocmask(SIG_UNBLOCK, &tstp, NULL);  /* 여기서 멈춘다 */
    sigprocmask(SIG_BLOCK, &tstp, NULL);    /* fg 하면 여기부터 */
    set_handler(SIGTSTP, on_tstp);
    term_raw();
    term_size();
    g_tick = 1;                             /* 멈춘 동안 지난 상태를 바로 다시 잰다 */
    timer_start(INTERVAL_MS);
}

static void stamp(char *buf, size_t len)
{
    time_t now = time(NULL);
    strftime(buf, len, "%H:%M:%S", localtime(&now));
}

/* ---------- 사용자 이름 (getpwuid 결과를 캐시) ---------- */

static const char *user_name(uid_t uid)
{
    static struct { uid_t uid; char name[16]; } cache[256];
    static int n;
    for (int i = 0; i < n; i++)
        if (cache[i].uid == uid)
            return cache[i].name;
    struct passwd *pw = getpwuid(uid);
    if (n == 256)
        n = 0;
    cache[n].uid = uid;
    if (pw)
        snprintf(cache[n].name, sizeof cache[n].name, "%s", pw->pw_name);
    else
        snprintf(cache[n].name, sizeof cache[n].name, "%d", (int)uid);
    return cache[n++].name;
}

/* ---------- kstat: CPU, 네트워크 ---------- */

static kstat_named_t *named(kstat_t *ks, const char *name)
{
    return (kstat_named_t *)kstat_data_lookup(ks, (char *)name);
}

static struct cpu *cpu_slot(int id)
{
    for (int i = 0; i < ncpu; i++)
        if (cpus[i].id == id)
            return &cpus[i];
    if (ncpu == MAXCPU)
        return NULL;
    memset(&cpus[ncpu], 0, sizeof cpus[ncpu]);
    cpus[ncpu].id = id;
    cpus[ncpu].pct = -1;
    return &cpus[ncpu++];
}

static struct link *link_slot(const char *name)
{
    for (int i = 0; i < nlink; i++)
        if (strcmp(links[i].name, name) == 0)
            return &links[i];
    if (nlink == MAXNET)
        return NULL;
    memset(&links[nlink], 0, sizeof links[nlink]);
    snprintf(links[nlink].name, sizeof links[nlink].name, "%s", name);
    links[nlink].rx_kbs = links[nlink].tx_kbs = -1;
    return &links[nlink++];
}

static void sample_kstat(void)
{
    unsigned long long all_dbusy = 0, all_dtotal = 0;
    hrtime_t now = gethrtime();
    double gap = link_hr ? (now - link_hr) / 1e9 : 0;
    kstat_t *ks;

    if (!kc)
        return;
    kstat_chain_update(kc);
    for (ks = kc->kc_chain; ks; ks = ks->ks_next) {
        if (strcmp(ks->ks_module, "cpu_stat") == 0) {
            /* 코어(논리 CPU)별 user+kernel / 전체 틱 */
            cpu_stat_t cs;
            struct cpu *c;
            if (kstat_read(kc, ks, &cs) == -1 || !(c = cpu_slot(ks->ks_instance)))
                continue;
            uint_t *t = cs.cpu_sysinfo.cpu;
            unsigned long long busy = t[CPU_USER] + t[CPU_KERNEL];
            unsigned long long total = busy + t[CPU_IDLE] + t[CPU_WAIT];
            if (c->total && total > c->total) {
                c->pct = 100.0 * (busy - c->busy) / (total - c->total);
                all_dbusy += busy - c->busy;
                all_dtotal += total - c->total;
            }
            c->busy = busy;
            c->total = total;
        } else if (strcmp(ks->ks_module, "cpu_info") == 0) {
            /* 현재 클럭 */
            struct cpu *c;
            kstat_named_t *k;
            if (kstat_read(kc, ks, NULL) == -1 || !(c = cpu_slot(ks->ks_instance)))
                continue;
            if ((k = named(ks, "current_clock_Hz")) != NULL)
                c->mhz = k->value.ui64 / 1e6;
        } else if (strcmp(ks->ks_module, "link") == 0) {
            /* 네트워크 인터페이스별 받은/보낸 바이트 */
            struct link *l;
            kstat_named_t *rx, *tx;
            if (kstat_read(kc, ks, NULL) == -1)
                continue;
            rx = named(ks, "rbytes64");
            tx = named(ks, "obytes64");
            if (!rx || !tx || !(l = link_slot(ks->ks_name)))
                continue;
            if (l->rx && gap > 0) {
                l->rx_kbs = (rx->value.ui64 - l->rx) / 1024.0 / gap;
                l->tx_kbs = (tx->value.ui64 - l->tx) / 1024.0 / gap;
            }
            l->rx = rx->value.ui64;
            l->tx = tx->value.ui64;
        }
    }
    if (all_dtotal)
        cpu_all = 100.0 * all_dbusy / all_dtotal;
    link_hr = now;
}

/* ---------- 프로세스 ---------- */

static long long ns_of(timestruc_t t)
{
    return (long long)t.tv_sec * 1000000000LL + t.tv_nsec;
}

/* /proc/<pid>/psinfo 를 read 한 번으로 psinfo_t째 읽는다. 그사이 끝났으면 -1 */
static int read_psinfo(pid_t pid, psinfo_t *ps)
{
    char path[64];
    ssize_t n;
    int fd;

    snprintf(path, sizeof path, "/proc/%d/psinfo", (int)pid);
    if ((fd = open(path, O_RDONLY)) < 0)
        return -1;
    n = read(fd, ps, sizeof *ps);
    close(fd);
    return n == (ssize_t)sizeof *ps ? 0 : -1;
}

static struct proc *find(struct proc *tab, int n, pid_t pid)
{
    for (int i = 0; i < n; i++)
        if (tab[i].pid == pid)
            return &tab[i];
    return NULL;
}

/* pid와 시작 시각이 모두 같아야 같은 프로세스 */
static struct proc *find_same(struct proc *tab, int n, pid_t pid, long long start_ns)
{
    struct proc *p = find(tab, n, pid);
    return p && p->start_ns == start_ns ? p : NULL;
}

static int in_list(const struct target *tab, int n, pid_t pid, long long start_ns)
{
    for (int i = 0; i < n; i++)
        if (tab[i].pid == pid && tab[i].start_ns == start_ns)
            return 1;
    return 0;
}

static int is_stubborn(const struct proc *p)
{
    return in_list(stubborn, nstubborn, p->pid, p->start_ns);
}

/* 위로 올릴 순서: 내 좀비·폭주 → 남의 좀비·폭주 → CPU → 메모리 */
static int rank(const struct proc *p)
{
    int flagged = p->zombie || p->hog_sec >= HOG_SEC;
    return flagged ? (p->mine ? 0 : 1) : 2;
}

static int by_rank(const void *a, const void *b)
{
    const struct proc *x = &cur[*(const int *)a], *y = &cur[*(const int *)b];
    if (rank(x) != rank(y))
        return rank(x) - rank(y);
    if (x->cpu != y->cpu)
        return x->cpu < y->cpu ? 1 : -1;
    return x->rss_kb < y->rss_kb ? 1 : (x->rss_kb > y->rss_kb ? -1 : 0);
}

/* /proc/<pid>/psinfo 를 모두 읽는다 */
static void sample_procs(void)
{
    DIR *d = opendir("/proc");
    struct dirent *e;
    uid_t seen[512];
    int nseen = 0;
    hrtime_t now = gethrtime();

    /* 비교 기준은 MIN_GAP_NS 이상 지났을 때만 바꾼다. r을 연달아 눌러도
       CPU%와 폭주 시간은 늘 0.5초 이상 떨어진 두 측정으로 계산된다 */
    if (now - cur_hr >= MIN_GAP_NS) {
        memcpy(prev, cur, sizeof(cur[0]) * ncur);
        nprev = ncur;
        prev_hr = cur_hr;
    }
    cur_hr = now;
    hrtime_t gap = cur_hr - prev_hr;
    ncur = nmine = nzombie = nhog = 0;

    while (d && (e = readdir(d)) != NULL && ncur < MAXP) {
        psinfo_t ps;

        if (e->d_name[0] < '0' || e->d_name[0] > '9')
            continue;
        if (read_psinfo((pid_t)atoi(e->d_name), &ps) < 0)
            continue;                       /* 그사이 끝난 프로세스 */

        struct proc *p = &cur[ncur++];
        p->pid = ps.pr_pid;
        p->ppid = ps.pr_ppid;
        p->uid = ps.pr_uid;
        p->mine = (ps.pr_uid == me);
        p->zombie = (ps.pr_nlwp == 0);      /* 좀비는 LWP가 0개 */
        snprintf(p->name, sizeof p->name, "%s",
                 p->zombie ? "<defunct>" : ps.pr_fname);
        p->rss_kb = ps.pr_rssize;
        p->cpu_ns = ns_of(ps.pr_time);
        p->start_ns = ns_of(ps.pr_start);
        p->protect = 0;

        struct proc *o = find_same(prev, nprev, p->pid, p->start_ns);
        if (!o) {
            p->cpu = 0;
            p->hog_sec = 0;
        } else {
            p->cpu = 100.0 * (p->cpu_ns - o->cpu_ns) / (double)gap;
            p->hog_sec = p->cpu >= HOG_PCT ? o->hog_sec + gap / 1e9 : 0;
        }

        nmine += p->mine;
        nzombie += p->zombie;
        nhog += (!p->zombie && p->hog_sec >= HOG_SEC);

        int known = 0;
        for (int i = 0; i < nseen; i++)
            if (seen[i] == p->uid)
                known = 1;
        if (!known && nseen < 512)
            seen[nseen++] = p->uid;
    }
    if (d)
        closedir(d);
    nusers_running = nseen;

    /* smon 자신과 조상(셸, sshd)은 보호 */
    for (pid_t pid = getpid(); pid > 1;) {
        struct proc *p = find(cur, ncur, pid);
        if (!p)
            break;
        p->protect = 1;
        pid = p->ppid;
    }

    for (int i = 0; i < ncur; i++)
        order[i] = i;
    qsort(order, ncur, sizeof order[0], by_rank);
}

/* ---------- 정리 대상 (내 프로세스에만) ---------- */

/* 'z': 내 좀비의 부모(내 것이고 보호 대상이 아닌 것), 'x': 내 폭주 프로세스 */
static int targets(char what, struct target *out, int max)
{
    int n = 0;
    for (int i = 0; i < ncur && n < max; i++) {
        struct proc *p = &cur[i], *t = NULL;

        if (!p->mine)
            continue;
        if (what == 'z' && p->zombie) {
            struct proc *parent = find(cur, ncur, p->ppid);
            if (parent && parent->mine && !parent->protect)
                t = parent;
        } else if (what == 'x' && !p->zombie && !p->protect && p->hog_sec >= HOG_SEC) {
            t = p;
        }
        if (!t || in_list(out, n, t->pid, t->start_ns))
            continue;
        out[n].pid = t->pid;
        out[n].start_ns = t->start_ns;
        out[n].sig = is_stubborn(t) ? SIGKILL : SIGTERM;
        snprintf(out[n].name, sizeof out[n].name, "%s", t->name);
        n++;
    }
    return n;
}

/* 끝난 프로세스는 "SIGTERM 무시" 목록에서 뺀다 */
static void prune_stubborn(void)
{
    int n = 0;
    for (int i = 0; i < nstubborn; i++)
        if (find_same(cur, ncur, stubborn[i].pid, stubborn[i].start_ns))
            stubborn[n++] = stubborn[i];
    nstubborn = n;
}

/* 시그널을 보낸 대상이 끝났는지 측정할 때마다 확인한다 */
static void check_sent(void)
{
    char ts[16];
    int alive = 0, ignored = 0;

    if (nsent == 0)
        return;
    for (int i = 0; i < nsent; i++) {
        struct proc *p = find_same(cur, ncur, sent[i].pid, sent[i].start_ns);
        if (p && !p->zombie)                /* 좀비가 됐으면 끝난 것 */
            sent[alive++] = sent[i];
    }
    nsent = alive;
    stamp(ts, sizeof ts);
    if (alive == 0) {
        if (sent_what == 'z')
            snprintf(msg, sizeof msg, "[%s] 좀비의 부모 %d개 종료됨 -> 좀비는 init이 넘겨받아 회수",
                     ts, nsent_total);
        else
            snprintf(msg, sizeof msg, "[%s] 폭주 프로세스 %d개 종료됨", ts, nsent_total);
        return;
    }
    if (cur_hr - sent_hr < WATCH_NS)
        return;                             /* 조금 더 지켜본다 */

    for (int i = 0; i < alive; i++)
        if (sent[i].sig == SIGTERM && nstubborn < MAXT) {
            stubborn[nstubborn++] = sent[i];
            ignored++;
        }
    if (ignored)
        snprintf(msg, sizeof msg, "[%s] %d개가 SIGTERM을 무시하고 살아 있음 -> 다시 %c, y 하면 SIGKILL",
                 ts, ignored, sent_what);
    else
        snprintf(msg, sizeof msg, "[%s] %d개가 아직 끝나지 않음", ts, alive);
    nsent = 0;
}

static void sample(void)
{
    struct utmpx *ut;
    struct statvfs vfs;
    long pg = sysconf(_SC_PAGESIZE);

    if (getloadavg(load, 3) != 3)
        load[0] = load[1] = load[2] = -1;

    mem_total = (double)sysconf(_SC_PHYS_PAGES) * pg / (1 << 30);
    mem_used = mem_total - (double)sysconf(_SC_AVPHYS_PAGES) * pg / (1 << 30);

    disk_pct = -1;
    if (statvfs(home, &vfs) == 0 && vfs.f_blocks > 0)
        disk_pct = 100.0 * (vfs.f_blocks - vfs.f_bavail) / vfs.f_blocks;

    logins = 0;
    setutxent();
    while ((ut = getutxent()) != NULL)
        if (ut->ut_type == USER_PROCESS)
            logins++;
    endutxent();

    sample_kstat();
    sample_procs();
    prune_stubborn();
    check_sent();
}

/* ---------- 키 입력: 표시 → 확인(y) → 시그널 ---------- */

/* "1234 hog, 1240 hog 외 2개" */
static void list_targets(char *buf, size_t len, const struct target *t, int n)
{
    size_t used = 0;

    buf[0] = '\0';
    for (int i = 0; i < n && i < 3 && used < len; i++)
        used += snprintf(buf + used, len - used, "%s%d %s", i ? ", " : "",
                         (int)t[i].pid, t[i].name);
    if (n > 3 && used < len)
        snprintf(buf + used, len - used, " 외 %d개", n - 3);
}

static void ask_kill(char what)
{
    const char *label = what == 'z' ? "좀비의 부모" : "폭주 프로세스";
    char ts[16], list[128];
    int nkill = 0;

    stamp(ts, sizeof ts);
    nask = targets(what, ask, MAXT);
    if (nask == 0) {
        snprintf(msg, sizeof msg, "[%s] %s", ts,
                 what == 'z' ? "정리할 수 있는 내 좀비 없음 (남의 것·셸이 부모인 것은 제외)"
                             : "내 폭주 프로세스 없음");
        return;
    }
    for (int i = 0; i < nask; i++)
        nkill += ask[i].sig == SIGKILL;
    list_targets(list, sizeof list, ask, nask);
    ask_what = what;
    if (nkill == 0)
        snprintf(msg, sizeof msg, "[%s] 내 %s %d개(%s)에 SIGTERM을 보낼까? (y/n)",
                 ts, label, nask, list);
    else if (nkill == nask)
        snprintf(msg, sizeof msg, "[%s] SIGTERM을 무시한 내 %s %d개(%s)에 SIGKILL을 보낼까? (y/n)",
                 ts, label, nask, list);
    else
        snprintf(msg, sizeof msg, "[%s] 내 %s %d개(%s)에 SIGTERM을 보낼까? 무시했던 %d개는 SIGKILL (y/n)",
                 ts, label, nask, list, nkill);
}

static void confirm(char c)
{
    char what = ask_what;
    const char *label = what == 'z' ? "좀비의 부모" : "폭주 프로세스";
    struct target now[MAXT];
    char ts[16];
    int nnow, nkill = 0, skipped = 0;

    stamp(ts, sizeof ts);
    ask_what = 0;
    if (c != 'y') {
        snprintf(msg, sizeof msg, "[%s] 취소", ts);
        return;
    }

    /* 보여 준 대상 가운데 지금도 조건에 맞고, 같은 프로세스인 것에만 보낸다 */
    nnow = targets(what, now, MAXT);
    sent_what = what;
    nsent = 0;
    for (int i = 0; i < nask; i++) {
        struct target *t = &ask[i];
        psinfo_t ps;

        if (!in_list(now, nnow, t->pid, t->start_ns)    /* 그사이 조건이 바뀜 */
            || read_psinfo(t->pid, &ps) < 0              /* 그사이 끝남 */
            || ps.pr_uid != me || ns_of(ps.pr_start) != t->start_ns
            || kill(t->pid, t->sig) < 0) {
            skipped++;
            continue;
        }
        nkill += t->sig == SIGKILL;
        sent[nsent++] = *t;
    }
    nsent_total = nsent;
    sent_hr = gethrtime();

    if (nsent == 0) {
        snprintf(msg, sizeof msg, "[%s] 보낼 대상 없음 (그사이 끝났거나 조건이 바뀜)", ts);
        return;
    }
    snprintf(msg, sizeof msg, "[%s] %s %d개에 %s 보냄, 끝나는지 확인 중%s", ts, label, nsent,
             nkill == 0 ? "SIGTERM" : nkill == nsent ? "SIGKILL" : "SIGTERM/SIGKILL",
             skipped ? " (바뀐 것은 건너뜀)" : "");
    timer_start(RECHECK_MS);                /* 0.5초 뒤에 다시 재서 결과를 보여 준다 */
}

static void key(char c)
{
    if (ask_what) {
        confirm(c);
        return;
    }
    switch (c) {
    case 'q':
        g_quit = 1;
        break;
    case 'r':
        sample();
        break;
    case 'z':
    case 'x':
        ask_kill(c);
        break;
    }
}

/* ---------- 화면 ---------- */

static void bar(int width, double pct)
{
    int fill = pct < 0 ? 0 : (int)(pct * width / 100 + 0.5);
    for (int i = 0; i < width; i++)
        fputs(i < fill ? "#" : ".", stdout);
}

static void rate(double kbs)
{
    if (kbs < 0)
        printf("     -   ");
    else if (kbs >= 1024)
        printf("%6.1f MB/s", kbs / 1024);
    else
        printf("%6.1f KB/s", kbs);
}

static void draw(int interactive)
{
    char ts[32];
    time_t now = time(NULL);
    int used = 0;
    double mhz_min = 0, mhz_max = 0;

    strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", localtime(&now));
    if (interactive)
        fputs("\033[H\033[J", stdout); /* 화면 지우기 */

    printf("smon - %s (%s %s)  %s\n", un.nodename, un.sysname, un.release, ts);
    used++;

    for (int i = 0; i < ncpu; i++) {
        if (cpus[i].mhz <= 0)
            continue;
        if (mhz_min == 0 || cpus[i].mhz < mhz_min)
            mhz_min = cpus[i].mhz;
        if (cpus[i].mhz > mhz_max)
            mhz_max = cpus[i].mhz;
    }
    printf("CPU  [");
    bar(20, cpu_all);
    if (cpu_all < 0)
        printf("]   -   ");
    else
        printf("] %3.0f%%  ", cpu_all);
    printf("부하 %.2f %.2f %.2f   클럭 %.1f~%.1f GHz\n",
           load[0], load[1], load[2], mhz_min / 1000, mhz_max / 1000);
    used++;

    /* 코어별: 한 줄에 4개 */
    for (int i = 0; i < ncpu; i++) {
        printf("  cpu%-2d [", cpus[i].id);
        bar(8, cpus[i].pct);
        if (cpus[i].pct < 0)
            printf("]   - ");
        else
            printf("] %3.0f%%", cpus[i].pct);
        if (i % 4 == 3 || i == ncpu - 1) {
            putchar('\n');
            used++;
        }
    }

    printf("MEM  [");
    bar(20, mem_total > 0 ? 100.0 * mem_used / mem_total : -1);
    printf("] %3.0f%%  %.1f / %.1f GB\n",
           mem_total > 0 ? 100.0 * mem_used / mem_total : 0, mem_used, mem_total);
    printf("DISK [");
    bar(20, disk_pct);
    printf("] %3.0f%%  %s\n", disk_pct, home);
    used += 2;

    for (int i = 0; i < nlink; i++) {
        printf("NET  %-6s 받음 ", links[i].name);
        rate(links[i].rx_kbs);
        printf("   보냄 ");
        rate(links[i].tx_kbs);
        putchar('\n');
        used++;
    }
    printf("온도 이 서버는 일반 사용자가 읽을 수 있는 온도 센서를 제공하지 않음\n");
    printf("로그인 %d개, 프로세스 %d개 (사용자 %d명), 내 것 %d개, 좀비 %d개, 폭주 %d개\n\n",
           logins, ncur, nusers_running, nmine, nzombie, nhog);
    used += 3;

    printf("   PID   PPID  사용자     상태  CPU%%   메모리  이름\n");
    used++;
    int footer = interactive ? 3 : 0;
    int room = interactive ? rows - used - footer : ncur;
    if (room < 0)
        room = 0;
    for (int k = 0; k < ncur && k < room; k++) {
        struct proc *p = &cur[order[k]];
        const char *note = "";
        if (p->zombie)
            note = "  <- 좀비 (부모가 회수 안 함)";
        else if (is_stubborn(p))
            note = "  <- SIGTERM 무시함 (다시 정리하면 SIGKILL)";
        else if (p->hog_sec >= HOG_SEC)
            note = "  <- CPU 폭주";
        printf("%6d %6d  %-9.9s%s  %s  %5.1f %6.1fM  %s%s\n",
               (int)p->pid, (int)p->ppid, user_name(p->uid),
               p->mine ? "*" : " ",
               p->zombie ? "Z" : (p->protect ? "@" : "-"),
               p->cpu, p->rss_kb / 1024.0, p->name, note);
    }
    if (ncur > room)
        printf("   ... %d개 더\n", ncur - room);

    if (interactive) {
        printf("* = 내 프로세스, @ = 이 smon과 그 셸   q 종료  r 갱신  z 좀비 정리  x 폭주 정리\n");
        if (msg[0])
            printf("%s", msg);
    }
    fflush(stdout);
}

/* ---------- main ---------- */

int main(int argc, char **argv)
{
    static char outbuf[1 << 16];
    int once = (argc == 2 && strcmp(argv[1], "-1") == 0);
    struct passwd *pw;
    sigset_t waitmask;

    if (argc > 1 && !once) {
        fprintf(stderr, "사용법: %s [-1]\n", argv[0]);
        return 2;
    }

    me = getuid();
    if ((pw = getpwuid(me)) != NULL)
        home = strdup(pw->pw_dir);
    uname(&un);
    kc = kstat_open();

    sample();               /* 첫 측정은 비교 기준 */
    if (once) {
        sleep(1);
        sample();
        draw(0);
        return 0;
    }

    /* 화면 한 장을 버퍼에 모았다가 fflush 때 write 한 번으로 내보낸다 (깜빡임 방지) */
    setvbuf(stdout, outbuf, _IOFBF, sizeof outbuf);

    /*
     * 이 시그널들은 평소에 막아 두고, 키 입력을 기다리는 read() 동안에만 받는다.
     * 측정·그리기 도중에는 시그널이 끼어들지 않아 출력이 EINTR로 끊기지 않는다.
     */
    sigemptyset(&sigs);
    sigaddset(&sigs, SIGALRM);
    sigaddset(&sigs, SIGINT);
    sigaddset(&sigs, SIGQUIT);
    sigaddset(&sigs, SIGTERM);
    sigaddset(&sigs, SIGHUP);
    sigaddset(&sigs, SIGWINCH);
    sigaddset(&sigs, SIGTSTP);
    sigprocmask(SIG_BLOCK, &sigs, &waitmask);

    set_handler(SIGALRM, on_alarm);
    set_handler(SIGINT, on_quit);
    set_handler(SIGQUIT, on_quit);
    set_handler(SIGTERM, on_quit);
    set_handler(SIGHUP, on_quit);
    set_handler(SIGWINCH, on_winch);
    set_handler(SIGTSTP, on_tstp);

    atexit(term_restore);
    term_raw();
    term_size();
    draw(1);
    timer_start(INTERVAL_MS);

    while (!g_quit) {
        char c;
        ssize_t n = -1;
        int err = EINTR;

        /* 막음을 푸는 순간 보류된 시그널이 처리된다. 플래그가 섰으면 read를 건너뛴다.
           타이머가 주기적이라, 확인과 read 사이에 온 SIGALRM도 다음 주기에 다시 깨운다 */
        sigprocmask(SIG_SETMASK, &waitmask, NULL);
        if (!g_tick && !g_quit && !g_winch && !g_tstp) {
            n = read(STDIN_FILENO, &c, 1);
            err = errno;
        }
        sigprocmask(SIG_BLOCK, &sigs, NULL);

        if (n == 0 || (n < 0 && err != EINTR))
            break;                  /* 입력이 닫힘 */
        if (n == 1)
            key(c);

        if (g_tstp) {
            g_tstp = 0;
            suspend();
        }
        if (g_winch) {
            g_winch = 0;
            term_size();
        }
        if (g_tick) {
            g_tick = 0;
            sample();
        }
        if (!g_quit)
            draw(1);
    }

    timer_stop();
    term_restore();
    if (kc)
        kstat_close(kc);
    return 0;
}
