/*
 * vm.c - SV39 三级页表、用户地址空间与受控内存拷贝（lab3 核心）
 *
 * 本文件实现：
 *   1. 内核页表 kvmmake/kvminit/kvminithart；
 *   2. 页表遍历 walk，以及带“失败回滚”的 mappages；
 *   3. 用户地址空间的创建、装载、复制、释放；
 *   4. copyin/copyout/copyinstr 受控拷贝（绝不直接解引用用户指针）；
 *   5. dump_pagetable 页表观测输出。
 *
 * 重要不变式：
 *   - mappages 只负责“页表页”的生命周期。调用者传入的物理页（pa）由调用者
 *     负责释放；mappages 失败时会拆除本次调用已经建立的叶子映射并回收本次
 *     新建的空页表页，但不会 kfree(pa)。
 *   - 用户页表叶子必须带 PTE_U 才能被用户态访问；trapframe/trampoline 不带
 *     PTE_U，因此用户无法直接读写。
 *   - 保护页（guard）不建立任何映射。uvmunmap/uvmcopy 遇到空洞必须跳过。
 */

#include "param.h"
#include "types.h"
#include "memlayout.h"
#include "riscv.h"
#include "defs.h"
#include "spinlock.h"
#include "proc.h"
#include "ulayout.h"
#include "vm.h"
#include "course_sid.h"

/*
 * the kernel's page table.
 */
pagetable_t kernel_pagetable;

/*
 * 写时复制（COW）全局自旋锁：
 * 串行化双核（-smp 2）下对同一共享物理页的 refcnt 读取、分离拷贝与递减操作，
 * 防止两颗核心同时看到 refcnt == 2 而各自触发一次冗余拷贝（导致 cowpair 计数偏差）。
 * 锁序约束：cow_lock -> kmem.lock（绝不在持有 cow_lock 时调用 printf 或获取 p->lock）。
 */
static struct spinlock cow_lock;

extern char etext[];     // kernel.ld sets this to end of kernel code.
extern char trampoline[]; // trampoline.S

// ---------------------------------------------------------------------------
// 内核页表
// ---------------------------------------------------------------------------

// Make a direct-map page table for the kernel.
pagetable_t
kvmmake(void)
{
  pagetable_t kpgtbl;

  kpgtbl = (pagetable_t)kalloc();
  if (kpgtbl == 0)
    panic("kvmmake: kalloc");
  memset(kpgtbl, 0, PGSIZE);

  // UART 寄存器：内核 console.c 直接读写，必须恒等映射。
  kvmmap(kpgtbl, UART0, UART0, PGSIZE, PTE_R | PTE_W);

  // [Lab6 硬件接线] VirtIO 磁盘 MMIO 寄存器恒等映射（避免访盘触发 S 态页错误）
  kvmmap(kpgtbl, VIRTIO0, VIRTIO0, PGSIZE, PTE_R | PTE_W);

  // [Lab6 硬件接线] SiFive 测试复位设备恒等映射（供 crash_at 写 0x7777 触发热复位）
  kvmmap(kpgtbl, TEST_DEVICE_PA, TEST_DEVICE_PA, PGSIZE, PTE_R | PTE_W);

  // PLIC：内核 plic.c 进行 claim/complete，必须恒等映射。
  kvmmap(kpgtbl, PLIC, PLIC, 0x4000000, PTE_R | PTE_W);

  /*
   * CLINT 说明：
   *   本内核的时钟通过 rdtime 与 stimecmp CSR（sstc 扩展）完成，clockintr()
   *   不直接访问 CLINT 的 MMIO 寄存器，因此不需要映射 CLINT。若后续改成
   *   CLINT 定时器，则必须在此补上 CLINT_BASE 的恒等映射。
   */

  // 内核代码段：可读可执行，不可写。
  kvmmap(kpgtbl, KERNBASE, KERNBASE, (uint64)etext - KERNBASE,
         PTE_R | PTE_X);

  /*
   * 内核数据段 + 全部可用物理内存：必须一直映射到 PHYSTOP，而不能只映射到
   * 内核镜像末尾。原因：开启分页后，内核通过恒等映射直接读写 kalloc 返回的
   * 页表页、用户数据页、内核栈页，这些页分布在整个 [kernel_end, PHYSTOP)。
   */
  kvmmap(kpgtbl, (uint64)etext, (uint64)etext,
         PHYSTOP - (uint64)etext, PTE_R | PTE_W);

  // 跳板页在内核页表与每个用户页表中都映射到同一个高虚拟地址 TRAMPOLINE。
  kvmmap(kpgtbl, TRAMPOLINE, (uint64)trampoline, PGSIZE, PTE_R | PTE_X);

  // 为每个进程分配并映射内核栈（高地址，KSTACK 宏）。
  proc_mapstacks(kpgtbl);

  return kpgtbl;
}

// add a mapping to the kernel page table.
// only used when booting.
// does not flush TLB or enable paging.
void
kvmmap(pagetable_t kpgtbl, uint64 va, uint64 pa, uint64 sz, int perm)
{
  if (mappages(kpgtbl, va, sz, pa, perm) != 0)
    panic("kvmmap");
}

// Initialize the kernel_pagetable, shared by all CPUs.
void
kvminit(void)
{
  initlock(&cow_lock, "cow");
  kernel_pagetable = kvmmake();
}

// Switch the current CPU's h/w page table register to
// the kernel's page table, and enable paging.
void
kvminithart(void)
{
  // 等待之前的页表写入完成，再切换 satp。
  sfence_vma();

  w_satp(MAKE_SATP(kernel_pagetable));

  // 清掉可能残留的 TLB 表项，保证新映射立即生效。
  sfence_vma();
}

// ---------------------------------------------------------------------------
// 页表遍历与映射建立
// ---------------------------------------------------------------------------

// 释放“已经没有任何有效表项”的页表页，返回该级页表是否为空。
// level: 2 = 根页表，1 = 中间级，0 = 叶子页表。
// 只应由 mappages 回滚路径调用；根页表本身不会被释放。
static int
vm_prune(pagetable_t pagetable, int level)
{
  int empty = 1;

  for (int i = 0; i < 512; i++) {
    pte_t pte = pagetable[i];
    if ((pte & PTE_V) == 0)
      continue;

    if (pte & (PTE_R | PTE_W | PTE_X)) {
      // 叶子表项：该页表非空。
      empty = 0;
    } else if (level > 0) {
      // 非叶子表项：递归检查下一级，若下一级为空则回收它。
      pagetable_t child = (pagetable_t)PTE2PA(pte);
      if (vm_prune(child, level - 1)) {
        pagetable[i] = 0;
        kfree(child);
      } else {
        empty = 0;
      }
    } else {
      // level 0 不应出现非叶子表项；保守地视为非空。
      empty = 0;
    }
  }
  return empty;
}

/*
 * 带“新建页表页记录”的 walk。
 *
 * 当 alloc != 0 且中间级页表缺失时，本函数会 kalloc 新页表页。若中途分配失败，
 * 会把本次已经新建的页表页按逆序释放（并清掉父表中的指针），保证不泄漏。
 *
 * parents[i] 指向“父页表中指向新页表页的那个 PTE 槽位”；
 * newpas[i]  是新页表页的物理地址。最多记录 2 个（L1、L0 各一个）。
 */
static pte_t *
walk_alloc_track(pagetable_t pagetable, uint64 va,
                 pte_t **parents, uint64 *newpas, int *nnew)
{
  for (int level = 2; level > 0; level--) {
    pte_t *pte = &pagetable[PX(level, va)];

    if (*pte & PTE_V) {
      // 中间级出现叶子表项说明页表结构损坏（本实验不使用大页）。
      if (*pte & (PTE_R | PTE_W | PTE_X))
        goto fail;
      pagetable = (pagetable_t)PTE2PA(*pte);
    } else {
      if (*nnew >= 2)
        goto fail;

      char *mem = kalloc();
      if (mem == 0)
        goto fail;

      memset(mem, 0, PGSIZE);
      *pte = PA2PTE(mem) | PTE_V;

      // 记录“父 PTE 槽位 -> 新页表页”，失败时逆序撤销。
      parents[*nnew] = pte;
      newpas[*nnew] = (uint64)mem;
      (*nnew)++;
      pagetable = (pagetable_t)mem;
    }
  }

  return &pagetable[PX(0, va)];

fail:
  // 逆序释放：先释放 L0，再释放 L1；清 PTE 时父页表仍然有效。
  for (int i = *nnew - 1; i >= 0; i--) {
    *parents[i] = 0;
    kfree((void *)newpas[i]);
  }
  *nnew = 0;
  return 0;
}

/*
 * 返回虚拟地址 va 对应的叶子 PTE 指针；alloc=0 时中间级缺失返回 0。
 * 返回 PTE 指针（而不是物理地址）的原因：调用者需要读/改权限位、重新指向
 * 物理页，或判断 PTE_V/PTE_U；物理地址可以由 PTE2PA(*pte) 随时得到。
 */
pte_t *
walk(pagetable_t pagetable, uint64 va, int alloc)
{
  if (pagetable == 0 || va >= MAXVA)
    return 0;

  if (!alloc) {
    for (int level = 2; level > 0; level--) {
      pte_t *pte = &pagetable[PX(level, va)];
      if ((*pte & PTE_V) == 0)
        return 0;
      if (*pte & (PTE_R | PTE_W | PTE_X))
        return 0;
      pagetable = (pagetable_t)PTE2PA(*pte);
    }
    return &pagetable[PX(0, va)];
  }

  pte_t *parents[2];
  uint64 newpas[2];
  int nnew = 0;
  return walk_alloc_track(pagetable, va, parents, newpas, &nnew);
}

/*
 * 查用户虚拟地址对应的物理地址。
 * perm 指定额外要求的权限位（copyin 用 PTE_R，copyout 用 PTE_W）。
 * 返回 0 表示地址非法/未映射/不是用户页/权限不足。
 */
uint64
walkaddr(pagetable_t pagetable, uint64 va, int perm)
{
  if (va >= MAXVA)
    return 0;

  pte_t *pte = walk(pagetable, va, 0);
  if (pte == 0)
    return 0;
  if ((*pte & PTE_V) == 0)
    return 0;
  if ((*pte & PTE_U) == 0)
    return 0;
  if ((*pte & perm) != perm)
    return 0;

  return PTE2PA(*pte);
}

/*
 * 为 [va, va+size) 建立到 [pa, pa+size) 的映射。
 *
 * 回滚不变式（本实验核心考查点）：
 *   - 若第 N 页的中间页表分配失败，先由 walk_alloc_track 回收本页新建的
 *     页表页；随后本函数拆除本次调用已经建立的 [va, a) 叶子映射，并调用
 *     vm_prune 回收那些已经变空的页表页。
 *   - 传入的物理页 pa 不会被本函数释放；调用者拥有 pa 的生命周期。
 *   - 重复映射返回 -1，不 panic；内核 kvmmap 在启动期若失败会 panic。
 */
int
mappages(pagetable_t pagetable, uint64 va, uint64 size, uint64 pa, int perm)
{
  uint64 a, last;

  if (pagetable == 0 || size == 0)
    return -1;
  if ((va % PGSIZE) != 0 || (size % PGSIZE) != 0)
    return -1;
  // 防止 va + size 溢出或越过 SV39 可表示范围。
  if (va >= MAXVA || size > MAXVA - va)
    return -1;

  a = va;
  last = va + size - PGSIZE;

  for (;;) {
    pte_t *parents[2];
    uint64 newpas[2];
    int nnew = 0;

    pte_t *pte = walk_alloc_track(pagetable, a, parents, newpas, &nnew);
    if (pte == 0) {
      // 本页的中间页表分配失败；walk_alloc_track 已回收本页新建的页表页。
      if (a > va) {
        uvmunmap(pagetable, va, (a - va) / PGSIZE, 0);
        vm_prune(pagetable, 2);
      }
      return -1;
    }

    if (*pte & PTE_V) {
      // 该虚拟地址已经有有效映射：拒绝覆盖，回滚本次已建立的部分。
      if (a > va) {
        uvmunmap(pagetable, va, (a - va) / PGSIZE, 0);
      }
      vm_prune(pagetable, 2);
      return -1;
    }

    *pte = PA2PTE(pa) | perm | PTE_V;

    if (a == last)
      break;
    a += PGSIZE;
    pa += PGSIZE;
  }
  return 0;
}

// ---------------------------------------------------------------------------
// 用户页表生命周期
// ---------------------------------------------------------------------------

// create an empty user page table.
// returns 0 if out of memory.
pagetable_t
uvmcreate(void)
{
  pagetable_t pagetable;

  pagetable = (pagetable_t)kalloc();
  if (pagetable == 0)
    return 0;
  memset(pagetable, 0, PGSIZE);
  return pagetable;
}

// Load the user initcode into address 0 of pagetable,
// for the very first process.
// sz must be less than a page.
void
uvmfirst(pagetable_t pagetable, uchar *src, uint sz)
{
  char *mem;

  if (sz >= PGSIZE)
    panic("uvmfirst: more than a page");

  mem = kalloc();
  if (mem == 0)
    panic("uvmfirst: kalloc");
  memset(mem, 0, PGSIZE);
  memmove(mem, src, sz);

  if (mappages(pagetable, 0, PGSIZE, (uint64)mem,
               PTE_W | PTE_R | PTE_X | PTE_U) != 0) {
    kfree(mem);
    panic("uvmfirst: mappages");
  }
}

/*
 * 在指定虚拟地址起连续分配 npages 个物理页并映射。
 * 失败时自动回滚本函数已分配的页，返回 -1。
 * perm 由调用者给出（通常 PTE_R|PTE_W 或 PTE_R|PTE_X），本函数补 PTE_U。
 */
int
uvmallocat(pagetable_t pagetable, uint64 va, uint64 npages, int perm)
{
  uint64 i;

  if ((va % PGSIZE) != 0)
    return -1;

  for (i = 0; i < npages; i++) {
    char *mem = kalloc();
    if (mem == 0) {
      uvmunmap(pagetable, va, i, 1);
      vm_prune(pagetable, 2);
      return -1;
    }
    memset(mem, 0, PGSIZE);

    if (mappages(pagetable, va + i * PGSIZE, PGSIZE, (uint64)mem,
                 perm | PTE_U) != 0) {
      kfree(mem);
      uvmunmap(pagetable, va, i, 1);
      vm_prune(pagetable, 2);
      return -1;
    }
  }
  return 0;
}

/*
 * 把内核中的平铺用户程序镜像装载到用户页表。
 *
 * src       : 内核镜像中二进制起始地址（恒等映射，可直接 memmove）
 * filesz    : 二进制文件字节数（start.._uprog_end）
 * memsz     : 程序虚拟内存范围（start..end 符号，含 .bss）
 * text_end  : 代码段/只读数据段与数据段的页对齐边界（相对虚拟地址 0）
 *
 * 权限：
 *   [0, text_end)              -> r-xu（代码段与只读数据，禁止写）
 *   [text_end, image_end)      -> rw-u（数据段、bss）
 *
 * 该函数直接分配物理页、把内容拷贝到物理页，再建立最终权限映射；这样不需要
 * 先把代码页映射成可写（copyout 对只读页会拒绝）。
 */
int
uvmload(pagetable_t pagetable, uint64 src, uint64 filesz,
        uint64 memsz, uint64 text_end)
{
  uint64 a;

  if (pagetable == 0 || memsz == 0 || filesz > memsz)
    return -1;

  uint64 image_end = PGROUNDUP(memsz);
  uint64 text_pg = PGROUNDUP(text_end);
  if (text_pg > image_end)
    return -1;

  for (a = 0; a < image_end; a += PGSIZE) {
    char *mem = kalloc();
    if (mem == 0)
      goto fail;

    memset(mem, 0, PGSIZE);

    // 只拷贝二进制中真实存在的字节；其余部分保持 0（.bss 的语义）。
    if (a < filesz) {
      uint64 n = filesz - a;
      if (n > PGSIZE)
        n = PGSIZE;
      memmove(mem, (char *)(src + a), n);
    }

    int perm;
    if (a < text_pg)
      perm = PTE_R | PTE_X | PTE_U;   // 代码页：可读可执行、不可写
    else
      perm = PTE_R | PTE_W | PTE_U;   // 数据页：可读写、不可执行

    if (mappages(pagetable, a, PGSIZE, (uint64)mem, perm) != 0) {
      kfree(mem);
      goto fail;
    }
  }
  return 0;

fail:
  if (a > 0) {
    uvmunmap(pagetable, 0, a / PGSIZE, 1);
    vm_prune(pagetable, 2);
  }
  return -1;
}

// Remove npages of mappings starting from va. va must be
// page-aligned. It's OK if the mappings don't exist.
// Optionally free the physical memory.
// 注意：guard 页空洞在这里会被直接跳过，不会报错。
void
uvmunmap(pagetable_t pagetable, uint64 va, uint64 npages, int do_free)
{
  uint64 a;

  if ((va % PGSIZE) != 0)
    return;

  for (a = va; a < va + npages * PGSIZE; a += PGSIZE) {
    pte_t *pte = walk(pagetable, a, 0);
    if (pte == 0)
      continue;
    if ((*pte & PTE_V) == 0)
      continue;
    // 非叶子表项不是用户数据页，跳过以免误释放页表页。
    if ((*pte & (PTE_R | PTE_W | PTE_X)) == 0)
      continue;

    if (do_free) {
      uint64 pa = PTE2PA(*pte);
      // 先让 PTE 失效，再释放物理页：避免其它 hart/后续 walk 通过旧 PTE
      // 访问已经被 kalloc 重新分配给别人的页（use-after-free/信息泄漏）。
      *pte = 0;
      kfree((void *)pa);
    } else {
      *pte = 0;
    }
  }
}

// Allocate PTEs and physical memory to grow a process from oldsz to
// newsz, which need not be page aligned.  Returns new size or 0 on error.
uint64
uvmalloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz, int xperm)
{
  char *mem;
  uint64 a;

  if (newsz < oldsz)
    return oldsz;

  oldsz = PGROUNDUP(oldsz);

  for (a = oldsz; a < newsz; a += PGSIZE) {
    mem = kalloc();
    if (mem == 0)
      goto fail;

    memset(mem, 0, PGSIZE);

    if (mappages(pagetable, a, PGSIZE, (uint64)mem,
                 PTE_R | PTE_W | PTE_U | xperm) != 0) {
      kfree(mem);
      goto fail;
    }
  }
  return newsz;

fail:
  // 只回滚本次调用新建立的 [oldsz, a) 页，已有映射不受影响。
  if (a > oldsz) {
    uvmunmap(pagetable, oldsz, (a - oldsz) / PGSIZE, 1);
    vm_prune(pagetable, 2);
  }
  return 0;
}

// Deallocate user pages to bring the process size from oldsz to newsz.
// 这里只解除堆区映射；保护页/栈不会经过这个函数（growproc 会保证下界）。
uint64
uvmdealloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz)
{
  if (newsz >= oldsz)
    return oldsz;

  uint64 oldup = PGROUNDUP(oldsz);
  uint64 newup = PGROUNDUP(newsz);

  if (newup < oldup) {
    uvmunmap(pagetable, newup, (oldup - newup) / PGSIZE, 1);
    vm_prune(pagetable, 2);
  }

  return newsz;
}

// Recursively free page-table pages.
// All leaf mappings must already have been removed.
void
freewalk(pagetable_t pagetable)
{
  for (int i = 0; i < 512; i++) {
    pte_t pte = pagetable[i];
    if ((pte & PTE_V) && (pte & (PTE_R | PTE_W | PTE_X)) == 0) {
      // 非叶子表项：递归释放下一级页表页。
      uint64 child = PTE2PA(pte);
      freewalk((pagetable_t)child);
      pagetable[i] = 0;
    } else if (pte & PTE_V) {
      // 叶子还没有被拆除，说明调用者漏了 uvmunmap。
      panic("freewalk: leaf");
    }
  }
  kfree((void *)pagetable);
}

// Free user memory pages, then free page-table pages.
void
uvmfree(pagetable_t pagetable, uint64 sz)
{
  if (pagetable == 0)
    return;
  if (sz > 0)
    uvmunmap(pagetable, 0, PGROUNDUP(sz) / PGSIZE, 1);
  freewalk(pagetable);
}

/*
 * 父子进程地址空间写时复制（COW）共享映射（lab5 重构）：
 *   - 遍历父进程 [0, sz) 区间，不分配新的用户数据物理页；
 *   - 遇到未映射空洞（如 LAB3_GUARD_PAGES 栈下保护页）直接 continue 跳过；
 *   - 对于原可写页（PTE_W == 1）：同时清除父子 PTE 的 PTE_W 并置上 PTE_COW，
 *     让双方共享同一物理页；
 *   - 对于原本只读的代码段（无 PTE_W 且无 PTE_COW）：保持原只读权限共享，
 *     绝不附加 PTE_COW，确保非法写代码段时能准确识别并杀死进程；
 *   - 先 mappages 成功后调用 kref_inc(pa)，保证失败回滚时 uvmunmap 严格守恒；
 *   - 末尾调用 sfence_vma() 刷新当前核 TLB，确保父进程原有可写缓存失效；
 *   - TRAMPOLINE 与 TRAPFRAME 不在 [0, sz) 范围内，绝不参与 COW。
 */
int
uvmcopy(pagetable_t old, pagetable_t new, uint64 sz)
{
  pte_t *pte;
  uint64 pa, i;
  uint flags;

  for (i = 0; i < sz; i += PGSIZE) {
    pte = walk(old, i, 0);
    if (pte == 0)
      continue;                 // 中间级缺失：必为空洞
    if ((*pte & PTE_V) == 0)
      continue;                 // guard 页：跳过而非报错
    if ((*pte & (PTE_R | PTE_W | PTE_X)) == 0)
      continue;                 // 非叶子，安全跳过

    acquire(&cow_lock);
    pa = PTE2PA(*pte);
    flags = PTE_FLAGS(*pte) & (PTE_R | PTE_W | PTE_X | PTE_U | PTE_COW | PTE_RSW1);

    if (flags & PTE_W) {
      // 可写页降级为只读 COW，同步写回父进程自身 *pte。
      flags = (flags & ~PTE_W) | PTE_COW;
      *pte = PA2PTE(pa) | flags | PTE_V;
    }
#if LAB5_REFCNT_SCHEME == 0
    if ((flags & PTE_COW) && kref_get(pa) >= 2) {
      // 方案 0：三路及以上共享溢出态置 PTE_RSW1。
      flags |= PTE_RSW1;
      *pte = PA2PTE(pa) | flags | PTE_V;
    }
#endif

    // 先映射至子页表，成功后再递增引用计数，保证失败回滚时不出现 refcnt 泄漏。
    if (mappages(new, i, PGSIZE, pa, flags) != 0) {
      release(&cow_lock);
      goto err;
    }
    kref_inc(pa);
    release(&cow_lock);
  }

  // 父进程 PTE 写权限已被撤销，必须刷新当前核 TLB。
  sfence_vma();
  return 0;

err:
  // 回滚已经映射到子页表的 [0, i) 页（uvmunmap 会递减对应物理页 refcnt）。
  if (i > 0) {
    uvmunmap(new, 0, i / PGSIZE, 1);
    vm_prune(new, 2);
  }
  sfence_vma();
  return -1;
}

/*
 * 写时复制（COW）按需分离处理（供 usertrap scause==15 与 copyout 共用）：
 *   1. 四步合法性判定：va < MAXVA、PTE_V == 1、PTE_U == 1、PTE_COW == 1；
 *      若已具 PTE_W 直接返回 0；若既无 PTE_W 又无 PTE_COW 属于非法只读写，返回 -1。
 *   2. 独占原地恢复优化：当 kref_get(old_pa) == 1 时，说明其他共享方已分离或退出，
 *      直接清除 PTE_COW/PTE_RSW1 并恢复 PTE_W，零拷贝且不计入 pmc(0)。
 *   3. 共享分离路径（refcnt > 1）：分配新页、先 memmove 拷贝数据并切换 PTE，
 *      递增 pmc(0) 全局拷贝计数，再调用 kfree(old_pa) 递减旧页计数并刷新 TLB。
 *   4. 配额降级（LAB5_COW_BUDGET）：按单进程累计 p->cow_copies，达到上限时
 *      释放锁后打印一次降级告警并继续完成拷贝，不破坏 bench 回归。
 */
int
cow_alloc(pagetable_t pagetable, uint64 va)
{
  if (pagetable == 0 || va >= MAXVA)
    return -1;

  uint64 va0 = PGROUNDDOWN(va);
  int budget_warn = 0;
  int warn_pid = 0;

  acquire(&cow_lock);

  pte_t *pte = walk(pagetable, va0, 0);
  if (pte == 0 || (*pte & PTE_V) == 0 || (*pte & PTE_U) == 0) {
    release(&cow_lock);
    return -1;
  }

  // 若已恢复可写（如并发竞争下的重复进入），直接成功返回。
  if (*pte & PTE_W) {
    release(&cow_lock);
    return 0;
  }

  // 非 COW 只读页（如 .text 代码段）：拒绝写入，交由调用者杀死进程或报错。
  if ((*pte & PTE_COW) == 0) {
    release(&cow_lock);
    return -1;
  }

  uint64 old_pa = PTE2PA(*pte);
  uint flags = PTE_FLAGS(*pte);

  // 优化：refcnt == 1 表示当前进程是该物理页的唯一持有者，原地恢复写权限即可。
  if (kref_get(old_pa) == 1) {
    flags = (flags & ~(PTE_COW | PTE_RSW1)) | PTE_W;
    *pte = PA2PTE(old_pa) | flags;
    sfence_vma();
    release(&cow_lock);
    return 0;
  }

  // refcnt > 1：分配新物理页执行数据复制。
  char *new_pa = (char *)kalloc();
  if (new_pa == 0) {
    release(&cow_lock);
    return -1;
  }

  // 严格先拷贝数据并更新 PTE，再递增全局计数并递减旧页引用计数，最后刷新 TLB。
  memmove(new_pa, (void *)old_pa, PGSIZE);
  flags = (flags & ~(PTE_COW | PTE_RSW1)) | PTE_W;
  *pte = PA2PTE(new_pa) | flags;
  kcow_copy_inc();
  kfree((void *)old_pa);
  sfence_vma();

  // 单进程 COW 配额记账（LAB5_COW_BUDGET）：首次到达配额时打标记，解锁后告警。
  struct proc *p = myproc();
  if (p != 0) {
    p->cow_copies++;
    if (p->cow_copies == LAB5_COW_BUDGET) {
      budget_warn = 1;
      warn_pid = p->pid;
    }
  }

  release(&cow_lock);

  if (budget_warn) {
    printf("[cow] pid=%d reached LAB5_COW_BUDGET=%d, downgrade: continue copying\n",
           warn_pid, LAB5_COW_BUDGET);
  }
  return 0;
}

// 递归统计一棵 SV39 页表中指向物理页 target_pa 的有效用户叶子表项数量
// （供 LAB5_REFCNT_SCHEME == 2 页表反向扫描方案在自测时与 refcnt[] 交叉校验）。
static int
uvm_scan_level(pagetable_t pagetable, int level, uint64 target_pa)
{
  int cnt = 0;

  for (int i = 0; i < 512; i++) {
    pte_t pte = pagetable[i];
    if ((pte & PTE_V) == 0)
      continue;
    if (pte & (PTE_R | PTE_W | PTE_X)) {
      if ((pte & PTE_U) && PTE2PA(pte) == target_pa)
        cnt++;
    } else if (level > 0) {
      cnt += uvm_scan_level((pagetable_t)PTE2PA(pte), level - 1, target_pa);
    }
  }
  return cnt;
}

int
uvm_scan_refcnt(pagetable_t pagetable, uint64 target_pa)
{
  if (pagetable == 0)
    return 0;
  return uvm_scan_level(pagetable, 2, target_pa);
}

// mark a PTE invalid for user access.
void
uvmclear(pagetable_t pagetable, uint64 va)
{
  pte_t *pte;

  pte = walk(pagetable, va, 0);
  if (pte == 0)
    panic("uvmclear");
  *pte &= ~PTE_U;
}

// ---------------------------------------------------------------------------
// 受控内存拷贝：内核绝不直接解引用用户指针
// ---------------------------------------------------------------------------

// Copy from kernel to user.
// 逐页处理：允许缓冲区跨物理页；每页都检查 PTE_V/PTE_U/PTE_W。
// Lab 5：若目标页为 COW 只读共享页（无 PTE_W 但带 PTE_COW），内核软件查页表
// 写入不会触发硬件写缺页异常，必须先主动调用 cow_alloc() 分离出独占可写页。
int
copyout(pagetable_t pagetable, uint64 dstva, char *src, uint64 len)
{
  uint64 n, va0, pa0;

  while (len > 0) {
    va0 = PGROUNDDOWN(dstva);
    if (va0 >= MAXVA)
      return -1;

    // 目标页必须是用户可写页；若处于 COW 态则先分离，写代码页/guard 页仍拒绝。
    pa0 = walkaddr(pagetable, va0, PTE_W);
    if (pa0 == 0) {
      if (cow_alloc(pagetable, va0) < 0)
        return -1;
      pa0 = walkaddr(pagetable, va0, PTE_W);
      if (pa0 == 0)
        return -1;
    }

    n = PGSIZE - (dstva - va0);
    if (n > len)
      n = len;
    memmove((void *)(pa0 + (dstva - va0)), src, n);

    len -= n;
    src += n;
    dstva = va0 + PGSIZE;
  }
  return 0;
}

// Copy from user to kernel.
int
copyin(pagetable_t pagetable, char *dst, uint64 srcva, uint64 len)
{
  uint64 n, va0, pa0;

  while (len > 0) {
    va0 = PGROUNDDOWN(srcva);
    if (va0 >= MAXVA)
      return -1;

    // 源页必须是用户可读页；guard 页/未映射页会失败。
    pa0 = walkaddr(pagetable, va0, PTE_R);
    if (pa0 == 0)
      return -1;

    n = PGSIZE - (srcva - va0);
    if (n > len)
      n = len;
    memmove(dst, (void *)(pa0 + (srcva - va0)), n);

    len -= n;
    dst += n;
    srcva = va0 + PGSIZE;
  }
  return 0;
}

// Copy a null-terminated string from user to kernel.
int
copyinstr(pagetable_t pagetable, char *dst, uint64 srcva, uint64 max)
{
  uint64 n, va0, pa0;
  int got_null = 0;

  while (got_null == 0 && max > 0) {
    va0 = PGROUNDDOWN(srcva);
    if (va0 >= MAXVA)
      return -1;

    pa0 = walkaddr(pagetable, va0, PTE_R);
    if (pa0 == 0)
      return -1;

    n = PGSIZE - (srcva - va0);
    if (n > max)
      n = max;

    char *p = (char *)(pa0 + (srcva - va0));
    while (n > 0) {
      if (*p == '\0') {
        *dst = '\0';
        got_null = 1;
        break;
      } else {
        *dst = *p;
      }
      --n;
      --max;
      p++;
      dst++;
    }

    srcva = va0 + PGSIZE;
  }
  if (got_null)
    return 0;
  return -1;
}

// ---------------------------------------------------------------------------
// 页表观测：严格遵循 dump_pagetable-ABI.md v2
// ---------------------------------------------------------------------------

static void
dump_level(pagetable_t pagetable, int level, uint64 vabase)
{
  for (int i = 0; i < 512; i++) {
    pte_t pte = pagetable[i];
    if ((pte & PTE_V) == 0)
      continue;

    // 该表项所管辖虚拟地址区间的起始地址。
    uint64 va = vabase + ((uint64)i << PXSHIFT(level));
    uint64 pa = PTE2PA(pte);

    if (pte & (PTE_R | PTE_W | PTE_X)) {
      // 叶子页表项：输出 R/W/X/U 四位权限（A/D 位不输出）。
      printf("LEAF va=0x%lx pa=0x%lx perm=%c%c%c%c\n",
             va, pa,
             (pte & PTE_R) ? 'r' : '-',
             (pte & PTE_W) ? 'w' : '-',
             (pte & PTE_X) ? 'x' : '-',
             (pte & PTE_U) ? 'u' : '-');
    } else {
      // 非叶表项：没有 rwx 权限。
      printf("L%d va=0x%lx pa=0x%lx perm=----\n", level, va, pa);
      if (level > 0)
        dump_level((pagetable_t)pa, level - 1, va);
    }
  }
}

// 打印一棵用户页表。输出顺序按虚拟地址升序（递归天然保证）。
void
dump_pagetable(pagetable_t pagetable)
{
  printf("DUMP-PAGETABLE begin\n");
  if (pagetable != 0)
    dump_level(pagetable, 2, 0);
  printf("DUMP-PAGETABLE end\n");
}
