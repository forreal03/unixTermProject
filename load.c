/*
 * load.c - 코어 N개를 SEC초 동안 점유하는 시연용 부하
 *
 *   ./load 4        자식 4개가 각각 CPU 하나를 10초 동안 사용
 *   ./load 4 15     15초 동안
 *
 * 자식은 alarm(SEC)를 걸고 무한 루프를 돈다. 시간이 되면 SIGALRM 기본 동작으로
 * 스스로 종료되므로, 시연이 꼬여도 부하가 남지 않는다. 부모는 모두 wait로 회수하고,
 * getrusage로 자식들이 쓴 CPU 시간을 합쳐 보여 준다 (smon 화면과 비교용).
 */
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/wait.h>

#define MAX_CHILD 4     /* 공용 서버: 8개 중 최대 4개만 */
#define MAX_SEC   30

int main(int argc, char **argv)
{
    int n = argc > 1 ? atoi(argv[1]) : 2;
    int sec = argc > 2 ? atoi(argv[2]) : 10;

    if (n < 1 || n > MAX_CHILD || sec < 1 || sec > MAX_SEC) {
        fprintf(stderr, "사용법: %s [자식 수 1-%d] [초 1-%d]\n", argv[0], MAX_CHILD, MAX_SEC);
        return 2;
    }

    printf("load: 자식 %d개가 %d초 동안 CPU 사용\n", n, sec);
    fflush(stdout);
    for (int i = 0; i < n; i++) {
        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            break;
        }
        if (pid == 0) {
            volatile unsigned long x = 0;
            alarm(sec);             /* SEC초 뒤 SIGALRM으로 종료 */
            for (;;)
                x++;
        }
        printf("  자식 %d: pid %d\n", i + 1, (int)pid);
    }

    int status;
    pid_t pid;
    while ((pid = wait(&status)) > 0) {
        if (WIFSIGNALED(status))
            printf("  pid %d 종료: 시그널 %d (%s)\n", (int)pid, WTERMSIG(status),
                   WTERMSIG(status) == SIGALRM ? "SIGALRM, 시간 다 됨" : "외부에서 종료됨");
        else
            printf("  pid %d 종료: exit %d\n", (int)pid, WEXITSTATUS(status));
    }
    printf("load: 모두 회수함 (좀비 없음)\n");

    struct rusage ru;
    if (getrusage(RUSAGE_CHILDREN, &ru) == 0) {
        double user = ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6;
        double sys = ru.ru_stime.tv_sec + ru.ru_stime.tv_usec / 1e6;
        printf("load: 자식들이 쓴 CPU 시간 %.1f초 (user %.1f + sys %.1f), 예상 %d초\n",
               user + sys, user, sys, n * sec);
    }
    return 0;
}
