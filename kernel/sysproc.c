#include "types.h"
#include "riscv.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"
#include "vm.h"

uint64
sys_exit(void)
{
  int n;
  argint(0, &n);
  exit(n);
  return 0; // not reached
}

uint64
sys_getpid(void)
{
  return myproc()->pid;
}

uint64
sys_fork(void)
{
  return fork();
}

uint64
sys_wait(void)
{
  uint64 p;
  argaddr(0, &p);
  return wait(p);
}

/*
 * SYS_sbrk (调用号 12)
 *   a0 = n（可正可负）
 *   a1 = 策略：SBRK_EAGER / SBRK_LAZY
 *
 * 本实验实现 EAGER 语义：正增长立即分配物理页并建立映射；LAZY 暂按 EAGER 处理。
 * 返回值遵循 xv6 约定：
 *   n > 0  成功时返回“扩展前的堆顶”，也就是新分配区间的起始地址；
 *   n == 0 返回当前堆顶；
 *   n < 0  成功时返回“收缩前的堆顶”（旧边界）；
 *   失败    返回 -1，且本次已经分配的部分必须全部回滚。
 */
uint64
sys_sbrk(void)
{
  int n;
  int strategy;
  struct proc *p = myproc();
  uint64 oldsz = p->sz;

  argint(0, &n);
  argint(1, &strategy);

  // lab3 只要求 EAGER；LAZY 按 EAGER 执行（完整按需分页留待 lab5）。
  if (strategy != SBRK_EAGER && strategy != SBRK_LAZY)
    return -1;

  if (n == 0)
    return oldsz;

  if (growproc(n) < 0)
    return -1;

  return oldsz;
}

/*
 * SYS_dumps (调用号 23)：现场重放页表观测。
 * a0 = pid，<=0 表示当前进程。
 */
uint64
sys_dumps(void)
{
  int pid;

  argint(0, &pid);
  return dump_proc(pid);
}

uint64
sys_pause(void)
{
  int n;
  uint ticks0;

  argint(0, &n);
  acquire(&tickslock);
  ticks0 = ticks;
  while (ticks - ticks0 < (uint)n) {
    if (killed(myproc())) {
      release(&tickslock);
      return -1;
    }
    sleep(&ticks, &tickslock);
  }
  release(&tickslock);
  return 0;
}

uint64
sys_kill(void)
{
  int pid;

  argint(0, &pid);
  return kill(pid);
}

// return how many clock tick interrupts have occurred
// since start.
uint64
sys_uptime(void)
{
  uint xticks;

  acquire(&tickslock);
  xticks = ticks;
  release(&tickslock);
  return xticks;
}
