// Physical memory allocator for lab3.
//
// 设计要点（与实验说明书“阶段一”对应）：
//   1. 以 4KB 物理页为分配粒度；
//   2. 用位图（bitmap）记录每个物理页的空闲/占用状态：
//        0 = 空闲，1 = 已分配（保留页也置 1）；
//      位图本身是内核 .bss 中的静态数组，不占用被管理的物理页；
//   3. 可用内存上界 = [kernel_end, PHYSTOP) 的总页数 - LAB3_MEMCAP_DELTA；
//   4. 按 LAB3_ALLOC_ORDER 决定分配顺序：
//        0 = 升序（从低地址向高地址）
//        1 = 降序（从高地址向低地址）
//        2 = 中点（从物理内存中点开始，向高地址扫描，越界后回绕到 0）
//      位图的释放/分配均为 O(1)（查找借助 hint，不会反复从头扫描）；
//   5. kfree 先把整页填垃圾数据，便于暴露 use-after-free；kalloc 返回前清零，
//      既满足安全隔离，也保证新进程的 .bss/栈/页表页初始为 0。
//
// 与 xv6 原版空闲链表相比，位图在 memcap 这类“批量分配后批量回收”的场景下
// 不会出现有序链表逐页插入的 O(n^2) 问题，释放路径严格 O(1)。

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

// 释放时填入的垃圾字节，用于尽早暴露悬挂指针。
#define JUNK_BYTE      0xAA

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
// 当前空闲页数（仅用于统计和调试）。
static uint64 free_pages;

struct {
  struct spinlock lock;
#if LAB3_ALLOC_ORDER == 2
  // 中点分配模式的搜索起点：每次分配后推进到下一个位置。
  uint64 alloc_hint;
#endif
} kmem;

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

  // 初始全部标记为占用，再把可用区间清零（0 = 空闲）。
  memset(free_bitmap, 0xFF, sizeof(free_bitmap));
  for (uint64 i = 0; i < usable_pages; i++)
    bit_clear(i);

  free_pages = usable_pages;

#if LAB3_ALLOC_ORDER == 2
  // 个性化参数 LAB3_ALLOC_ORDER = 2：从物理内存中点开始分配。
  kmem.alloc_hint = usable_pages / 2;
#endif
}

// 释放一个物理页。pa 必须是 kalloc 返回过的页首地址。
void
kfree(void *pa)
{
  uint64 p = (uint64)pa;

  // 越界、未对齐、重复释放都属于内核实现错误，直接 panic 便于定位。
  if ((p % PGSIZE) != 0 || p < managed_base ||
      p >= managed_base + usable_pages * PGSIZE)
    panic("kfree: invalid page");

  uint64 i = (p - managed_base) / PGSIZE;
  acquire(&kmem.lock);
  if (!bit_test(i)) {
    // 该位已经是 0（空闲），说明同一页被释放了两次。
    panic("kfree: double free");
  }
  // 填垃圾数据，便于暴露释放后的悬挂指针；此时仍持锁，页不会被人抢走。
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
  bit_set(i);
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
