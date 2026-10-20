#include "types.h"
#include "riscv.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"
#include "ulayout.h"

/*
 * ============================================================================
 * sysfile.c - 文件与输入输出相关系统调用实现
 * ============================================================================
 * 本文件负责处理与文件系统、控制台 I/O 以及程序加载执行相关的系统调用。
 * 在操作系统教学实验的当前阶段：
 * 1. 完整的磁盘文件系统尚未引入（计划于 Lab 6 实现）。
 * 2. 所有的 I/O 均重定向至控制台（fd 0 为标准输入，fd 1/2 为标准输出/错误）。
 * 3. 进程执行 sys_exec() 采用嵌入式扁平二进制（Flat Binary）机制，直接从
 *    内核镜像中查找并加载用户程序，无需经过磁盘文件系统解析 ELF 头部。
 * ============================================================================
 */

/*
 * sys_exec - 执行新程序系统调用 (exec)
 *
 * lab3 的关键要求：先构建“全新地址空间”，全部映射成功后，才释放旧地址空间；
 * 任何一步失败都必须保留旧页表，让进程可以继续运行并返回 -1。
 *
 * 新地址空间布局见 kernel/ulayout.h：
 *   代码段 r-xu | 数据段 rw-u | guard 空洞 | 用户栈 rw-u | 堆（初始为空）
 */
uint64
sys_exec(void)
{
  char path[128];
  uint64 uargv;

  // 1. 获取程序名；参数数组 argv 留待 lab5 实现完整 exec 时解析。
  if (argstr(0, path, sizeof(path)) < 0)
    return -1;
  argaddr(1, &uargv);
  (void)uargv;

  // 2. 去掉 shell 输入可能带上的换行/回车/空格。
  int len = strlen(path);
  while (len > 0 && (path[len - 1] == '\n' || path[len - 1] == '\r' ||
                     path[len - 1] == ' ')) {
    path[len - 1] = '\0';
    len--;
  }

  // 3. 在内嵌程序表中查找：二进制范围、代码/数据边界、含 bss 的内存范围。
  uint64 start = 0, bin_end = 0, data_start = 0, mem_end = 0;
  if (uprog_find(path, &start, &bin_end, &data_start, &mem_end) < 0)
    return -1;

  if (bin_end <= start)
    return -1;

  uint64 filesz = bin_end - start; // 平铺二进制字节数
  uint64 memsz = mem_end;          // end 是用户虚拟地址（镜像从 0 开始）
  if (memsz < filesz)
    return -1;

  uint64 image_end = PGROUNDUP(memsz);
  uint64 heapbase = USER_HEAP_BASE(image_end);

  // 用户地址空间不能撞上 TRAPFRAME/TRAMPOLINE 高地址区。
  if (heapbase >= TRAPFRAME)
    return -1;

  struct proc *p = myproc();

  // 4. 创建全新页表（其中已映射 trampoline 与当前进程的 trapframe）。
  pagetable_t pagetable = proc_pagetable(p);
  if (pagetable == 0)
    return -1;

  // 5. 装载代码段与数据段；失败则只释放新页表，旧地址空间原封不动。
  if (uvmload(pagetable, start, filesz, memsz, data_start) < 0) {
    proc_freepagetable(pagetable, 0);
    return -1;
  }

  // 6. 映射 guard 页之后的用户栈。
  if (uvmallocat(pagetable, USER_STACK_BASE(image_end),
                 USER_STACK_PAGES, PTE_R | PTE_W) < 0) {
    // uvmload 已经映射了 [0, image_end)，必须一并释放。
    proc_freepagetable(pagetable, image_end);
    return -1;
  }

  // 7. 全部映射成功，提交新地址空间。
  pagetable_t oldpagetable = p->pagetable;
  uint64 oldsz = p->sz;

  p->pagetable = pagetable;
  p->sz = heapbase;
  p->heapbase = heapbase;

  // 8. 重置用户现场：入口 0，栈顶 heapbase（16 字节对齐）。
  p->trapframe->epc = 0;
  p->trapframe->sp = heapbase;

  // 9. 旧地址空间现在才可以安全释放。
  proc_freepagetable(oldpagetable, oldsz);

  safestrcpy(p->name, path, sizeof(p->name));
  return 0;
}

/*
 * sys_read - 读文件/输入流系统调用 (read)
 *
 * 语法: int read(int fd, void *buf, int n);
 * 入参:
 *   fd - 文件描述符 (0 为标准输入 stdin)
 *   p  - 用户空间缓冲区虚拟地址 (存放读入数据的地址)
 *   n  - 请求读取的最大字节数
 * 返回值:
 *   成功读取的字节数，或者 -1 表示错误
 */
uint64
sys_read(void)
{
  int fd, n;
  uint64 p;

  // 解析系统调用传入的 3 个参数
  argint(0, &fd);
  argaddr(1, &p);
  argint(2, &n);

  if (fd == 0) {
    // fd == 0 表示标准输入 stdin
    // 委托给控制台驱动的 consoleread() 读取键盘/串口输入
    // 参数 1 表示目标地址 p 位于用户虚拟地址空间
    return consoleread(1, p, n);
  }

  // 尚未支持普通磁盘文件读操作，非 0 文件描述符返回失败
  return -1;
}

/*
 * sys_write - 写文件/输出流系统调用 (write)
 *
 * 语法: int write(int fd, const void *buf, int n);
 * 入参:
 *   fd - 文件描述符 (1 为标准输出 stdout, 2 为标准错误 stderr)
 *   p  - 用户空间缓冲区虚拟地址 (包含待输出数据的地址)
 *   n  - 请求写入的字节数
 * 返回值:
 *   成功写入的字节数，或者 -1 表示错误
 */
uint64
sys_write(void)
{
  int fd, n;
  uint64 p;

  // 解析系统调用传入的 3 个参数
  argint(0, &fd);
  argaddr(1, &p);
  argint(2, &n);

  if (fd == 1 || fd == 2) {
    // fd == 1 (stdout) 或 fd == 2 (stderr)
    // 委托给控制台驱动的 consolewrite() 将字符发送至串口 UART
    // 参数 1 表示源数据地址 p 位于用户虚拟地址空间
    return consolewrite(1, p, n);
  }

  // 尚未支持普通磁盘文件写操作，其他文件描述符返回失败
  return -1;
}

/*
 * ============================================================================
 * 尚未实现的底层文件系统调用桩函数 (Lab 6 实验目标)
 * 当前阶段安全返回 -1 (表示调用失败/未实现)，防止未定义行为。
 * ============================================================================
 */

// 创建管道 (pipe): 在进程间建立基于单向数据流的 IPC 通道
uint64 sys_pipe(void)   { return -1; }

// 获取文件状态 (fstat): 读取文件的元信息 (如文件类型、大小、inode 编号等)
uint64 sys_fstat(void)  { return -1; }

// 改变当前工作目录 (chdir): 修改进程上下文中记录的当前目录 inode (cwd)
uint64 sys_chdir(void)  { return -1; }

// 复制文件描述符 (dup): 分配一个新的文件描述符并指向相同的已打开文件结构
uint64 sys_dup(void)    { return -1; }

// 打开或创建文件 (open): 根据路径查找或创建 inode，在进程文件表中分配描述符
uint64 sys_open(void)   { return -1; }

// 创建设备文件 (mknod): 在文件系统中创建关联特定主/次设备号的特殊文件
uint64 sys_mknod(void)  { return -1; }

// 删除文件硬链接/删除文件 (unlink): 移除目录项，若链接数为 0 则释放文件数据
uint64 sys_unlink(void) { return -1; }

// 创建硬链接 (link): 为现有文件的 inode 在指定路径下创建新的目录项
uint64 sys_link(void)   { return -1; }

// 创建目录 (mkdir): 在文件系统中新建目录并初始化 "." 和 ".." 目录项
uint64 sys_mkdir(void)  { return -1; }

// 关闭文件描述符 (close): 释放进程文件表中对应的文件引用
uint64 sys_close(void)  { return -1; }

// 同步磁盘缓存 (sync): 将内存中脏的块缓冲区 (buffer cache) 强制刷写到持久化磁盘
uint64 sys_sync(void)   { return -1; }

