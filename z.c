#include <unistd.h>
/* 좀비를 하나 만들고 60초 동안 회수하지 않는 부모 */
int main(void){ if (fork() == 0) return 0; sleep(60); return 0; }
