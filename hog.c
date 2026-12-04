/*
 * hog.c - CPU를 계속 쓰는 무한 루프 (smon의 "CPU 폭주" 시연용)
 *
 * smon에서 x로 정리하는 게 목적이지만, 잊어도 60초 뒤 SIGALRM으로 스스로 끝난다.
 */
#include <unistd.h>

int main(void)
{
    volatile unsigned long n = 0;
    alarm(60);
    for (;;)
        n++;
}
