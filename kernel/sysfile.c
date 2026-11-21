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
 * kexec - 将内嵌程序映像与已拷贝至内核缓冲区的 argv[] 装配到全新用户地址空间（lab5）
 *
 * 关键不变式：
 *   1. 先构建全新页表并完成代码段/数据段/用户栈及 argc/argv 参数装配，
 *      全部成功后才替换 p->pagetable 并释放旧地址空间；任何失败路径均释放新页表，
 *      保留旧地址空间不变，确保无物理页泄漏。
 *   2. 用户栈顶布局（RISC-V LP64 ABI，从高地址 stack_top 向下生长）：
 *        stack_top   : 用户栈顶高地址边界（4KB 对齐）
 *        [字符串区]   : 依次压入 argv[0..argc-1] 字符串（每项 16 字节向下对齐）
 *        [可选 8B 填充]: 位于 ustack[argc] 哨兵与字符串区之间，保证最终 sp % 16 == 0
 *        ustack[argc]: 0（NULL 结尾哨兵）
 *        ...
 *        ustack[0]   : 指向 argv[0] 字符串的用户虚拟地址  <-- 最终 sp 与 a1
 *   3. 返回值机制：syscall() 会执行 p->trapframe->a0 = syscalls[num]()，
 *      因此本函数与 sys_exec() 成功时必须返回 argc（由 syscall() 写入 a0），
 *      失败时返回 -1。
 */
static int
kexec(const char *path, char *const argv[], int argc)
{
  // 1. 在内嵌程序表中查找：二进制范围、代码/数据边界、含 bss 的内存范围。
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
  uint64 stack_base = USER_STACK_BASE(image_end);
  uint64 heapbase = USER_HEAP_BASE(image_end); // 同时也是用户栈顶 stack_top

  // 用户地址空间不能撞上 TRAPFRAME/TRAMPOLINE 高地址区。
  if (heapbase >= TRAPFRAME)
    return -1;

  struct proc *p = myproc();

  // 2. 创建全新页表（其中已映射 trampoline 与当前进程的 trapframe）。
  pagetable_t pagetable = proc_pagetable(p);
  if (pagetable == 0)
    return -1;

  // 3. 装载代码段与数据段；失败则只释放新页表，旧地址空间原封不动。
  if (uvmload(pagetable, start, filesz, memsz, data_start) < 0) {
    proc_freepagetable(pagetable, 0);
    return -1;
  }

  // 4. 映射 guard 页之后的用户栈 [stack_base, heapbase)。
  if (uvmallocat(pagetable, stack_base, USER_STACK_PAGES, PTE_R | PTE_W) < 0) {
    // uvmload 已经映射了 [0, image_end)，必须一并释放。
    proc_freepagetable(pagetable, image_end);
    return -1;
  }

  // 5. 在新用户栈顶按 16 字节对齐压入 argv[] 字符串本体与指针数组。
  uint64 sp = heapbase;
  uint64 ustack[MAXARG + 1];

  // 第一步：压入各参数字符串（含 '\0'），并记录各自用户虚拟地址 ustack[i]。
  for (int i = 0; i < argc; i++) {
    uint64 slen = (uint64)strlen(argv[i]) + 1;
    if (sp < stack_base || slen > sp - stack_base)
      goto bad;
    sp -= slen;
    sp &= ~0xfULL; // 按 16 字节向下对齐
    if (sp < stack_base)
      goto bad;
    if (copyout(pagetable, sp, (char *)argv[i], slen) < 0)
      goto bad;
    ustack[i] = sp;
  }
  ustack[argc] = 0; // NULL 结尾哨兵

  // 第二步：为 ustack[0..argc] 指针数组腾出空间并按 16 字节向下对齐，
  // 使对齐填充位于 ustack[argc] 上方，确保最终 sp == &argv[0] 且 sp % 16 == 0。
  uint64 ptrs_bytes = (uint64)(argc + 1) * sizeof(uint64);
  if (sp < stack_base || ptrs_bytes > sp - stack_base)
    goto bad;
  sp -= ptrs_bytes;
  sp &= ~0xfULL;
  if (sp < stack_base)
    goto bad;
  if (copyout(pagetable, sp, (char *)ustack, ptrs_bytes) < 0)
    goto bad;

  // 6. 全部映射与参数装配成功，原子提交新地址空间。
  pagetable_t oldpagetable = p->pagetable;
  uint64 oldsz = p->sz;

  p->pagetable = pagetable;
  p->sz = heapbase;
  p->heapbase = heapbase;
  p->cow_copies = 0; // 替换程序映像后重置本进程的 COW 配额计数

  // 7. 设置用户入口现场：入口 VA 0，sp = 栈顶，a1 = argv 首地址（a0 由返回值 argc 写入）。
  p->trapframe->epc = 0;
  p->trapframe->sp = sp;
  p->trapframe->a1 = sp;

  // 8. 旧地址空间现在才可以安全释放（递减共享页 refcnt）。
  proc_freepagetable(oldpagetable, oldsz);

  safestrcpy(p->name, path, sizeof(p->name));
  return argc;

bad:
  // 新页表已映射 [0, image_end) 与用户栈 [stack_base, heapbase)，统一回收避免泄漏。
  proc_freepagetable(pagetable, heapbase);
  return -1;
}

/*
 * sys_exec - 执行新程序系统调用 (exec)
 *
 * 从旧用户地址空间安全提取 path 与 argv[] 字符串数组：
 *   - 拒绝空 uargv 指针、越界/未映射指针、超过 MAXARG 个参数或总长度超过 1 页的参数；
 *   - 使用 kalloc() 分配 1 页临时内核缓冲区存放参数字符串，避免在内核栈开大数组溢出；
 *   - 无论成功或失败均释放该临时内核页，保证零泄漏。
 */
uint64
sys_exec(void)
{
  char path[MAXPATH];
  uint64 uargv;
  char *kargv[MAXARG];
  int argc = 0;

  // 1. 提取程序路径名与用户态 argv 指针。
  if (argstr(0, path, sizeof(path)) < 0)
    return -1;
  argaddr(1, &uargv);
  // 用户态 0x0 映射着只读代码段，显式拒绝 NULL argv 指针防止误读代码页。
  if (uargv == 0)
    return -1;

  // 2. 兼容去掉末尾可能残留的换行/回车/空格。
  int len = strlen(path);
  while (len > 0 && (path[len - 1] == '\n' || path[len - 1] == '\r' ||
                     path[len - 1] == ' ')) {
    path[len - 1] = '\0';
    len--;
  }
  if (len == 0)
    return -1;

  // 3. 分配 1 页临时内核缓冲区，逐项从旧地址空间读取 argv[i] 指针与字符串。
  char *argbuf = (char *)kalloc();
  if (argbuf == 0)
    return -1;

  struct proc *p = myproc();
  uint64 off = 0;
  int ret = -1;

  for (int i = 0; ; i++) {
    if (i >= MAXARG)
      goto out;

    uint64 ptr_va = uargv + (uint64)i * sizeof(uint64);
    if (ptr_va < uargv) // 防止无符号地址加法溢出
      goto out;

    uint64 uarg = 0;
    if (fetchaddr(ptr_va, &uarg) != 0)
      goto out;

    if (uarg == 0)
      break;

    if (off >= PGSIZE)
      goto out;

    if (copyinstr(p->pagetable, argbuf + off, uarg, PGSIZE - off) < 0)
      goto out;

    kargv[argc++] = argbuf + off;
    off += (uint64)strlen(argbuf + off) + 1;
  }

  // 4. 装载新程序并装配用户栈；成功时返回 argc，经 syscall() 写入 p->trapframe->a0。
  ret = kexec(path, kargv, argc);

out:
  kfree(argbuf);
  return (uint64)ret;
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

