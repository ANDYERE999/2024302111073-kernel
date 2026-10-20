#ifndef VM_H
#define VM_H

/*
 * sbrk 策略参数（用户库 sbrk()/sbrklazy() 传入 a1）：
 *   SBRK_EAGER - 请求时立即分配物理页并建立映射；
 *   SBRK_LAZY  - 只增长虚拟边界，缺页时再分配（lab3 暂按 EAGER 处理）。
 */
#define SBRK_EAGER 1
#define SBRK_LAZY  2

#endif /* VM_H */
