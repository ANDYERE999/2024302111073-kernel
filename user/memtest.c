/*
 * memtest.c - lab3 自测用例（非官方，供设计笔记/现场演示）
 *
 * 覆盖三件事：
 *   1. 跨页受控拷贝：用户缓冲区跨两个物理页，write 的 copyin 必须逐页正确搬运；
 *   2. fork 物理隔离：子进程修改全局变量和堆，父进程不受影响；
 *   3. guard page：子进程写用户栈下方的保护页，应触发缺页并被内核安全终止。
 */
#include "kernel/types.h"
#include "kernel/riscv.h"
#include "user/user.h"

static volatile int gv = 7;  // 已初始化数据，位于 rw-u 数据页

int
main(void)
{
  // 申请两页堆空间（sbrk 返回旧堆顶 = 新区域起始地址）。
  char *p = sbrk(2 * PGSIZE);
  if (p == SBRK_ERROR || p == 0) {
    printf("TEST-CROSS FAIL: sbrk\n");
    exit(1);
  }

  for (int i = 0; i < 2 * PGSIZE; i++)
    p[i] = 'A';

  // 让 32 字节缓冲区从第一页末尾开始，跨越 0x1000 边界。
  for (int i = 0; i < 32; i++)
    p[PGSIZE - 16 + i] = 'a' + (i % 26);

  int n = write(1, p + PGSIZE - 16, 32);
  write(1, "\n", 1);
  if (n == 32)
    printf("TEST-CROSS PASS: cross-page write copied %d bytes\n", n);
  else
    printf("TEST-CROSS FAIL: write returned %d\n", n);

  // fork 深拷贝：子进程改 gv 和 p[0]，父进程应看到原值。
  int pid = fork();
  if (pid == 0) {
    gv = 99;
    p[0] = 'X';
    exit(0);
  }
  int st;
  wait(&st);
  if (gv == 7 && p[0] == 'A')
    printf("TEST-FORK PASS: parent memory isolated from child\n");
  else
    printf("TEST-FORK FAIL: gv=%d p0=%c\n", gv, p[0]);

  // guard page：p 是堆起点，也是用户栈顶；p-2*PGSIZE 落在 guard 空洞内。
  pid = fork();
  if (pid == 0) {
    char *guard = p - 2 * PGSIZE;
    *guard = 1;                 // 未映射，必须触发 store page fault
    printf("TEST-GUARD FAIL: guard write survived\n");
    exit(0);
  }
  wait(&st);
  if (st != 0)
    printf("TEST-GUARD PASS: guard access killed (status=%d)\n", st);
  else
    printf("TEST-GUARD FAIL: child exited normally\n");

  exit(0);
}
