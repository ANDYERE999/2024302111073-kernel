// Sleeping locks (lab6 stage 1)

#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "proc.h"
#include "sleeplock.h"

void
initsleeplock(struct sleeplock *lk, char *name)
{
  initlock(&lk->lk, "sleep lock");
  lk->name = name;
  lk->locked = 0;
  lk->pid = 0;
}

// [Lab6 阶段一] 获取睡眠锁：用内部自旋锁 lk->lk 保护 locked 状态，
// 拿不到锁时调用 sleep 让出 CPU，避免持自旋锁等待磁盘中断导致死锁
void
acquiresleep(struct sleeplock *lk)
{
  acquire(&lk->lk);
  while (lk->locked) {
    sleep(lk, &lk->lk);
  }
  lk->locked = 1;
  lk->pid = myproc() ? myproc()->pid : 0;
  release(&lk->lk);
}

void
releasesleep(struct sleeplock *lk)
{
  acquire(&lk->lk);
  lk->locked = 0;
  lk->pid = 0;
  wakeup(lk);
  release(&lk->lk);
}

int
holdingsleep(struct sleeplock *lk)
{
  int r;
  int pid = myproc() ? myproc()->pid : 0;

  acquire(&lk->lk);
  r = lk->locked && (lk->pid == pid);
  release(&lk->lk);
  return r;
}
