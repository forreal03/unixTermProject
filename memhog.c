/*
 * memhog.c - 메모리를 MB만큼 실제로 사용하는 시연용 프로그램
 *
 *   ./memhog 500        500MB를 잡고 20초 동안 유지
 *   ./memhog 500 30     30초 동안
 *
 * malloc만 하면 실제 메모리(RSS)가 늘지 않으므로 모든 페이지에 값을 쓴다.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MAX_MB  1024    /* 공용 서버: 최대 1GB */
#define MAX_SEC 60

int main(int argc, char **argv)
{
    int mb = argc > 1 ? atoi(argv[1]) : 500;
    int sec = argc > 2 ? atoi(argv[2]) : 20;

    if (mb < 1 || mb > MAX_MB || sec < 1 || sec > MAX_SEC) {
        fprintf(stderr, "사용법: %s [MB 1-%d] [초 1-%d]\n", argv[0], MAX_MB, MAX_SEC);
        return 2;
    }

    size_t size = (size_t)mb << 20;
    char *p = malloc(size);
    if (!p) {
        perror("malloc");
        return 1;
    }
    memset(p, 1, size);     /* 모든 페이지를 실제로 사용 */
    printf("memhog: %dMB 사용 중, %d초 뒤 해제 (pid %d)\n", mb, sec, (int)getpid());
    fflush(stdout);
    sleep(sec);
    free(p);
    printf("memhog: 해제하고 종료\n");
    return 0;
}
