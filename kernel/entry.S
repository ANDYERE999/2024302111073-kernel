#include "course_sid.h"
#include "param.h"

/*
 * entry.S: RISC-V 裸机第一条指令入口
 * 链接脚本 kernel.ld 将 _entry 放置在 0x80000000
 */

.section .text
.globl _entry
_entry:
    # 1. 立即关闭机器模式所有中断(mie 置 0)
    # 防止在栈未初始化、异常向量未设置前响应外部/时钟中断导致系统崩溃
    csrw mie, zero

    # 2. 读取硬件线程号 mhartid，超出 NCPU 的核心挂起
    csrr tp, mhartid
    li   t2, NCPU
    bge  tp, t2, park

    # 3. 按核划分初始内核栈
    # 栈由高向低生长, 每个核心栈顶设为 bootstack + (mhartid + 1) * (LAB1_STACK_KB * 1024)
    la   sp, bootstack
    li   t0, LAB1_STACK_KB * 1024
    addi t1, tp, 1
    mul  t0, t0, t1
    add  sp, sp, t0

    # 4. 配置机器模式初始陷阱向量基址寄存器(mtvec)
    # 标号 park_trap 严格 4 字节对齐, 避免 QEMU 静默丢弃写入
    la   t1, park_trap
    csrw mtvec, t1

    # 5. 跳转至 C 语言入口 start()
    call start

    # 兜底自旋
park:
    wfi
    j park

    # mtvec 要求必须 4 字节对齐(低 2 位为模式位)
.balign 4
park_trap:
    wfi
    j park_trap

.section .bss
.balign 16
.globl bootstack
bootstack:
    # 初始内核栈空间: 每核 12KB (LAB1_STACK_KB)，共 NCPU 份，支持单核与双核 (-smp 2)
    .space LAB1_STACK_KB * 1024 * NCPU
