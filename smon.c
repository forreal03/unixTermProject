/*
 * smon.c - Solaris 실습 서버 상태 모니터
 *
 *   ./smon      2초마다 갱신하는 상태판 (q 종료, r 갱신, z 좀비 정리, x 폭주 정리)
 *   ./smon -1   한 번만 출력하고 종료 (스크립트·테스트용)
 *
 * 빌드: gcc -std=gnu99 -Wall -Wextra -o smon smon.c -lkstat
 *
 * 모든 사용자의 프로세스를 보여 주지만, 정리(z, x)는 내 프로세스에만 한다.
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

#define INTERVAL    2       /* 갱신 간격(초) */
#define HOG_PCT     80.0    /* 이 이상 CPU를 쓰는 상태가 */
#define HOG_SEC     10.0    /* 이 시간(초) 넘게 이어지면 폭주로 표시 */
#define MIN_GAP_NS  500000000LL /* 측정 간격이 이보다 짧으면 CPU%를 새로 계산하지 않음 */
#define MAXP        4096    /* 프로세스 최대 개수 */
#define MAXCPU      64
#define MAXNET      8       /* 네트워크 인터페이스 최대 개수 */

struct proc {
    pid_t pid, ppid;
    uid_t uid;
    char name[PRFNSZ];
    int zombie;
    int mine;
    int protect;        /* smon 자신과 그 조상(셸, sshd): 정리 대상에서 제외 */
    double cpu;         /* 지난 갱신 이후 CPU 사용률 (한 코어 = 100%) */
    double hog_sec;     /* HOG_PCT 이상이 이어진 시간(초) */
    long long cpu_ns;   /* 누적 CPU 시간 */
    size_t rss_kb;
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

static volatile sig_atomic_t g_tick, g_quit, g_winch;
static struct termios saved_tio;
static int raw_on;
static int rows = 24;

static char msg[160];
static char pending;    /* 확인을 기다리는 동작: 'z' 또는 'x' */

static void on_alarm(int s) { (void)s; g_tick = 1; }
static void on_quit(int s)  { (void)s; g_quit = 1; }
static void on_winch(int s) { (void)s; g_winch = 1; }

/* ---------- 터미널 ---------- */

static void term_restore(void)
{
    if (raw_on) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved_tio);
        fputs("\033[?25h\n", stdout); /* 커서 다시 보이기 */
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
    atexit(term_restore);
    fputs("\033[?25l", stdout);   /* 커서 숨기기 */
}

static void term_size(void)
{
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0)
        rows = ws.ws_row;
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

static struct proc *find(struct proc *tab, int n, pid_t pid)
{
    for (int i = 0; i < n; i++)
        if (tab[i].pid == pid)
            return &tab[i];
    return NULL;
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

    memcpy(prev, cur, sizeof(cur[0]) * ncur);
    nprev = ncur;
    prev_hr = cur_hr;
    cur_hr = gethrtime();
    ncur = nmine = nzombie = nhog = 0;

    while (d && (e = readdir(d)) != NULL && ncur < MAXP) {
        char path[64];
        psinfo_t ps;
        int fd;

        if (e->d_name[0] < '0' || e->d_name[0] > '9')
            continue;
        snprintf(path, sizeof path, "/proc/%s/psinfo", e->d_name);
        if ((fd = open(path, O_RDONLY)) < 0)
            continue;                       /* 그사이 끝난 프로세스 */
        ssize_t n = read(fd, &ps, sizeof ps);
        close(fd);
        if (n != (ssize_t)sizeof ps)
            continue;

        struct proc *p = &cur[ncur++];
        p->pid = ps.pr_pid;
        p->ppid = ps.pr_ppid;
        p->uid = ps.pr_uid;
        p->mine = (ps.pr_uid == me);
        p->zombie = (ps.pr_nlwp == 0);      /* 좀비는 LWP가 0개 */
        snprintf(p->name, sizeof p->name, "%s",
                 p->zombie ? "<defunct>" : ps.pr_fname);
        p->rss_kb = ps.pr_rssize;
        p->cpu_ns = (long long)ps.pr_time.tv_sec * 1000000000LL + ps.pr_time.tv_nsec;
        p->protect = 0;

        struct proc *o = find(prev, nprev, p->pid);
        hrtime_t gap = cur_hr - prev_hr;
        if (!o) {
            p->cpu = 0;
            p->hog_sec = 0;
        } else if (gap < MIN_GAP_NS) {
            /* 키 입력 직후처럼 바로 다시 잰 경우: 값이 튀니 이전 값을 유지 */
            p->cpu = o->cpu;
            p->hog_sec = o->hog_sec;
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
}

/* ---------- 정리 동작 (내 프로세스에만) ---------- */

/* 'z': 내 좀비의 부모(내 것이고 보호 대상이 아닌 것), 'x': 내 폭주 프로세스 */
static int targets(char what, pid_t *out, int max)
{
    int n = 0;
    for (int i = 0; i < ncur && n < max; i++) {
        struct proc *p = &cur[i];
        pid_t t = 0;

        if (!p->mine)
            continue;
        if (what == 'z' && p->zombie) {
            struct proc *parent = find(cur, ncur, p->ppid);
            if (parent && parent->mine && !parent->protect)
                t = parent->pid;
        } else if (what == 'x' && !p->zombie && !p->protect && p->hog_sec >= HOG_SEC) {
            t = p->pid;
        }
        if (!t)
            continue;
        int dup = 0;
        for (int j = 0; j < n; j++)
            if (out[j] == t)
                dup = 1;
        if (!dup)
            out[n++] = t;
    }
    return n;
}

static void stamp(char *buf, size_t len)
{
    time_t now = time(NULL);
    strftime(buf, len, "%H:%M:%S", localtime(&now));
}

static void key(char c)
{
    pid_t t[64];
    char ts[16];
    int n;

    stamp(ts, sizeof ts);
    if (pending) {
        char what = pending;
        pending = 0;
        if (c != 'y') {
            snprintf(msg, sizeof msg, "[%s] 취소", ts);
            return;
        }
        n = targets(what, t, 64);
        int ok = 0;
        for (int i = 0; i < n; i++)
            if (kill(t[i], SIGTERM) == 0)
                ok++;
        snprintf(msg, sizeof msg, "[%s] %d개 프로세스에 SIGTERM 보냄 (%s)", ts, ok,
                 what == 'z' ? "좀비의 부모" : "CPU 폭주");
        sleep(1);           /* 종료가 반영된 뒤 다시 측정 */
        sample();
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
        n = targets(c, t, 64);
        if (n == 0) {
            snprintf(msg, sizeof msg, "[%s] %s", ts,
                     c == 'z' ? "정리할 수 있는 내 좀비 없음 (남의 것·셸이 부모인 것은 제외)"
                              : "내 폭주 프로세스 없음");
        } else {
            pending = c;
            snprintf(msg, sizeof msg, "[%s] 내 %s %d개에 SIGTERM을 보낼까? (y/n)", ts,
                     c == 'z' ? "좀비의 부모" : "폭주 프로세스", n);
        }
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
    int once = (argc > 1 && strcmp(argv[1], "-1") == 0);
    struct passwd *pw;
    struct sigaction sa;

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

    memset(&sa, 0, sizeof sa);
    sigemptyset(&sa.sa_mask);
    sa.sa_handler = on_alarm;   /* SA_RESTART 없음: read()가 EINTR로 깨어난다 */
    sigaction(SIGALRM, &sa, NULL);
    sa.sa_handler = on_quit;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sa.sa_handler = on_winch;
    sigaction(SIGWINCH, &sa, NULL);

    term_raw();
    term_size();
    draw(1);
    alarm(INTERVAL);

    while (!g_quit) {
        char c;
        ssize_t n = read(STDIN_FILENO, &c, 1);

        if (n == 1)
            key(c);
        else if (n == 0)
            break;                  /* 입력이 닫힘 */
        else if (errno != EINTR)
            break;

        if (g_tick) {
            g_tick = 0;
            sample();
            alarm(INTERVAL);
        }
        if (g_winch) {
            g_winch = 0;
            term_size();
        }
        if (!g_quit)
            draw(1);
    }

    alarm(0);
    term_restore();
    if (kc)
        kstat_close(kc);
    return 0;
}
