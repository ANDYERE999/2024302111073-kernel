// user/alt.c：两个子进程分别持续打印 A、B，验证时钟中断抢占与进程交替调度
#include "kernel/types.h"
#include "user/user.h"

static inline __attribute__((always_inline)) void
run(char c)
{
  for (int i = 0; i < 40; i++) {
    for (volatile int d = 0; d < 20000000; d++)
      ;
    write(1, &c, 1);
  }
  exit(0);
}

int
main(void)
{
  if (fork() == 0)
    run('A');
  if (fork() == 0)
    run('B');
  wait(0);
  wait(0);
  printf("\nalt done\n");
  exit(0);
}
