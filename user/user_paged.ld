/*
 * user_paged.ld - 由预置 user.ld 派生（lab3）
 *
 * 预置 user.ld 不允许修改，且 .rodata 之后紧接 .data：
 * 当程序小于 4KB 时，代码与数据会落在同一物理页，页粒度权限无法同时满足
 * “代码不可写”与“数据可写”。本派生脚本在 .data 前插入 4KB 对齐，并导出：
 *   _data_start : 数据段起始虚拟地址（页对齐，传给内核用于划分 r-xu/rw-u）
 *   end         : 程序虚拟内存结束地址（含 .bss，传给内核用于计算镜像大小）
 *
 * 除对齐与两个符号外，段顺序与预置 user.ld 保持一致，用户程序仍从 0 链接。
 */
OUTPUT_ARCH(riscv)
ENTRY(main)

SECTIONS
{
  . = 0x0;

  .text : { *(.text.startup .text.startup.*) *(.text .text.*) }
  .rodata : { *(.rodata .rodata.*) *(.srodata .srodata.*) }

  /* 关键：数据段从全新的 4KB 页边界开始。 */
  . = ALIGN(0x1000);
  _data_start = .;

  .data : { *(.data .data.*) *(.sdata .sdata.*) }
  .bss : {
    *(.bss .bss.*)
    *(.sbss*)
  }

  end = .;
}
