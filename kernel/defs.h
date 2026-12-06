#ifndef DEFS_H
#define DEFS_H

#include "types.h"

struct proc;
struct context;
struct spinlock;
struct trapframe;
struct cpu;
struct buf;
struct sleeplock;
struct superblock;
struct inode;
struct file;
struct stat;

// console.c
void            consoleinit(void);
void            consoleintr(int);
void            consputc(int);
int             consoleread(int, uint64, int);
int             consolewrite(int, uint64, int);

// printf.c
void            printfinit(void);
int             printf(char*, ...);
void            panic(char*) __attribute__((noreturn));

// kalloc.c
void*           kalloc(void);
void            kfree(void *);
void            kinit(void);
void            kref_inc(uint64);
uint16          kref_get(uint64);
uint64          kshared_count(void);
void            kcow_copy_inc(void);
uint64          kcow_copy_count(void);
uint64          kfree_count(void);
void            kref_selftest(void);

// string.c
int             memcmp(const void*, const void*, uint);
void*           memmove(void*, const void*, uint);
void*           memcpy(void*, const void*, uint);
void*           memset(void*, int, uint);
char*           safestrcpy(char*, const char*, int);
int             strlen(const char*);
int             strncmp(const char*, const char*, uint);
char*           strncpy(char*, const char*, int);
int             strcmp(const char*, const char*);

// proc.c
int             cpuid(void);
void            exit(int);
int             fork(void);
int             growproc(int);
int             dump_proc(int);
void            proc_mapstacks(pagetable_t);
pagetable_t     proc_pagetable(struct proc *);
void            proc_freepagetable(pagetable_t, uint64);
int             kill(int);
int             killed(struct proc*);
void            setkilled(struct proc*);
struct cpu*     mycpu(void);
struct cpu*     getmycpu(void);
struct proc*    myproc();
void            procinit(void);
void            scheduler(void) __attribute__((noreturn));
void            sched(void);
void            sleep(void*, struct spinlock*);
void            userinit(void);
int             wait(uint64);
void            wakeup(void*);
void            yield(void);
int             either_copyout(int user_dst, uint64 dst, void *src, uint64 len);
int             either_copyin(void *dst, int user_src, uint64 src, uint64 len);
void            procdump(void);

// swtch.S
void            swtch(struct context*, struct context*);

// spinlock.c
void            acquire(struct spinlock*);
int             holding(struct spinlock*);
void            initlock(struct spinlock*, char*);
void            release(struct spinlock*);
void            push_off(void);
void            pop_off(void);

// syscall.c
void            argint(int, int*);
int             argstr(int, char*, int);
void            argaddr(int, uint64*);
int             fetchstr(uint64, char*, int);
int             fetchaddr(uint64, uint64*);
void            syscall(void);

// trap.c
extern uint     ticks;
void            trapinit(void);
void            trapinithart(void);
void            usertrapret(void);
extern struct spinlock tickslock;

// plic.c
void            plicinit(void);
void            plicinithart(void);
int             plic_claim(void);
void            plic_complete(int);

// vm.c
void            kvminit(void);
void            kvminithart(void);
void            kvmmap(pagetable_t, uint64, uint64, uint64, int);
int             mappages(pagetable_t, uint64, uint64, uint64, int);
pagetable_t     uvmcreate(void);
void            uvmfirst(pagetable_t, uchar *, uint);
uint64          uvmalloc(pagetable_t, uint64, uint64, int);
uint64          uvmdealloc(pagetable_t, uint64, uint64);
int             uvmallocat(pagetable_t, uint64, uint64, int);
int             uvmload(pagetable_t, uint64, uint64, uint64, uint64);
int             uvmcopy(pagetable_t, pagetable_t, uint64);
void            uvmfree(pagetable_t, uint64);
void            uvmunmap(pagetable_t, uint64, uint64, int);
void            uvmclear(pagetable_t, uint64);
pte_t *         walk(pagetable_t, uint64, int);
uint64          walkaddr(pagetable_t, uint64, int);
int             copyout(pagetable_t, uint64, char *, uint64);
int             copyin(pagetable_t, char *, uint64, uint64);
int             copyinstr(pagetable_t, char *, uint64, uint64);
int             cow_alloc(pagetable_t, uint64);
int             uvm_scan_refcnt(pagetable_t, uint64);
void            dump_pagetable(pagetable_t);

// bio.c
void            binit(void);
struct buf*     bread(uint, uint);
void            brelse(struct buf*);
void            bwrite(struct buf*);
void            bpin(struct buf*);
void            bunpin(struct buf*);
#ifdef LAB6_SELFTEST
void            bio_selftest(void);
#endif

// log.c
void            initlog(int, struct superblock*);
void            begin_op(void);
void            end_op(void);
void            log_write(struct buf*);
#ifdef LAB6_SELFTEST
void            log_selftest(void);
#endif

// fs.c
void            fsinit(int);
int             dirlink(struct inode*, char*, uint);
struct inode*   dirlookup(struct inode*, char*, uint*);
struct inode*   ialloc(uint, short);
struct inode*   idup(struct inode*);
void            iinit(void);
void            ilock(struct inode*);
void            iput(struct inode*);
void            iunlock(struct inode*);
void            iunlockput(struct inode*);
void            iupdate(struct inode*);
int             namecmp(const char*, const char*);
struct inode*   namei(char*);
struct inode*   nameiparent(char*, char*);
int             readi(struct inode*, int, uint64, uint, uint);
void            stati(struct inode*, struct stat*);
int             writei(struct inode*, int, uint64, uint, uint);
void            itrunc(struct inode*);

// file.c
struct file*    filealloc(void);
void            fileclose(struct file*);
struct file*    filedup(struct file*);
void            fileinit(void);
int             fileread(struct file*, uint64, int);
int             filestat(struct file*, uint64);
int             filewrite(struct file*, uint64, int);

// sleeplock.c
void            acquiresleep(struct sleeplock*);
void            releasesleep(struct sleeplock*);
int             holdingsleep(struct sleeplock*);
void            initsleeplock(struct sleeplock*, char*);

// virtio_disk.c
void            virtio_disk_init(void);
void            virtio_disk_rw(struct buf*, int);
void            virtio_disk_intr(void);

// crash.c
int             crash_should_fire(int);
void            crash_at(int);

// sysfile.c
int             kexec(char*, char**);

// number of elements in fixed-size array
#define NELEM(x) (sizeof(x)/sizeof((x)[0]))

#endif
