/*
 * z.c - 좀비를 하나 만들고 60초 동안 회수하지 않는 부모 (smon의 "좀비" 시연용)
 *
 * 자식은 바로 끝나지만 부모가 wait을 하지 않아 자식은 좀비로 남는다.
 * smon에서 z로 부모를 끝내면 좀비는 init에게 넘어가 회수된다.
 * 잊어도 60초 뒤 부모가 끝나면서 같은 일이 일어난다.
 */
#include <stdio.h>
#include <unistd.h>

int main(void)
{
    pid_t pid = fork();

    if (pid < 0) {
        perror("fork");
        return 1;
    }
    if (pid == 0)
        _exit(0);               /* 자식: 바로 끝나 좀비가 된다 */

    printf("z: 부모 pid %d, 좀비 자식 pid %d (60초 동안 회수 안 함)\n",
           (int)getpid(), (int)pid);
    fflush(stdout);
    sleep(60);
    return 0;
}
