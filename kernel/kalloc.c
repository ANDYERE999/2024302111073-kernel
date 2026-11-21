// Physical memory allocator for lab3 & lab5 (bitmap + page refcount).
//
// 设计要点（与 lab3/lab5 实验说明书对应）：
//   1. 以 4KB 物理页为分配粒度；
//   2. 用位图（bitmap）记录每个物理页的空闲/占用状态：
//        0 = 空闲，1 = 已分配（保留页也置 1）；
//      位图本身是内核 .bss 中的静态数组，不占用被管理的物理页；
//   3. 可用内存上界 = [kernel_end, PHYSTOP) 的总页数 - LAB3_MEMCAP_DELTA；
//   4. 按 LAB3_ALLOC_ORDER 决定分配顺序（本学号为 2 = 中点分配）；
//   5. Lab 5 引用计数与写时复制（COW）支持：
//      - 为每个物理页维护 uint16 refcnt[]，与空闲位图共用同一把自旋锁 kmem.lock，
//        使“修改引用计数”与“修改空闲位图”在同一临界区内原子完成，消除双核竞态与死锁；
//      - 本学号 LAB5_REFCNT_SCHEME == 2（页表扫描）：日常分配/共享/回收通过 refcnt[]
//        保证 O(1) 性能，并在启动自测阶段结合 uvm_scan_refcnt 反向扫描校验一致性；
//      - kalloc() 分配时将 refcnt 置 1；uvmcopy() 共享时调用 kref_inc() 递增；
//      - kfree() 仅递减 refcnt，且**仅当 refcnt 归 0 时**才执行 memset(pa, 0x5a, PGSIZE)
//        毒化并归还空闲位图，绝不在 refcnt > 0 时破坏其他共享进程的数据；
//      - 同步维护 shared_pages（refcnt > 1 的页数，O(1) 增量更新）与 cow_copies
//        （累计实际分配拷贝次数），供 SYS_pmc(0/1) 系统调用观测。

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "riscv.h"
#include "defs.h"
#include "course_sid.h"

// 物理内存最大页数（QEMU virt：0x80000000 ~ 0x88000000，共 128MB）。
#define MAX_PHYS_PAGES ((PHYSTOP - KERNBASE) / PGSIZE)

// 位图字数：每个 uint64 管理 64 个物理页。
#define BITMAP_WORDS   (MAX_PHYS_PAGES / 64)

// 释放归零时填入的垃圾字节（lab5 规范约定 0x5a），用于尽早暴露悬挂指针。
#define JUNK_BYTE      0x5a

// kernel.ld 导出的内核镜像结束地址（包含 .bss）。
extern char kernel_end[];

// 空闲位图。128MB / 4KB = 32768 页，正好需要 512 个 uint64（4KB）。
static uint64 free_bitmap[BITMAP_WORDS];

// 位图第 0 位对应的物理地址（kernel_end 向上取整）。
static uint64 managed_base;
// [managed_base, PHYSTOP) 的总页数。
static uint64 managed_pages;
// 允许分配的总页数 = managed_pages - LAB3_MEMCAP_DELTA。
static uint64 usable_pages;
// 当前空闲页数（受 kmem.lock 保护）。
static uint64 free_pages;

struct {
  struct spinlock lock;
  // 每个受管物理页的引用计数（32768 * 2B = 64KB），受 kmem.lock 保护。
  uint16 refcnt[MAX_PHYS_PAGES];
  // 当前处于共享态（refcnt > 1）的物理页总数，供 pmc(1) O(1) 读取。
  uint64 shared_pages;
  // 自启动以来 COW 实际分配新物理页并拷贝的累计次数，供 pmc(0) 读取。
  uint64 cow_copies;
#if LAB3_ALLOC_ORDER == 2
  // 中点分配模式的搜索起点：每次分配后推进到下一个位置。
  uint64 alloc_hint;
#endif
} kmem;

// 将受管物理页地址转换为位图/refcnt 下标；非法或未对齐直接 panic。
static inline uint64
pa_to_idx(uint64 pa, const char *caller)
{
  if ((pa % PGSIZE) != 0 || pa < managed_base ||
      pa >= managed_base + usable_pages * PGSIZE) {
    printf("%s: invalid pa=0x%lx\n", (char *)caller, pa);
    panic("kalloc: invalid page");
  }
  return (pa - managed_base) / PGSIZE;
}

// ---------------------------------------------------------------------------
// 位图基础操作。调用者必须持有 kmem.lock（kinit 阶段除外）。
// ---------------------------------------------------------------------------

static inline int
bit_test(uint64 i)
{
  return (free_bitmap[i / 64] >> (i % 64)) & 1ULL;
}

static inline void
bit_set(uint64 i)
{
  free_bitmap[i / 64] |= (1ULL << (i % 64));
}

static inline void
bit_clear(uint64 i)
{
  free_bitmap[i / 64] &= ~(1ULL << (i % 64));
}

// 在位图中寻找一个空闲页，返回页号；找不到返回 (uint64)-1。
// 注意：该函数在持锁状态下调用，不能睡眠/分配内存。
static uint64
find_free_page(void)
{
  uint64 i;

  if (usable_pages == 0)
    return (uint64)-1;

#if LAB3_ALLOC_ORDER == 0
  // 升序：从 0 开始向高地址找。
  for (i = 0; i < usable_pages; i++) {
    if (!bit_test(i))
      return i;
  }
#elif LAB3_ALLOC_ORDER == 1
  // 降序：从最高可用页向低地址找。
  for (i = usable_pages; i > 0; i--) {
    if (!bit_test(i - 1))
      return i - 1;
  }
#else
  // 中点：从 alloc_hint（初始为 usable_pages/2）开始向高地址扫描，
  // 到达末尾后回绕到 0。这样既体现“从中间开始”，又只做一次线性扫描。
  i = kmem.alloc_hint;
  for (uint64 n = 0; n < usable_pages; n++) {
    if (!bit_test(i))
      return i;
    i++;
    if (i == usable_pages)
      i = 0;
  }
#endif

  return (uint64)-1;
}

// ---------------------------------------------------------------------------
// 对外接口
// ---------------------------------------------------------------------------

// 初始化物理页分配器。必须在建立内核页表之前调用（此时还是恒等映射）。
void
kinit(void)
{
  initlock(&kmem.lock, "kmem");

  // 内核镜像之后才是可分配区域；kernel_end 可能不是页对齐的，先向上取整。
  managed_base = PGROUNDUP((uint64)kernel_end);

  if (managed_base >= PHYSTOP)
    panic("kinit: no memory");

  managed_pages = (PHYSTOP - managed_base) / PGSIZE;
  if (managed_pages > MAX_PHYS_PAGES)
    managed_pages = MAX_PHYS_PAGES;

  // 预留 LAB3_MEMCAP_DELTA 页，形成“系统可用内存上限”。
  if (managed_pages <= LAB3_MEMCAP_DELTA)
    panic("kinit: memcap too large");
  usable_pages = managed_pages - LAB3_MEMCAP_DELTA;

  // 初始全部标记为占用，再把可用区间清零（0 = 空闲）；所有引用计数清零。
  memset(free_bitmap, 0xFF, sizeof(free_bitmap));
  memset(kmem.refcnt, 0, sizeof(kmem.refcnt));
  for (uint64 i = 0; i < usable_pages; i++)
    bit_clear(i);

  free_pages = usable_pages;
  kmem.shared_pages = 0;
  kmem.cow_copies = 0;

#if LAB3_ALLOC_ORDER == 2
  // 个性化参数 LAB3_ALLOC_ORDER = 2：从物理内存中点开始分配。
  kmem.alloc_hint = usable_pages / 2;
#endif
}

// 递增物理页引用计数（供 uvmcopy 建立 COW/只读共享映射时调用）。
void
kref_inc(uint64 pa)
{
  uint64 i = pa_to_idx(pa, "kref_inc");

  acquire(&kmem.lock);
  if (!bit_test(i) || kmem.refcnt[i] < 1) {
    release(&kmem.lock);
    panic("kref_inc: unallocated page");
  }
  if (kmem.refcnt[i] == 0xFFFF) {
    release(&kmem.lock);
    panic("kref_inc: refcnt overflow");
  }
  // 引用计数从 1 升至 2 时，该页首次进入共享态（refcnt > 1）。
  if (kmem.refcnt[i] == 1)
    kmem.shared_pages++;
  kmem.refcnt[i]++;
  release(&kmem.lock);
}

// 查询物理页当前引用计数。
uint16
kref_get(uint64 pa)
{
  uint64 i = pa_to_idx(pa, "kref_get");
  uint16 cnt;

  acquire(&kmem.lock);
  cnt = kmem.refcnt[i];
  release(&kmem.lock);
  return cnt;
}

// 返回当前处于共享态（refcnt > 1）的物理页总数（供 pmc(1) 使用）。
uint64
kshared_count(void)
{
  uint64 cnt;

  acquire(&kmem.lock);
  cnt = kmem.shared_pages;
  release(&kmem.lock);
  return cnt;
}

// 递增全局 COW 实际拷贝次数（仅在 cow_alloc 分配新页拷贝时调用；原地恢复不调用）。
void
kcow_copy_inc(void)
{
  acquire(&kmem.lock);
  kmem.cow_copies++;
  release(&kmem.lock);
}

// 返回自启动以来 COW 实际分配拷贝总次数（供 pmc(0) 使用）。
uint64
kcow_copy_count(void)
{
  uint64 cnt;

  acquire(&kmem.lock);
  cnt = kmem.cow_copies;
  release(&kmem.lock);
  return cnt;
}

// 返回当前空闲物理页总数（用于启动自测与泄漏检查）。
uint64
kfree_count(void)
{
  uint64 cnt;

  acquire(&kmem.lock);
  cnt = free_pages;
  release(&kmem.lock);
  return cnt;
}

// 释放一个物理页。pa 必须是 kalloc 返回过的页首地址。
// Lab 5：仅当引用计数递减至 0 时，才执行 0x5a 毒化并归还空闲位图。
void
kfree(void *pa)
{
  uint64 i = pa_to_idx((uint64)pa, "kfree");

  acquire(&kmem.lock);
  if (!bit_test(i) || kmem.refcnt[i] < 1) {
    release(&kmem.lock);
    panic("kfree: refcnt underflow");
  }

  // 引用计数从 2 降至 1 时，该页退出共享态。
  if (kmem.refcnt[i] == 2)
    kmem.shared_pages--;

  --kmem.refcnt[i];
  if (kmem.refcnt[i] > 0) {
    // 仍有其他页表引用该物理页，绝不能填 0x5a 或归还位图。
    release(&kmem.lock);
    return;
  }

  // 引用计数已归 0：填 0x5a 垃圾字节便于暴露 use-after-free，并归还位图。
  // 此时仍持有 kmem.lock，其他核心无法抢先分配此页。
  memset(pa, JUNK_BYTE, PGSIZE);
  bit_clear(i);   // 0 = 空闲
  free_pages++;
  release(&kmem.lock);
}

// 分配一个 4KB 物理页；内存耗尽时返回 0（调用者必须检查）。
void *
kalloc(void)
{
  uint64 i;

  acquire(&kmem.lock);
  i = find_free_page();
  if (i == (uint64)-1) {
    release(&kmem.lock);
    return 0;
  }
  if (kmem.refcnt[i] != 0) {
    release(&kmem.lock);
    panic("kalloc: non-zero refcnt on free page");
  }
  bit_set(i);
  kmem.refcnt[i] = 1;
  free_pages--;
#if LAB3_ALLOC_ORDER == 2
  kmem.alloc_hint = (i + 1) % usable_pages;
#endif
  release(&kmem.lock);

  void *pa = (void *)(managed_base + i * PGSIZE);
  // 新分配的页必须清零：页表页、用户数据页、栈页都依赖这一语义。
  memset(pa, 0, PGSIZE);
  return pa;
}

// 阶段一启动自测：验证引用计数分配、共享递增、递减不毒化与归零回收严格守恒。
void
kref_selftest(void)
{
  uint64 free0 = kfree_count();
  uint64 shared0 = kshared_count();

  char *p = (char *)kalloc();
  if (p == 0)
    panic("kref_selftest: kalloc failed");
  if (kref_get((uint64)p) != 1 || kfree_count() != free0 - 1)
    panic("kref_selftest: initial refcnt/free mismatch");

  // 写入特征字节，后续校验 refcnt > 0 时不会被 kfree 误覆写为 0x5a。
  p[0] = 0x42;
  p[PGSIZE - 1] = 0x24;

  kref_inc((uint64)p);
  kref_inc((uint64)p);
  if (kref_get((uint64)p) != 3 || kshared_count() != shared0 + 1)
    panic("kref_selftest: refcnt/shared after inc mismatch");

  kfree(p);
  if (kref_get((uint64)p) != 2 || kshared_count() != shared0 + 1 ||
      p[0] != 0x42 || p[PGSIZE - 1] != 0x24)
    panic("kref_selftest: state corrupted after 1st kfree");

  kfree(p);
  if (kref_get((uint64)p) != 1 || kshared_count() != shared0 ||
      p[0] != 0x42 || p[PGSIZE - 1] != 0x24)
    panic("kref_selftest: state corrupted after 2nd kfree");

  kfree(p);
  if (kref_get((uint64)p) != 0 || kfree_count() != free0 ||
      kshared_count() != shared0)
    panic("kref_selftest: leak or shared mismatch after final kfree");

  printf("[kref] selftest PASS (scheme=%d, free=%lu, shared=%lu)\n",
         LAB5_REFCNT_SCHEME, free0, shared0);
}
