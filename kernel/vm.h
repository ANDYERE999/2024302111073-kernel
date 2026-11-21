#ifndef VM_H
#define VM_H

/*
 * sbrk 策略参数（用户库 sbrk()/sbrklazy() 传入 a1）：
 *   SBRK_EAGER - 请求时立即分配物理页并建立映射；
 *   SBRK_LAZY  - 只增长虚拟边界，缺页时再分配（lab3 暂按 EAGER 处理）。
 */
#define SBRK_EAGER 1
#define SBRK_LAZY  2

/*
 * SV39 页表项软件保留位（RSW, bit 8 & bit 9，硬件忽略、专供 OS 使用）：
 *   PTE_COW  (bit 8) - 写时复制（Copy-on-Write）只读共享标记；
 *   PTE_RSW1 (bit 9) - 第二个软件保留位（供 LAB5_REFCNT_SCHEME == 0 标记三路及以上共享溢出）。
 */
#define PTE_COW  (1L << 8)
#define PTE_RSW1 (1L << 9)

#endif /* VM_H */
