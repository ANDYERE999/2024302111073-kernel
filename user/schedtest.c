/*
 * schedtest.c — Lab 4 彩票调度（LAB4_POLICY_ID = 3）与观测接口自测套件
 *
 * 覆盖实验说明书第 4 节要求的自测场景：
 *   1. TEST-API：观测系统调用边界与异常参数校验（setickets(0/-5) 返回 -1，
 *      schedstat 查询不存在/已退出进程返回 -1，查询自身 pid=-1 返回 0）；
 *   2. TEST-DEFAULT：不调用 setickets 时，两个纯计算子进程均使用内核静态默认票数
 *      （7 + 学号 % 13 = 8 票），CPU 占比接近 1:1（50% ± 15%）；
 *   3. TEST-DYNAMIC：动态改票验证——同一对子进程在阶段一设票 20:60（期望 1:3，约 25%:75%），
 *      阶段二在子进程内调用 setickets 改票为 60:20（期望 3:1，约 75%:25%），
 *      验证改票后两进程 CPU 占比随之翻转。
 */
#include "common.h"

#define PHASE_TICKS 80
#define MARGIN_TICKS 40

int
main(void)
{
  int cpu = -1, slice = -1;

  // ---- 1. 系统调用边界与容错自检 ----
  ASSERT(setickets(0) == -1, "setickets(0) 应返回 -1");
  ASSERT(setickets(-5) == -1, "setickets(-5) 应返回 -1");
  ASSERT(schedstat(9999, &cpu, &slice) == -1, "查询不存在 pid 应返回 -1");
  ASSERT(schedstat(-1, &cpu, &slice) == 0 && cpu >= 0 && slice >= 0,
         "schedstat(-1) 查询自身失败");

  // 验证已退出（ZOMBIE）或已回收进程查询返回 -1
  int dead = fork();
  ASSERT(dead >= 0, "fork 失败");
  if (dead == 0)
    exit(0);
  int st = -1;
  ASSERT(wait(&st) == dead && st == 0, "wait 回收失败");
  ASSERT(schedstat(dead, &cpu, &slice) == -1, "已退出进程 schedstat 应返回 -1");
  printf("TEST-API PASS: syscall boundary and zombie checks ok\n");

  // ---- 2. 默认静态票数（8:8 = 1:1）比例验证 ----
  setickets(500); // 父进程高票数以便及时采样
  unsigned long dl1 = deadline_after(PHASE_TICKS + MARGIN_TICKS);

  int d1 = fork();
  if (d1 == 0) {
    // 不调用 setickets，使用内核静态默认票数 7 + sid % 13 = 8
    burn_until(dl1);
    exit(0);
  }
  int d2 = fork();
  if (d2 == 0) {
    burn_until(dl1);
    exit(0);
  }
  ASSERT(d1 > 0 && d2 > 0, "fork 失败");

  int b1 = cpu_of(d1), b2 = cpu_of(d2);
  sleep(PHASE_TICKS);
  int c1 = cpu_of(d1) - b1;
  int c2 = cpu_of(d2) - b2;
  kill(d1);
  kill(d2);
  wait(0);
  wait(0);

  ASSERT(c1 + c2 > PHASE_TICKS / 2, "默认票数阶段采样不足");
  int share_default = c1 * 100 / (c1 + c2);
  printf("RESULT default_tickets_ratio = %d:%d (share=%d%%)\n",
         c1, c2, share_default);
  ASSERT(share_default >= 35 && share_default <= 65,
         "默认等票数 (8:8) CPU 份额偏离 50% 超过 ±15%");
  printf("TEST-DEFAULT PASS: default tickets (8:8) 1:1 share verified\n");

  // ---- 3. setickets 动态改票（20:60 -> 60:20）比例翻转验证 ----
  unsigned long dl_phase1 = deadline_after(PHASE_TICKS);
  unsigned long dl_phase2 = deadline_after(PHASE_TICKS * 2 + MARGIN_TICKS);

  int p1 = fork();
  if (p1 == 0) {
    setickets(20);
    burn_until(dl_phase1);
    setickets(60);
    burn_until(dl_phase2);
    exit(0);
  }
  int p2 = fork();
  if (p2 == 0) {
    setickets(60);
    burn_until(dl_phase1);
    setickets(20);
    burn_until(dl_phase2);
    exit(0);
  }
  ASSERT(p1 > 0 && p2 > 0, "fork 失败");

  int p1_t0 = cpu_of(p1), p2_t0 = cpu_of(p2);
  sleep(PHASE_TICKS);
  int p1_t1 = cpu_of(p1), p2_t1 = cpu_of(p2);
  sleep(PHASE_TICKS);
  int p1_t2 = cpu_of(p1), p2_t2 = cpu_of(p2);
  kill(p1);
  kill(p2);
  wait(0);
  wait(0);

  int w1_c1 = p1_t1 - p1_t0, w1_c2 = p2_t1 - p2_t0;
  int w2_c1 = p1_t2 - p1_t1, w2_c2 = p2_t2 - p2_t1;
  ASSERT(w1_c1 + w1_c2 > PHASE_TICKS / 2, "阶段一采样不足");
  ASSERT(w2_c1 + w2_c2 > PHASE_TICKS / 2, "阶段二采样不足");

  int share_w1 = w1_c1 * 100 / (w1_c1 + w1_c2);
  int share_w2 = w2_c1 * 100 / (w2_c1 + w2_c2);
  printf("RESULT dynamic_phase1 (20:60) = %d:%d (p1=%d%%)\n",
         w1_c1, w1_c2, share_w1);
  printf("RESULT dynamic_phase2 (60:20) = %d:%d (p1=%d%%)\n",
         w2_c1, w2_c2, share_w2);

  ASSERT(share_w1 >= 10 && share_w1 <= 40, "阶段一 (20:60) 份额偏离 25% 超过 ±15%");
  ASSERT(share_w2 >= 60 && share_w2 <= 90, "阶段二 (60:20) 份额偏离 75% 超过 ±15%");
  ASSERT(share_w2 > share_w1 + 25, "setickets 动态改票后份额未发生显著翻转");
  printf("TEST-DYNAMIC PASS: setickets dynamic ratio flip verified\n");

  PASS("schedtest");
  return 0;
}
