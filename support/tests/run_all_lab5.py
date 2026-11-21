#!/usr/bin/env python3
"""run_all_lab5.py — lab5 自动化验收与全量回归测试入口

覆盖：
  1. lab5 课程测试（单核 -smp 1 & 双核 -smp 2）：zerocopy / cowpair / echo hi
  2. lab5 综合自测（单核 -smp 1 & 双核 -smp 2）：cowtest
  3. lab4 回归：alt / bench / lottery_test / schedtest（单核 + 双核 bench）
  4. lab3 回归：dump_pagetable / dump_replay / badaccess / memtest / memcap
  5. lab2 回归：hi / badecall / bufstorm / storm_overflow

用法（在工程根目录）：
  python3 support/tests/run_all_lab5.py
"""
import os
import subprocess
import sys

TESTS = [
    # (测试名称, 脚本路径, SMP核数)
    ("zerocopy", "support/tests/test_zerocopy.txt", "1"),
    ("cowpair", "support/tests/test_cowpair.txt", "1"),
    ("echo", "support/tests/test_echo.txt", "1"),
    ("cowtest", "support/tests/test_cowtest.txt", "1"),
    ("smp2_zerocopy", "support/tests/test_zerocopy.txt", "2"),
    ("smp2_cowpair", "support/tests/test_cowpair.txt", "2"),
    ("smp2_echo", "support/tests/test_echo.txt", "2"),
    ("smp2_cowtest", "support/tests/test_cowtest.txt", "2"),
    ("hi", "support/tests/test_hi.txt", "1"),
    ("badecall", "support/tests/test_badecall.txt", "1"),
    ("bufstorm", "support/tests/test_bufstorm.txt", "1"),
    ("storm_overflow", "support/tests/test_storm_overflow.txt", "1"),
    ("dump_pagetable", "support/tests/test_dump.txt", "1"),
    ("dump_replay", "support/tests/test_dumpcmd.txt", "1"),
    ("badaccess", "support/tests/test_badaccess.txt", "1"),
    ("memtest", "support/tests/test_memtest.txt", "1"),
    ("memcap", "support/tests/test_memcap.txt", "1"),
    ("alt", "support/tests/test_alt.txt", "1"),
    ("bench", "support/tests/test_bench.txt", "1"),
    ("lottery_test", "support/tests/test_lottery.txt", "1"),
    ("schedtest", "support/tests/test_schedtest.txt", "1"),
    ("smp2_bench", "support/tests/test_bench.txt", "2"),
]


def main():
    root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    print("=== Running All Lab 5 Acceptance & Regression Tests ===")
    print(f"Tree root: {root}\n")

    passed = 0
    failed = 0

    for name, script, smp in TESTS:
        script_path = os.path.join(root, script)
        log_path = os.path.join(root, f"test_lab5_{name}.log")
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
        print("ALL LAB5 TESTS & REGRESSIONS PASSED! Ready for acceptance.")
        sys.exit(0)
    print("SOME TESTS FAILED! Check logs.")
    sys.exit(1)


if __name__ == "__main__":
    main()
