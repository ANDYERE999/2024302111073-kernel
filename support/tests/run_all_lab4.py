#!/usr/bin/env python3
"""run_all_lab4.py — lab4 自动化回归与验收测试入口

覆盖：
  1. lab2 回归：hi / badecall / bufstorm / storm_overflow（单核 -smp 1）
  2. lab3 回归：dump_pagetable（启动自动输出）/ dump_replay（命令重放）/ badaccess / memtest
  3. lab4 阶段二：alt（时钟中断驱动抢占与双子进程交错输出）
  4. lab4 阶段三：bench（100 轮 fork/exit/wait 往返 + 8 并发子进程混合负载回收）
  5. lab4 阶段四：lottery_test（LAB4_POLICY_ID=3 彩票调度 60:20 份额断言）
  6. lab4 自测套件：schedtest（系统调用容错 + 默认票数 8:8 比例 + setickets 动态改票翻转）
  7. lab4 挑战任务（双核 -smp 2）：smp2_bench / smp2_alt / smp2_badaccess（多核同步与并发验证）

用法（在工程根目录）：
  python3 support/tests/run_all_lab4.py
"""
import os
import subprocess
import sys

TESTS = [
    # (测试名称, 脚本路径, SMP核数)
    ("hi", "support/tests/test_hi.txt", "1"),
    ("badecall", "support/tests/test_badecall.txt", "1"),
    ("bufstorm", "support/tests/test_bufstorm.txt", "1"),
    ("storm_overflow", "support/tests/test_storm_overflow.txt", "1"),
    ("dump_pagetable", "support/tests/test_dump.txt", "1"),
    ("dump_replay", "support/tests/test_dumpcmd.txt", "1"),
    ("badaccess", "support/tests/test_badaccess.txt", "1"),
    ("memtest", "support/tests/test_memtest.txt", "1"),
    ("alt", "support/tests/test_alt.txt", "1"),
    ("bench", "support/tests/test_bench.txt", "1"),
    ("lottery_test", "support/tests/test_lottery.txt", "1"),
    ("schedtest", "support/tests/test_schedtest.txt", "1"),
    ("smp2_bench", "support/tests/test_bench.txt", "2"),
    ("smp2_alt", "support/tests/test_alt.txt", "2"),
    ("smp2_badaccess", "support/tests/test_badaccess.txt", "2"),
]


def main():
    root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    print("=== Running All Lab 4 Automated Tests (Single-Core & Dual-Core SMP) ===")
    print(f"Tree root: {root}\n")

    passed = 0
    failed = 0

    for name, script, smp in TESTS:
        script_path = os.path.join(root, script)
        log_path = os.path.join(root, f"test_lab4_{name}.log")
        cmd = [
            sys.executable,
            os.path.join(root, "support", "inject_uart.py"),
            "--tree", root,
            "--script", script_path,
            "--log", log_path,
            "--smp", smp,
        ]
        print(f"--> Running test [{name}] (-smp {smp}) ...")
        res = subprocess.run(cmd)
        if res.returncode == 0:
            print(f"[PASS] {name} (-smp {smp})\n")
            passed += 1
        else:
            print(f"[FAIL] {name} (-smp {smp}) (see {log_path})\n")
            failed += 1

    print("=" * 60)
    print(f"Total: {len(TESTS)} | Passed: {passed} | Failed: {failed}")
    if failed == 0:
        print("ALL LAB4 TESTS (INCLUDING SMP=2 CHALLENGE) PASSED! Ready for acceptance.")
        sys.exit(0)
    print("SOME TESTS FAILED! Check logs.")
    sys.exit(1)


if __name__ == "__main__":
    main()
