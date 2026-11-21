/*
 * dump.c - 现场重放页表观测（lab3 回归）
 *
 * 在 shell 中执行 `dump`，会通过 SYS_dumps(27) 打印当前进程的页表。
 * 启动时 userinit() 已经自动打印过一次 sh 的页表；本程序用于验收现场
 * 按需重放，验证 dump_pagetable 不依赖某个固定进程。
 * 注：lab4 分配 23–25、lab5 分配 SYS_pmc=26，因此现场重放页表使用扩展
 * 调用号 27 并通过内联汇编触发，保持预置 gifts/user.h 与 usys.pl 只读。
 */
#include "kernel/types.h"
#include "user/user.h"

#define SYS_dumps 27

static int
dumps(int pid)
{
  int ret;
  asm volatile("li a7, %1\n"
               "mv a0, %2\n"
               "ecall\n"
               "mv %0, a0"
               : "=r"(ret)
               : "i"(SYS_dumps), "r"(pid)
               : "a7", "a0", "memory");
  return ret;
}

int
main(void)
{
  printf("dump: replay begin\n");
  if (dumps(0) < 0)
    printf("dump: cannot dump current process\n");
  printf("dump: replay end\n");
  exit(0);
}
