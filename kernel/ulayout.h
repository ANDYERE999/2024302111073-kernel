/*
 * ulayout.h - 用户进程虚拟地址空间布局（lab3 新增）
 *
 * 本文件只放“布局计算”，不分配任何物理内存。lab3 的用户空间布局为：
 *
 *   0x0000000000000000  +-----------------------------+
 *                       | 代码段 .text/.rodata        |  权限 r-xu
 *                       | （可读、可执行、不可写）      |
 *                       +-----------------------------+
 *                       | 数据段 .data/.bss           |  权限 rw-u
 *                       | （可读写、不可执行）          |
 *   image_end ----------+-----------------------------+
 *                       | guard page 1                |  不建立映射
 *                       | guard page 2                |  不建立映射
 *   stack_base ---------+-----------------------------+
 *                       | 用户栈（USERSTACK 页）       |  权限 rw-u
 *                       | sp 初始指向栈顶（高地址）      |
 *   heap_base ----------+-----------------------------+
 *                       | 堆（sbrk 从低向高增长）       |  权限 rw-u
 *                       | ...                         |
 *                       +-----------------------------+
 *   TRAPFRAME           | 陷入帧页（仅内核可访问）      |  权限 rw--
 *   TRAMPOLINE          | 跳板页（用户/内核同址映射）    |  权限 r-x-
 *
 * 说明：
 *  - image_end 按 4KB 向上取整；guard 页紧贴数据段之后、用户栈之前。
 *  - 用户栈向下增长，一旦越过 stack_base 就会落到未映射的 guard 页，
 *    硬件产生 store/load page fault，usertrap 将该进程终止，而不会破坏内核。
 *  - 堆从 heap_base 向上增长，与栈之间不会相互覆盖。
 *  - LAB3_GUARD_PAGES 与 USERSTACK 均来自课程个性化参数/基线参数。
 */
#ifndef ULAYOUT_H
#define ULAYOUT_H

#include "types.h"
#include "param.h"
#include "riscv.h"
#include "course_sid.h"

/* 每个进程的保护页数量，来自个性化参数（本学号为 2 页）。 */
#define USER_GUARD_PAGES LAB3_GUARD_PAGES

/* 用户栈页数，基线 param.h 中 USERSTACK = 1。 */
#define USER_STACK_PAGES USERSTACK

/* 用户栈的起始虚拟地址（最低地址，栈向低地址生长）。 */
#define USER_STACK_BASE(image_end) \
  ((uint64)(image_end) + (uint64)USER_GUARD_PAGES * PGSIZE)

/* 用户堆的起始虚拟地址，也是进程初始的 p->sz / 用户栈顶。 */
#define USER_HEAP_BASE(image_end) \
  (USER_STACK_BASE(image_end) + (uint64)USER_STACK_PAGES * PGSIZE)

#endif /* ULAYOUT_H */
