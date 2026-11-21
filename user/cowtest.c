/*
 * cowtest.c - lab5 综合自测程序（COW、引用计数、写保护、配额降级与 exec 参数栈）
 *
 * 覆盖实验说明书第 4 节全部五项自测场景：
 *   1. 单页多轮交替 COW 写与引用计数守恒（含 pmc(0)/pmc(1) 验证）；
 *   2. 多子进程并发 COW 写、数据完全隔离，且所有子进程退出回收后 pmc(1) 归零；
 *   3. 向只读代码段（虚拟地址 0x0）非法写入被内核终止，内核与父进程继续正常运行；
 *   4. 触发 LAB5_COW_BUDGET（本学号 225）单进程配额降级告警后继续完成拷贝；
 *   5. exec 多参数传递校验与非法指针（NULL/越界/坏元素指针）安全拒绝。
 */
#include "kernel/types.h"
#include "kernel/course_sid.h"
#include "user/user.h"

static void
test_alternating_cow(void)
{
  char *page = sbrk(4096);
  if (page == (char *)-1) {
    printf("COWTEST-1 FAIL: sbrk\n");
    exit(1);
  }

  for (int round = 0; round < 4; round++) {
    char base = (char)(0x10 + round);
    for (int i = 0; i < 4096; i++)
      page[i] = base;

    unsigned long long s0 = pmc(1);
    unsigned long long c0 = pmc(0);
    int pid = fork();
    if (pid < 0) {
      printf("COWTEST-1 FAIL: fork round %d\n", round);
      exit(1);
    }
    if (pid == 0) {
      // fork 后共享页计数必须大于 0
      if (pmc(1) == 0) {
        printf("COWTEST-1 FAIL: child shared==0\n");
        exit(1);
      }
      char cval = (char)(0x80 + round);
      // 偶数轮写前半页，奇数轮写后半页，验证整页分离与未写区域内容保留
      if ((round & 1) == 0) {
        for (int i = 0; i < 2048; i++)
          page[i] = cval;
        for (int i = 0; i < 2048; i++)
          if (page[i] != cval) exit(2);
        for (int i = 2048; i < 4096; i++)
          if (page[i] != base) exit(3);
      } else {
        for (int i = 2048; i < 4096; i++)
          page[i] = cval;
        for (int i = 0; i < 2048; i++)
          if (page[i] != base) exit(4);
        for (int i = 2048; i < 4096; i++)
          if (page[i] != cval) exit(5);
      }
      exit(0);
    }

    char pval = (char)(0x40 + round);
    for (int i = 0; i < 4096; i++)
      page[i] = pval;
    for (int i = 0; i < 4096; i++) {
      if (page[i] != pval) {
        printf("COWTEST-1 FAIL: parent data corrupted\n");
        exit(1);
      }
    }

    int st = -1;
    if (wait(&st) != pid || st != 0) {
      printf("COWTEST-1 FAIL: child exit st=%d\n", st);
      exit(1);
    }

    unsigned long long c1 = pmc(0);
    unsigned long long s1 = pmc(1);
    if (c1 - c0 != 2 || s1 != s0) {
      printf("COWTEST-1 FAIL: round %d delta=%llu s0=%llu s1=%llu\n",
             round, c1 - c0, s0, s1);
      exit(1);
    }
  }

  sbrk(-4096);
  printf("COWTEST-1 PASS: multi-round alternating COW and refcnt conserved\n");
}

static void
test_multi_children_cow(void)
{
  const int nkids = 6;
  char *buf = sbrk(2 * 4096);
  if (buf == (char *)-1) {
    printf("COWTEST-2 FAIL: sbrk\n");
    exit(1);
  }
  for (int i = 0; i < 2 * 4096; i++)
    buf[i] = 0x55;

  unsigned long long s_before = pmc(1);
  int pids[6];

  for (int k = 0; k < nkids; k++) {
    int pid = fork();
    if (pid < 0) {
      printf("COWTEST-2 FAIL: fork %d\n", k);
      exit(1);
    }
    if (pid == 0) {
      char tag = (char)(0xa0 + k);
      for (int i = 0; i < 2 * 4096; i++)
        buf[i] = tag;
      // 校验 2 页数据均已独立分离，未被其他兄弟进程污染
      for (int i = 0; i < 2 * 4096; i++) {
        if (buf[i] != tag)
          exit(1);
      }
      exit(0);
    }
    pids[k] = pid;
  }

  // 父进程也写入自身副本，检验与全部 6 个子进程并发隔离
  for (int i = 0; i < 2 * 4096; i++)
    buf[i] = 0x33;

  for (int k = 0; k < nkids; k++) {
    int st = -1;
    int r = wait(&st);
    if (r <= 0 || st != 0) {
      printf("COWTEST-2 FAIL: wait r=%d st=%d\n", r, st);
      exit(1);
    }
    (void)pids[k];
  }

  for (int i = 0; i < 2 * 4096; i++) {
    if (buf[i] != 0x33) {
      printf("COWTEST-2 FAIL: parent corrupted\n");
      exit(1);
    }
  }

  unsigned long long s_after = pmc(1);
  sbrk(-2 * 4096);
  if (s_before != 0 || s_after != 0) {
    printf("COWTEST-2 FAIL: shared not zero (before=%llu after=%llu)\n",
           s_before, s_after);
    exit(1);
  }
  printf("COWTEST-2 PASS: %d concurrent children isolated and pmc(1) returned to 0\n",
         nkids);
}

static void
test_ro_text_write_kill(void)
{
  int pid = fork();
  if (pid < 0) {
    printf("COWTEST-3 FAIL: fork\n");
    exit(1);
  }
  if (pid == 0) {
    // 尝试写入只读代码段（VA 0x0），该页无 PTE_W 且无 PTE_COW，必须被内核杀死
    volatile char *code = (volatile char *)0x0;
    *code = 0x7f;
    printf("COWTEST-3 FAIL: write to VA 0x0 survived!\n");
    exit(0);
  }

  int st = 0;
  int r = wait(&st);
  if (r != pid || st == 0) {
    printf("COWTEST-3 FAIL: child not killed (r=%d st=%d)\n", r, st);
    exit(1);
  }
  printf("COWTEST-3 PASS: write to read-only text (0x0) killed child (st=%d)\n", st);
}

static void
test_cow_budget_downgrade(void)
{
  // 分配略高于 LAB5_COW_BUDGET 的连续可写堆页（225 + 5 = 230 页），
  // 让子进程短暂停留以保持共享引用计数 == 2，父进程顺序写入每页触发超额配额告警并验证降级后继续成功完成。
  const int npages = LAB5_COW_BUDGET + 5;
  char *area = sbrk(npages * 4096);
  if (area == (char *)-1) {
    printf("COWTEST-4 FAIL: sbrk(%d pages)\n", npages);
    exit(1);
  }

  for (int i = 0; i < npages; i++)
    area[i * 4096] = (char)(i & 0xff);

  unsigned long long c0 = pmc(0);
  int pid = fork();
  if (pid < 0) {
    printf("COWTEST-4 FAIL: fork\n");
    exit(1);
  }
  if (pid == 0) {
    // 稍作等待，保证父进程在共享态（refcnt == 2）下完成全部 COW 分离
    pause(4);
    for (int i = 0; i < npages; i++) {
      if (area[i * 4096] != (char)(i & 0xff)) {
        printf("COWTEST-4 FAIL: child page %d corrupted\n", i);
        exit(1);
      }
    }
    exit(0);
  }

  for (int i = 0; i < npages; i++)
    area[i * 4096] = (char)((i ^ 0x5a) & 0xff);

  for (int i = 0; i < npages; i++) {
    if (area[i * 4096] != (char)((i ^ 0x5a) & 0xff)) {
      printf("COWTEST-4 FAIL: parent page %d mismatch\n", i);
      exit(1);
    }
  }

  int st = -1;
  if (wait(&st) != pid || st != 0) {
    printf("COWTEST-4 FAIL: child st=%d\n", st);
    exit(1);
  }

  unsigned long long c1 = pmc(0);
  sbrk(-npages * 4096);
  if ((int)(c1 - c0) < LAB5_COW_BUDGET || pmc(1) != 0) {
    printf("COWTEST-4 FAIL: copies=%llu budget=%d shared=%llu\n",
           c1 - c0, LAB5_COW_BUDGET, pmc(1));
    exit(1);
  }
  printf("COWTEST-4 PASS: budget=%d downgrade survived (copies=%llu, shared=0)\n",
         LAB5_COW_BUDGET, c1 - c0);
}

static void
test_exec_argv_and_badptrs(void)
{
  // 1. 非法 argv 指针必须被安全拒绝返回 -1，且原进程继续正常运行
  if (exec("echo", (char **)0) != -1) {
    printf("COWTEST-5 FAIL: NULL argv accepted\n");
    exit(1);
  }
  if (exec("echo", (char **)0xdeadbeef00ULL) != -1) {
    printf("COWTEST-5 FAIL: wild argv accepted\n");
    exit(1);
  }
  char *bad_elem[3];
  bad_elem[0] = "echo";
  bad_elem[1] = (char *)0xdeadbeef00ULL;
  bad_elem[2] = 0;
  if (exec("echo", bad_elem) != -1) {
    printf("COWTEST-5 FAIL: bad argv[1] accepted\n");
    exit(1);
  }
  char *ok_argv[4];
  ok_argv[0] = "no_such_prog";
  ok_argv[1] = 0;
  if (exec("no_such_prog", ok_argv) != -1) {
    printf("COWTEST-5 FAIL: nonexistent prog accepted\n");
    exit(1);
  }

  // 2. 合法多参数 exec("echo", ["echo", "alpha", "beta", 0]) 必须正常输出并退出 0
  int pid = fork();
  if (pid < 0) {
    printf("COWTEST-5 FAIL: fork\n");
    exit(1);
  }
  if (pid == 0) {
    char *argv[4];
    argv[0] = "echo";
    argv[1] = "alpha";
    argv[2] = "beta";
    argv[3] = 0;
    exec("echo", argv);
    printf("COWTEST-5 FAIL: exec echo returned\n");
    exit(1);
  }
  int st = -1;
  if (wait(&st) != pid || st != 0) {
    printf("COWTEST-5 FAIL: echo child st=%d\n", st);
    exit(1);
  }

  // 3. pmc 非法参数必须返回 (unsigned long long)-1
  if (pmc(99) != (unsigned long long)-1) {
    printf("COWTEST-5 FAIL: pmc(99) should fail\n");
    exit(1);
  }

  printf("COWTEST-5 PASS: exec multi-arg and invalid pointer rejection ok\n");
}

int
main(void)
{
  printf("=== cowtest begin (sid=%lld, scheme=%d, budget=%d, kill=%d) ===\n",
         (long long)COURSE_SID, LAB5_REFCNT_SCHEME, LAB5_COW_BUDGET, LAB5_KILL_SEMANTICS);
  test_alternating_cow();
  test_multi_children_cow();
  test_ro_text_write_kill();
  test_cow_budget_downgrade();
  test_exec_argv_and_badptrs();
  printf("PASS: cowtest\n");
  exit(0);
}
