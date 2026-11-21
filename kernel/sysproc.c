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
  if (n < 0)
    n = 0;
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

/*
 * SYS_schedstat (调用号 23)
 *   int schedstat(int pid, int *cpu_ticks, int *last_slice_ticks);
 *   pid == -1 表示查询自身；目标须为存活进程（SLEEPING/RUNNABLE/RUNNING），
 *   不存在或已退出（ZOMBIE）返回 -1。
 *   持 p->lock 读取计数，释放锁后经 copyout 写回用户空间。
 */
uint64
sys_schedstat(void)
{
  int pid;
  uint64 cpu_addr, slice_addr;
  int cpu_ticks = 0, last_slice_ticks = 0;
  int found = 0;
  struct proc *cur = myproc();

  argint(0, &pid);
  argaddr(1, &cpu_addr);
  argaddr(2, &slice_addr);

  if (cpu_addr == 0 || slice_addr == 0)
    return -1;

  if (pid == -1) {
    acquire(&cur->lock);
    if (cur->state == SLEEPING || cur->state == RUNNABLE || cur->state == RUNNING) {
      cpu_ticks = cur->cpu_ticks;
      last_slice_ticks = cur->last_slice_ticks;
      found = 1;
    }
    release(&cur->lock);
  } else if (pid > 0) {
    for (struct proc *p = proc; p < &proc[NPROC]; p++) {
      acquire(&p->lock);
      if (p->pid == pid &&
          (p->state == SLEEPING || p->state == RUNNABLE || p->state == RUNNING)) {
        cpu_ticks = p->cpu_ticks;
        last_slice_ticks = p->last_slice_ticks;
        found = 1;
        release(&p->lock);
        break;
      }
      release(&p->lock);
    }
  }

  if (!found)
    return -1;

  if (copyout(cur->pagetable, cpu_addr, (char *)&cpu_ticks, sizeof(cpu_ticks)) < 0)
    return -1;
  if (copyout(cur->pagetable, slice_addr, (char *)&last_slice_ticks, sizeof(last_slice_ticks)) < 0)
    return -1;

  return 0;
}

/*
 * SYS_time_rdtime (调用号 24)
 *   unsigned long time_rdtime(void);
 *   返回硬件计时器 time CSR 当前值（QEMU virt 10MHz），不是 tick。
 */
uint64
sys_time_rdtime(void)
{
  return r_time();
}

/*
 * SYS_setickets (调用号 25)
 *   int setickets(int tickets);
 *   设置当前进程票数，覆盖默认票数；tickets < 1 返回 -1，成功返回 0。
 */
uint64
sys_setickets(void)
{
  int n;
  struct proc *p = myproc();

  argint(0, &n);
  if (n < 1)
    return -1;

  acquire(&p->lock);
  p->tickets = n;
  release(&p->lock);
  return 0;
}

/*
 * SYS_pmc (调用号 26)：物理内存计数观测系统调用（lab5 §2.2）
 *   which == 0 : 返回自启动以来 cow_alloc 实际分配新物理页并完成拷贝的累计次数
 *                （refcnt == 1 原地恢复 PTE_W 不计入）；
 *   which == 1 : 返回当前物理页池中满足 refcnt > 1 的共享物理页总数；
 *   其余值     : 返回 -1。
 */
uint64
sys_pmc(void)
{
  int which;

  argint(0, &which);
  if (which == 0)
    return kcow_copy_count();
  if (which == 1)
    return kshared_count();
  return (uint64)-1;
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
