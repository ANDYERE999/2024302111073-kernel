// File-system system calls and ELF exec loader (lab6 stage 4)

#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "memlayout.h"
#include "stat.h"
#include "spinlock.h"
#include "proc.h"
#include "fs.h"
#include "sleeplock.h"
#include "file.h"
#include "fcntl.h"
#include "elf.h"
#include "ulayout.h"
#include "vm.h"

static int
argfd(int n, int *pfd, struct file **pf)
{
  int fd = 0;
  struct file *f;

  argint(n, &fd);
  if (fd < 0 || fd >= NOFILE || (f = myproc()->ofile[fd]) == 0)
    return -1;
  if (pfd)
    *pfd = fd;
  if (pf)
    *pf = f;
  return 0;
}

static int
fdalloc(struct file *f)
{
  struct proc *p = myproc();

  for (int fd = 0; fd < NOFILE; fd++) {
    if (p->ofile[fd] == 0) {
      p->ofile[fd] = f;
      return fd;
    }
  }
  return -1;
}

uint64
sys_dup(void)
{
  struct file *f;
  int fd;

  if (argfd(0, 0, &f) < 0)
    return -1;
  if ((fd = fdalloc(f)) < 0)
    return -1;
  filedup(f);
  return fd;
}

uint64
sys_read(void)
{
  struct file *f;
  int n = 0;
  uint64 p = 0;

  argaddr(1, &p);
  argint(2, &n);
  if (n < 0 || argfd(0, 0, &f) < 0)
    return -1;
  return fileread(f, p, n);
}

uint64
sys_write(void)
{
  struct file *f;
  int n = 0;
  uint64 p = 0;

  argaddr(1, &p);
  argint(2, &n);
  if (n < 0 || argfd(0, 0, &f) < 0)
    return -1;
  return filewrite(f, p, n);
}

uint64
sys_close(void)
{
  int fd;
  struct file *f;

  if (argfd(0, &fd, &f) < 0)
    return -1;
  myproc()->ofile[fd] = 0;
  fileclose(f);
  return 0;
}

uint64
sys_fstat(void)
{
  struct file *f;
  uint64 st = 0;

  argaddr(1, &st);
  if (argfd(0, 0, &f) < 0)
    return -1;
  return filestat(f, st);
}

uint64
sys_link(void)
{
  char name[DIRSIZ], new[MAXPATH], old[MAXPATH];
  struct inode *dp, *ip;

  if (argstr(0, old, MAXPATH) < 0 || argstr(1, new, MAXPATH) < 0)
    return -1;

  begin_op();
  if ((ip = namei(old)) == 0) {
    end_op();
    return -1;
  }

  ilock(ip);
  if (ip->type == T_DIR) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  ip->nlink++;
  iupdate(ip);
  iunlock(ip);

  if ((dp = nameiparent(new, name)) == 0)
    goto bad;
  ilock(dp);
  if (dp->dev != ip->dev || dirlink(dp, name, ip->inum) < 0) {
    iunlockput(dp);
    goto bad;
  }
  iunlockput(dp);
  iput(ip);

  end_op();
  return 0;

bad:
  ilock(ip);
  ip->nlink--;
  iupdate(ip);
  iunlockput(ip);
  end_op();
  return -1;
}

static int
isdirempty(struct inode *dp)
{
  struct dirent de;

  for (uint off = 2 * sizeof(de); off < dp->size; off += sizeof(de)) {
    if (readi(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
      panic("isdirempty: readi");
    if (de.inum != 0)
      return 0;
  }
  return 1;
}

// [Lab6 系统调用] 删除目录项并递减 nlink（禁止删除 "."、".." 及非空子目录）
uint64
sys_unlink(void)
{
  struct inode *ip, *dp;
  struct dirent de;
  char name[DIRSIZ], path[MAXPATH];
  uint off;

  if (argstr(0, path, MAXPATH) < 0)
    return -1;

  begin_op();
  if ((dp = nameiparent(path, name)) == 0) {
    end_op();
    return -1;
  }

  ilock(dp);

  // Cannot unlink "." or "..".
  if (namecmp(name, ".") == 0 || namecmp(name, "..") == 0)
    goto bad;

  if ((ip = dirlookup(dp, name, &off)) == 0)
    goto bad;
  ilock(ip);

  if (ip->nlink < 1)
    panic("unlink: nlink < 1");
  if (ip->type == T_DIR && !isdirempty(ip)) {
    iunlockput(ip);
    goto bad;
  }

  memset(&de, 0, sizeof(de));
  if (writei(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
    panic("unlink: writei");
  if (ip->type == T_DIR) {
    dp->nlink--;
    iupdate(dp);
  }
  iunlockput(dp);

  ip->nlink--;
  iupdate(ip);
  iunlockput(ip);

  end_op();
  return 0;

bad:
  iunlockput(dp);
  end_op();
  return -1;
}

static struct inode *
create(char *path, short type, short major, short minor)
{
  struct inode *ip, *dp;
  char name[DIRSIZ];

  if ((dp = nameiparent(path, name)) == 0)
    return 0;

  ilock(dp);
  if ((ip = dirlookup(dp, name, 0)) != 0) {
    iunlockput(dp);
    ilock(ip);
    if (type == T_FILE && (ip->type == T_FILE || ip->type == T_DEVICE))
      return ip;
    iunlockput(ip);
    return 0;
  }

  if ((ip = ialloc(dp->dev, type)) == 0) {
    iunlockput(dp);
    return 0;
  }

  ilock(ip);
  ip->major = major;
  ip->minor = minor;
  ip->nlink = 1;
  iupdate(ip);

  if (type == T_DIR) {
    if (dirlink(ip, ".", ip->inum) < 0 || dirlink(ip, "..", dp->inum) < 0)
      goto fail;
    dp->nlink++;
    iupdate(dp);
  }

  if (dirlink(dp, name, ip->inum) < 0)
    goto fail;

  iunlockput(dp);
  return ip;

fail:
  ip->nlink = 0;
  iupdate(ip);
  iunlockput(ip);
  iunlockput(dp);
  return 0;
}

// [Lab6 系统调用] 打开或创建文件，所有失败路径均配对释放锁与 end_op()
uint64
sys_open(void)
{
  char path[MAXPATH];
  int fd, omode = 0;
  struct file *f;
  struct inode *ip;
  int n;

  argint(1, &omode);
  if ((n = argstr(0, path, MAXPATH)) < 0)
    return -1;

  begin_op();

  if (omode & O_CREATE) {
    ip = create(path, T_FILE, 0, 0);
    if (ip == 0) {
      end_op();
      return -1;
    }
  } else {
    if ((ip = namei(path)) == 0) {
      end_op();
      return -1;
    }
    ilock(ip);
    if (ip->type == T_DIR && omode != O_RDONLY) {
      iunlockput(ip);
      end_op();
      return -1;
    }
  }

  if (ip->type == T_DEVICE && (ip->major < 0 || ip->major >= NDEV)) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  if ((f = filealloc()) == 0 || (fd = fdalloc(f)) < 0) {
    if (f)
      fileclose(f);
    iunlockput(ip);
    end_op();
    return -1;
  }

  if (ip->type == T_DEVICE) {
    f->type = FD_DEVICE;
    f->major = ip->major;
  } else {
    f->type = FD_INODE;
    f->off = 0;
  }
  f->ip = ip;
  f->readable = !(omode & O_WRONLY);
  f->writable = (omode & O_WRONLY) || (omode & O_RDWR);

  if ((omode & O_TRUNC) && ip->type == T_FILE) {
    itrunc(ip);
  }

  iunlock(ip);
  end_op();

  return fd;
}

uint64
sys_mkdir(void)
{
  char path[MAXPATH];
  struct inode *ip;

  begin_op();
  if (argstr(0, path, MAXPATH) < 0 || (ip = create(path, T_DIR, 0, 0)) == 0) {
    end_op();
    return -1;
  }
  iunlockput(ip);
  end_op();
  return 0;
}

uint64
sys_mknod(void)
{
  struct inode *ip;
  char path[MAXPATH];
  int major = 0, minor = 0;

  argint(1, &major);
  argint(2, &minor);

  begin_op();
  if (argstr(0, path, MAXPATH) < 0 ||
      (ip = create(path, T_DEVICE, major, minor)) == 0) {
    end_op();
    return -1;
  }
  iunlockput(ip);
  end_op();
  return 0;
}

uint64
sys_chdir(void)
{
  char path[MAXPATH];
  struct inode *ip;
  struct proc *p = myproc();

  begin_op();
  if (argstr(0, path, MAXPATH) < 0 || (ip = namei(path)) == 0) {
    end_op();
    return -1;
  }
  ilock(ip);
  if (ip->type != T_DIR) {
    iunlockput(ip);
    end_op();
    return -1;
  }
  iunlock(ip);
  if (p->cwd)
    iput(p->cwd);
  end_op();
  p->cwd = ip;
  return 0;
}

uint64
sys_pipe(void)
{
  return -1;
}

uint64
sys_sync(void)
{
  return 0;
}

static int
flags2perm(int flags)
{
  int perm = 0;
  if (flags & ELF_PROG_FLAG_EXEC)
    perm |= PTE_X;
  if (flags & ELF_PROG_FLAG_WRITE)
    perm |= PTE_W;
  if (flags & ELF_PROG_FLAG_READ)
    perm |= PTE_R;
  return perm;
}

// Load a program segment into pagetable at virtual address va.
// va must be page-aligned and the pages from va to va+sz must already be mapped.
static int
loadseg(pagetable_t pagetable, uint64 va, struct inode *ip, uint offset, uint sz)
{
  uint i, n;
  uint64 pa;

  for (i = 0; i < sz; i += PGSIZE) {
    pa = walkaddr(pagetable, va + i, 0);
    if (pa == 0)
      panic("loadseg: address should exist");
    if (sz - i < PGSIZE)
      n = sz - i;
    else
      n = PGSIZE;
    if (readi(ip, 0, (uint64)pa, offset + i, n) != (int)n)
      return -1;
  }

  return 0;
}

// [Lab6 磁盘 ELF 加载器] 从 fs.img 读取 ELF 头与程序段头，按段权限装配新页表与 argv 用户栈
int
kexec(char *path, char **argv)
{
  struct elfhdr elf;
  struct inode *ip;
  struct proghdr ph;
  pagetable_t pagetable = 0, oldpagetable;
  struct proc *p = myproc();
  uint64 sz = 0, oldsz;
  int argc = 0;

  if (argv) {
    while (argv[argc] != 0) {
      if (argc >= MAXARG)
        return -1;
      argc++;
    }
  }

  begin_op();

  if ((ip = namei(path)) == 0) {
    end_op();
    return -1;
  }
  ilock(ip);

  if (readi(ip, 0, (uint64)&elf, 0, sizeof(elf)) != sizeof(elf))
    goto bad;

  if (elf.magic != ELF_MAGIC)
    goto bad;

  if ((pagetable = proc_pagetable(p)) == 0)
    goto bad;

  // Load program into memory.
  for (int i = 0, off = elf.phoff; i < elf.phnum; i++, off += sizeof(ph)) {
    if (readi(ip, 0, (uint64)&ph, off, sizeof(ph)) != sizeof(ph))
      goto bad;
    if (ph.type != ELF_PROG_LOAD)
      continue;
    if (ph.memsz < ph.filesz)
      goto bad;
    if (ph.vaddr + ph.memsz < ph.vaddr)
      goto bad;
    if (ph.vaddr % PGSIZE != 0)
      goto bad;
    uint64 seg_end = PGROUNDUP(ph.vaddr + ph.memsz);
    if (seg_end > TRAPFRAME)
      goto bad;
    if (ph.vaddr < sz)
      goto bad;
    uint64 npages = (seg_end - ph.vaddr) / PGSIZE;
    if (npages > 0) {
      if (uvmallocat(pagetable, ph.vaddr, npages, flags2perm(ph.flags)) < 0)
        goto bad;
      sz = seg_end;
    }
    if (loadseg(pagetable, ph.vaddr, ip, ph.off, ph.filesz) < 0)
      goto bad;
  }
  iunlockput(ip);
  end_op();
  ip = 0;

  sz = PGROUNDUP(sz);
  uint64 stack_base = USER_STACK_BASE(sz);
  uint64 heapbase = USER_HEAP_BASE(sz);
  if (heapbase >= TRAPFRAME)
    goto bad;

  // Allocate user stack after guard pages.
  if (uvmallocat(pagetable, stack_base, USER_STACK_PAGES, PTE_R | PTE_W) < 0)
    goto bad;
  sz = heapbase;

  // Push argument strings, prepare rest of stack in ustack.
  uint64 sp = heapbase;
  uint64 ustack[MAXARG + 1];

  for (int i = 0; i < argc; i++) {
    uint64 slen = (uint64)strlen(argv[i]) + 1;
    if (sp < stack_base || slen > sp - stack_base)
      goto bad;
    sp -= slen;
    sp &= ~0xfULL;
    if (sp < stack_base)
      goto bad;
    if (copyout(pagetable, sp, argv[i], slen) < 0)
      goto bad;
    ustack[i] = sp;
  }
  ustack[argc] = 0;

  uint64 ptrs_bytes = (uint64)(argc + 1) * sizeof(uint64);
  if (sp < stack_base || ptrs_bytes > sp - stack_base)
    goto bad;
  sp -= ptrs_bytes;
  sp &= ~0xfULL;
  if (sp < stack_base)
    goto bad;
  if (copyout(pagetable, sp, (char *)ustack, ptrs_bytes) < 0)
    goto bad;

  // Commit to the user image.
  oldpagetable = p->pagetable;
  oldsz = p->sz;
  p->pagetable = pagetable;
  p->sz = heapbase;
  p->heapbase = heapbase;
  p->cow_copies = 0;
  p->trapframe->epc = elf.entry;
  p->trapframe->sp = sp;
  p->trapframe->a1 = sp;

  proc_freepagetable(oldpagetable, oldsz);

  safestrcpy(p->name, path, sizeof(p->name));
  return argc;

bad:
  // [Lab6 错误回滚清单] 释放已创建的新页表、解锁释放 inode 并关闭事务，防止内存/引用/事务泄漏
  if (pagetable)
    proc_freepagetable(pagetable, sz);
  if (ip) {
    iunlockput(ip);
    end_op();
  }
  return -1;
}

uint64
sys_exec(void)
{
  char path[MAXPATH];
  uint64 uargv = 0;
  char *kargv[MAXARG + 1];
  int argc = 0;

  if (argstr(0, path, sizeof(path)) < 0)
    return -1;
  argaddr(1, &uargv);
  if (uargv == 0)
    return -1;

  int len = strlen(path);
  while (len > 0 && (path[len - 1] == '\n' || path[len - 1] == '\r' ||
                     path[len - 1] == ' ')) {
    path[len - 1] = '\0';
    len--;
  }
  if (len == 0)
    return -1;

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
    if (ptr_va < uargv)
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
  kargv[argc] = 0;

  ret = kexec(path, kargv);

out:
  kfree(argbuf);
  return (uint64)ret;
}
