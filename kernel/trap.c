#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"
#include "course_sid.h"

struct spinlock tickslock;
uint ticks;

extern char trampoline[], uservec[], userret[];

// in kernelvec.S, calls kerneltrap().
void kernelvec();

int devintr();
void uartintr(void);
uint64 usertrap(void);

void
trapinit(void)
{
  initlock(&tickslock, "time");
}

// set up to take exceptions and traps while in the kernel.
void
trapinithart(void)
{
  w_stvec((uint64)kernelvec);
}

//
// set up trapframe and control registers for a return to user space
//
void
usertrapret(void)
{
  struct proc *p = myproc();

  // we're about to switch the destination of traps from
  // kerneltrap() to usertrap(). because a trap from kernel
  // code to usertrap would be a disaster, turn off interrupts.
  intr_off();

  // send syscalls, interrupts, and exceptions to uservec in trampoline.S
  uint64 trampoline_uservec = TRAMPOLINE + ((uint64)uservec - (uint64)trampoline);
  w_stvec(trampoline_uservec);

  // set up trapframe values that uservec will need when
  // the process next traps into the kernel.
  p->trapframe->kernel_satp = r_satp();         // kernel page table
  p->trapframe->kernel_sp = p->kstack + PGSIZE; // process's kernel stack
  p->trapframe->kernel_trap = (uint64)usertrap;
  p->trapframe->kernel_hartid = r_tp();         // hartid for cpuid()

  // set up the registers that trampoline.S's sret will use
  // to get to user space.

  // set S Previous Privilege mode to User.
  unsigned long x = r_sstatus();
  x &= ~SSTATUS_SPP; // clear SPP to 0 for user mode
  x |= SSTATUS_SPIE; // enable interrupts in user mode
  w_sstatus(x);

  // set S Exception Program Counter to the saved user pc.
  w_sepc(p->trapframe->epc);

  // tell trampoline.S the user page table to switch to.
  uint64 satp = MAKE_SATP(p->pagetable);

  // jump to userret in trampoline.S at the top of memory
  uint64 trampoline_userret = TRAMPOLINE + ((uint64)userret - (uint64)trampoline);
  ((void (*)(uint64))trampoline_userret)(satp);
}

//
// handle an interrupt, exception, or system call from user space.
// called from trampoline.S
//
uint64
usertrap(void)
{
  int which_dev = 0;

  if ((r_sstatus() & SSTATUS_SPP) != 0)
    panic("usertrap: not from user mode");

  // send interrupts and exceptions to kerneltrap(),
  // since we're now in the kernel.
  w_stvec((uint64)kernelvec);

  struct proc *p = myproc();

  // save user program counter.
  p->trapframe->epc = r_sepc();

  if (r_scause() == 8) {
    // system call

    if (killed(p))
      exit(-1);

    // sepc points to the ecall instruction,
    // but we want to return to the next instruction.
    p->trapframe->epc += 4;

    // an interrupt will change sepc, scause, and sstatus,
    // so enable only now that we're done with those registers.
    intr_on();

    syscall();
  } else if ((which_dev = devintr()) != 0) {
    // ok
  } else if (r_scause() == 15) {
    /*
     * Store/AMO Page Fault（写缺页异常，scause == 15）：
     * 根据个性化参数 LAB5_KILL_SEMANTICS 处理已被标记 killed 的进程：
     *   0 = 立即终止且不执行 COW 页面复制；
     *   1 = 允许先完成当前缺页复制，再在 usertrap() 末尾检查 killed 退出。
     */
    uint64 va = r_stval();
#if LAB5_KILL_SEMANTICS == 0
    if (killed(p))
      exit(-1);
#endif
    // 合法 COW 页由 cow_alloc 完成分离或原地恢复 PTE_W；非法写入（如写代码段/guard 页）
    // 或物理内存耗尽返回 -1，打印异常信息并标记杀死当前用户进程，内核继续运行。
    if (cow_alloc(p->pagetable, va) < 0) {
      printf("usertrap: pid=%d store page fault scause=0x%lx va=0x%lx sepc=0x%lx, kill process\n",
             p->pid, r_scause(), va, r_sepc());
      setkilled(p);
    }
  } else if (r_scause() == 12 || r_scause() == 13) {
    /*
     * 用户态取指/读页错误：
     *   12 = instruction page fault（取指）
     *   13 = load page fault（读）
     * 常见来源：访问 guard 页、越过 sbrk 堆顶、访问未映射/无 PTE_U 的地址。
     * 这里只杀死当前用户进程，内核继续运行。
     */
    const char *kind = (r_scause() == 12) ? "instruction" : "load";
    printf("usertrap: pid=%d %s page fault scause=0x%lx va=0x%lx sepc=0x%lx, kill process\n",
           p->pid, kind, r_scause(), r_stval(), r_sepc());
    setkilled(p);
  } else {
    printf("usertrap(): unexpected scause 0x%lx pid=%d\n", r_scause(), p->pid);
    printf("            sepc=0x%lx stval=0x%lx\n", r_sepc(), r_stval());
    setkilled(p);
  }

  if (killed(p))
    exit(-1);

  // give up the CPU if this is a timer interrupt.
  // 按 support/schedstat.patch 规范：只统计从用户态进入的时钟中断，
  // 在决定让出前对当前进程累加 cpu_ticks 与 last_slice_ticks。
  if (which_dev == 2) {
    acquire(&p->lock);
    p->cpu_ticks++;
    p->last_slice_ticks++;
    release(&p->lock);
    yield();
  }

  usertrapret();
  return 0;
}

// interrupts and exceptions from kernel code go here via kernelvec,
// on whatever the current kernel stack is.
void
kerneltrap()
{
  int which_dev = 0;
  uint64 sepc = r_sepc();
  uint64 sstatus = r_sstatus();
  uint64 scause = r_scause();

  if ((sstatus & SSTATUS_SPP) == 0)
    panic("kerneltrap: not from supervisor mode");
  if (intr_get() != 0)
    panic("kerneltrap: interrupts enabled");

  if ((which_dev = devintr()) == 0) {
    printf("scause=0x%lx sepc=0x%lx stval=0x%lx\n", scause, r_sepc(), r_stval());
    panic("kerneltrap");
  }

  // give up the CPU if this is a timer interrupt.
  if (which_dev == 2 && myproc() != 0 && myproc()->state == RUNNING)
    yield();

  // the yield() may have caused some traps to occur,
  // so restore trap registers for use by kernelvec.S's sepc instruction.
  w_sepc(sepc);
  w_sstatus(sstatus);
}

void
clockintr()
{
  if (cpuid() == 0) {
    acquire(&tickslock);
    ticks++;
    wakeup(&ticks);
    release(&tickslock);
  }

  // ask for the next timer interrupt. 1000000 is about 0.1 sec.
  w_stimecmp(r_time() + 1000000);
}

// check if it's an external interrupt or software interrupt,
// and handle it.
// returns 2 if timer interrupt,
// 1 if other device,
// 0 if not recognized.
int
devintr()
{
  uint64 scause = r_scause();

  if (scause == 0x8000000000000009L) {
    // supervisor external interrupt, via PLIC.
    int irq = plic_claim();

    if (irq == UART0_IRQ) {
      uartintr();
    } else if (irq == VIRTIO0_IRQ) {
      // [Lab6 硬件接线] 分发 VirtIO 磁盘外部中断，唤醒等待 DMA 完成的进程
      virtio_disk_intr();
    } else if (irq) {
      printf("unexpected interrupt irq=%d\n", irq);
    }

    if (irq)
      plic_complete(irq);

    return 1;
  } else if (scause == 0x8000000000000005L) {
    // supervisor timer interrupt.
    clockintr();
    return 2;
  } else {
    return 0;
  }
}
