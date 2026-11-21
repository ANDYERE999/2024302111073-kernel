#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"
#include "ulayout.h"

struct cpu cpus[NCPU];

struct proc proc[NPROC];

struct proc *initproc;

int nextpid = 1;
struct spinlock pid_lock;

extern void forkret(void);
extern char trampoline[];
extern uint64 _uprog_table[];

// Helps ensure that wakeups of wait()ing
// parents are not lost. Helps obey the
// memory model when using p->parent.
// Must be acquired before any p->lock.
struct spinlock wait_lock;

void freeproc(struct proc *p);

/*
 * 在内嵌程序表中查找程序。
 *
 * lab3 扩展后的表项 ABI（由 Makefile 的 kernel/userimg.S 生成）：
 *   .quad start       内核镜像中平铺二进制的起始地址（装载到用户 VA 0）
 *   .quad bin_end     内核镜像中平铺二进制的结束地址
 *   .quad data_start  用户 VA：代码/只读段与数据段的页对齐边界
 *   .quad mem_end     用户 VA：程序虚拟内存结束地址（含 .bss）
 *   .asciz "name"
 *   .balign 8
 * 下一项从“本程序二进制结束地址”按 8 字节对齐开始。
 */
int
uprog_find(const char *name, uint64 *pstart, uint64 *pbinend,
           uint64 *pdatastart, uint64 *pmemend)
{
  char *p = (char *)_uprog_table;

  while (1) {
    uint64 start = *(uint64 *)p;
    uint64 bin_end = *(uint64 *)(p + 8);
    uint64 data_start = *(uint64 *)(p + 16);
    uint64 mem_end = *(uint64 *)(p + 24);

    // 哨兵项：四个字段全 0。
    if (start == 0 && bin_end == 0 && data_start == 0 && mem_end == 0)
      break;

    char *pname = p + 32;
    if (strcmp(name, pname) == 0) {
      *pstart = start;
      *pbinend = bin_end;
      *pdatastart = data_start;
      *pmemend = mem_end;
      return 0;
    }

    // 关键：下一项在“本程序二进制结束”之后，而不是名字之后。
    // Makefile 在 _uprog_*_end 之后有 .balign 8，因此按 bin_end 向上对齐。
    p = (char *)(((uint64)bin_end + 7) & ~7ULL);
  }
  return -1;
}

// Allocate a page for each process's kernel stack.
// Map it high in memory, followed and preceded by a
// guard page.
void
proc_mapstacks(pagetable_t kpgtbl)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    char *pa = kalloc();
    if (pa == 0)
      panic("kalloc");
    uint64 va = KSTACK((int)(p - proc));
    kvmmap(kpgtbl, va, (uint64)pa, PGSIZE, PTE_R | PTE_W);
  }
}

// initialize the proc table at boot time.
void
procinit(void)
{
  struct proc *p;

  initlock(&pid_lock, "nextpid");
  initlock(&wait_lock, "wait_lock");
  for (p = proc; p < &proc[NPROC]; p++) {
    initlock(&p->lock, "proc");
    p->state = UNUSED;
    p->kstack = KSTACK((int)(p - proc));
  }
}

// Must be called with interrupts disabled,
// to prevent race with process being moved
// to a different CPU.
int
cpuid()
{
  int id = r_tp();
  return id;
}

// Return this CPU's cpu struct.
// Interrupts must be disabled.
struct cpu*
mycpu(void)
{
  int id = cpuid();
  struct cpu *c = &cpus[id];
  return c;
}

// Return the current struct proc *, or zero if none.
struct proc*
myproc(void)
{
  push_off();
  struct cpu *c = mycpu();
  struct proc *p = c->proc;
  pop_off();
  return p;
}

int
allocpid()
{
  int pid;

  acquire(&pid_lock);
  pid = nextpid;
  nextpid = nextpid + 1;
  release(&pid_lock);

  return pid;
}

// Look in the process table for an UNUSED proc.
// If found, initialize state required to run in the kernel,
// and return with p->lock held.
// If there are no free procs, or a memory allocation fails, return 0.
struct proc*
allocproc(void)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == UNUSED) {
      goto found;
    } else {
      release(&p->lock);
    }
  }
  return 0;

found:
  p->pid = allocpid();
  p->state = USED;
  p->sz = 0;
  p->heapbase = 0;
  p->cpu_ticks = 0;
  p->last_slice_ticks = 0;
  p->tickets = LAB4_DEFAULT_TICKETS;
  p->cow_copies = 0;

  // Allocate a trapframe page.
  if ((p->trapframe = (struct trapframe *)kalloc()) == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // An empty user page table.
  p->pagetable = proc_pagetable(p);
  if (p->pagetable == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // Set up new context to start executing at forkret,
  // which returns to user space.
  memset(&p->context, 0, sizeof(p->context));
  p->context.ra = (uint64)forkret;
  p->context.sp = p->kstack + PGSIZE;

  return p;
}

// free a proc structure and the data hanging off it,
// including user pages.
// p->lock must be held.
void
freeproc(struct proc *p)
{
  if (p->trapframe)
    kfree((void *)p->trapframe);
  p->trapframe = 0;
  if (p->pagetable)
    proc_freepagetable(p->pagetable, p->sz);
  p->pagetable = 0;
  p->sz = 0;
  p->heapbase = 0;
  p->pid = 0;
  p->parent = 0;
  p->name[0] = 0;
  p->chan = 0;
  p->killed = 0;
  p->xstate = 0;
  p->cpu_ticks = 0;
  p->last_slice_ticks = 0;
  p->tickets = 0;
  p->cow_copies = 0;
  p->state = UNUSED;
}

// Create a user page table for a given process, with no user memory,
// but with trampoline and trapframe pages.
pagetable_t
proc_pagetable(struct proc *p)
{
  pagetable_t pagetable;

  // An empty page table.
  pagetable = uvmcreate();
  if (pagetable == 0)
    return 0;

  // map the trampoline code (for system call return)
  // at the highest user virtual address.
  // only the supervisor uses it, on the way
  // to/from user space, so not PTE_U.
  if (mappages(pagetable, TRAMPOLINE, PGSIZE, (uint64)trampoline, PTE_R | PTE_X) < 0) {
    uvmfree(pagetable, 0);
    return 0;
  }

  // map the trapframe page just below the trampoline page, for
  // trampoline.S.
  if (mappages(pagetable, TRAPFRAME, PGSIZE, (uint64)(p->trapframe), PTE_R | PTE_W) < 0) {
    uvmunmap(pagetable, TRAMPOLINE, 1, 0);
    uvmfree(pagetable, 0);
    return 0;
  }

  return pagetable;
}

// Free a process's page table, and free the
// physical memory it refers to.
void
proc_freepagetable(pagetable_t pagetable, uint64 sz)
{
  uvmunmap(pagetable, TRAMPOLINE, 1, 0);
  uvmunmap(pagetable, TRAPFRAME, 1, 0);
  uvmfree(pagetable, sz);
}

/*
 * 现场重放页表 dump。
 *   pid <= 0：打印当前进程（通常是从 sh fork 出来的 dump 程序本身）；
 *   pid >  0：在进程表中查找该 pid 并打印目标进程页表。
 * 不硬编码“全局唯一进程”，因此 lab4 调度器改造后仍可复用。
 */
int
dump_proc(int pid)
{
  struct proc *p;

  if (pid <= 0) {
    p = myproc();
    if (p == 0 || p->pagetable == 0)
      return -1;
    dump_pagetable(p->pagetable);
    return 0;
  }

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->pid == pid && p->state != UNUSED) {
      dump_pagetable(p->pagetable);
      release(&p->lock);
      return 0;
    }
    release(&p->lock);
  }
  return -1;
}

/*
 * Set up first user process (loads sh from _uprog_table).
 *
 * 装载流程与 lab3 用户布局：
 *   1. 解析 sh 的二进制范围、代码/数据边界、含 bss 的内存范围；
 *   2. 在用户页表中映射代码段（r-xu）与数据段（rw-u）；
 *   3. 在数据段后留 LAB3_GUARD_PAGES 页不映射的 guard 空洞；
 *   4. 映射 USERSTACK 页用户栈；
 *   5. p->sz = heapbase = 栈顶，sbrk 从这里向上扩展。
 */
void
userinit(void)
{
  struct proc *p;

  p = allocproc();
  initproc = p;

  uint64 start = 0, bin_end = 0, data_start = 0, mem_end = 0;
  if (uprog_find("sh", &start, &bin_end, &data_start, &mem_end) < 0)
    panic("userinit: sh not found in _uprog_table");

  uint64 filesz = bin_end - start; // 两个都是内核镜像内地址
  uint64 memsz = mem_end;          // end 是用户虚拟地址，镜像起点为 0
  if (filesz == 0 || memsz < filesz)
    panic("userinit: bad sh image");

  uint64 image_end = PGROUNDUP(memsz);
  uint64 heapbase = USER_HEAP_BASE(image_end);
  if (heapbase >= TRAPFRAME)
    panic("userinit: image too large");

  // 代码段 + 数据段 + bss。
  if (uvmload(p->pagetable, start, filesz, memsz, data_start) < 0)
    panic("userinit: uvmload failed");

  // guard 页之后的用户栈（可读写、用户态可访问）。
  if (uvmallocat(p->pagetable, USER_STACK_BASE(image_end),
                 USER_STACK_PAGES, PTE_R | PTE_W) < 0)
    panic("userinit: user stack failed");

#if LAB5_REFCNT_SCHEME == 2
  // 方案 2（页表反向扫描）自测核对：验证单进程页表反向扫描映射数与 refcnt[] 一致。
  {
    uint64 code_pa = walkaddr(p->pagetable, 0, PTE_R);
    if (code_pa == 0 ||
        uvm_scan_refcnt(p->pagetable, code_pa) != (int)kref_get(code_pa))
      panic("userinit: scheme2 scan refcnt mismatch");
  }
#endif

  p->sz = heapbase;
  p->heapbase = heapbase;

  // prepare user register state
  p->trapframe->epc = 0;       // user main starts at virtual address 0
  p->trapframe->sp = heapbase; // 用户栈顶（栈向下增长）

  safestrcpy(p->name, "sh", sizeof(p->name));

  p->state = RUNNABLE;

  /*
   * dump_pagetable 观测规范：首个用户进程页表装配完成、返回用户态之前
   * 自动输出一次，便于和 lab0 地址空间快照图逐项对照。
   */
  dump_pagetable(p->pagetable);

  release(&p->lock);
}

/*
 * Grow or shrink user memory by n bytes.
 * 只允许在 [heapbase, ...) 的堆区操作：
 *   n > 0：uvmalloc 逐页分配并映射，失败自动回滚本次新增部分；
 *   n < 0：uvmdealloc 解除堆顶页映射，不能缩到 heapbase 以下；
 *   n = 0：由 sys_sbrk 直接返回当前堆顶。
 * 返回值：0 成功，-1 失败。
 */
int
growproc(int n)
{
  struct proc *p = myproc();
  uint64 oldsz = p->sz;

  if (n > 0) {
    uint64 newsz = oldsz + (uint64)n;
    // 防止 64 位地址回绕；同时不能越过 trapframe 所在的高地址区。
    if (newsz < oldsz || newsz >= TRAPFRAME)
      return -1;
    newsz = uvmalloc(p->pagetable, oldsz, newsz, 0);
    if (newsz == 0)
      return -1;
    p->sz = newsz;
  } else if (n < 0) {
    uint64 dec = (uint64)(-(long)n);
    // 不允许把堆缩到 heapbase 以下（否则会误拆用户栈/guard/代码）。
    if (dec > p->sz - p->heapbase)
      return -1;
    p->sz = uvmdealloc(p->pagetable, p->sz, p->sz - dec);
  }
  return 0;
}

// Create a new process, copying the parent.
// Sets up child kernel stack to return as from fork() system call.
int
fork(void)
{
  int pid;
  struct proc *np;
  struct proc *p = myproc();

  // Allocate process.
  if ((np = allocproc()) == 0) {
    return -1;
  }

  // Copy user memory from parent to child.
  if (uvmcopy(p->pagetable, np->pagetable, p->sz) < 0) {
    freeproc(np);
    release(&np->lock);
    return -1;
  }
  np->sz = p->sz;
  np->heapbase = p->heapbase;

  // copy saved user registers.
  *(np->trapframe) = *(p->trapframe);

  // Cause fork to return 0 in the child.
  np->trapframe->a0 = 0;

  safestrcpy(np->name, p->name, sizeof(p->name));

  pid = np->pid;

  release(&np->lock);

  acquire(&wait_lock);
  np->parent = p;
  release(&wait_lock);

  acquire(&np->lock);
  np->state = RUNNABLE;
  release(&np->lock);

  return pid;
}

// Exit the current process.  Does not return.
// An exited process remains in the zombie state
// until its parent calls wait().
void
exit(int status)
{
  struct proc *p = myproc();

  if (p == initproc)
    panic("init exiting");

  acquire(&wait_lock);

  // Pass any abandoned children to initproc.
  for (struct proc *pp = proc; pp < &proc[NPROC]; pp++) {
    if (pp->parent == p) {
      pp->parent = initproc;
      wakeup(initproc);
    }
  }

  // Parent might be sleeping in wait().
  wakeup(p->parent);

  acquire(&p->lock);

  p->xstate = status;
  p->state = ZOMBIE;

  release(&wait_lock);

  // Jump into the scheduler, never to return.
  sched();
  panic("zombie exit");
}

// Wait for a child process to exit and return its pid.
// Return -1 if this process has no children.
int
wait(uint64 addr)
{
  struct proc *pp;
  int havekids, pid;
  struct proc *p = myproc();

  acquire(&wait_lock);

  for (;;) {
    havekids = 0;
    for (pp = proc; pp < &proc[NPROC]; pp++) {
      if (pp->parent == p) {
        acquire(&pp->lock);
        havekids = 1;
        if (pp->state == ZOMBIE) {
          // Found one.
          pid = pp->pid;
          if (addr != 0 && copyout(p->pagetable, addr, (char *)&pp->xstate, sizeof(pp->xstate)) < 0) {
            release(&pp->lock);
            release(&wait_lock);
            return -1;
          }
          freeproc(pp);
          release(&pp->lock);
          release(&wait_lock);
          return pid;
        }
        release(&pp->lock);
      }
    }

    // No point waiting if we don't have any children.
    if (!havekids || killed(p)) {
      release(&wait_lock);
      return -1;
    }

    // Wait for a child to exit.
    sleep(p, &wait_lock);
  }
}

/*
 * 彩票调度伪随机数发生器（64 位 Knuth MMIX 线性同余发生器 LCG）
 * 首次调用时以硬件计时器 r_time() 作为种子初始化，之后执行 x = x * a + c，
 * 取高 32 位作为均匀分布随机数，避免低位短周期相关性。
 */
static uint64 lottery_seed = 0;

static uint32
lottery_rand(void)
{
  uint64 s = __atomic_load_n(&lottery_seed, __ATOMIC_RELAXED);
  if (s == 0) {
    s = r_time() ^ 0x9e3779b97f4a7c15ULL ^ ((uint64)cpuid() << 32);
    if (s == 0)
      s = 1;
  }
  s = s * 6364136223846793005ULL + 1442695040888963407ULL;
  __atomic_store_n(&lottery_seed, s, __ATOMIC_RELAXED);
  return (uint32)(s >> 32);
}

// Per-CPU process scheduler.
// Each CPU calls scheduler() after setting itself up.
// Scheduler never returns.  It loops, doing:
//  - choose a process to run (LAB4_POLICY_ID = 3: Lottery Scheduling).
//  - swtch to start running that process.
//  - eventually that process transfers control
//    via swtch back to the scheduler.
void
scheduler(void)
{
  struct proc *p;
  struct cpu *c = mycpu();
  int rr_idx = cpuid();

  c->proc = 0;
  for (;;) {
    // Avoid deadlock by ensuring that devices can interrupt.
    intr_on();

    int total_tickets = 0;
    int runnable_count = 0;
    int rr_base = (rr_idx + 1) % NPROC;

    // 第一趟扫描：统计当前所有 RUNNABLE 就绪进程及其总票数
    for (int i = 0; i < NPROC; i++) {
      p = &proc[(rr_base + i) % NPROC];
      acquire(&p->lock);
      if (p->state == RUNNABLE) {
        int t = p->tickets;
        if (t < 1)
          t = 1;
        total_tickets += t;
        runnable_count++;
      }
      release(&p->lock);
    }

    // 若整轮扫描无任何就绪进程，执行 wfi 暂停 CPU 等待下一次外部/时钟中断唤醒
    if (runnable_count == 0 || total_tickets <= 0) {
      asm volatile("wfi");
      continue;
    }

    // 抽取中奖票号 win ∈ [0, total_tickets - 1]
    uint32 win = lottery_rand() % (uint32)total_tickets;
    int acc = 0;

    // 第二趟扫描：从轮转游标 rr_base 出发累加票数，定位中奖进程并切入运行
    for (int i = 0; i < NPROC; i++) {
      int idx = (rr_base + i) % NPROC;
      p = &proc[idx];
      acquire(&p->lock);
      if (p->state == RUNNABLE) {
        int t = p->tickets;
        if (t < 1)
          t = 1;
        acc += t;
        if ((uint32)acc > win) {
          // Switch to chosen process.  It is the process's job
          // to release its lock and then reacquire it
          // before jumping back to us.
          p->state = RUNNING;
          p->last_slice_ticks = 0;
          c->proc = p;
          rr_idx = idx;
          swtch(&c->context, &p->context);

          // Process is done running for now.
          // It should have changed its p->state before coming back.
          c->proc = 0;
          release(&p->lock);
          break;
        }
      }
      release(&p->lock);
    }
  }
}

// Switch to scheduler.  Must hold only p->lock
// and have changed proc->state. Saves and restores
// intena because intena is a property of this
// kernel thread, not this CPU. It should
// be proc->intena and proc->noff, but that would
// break in the few places where a lock is held but
// there's no process.
void
sched(void)
{
  int intena;
  struct proc *p = myproc();

  if (!holding(&p->lock))
    panic("sched p->lock");
  if (mycpu()->noff != 1)
    panic("sched locks");
  if (p->state == RUNNING)
    panic("sched running");
  if (intr_get())
    panic("sched interruptible");

  intena = mycpu()->intena;
  swtch(&p->context, &mycpu()->context);
  mycpu()->intena = intena;
}

// Give up the CPU for one scheduling round.
void
yield(void)
{
  struct proc *p = myproc();
  acquire(&p->lock);
  p->state = RUNNABLE;
  sched();
  release(&p->lock);
}

// A fork child's very first scheduling by scheduler()
// will swtch to forkret.
void
forkret(void)
{
  static int first = 1;

  // Still holding p->lock from scheduler.
  release(&myproc()->lock);

  if (first) {
    first = 0;
  }

  usertrapret();
}

// Atomically release lock and sleep on chan.
// Reacquires lock when awakened.
void
sleep(void *chan, struct spinlock *lk)
{
  struct proc *p = myproc();

  // Must acquire p->lock in order to
  // change p->state and then call sched.
  // Once we hold p->lock, we can be
  // guaranteed that we won't miss any wakeup
  // (wakeup locks p->lock),
  // so it's okay to release lk.

  acquire(&p->lock);
  release(lk);

  // Go to sleep.
  p->chan = chan;
  p->state = SLEEPING;

  sched();

  // Tidy up.
  p->chan = 0;

  // Reacquire original lock.
  release(&p->lock);
  acquire(lk);
}

// Wake up all processes sleeping on chan.
// Must be called without any p->lock.
void
wakeup(void *chan)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    if (p != myproc()) {
      acquire(&p->lock);
      if (p->state == SLEEPING && p->chan == chan) {
        p->state = RUNNABLE;
      }
      release(&p->lock);
    }
  }
}

// Kill the process with the given pid.
// The victim won't exit until it tries to return
// to user space (see usertrap() in trap.c).
int
kill(int pid)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->pid == pid) {
      p->killed = 1;
      if (p->state == SLEEPING) {
        // Wake process from sleep().
        p->state = RUNNABLE;
      }
      release(&p->lock);
      return 0;
    }
    release(&p->lock);
  }
  return -1;
}

void
setkilled(struct proc *p)
{
  acquire(&p->lock);
  p->killed = 1;
  release(&p->lock);
}

int
killed(struct proc *p)
{
  int k;

  acquire(&p->lock);
  k = p->killed;
  release(&p->lock);
  return k;
}

// Copy to either a user address, or one of the kernel's
// addresses, depending on user_dst.
int
either_copyout(int user_dst, uint64 dst, void *src, uint64 len)
{
  struct proc *p = myproc();
  if (user_dst) {
    return copyout(p->pagetable, dst, src, len);
  } else {
    memmove((char *)dst, src, len);
    return 0;
  }
}

// Copy from either a user address, or one of the kernel's
// addresses, depending on user_src.
int
either_copyin(void *dst, int user_src, uint64 src, uint64 len)
{
  struct proc *p = myproc();
  if (user_src) {
    return copyin(p->pagetable, dst, src, len);
  } else {
    memmove(dst, (char *)src, len);
    return 0;
  }
}

// Print a process listing to console.  For debugging.
// Runs when user types ^P on console.
// No lock to avoid wedging a stuck machine further.
void
procdump(void)
{
  static char *states[] = {
  [UNUSED]    "unused",
  [USED]      "used",
  [SLEEPING]  "sleep ",
  [RUNNABLE]  "runble",
  [RUNNING]   "run   ",
  [ZOMBIE]    "zombie"
  };
  struct proc *p;
  char *state;

  printf("\n");
  for (p = proc; p < &proc[NPROC]; p++) {
    if (p->state == UNUSED)
      continue;
    if (p->state >= 0 && p->state < NELEM(states) && states[p->state])
      state = states[p->state];
    else
      state = "???";
    printf("%d %s %s tickets=%d cpu_ticks=%d last_slice=%d\n",
           p->pid, state, p->name, p->tickets, p->cpu_ticks, p->last_slice_ticks);
  }
}
