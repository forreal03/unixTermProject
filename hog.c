/*
 * hog.c - CPU를 계속 쓰는 무한 루프 (smon의 "CPU 폭주" 시연용)
 *
 *   ./hog       SIGTERM을 받으면 끝난다
 *   ./hog -i    SIGTERM을 무시한다 → smon은 다음 정리 때 SIGKILL을 보낸다
 *
 * smon에서 x로 정리하는 게 목적이지만, 잊어도 60초 뒤 SIGALRM으로 스스로 끝난다.
 * SIGKILL과 SIGALRM 기본 동작은 -i여도 그대로라 시연이 꼬여도 남지 않는다.
 */
#include <stdio.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    volatile unsigned long n = 0;
    int ignore = (argc > 1 && strcmp(argv[1], "-i") == 0);

    if (ignore)
        signal(SIGTERM, SIG_IGN);
    printf("hog: pid %d, 60초 뒤 스스로 종료%s\n", (int)getpid(),
           ignore ? " (SIGTERM 무시)" : "");
    fflush(stdout);
    alarm(60);
    for (;;)
        n++;
}
