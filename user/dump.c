/*
 * dump.c - 现场重放页表观测（lab3）
 *
 * 在 shell 中执行 `dump`，会通过 SYS_dumps 打印当前进程的页表。
 * 启动时 userinit() 已经自动打印过一次 sh 的页表；本程序用于验收现场
 * 按需重放，验证 dump_pagetable 不依赖某个固定进程。
 */
#include "kernel/types.h"
#include "user/user.h"

int
main(void)
{
  printf("dump: replay begin\n");
  if (dumps(0) < 0)
    printf("dump: cannot dump current process\n");
  printf("dump: replay end\n");
  exit(0);
}
