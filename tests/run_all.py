#!/usr/bin/env python3
"""Run all KimisOS deterministic regression tests for issues #2, #34, #35, #90, #100."""

import subprocess
import sys
from pathlib import Path

TESTS = [
    ("Real OS boot (end-to-end incl. #91 + fork)", "test_real_boot.py"),
    ("Issue #2  (.bss & NOBITS zero-init, zero skips)", "test_issue_2_bss.py"),
    ("Issue #34 (spinlock single-CPU IRQ save/restore)", "test_issue_34_spinlock.py"),
    ("Issue #35 (TSS esp0 shared kernel stack)", "test_issue_35_tss.py"),
    ("Issue #90 (load_elf_dynamic + module_start NULL)", "test_issue_90_elf_reloc.py"),
    ("Issue #100 (exec safety & PD isolation)", "test_issue_100_exec.py"),
    ("FAT sleeping mutex (blocking & handoff)", "test_fat_mutex.py"),
    ("Issue #128 & FAT32 driver behavior", "test_fat32.py"),
]


def main():
    tests_dir = Path(__file__).resolve().parent
    selected = set(sys.argv[1:])
    passed = 0
    failed = 0

    for label, filename in TESTS:
        if selected and not any(tok in filename or tok in label for tok in selected):
            continue
        print("=" * 72)
        print(f"RUNNING: {label} ({filename})")
        print("=" * 72)
        proc = subprocess.run([sys.executable, str(tests_dir / filename)])
        if proc.returncode == 0:
            passed += 1
        else:
            failed += 1

    print("=" * 72)
    print(f"SUMMARY: {passed} passed, {failed} failed")
    print("=" * 72)
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
