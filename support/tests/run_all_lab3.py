#!/usr/bin/env python3
"""run_all_lab3.py — lab3 自动化回归与验收测试入口

覆盖：
  - lab2 回归：hi / badecall / bufstorm / storm_overflow（inject_uart.py）
  - lab3 页表 dump 格式（启动时自动输出）
  - lab3 现场重放 dump（SYS_dumps + 用户程序 dump）
  - lab3 官方测试：badaccess（越界/写代码页被杀）、memcap（OOM 语义）
  - lab3 自测：memtest（跨页 copyin / fork 隔离 / guard page）

用法（在工程根目录）：
  python3 support/tests/run_all_lab3.py
"""
import os
import subprocess
import sys

TESTS = [
    ("hi", "support/tests/test_hi.txt"),
    ("badecall", "support/tests/test_badecall.txt"),
    ("bufstorm", "support/tests/test_bufstorm.txt"),
    ("storm_overflow", "support/tests/test_storm_overflow.txt"),
    ("dump_pagetable", "support/tests/test_dump.txt"),
    ("dump_replay", "support/tests/test_dumpcmd.txt"),
    ("badaccess", "support/tests/test_badaccess.txt"),
    ("memtest", "support/tests/test_memtest.txt"),
    ("memcap", "support/tests/test_memcap.txt"),
]


def main():
    root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    print("=== Running All Lab 3 Automated Tests ===")
    print(f"Tree root: {root}\n")

    passed = 0
    failed = 0

    for name, script in TESTS:
        script_path = os.path.join(root, script)
        log_path = os.path.join(root, f"test_lab3_{name}.log")
        cmd = [
            sys.executable,
            os.path.join(root, "support", "inject_uart.py"),
            "--tree", root,
            "--script", script_path,
            "--log", log_path,
        ]
        print(f"--> Running test [{name}] ...")
        res = subprocess.run(cmd)
        if res.returncode == 0:
            print(f"[PASS] {name}\n")
            passed += 1
        else:
            print(f"[FAIL] {name} (see {log_path})\n")
            failed += 1

    print("=" * 48)
    print(f"Total: {len(TESTS)} | Passed: {passed} | Failed: {failed}")
    if failed == 0:
        print("ALL LAB3 TESTS PASSED! Ready for acceptance.")
        sys.exit(0)
    print("SOME TESTS FAILED! Check logs.")
    sys.exit(1)


if __name__ == "__main__":
    main()
