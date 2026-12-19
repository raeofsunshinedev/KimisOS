#!/usr/bin/env python3
"""End-to-end real KimisOS boot test (no sudo, no kernel stubs, no test hooks).

Builds the real bootloader, kernel.elf, idm.elf, ifsm.elf, part_mgr.elf,
initrd.rd, and unmodified resources/exectest.s, packages them with diskwrite,
boots in QEMU, and verifies PCI scan, module loading, SYSINIT, EXEC,
load_segment_static (#91), and fork() exit codes for pid 2 and pid 3.
"""

import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from common import REPO_ROOT, get_toolchain, make_temp_dir


def run_sh(cmd, cwd, env=None, timeout=60):
    proc = subprocess.run(
        cmd,
        cwd=str(cwd),
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        timeout=timeout,
    )
    if proc.returncode != 0:
        raise RuntimeError(f"Command failed ({proc.returncode}): {cmd}\n{proc.stdout}")
    return proc.stdout


def main():
    tc = get_toolchain()
    tmp = make_temp_dir("kimisos-realboot-")
    try:
        shim = tmp / "shim"
        shim.mkdir()
        for alias, target in [
            ("gcc", tc["cc"]),
            ("ld", tc["ld"]),
            ("readelf", tc["readelf"]),
            ("objdump", tc["objdump"]),
        ]:
            (shim / alias).symlink_to(target)
        env = dict(os.environ, PATH=f"{shim}:{os.environ['PATH']}")

        build_dir = tmp / "src"
        shutil.copytree(
            REPO_ROOT,
            build_dir,
            ignore=shutil.ignore_patterns(
                ".git", "bin", "mount", "*.elf", "*.bin", "*.rd", "diskwrite", "intlog.*"
            ),
        )
        for sub in ["bin/boot", "bin/kernel", "bin/modules", "bin/shell"]:
            (build_dir / sub).mkdir(parents=True, exist_ok=True)

        make_out = run_sh(["make", "bootloader", "kernel", "shell"], build_dir, env=env)
        for obj in ["bin/bootloader.bin", "kernel.elf", "idm.elf", "ifsm.elf", "part_mgr.elf", "bin/shell/exectest"]:
            if not (build_dir / obj).exists():
                raise RuntimeError(f"Missing build artifact {obj}\n{make_out}")

        run_sh([tc["host_cc"], "tools/diskwrite.c", "-o", "diskwrite"], build_dir)
        run_sh(
            ["tar", "--format=ustar", "-cf", "initrd.rd", "idm.elf", "ifsm.elf", "part_mgr.elf", "initrc.conf"],
            build_dir,
        )

        # diskwrite requires a '.' in the filename; trailing dot gives empty 8.3 extension.
        shutil.copyfile(build_dir / "bin/shell/exectest", build_dir / "exectest.")
        shutil.copyfile(build_dir / "bin/bootloader.bin", build_dir / "image.bin")
        with open(build_dir / "image.bin", "r+b") as f:
            f.truncate(64 * 1024 * 1024)
        with open(build_dir / "test.bin", "wb") as f:
            f.truncate(64 * 1024 * 1024)
        run_sh(["./diskwrite", "initrd.rd", "kernel.elf", "exectest.", "-o", "image.bin"], build_dir)

        intlog_path = build_dir / "intlog.txt"
        qemu_cmd = [
            tc["qemu"],
            "-display", "none",
            "-serial", "stdio",
            "-monitor", "none",
            "-no-reboot",
            "-m", "256m",
            "-smp", "1",
            "-drive", f"format=raw,file={build_dir / 'image.bin'},if=ide,index=0",
            "-drive", f"format=raw,file={build_dir / 'test.bin'},if=ide,index=1",
            "-d", "int,cpu_reset",
            "-D", str(intlog_path),
        ]
        try:
            proc = subprocess.run(qemu_cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=12)
            serial = proc.stdout.decode("utf-8", errors="replace")
        except subprocess.TimeoutExpired as exc:
            raw = exc.stdout or b""
            serial = raw.decode("utf-8", errors="replace") if isinstance(raw, bytes) else raw

        intlog = intlog_path.read_text(errors="replace") if intlog_path.exists() else ""
        int_lines = intlog.splitlines()
        # QEMU 11.1.1 emits cold-start CPU Reset entries at boot (EIP=0000fff0) before
        # any interrupt fires; any Triple fault or CPU Reset after the first interrupt is a crash.
        first_int_idx = next(
            (idx for idx, ln in enumerate(int_lines) if "v=" in ln or "Servicing hardware INT" in ln),
            len(int_lines),
        )
        runtime_resets = sum(1 for ln in int_lines[first_int_idx:] if "CPU Reset" in ln)
        triple_faults = intlog.count("Triple fault")
        fatal_vectors = {}
        for vec in ("00", "06", "08", "0d", "0e"):
            cnt = len(re.findall(rf"check_exception.*v={vec}\b|\bv={vec}\b.*err=", intlog))
            if cnt:
                fatal_vectors[vec] = cnt

        # Strip backspaces only for readable log output; assertions check clean text.
        clean = serial.replace("\b", "")
        tail_bytes = clean[-2500:].encode("utf-8", errors="replace")
        view = memoryview(tail_bytes)
        written = 0
        while written < len(view):
            try:
                n = os.write(sys.stdout.fileno(), view[written:])
                written += n
            except BlockingIOError:
                import time
                time.sleep(0.05)
        os.write(sys.stdout.fileno(), b"\n")
        print(
            f"QEMU triple_faults={triple_faults} runtime_resets={runtime_resets} "
            f"first_int_line={first_int_idx} fatal_vectors={fatal_vectors}"
        )

        checks = [
            ("no triple faults", triple_faults == 0),
            ("no runtime CPU resets", runtime_resets == 0),
            ("no fatal CPU exceptions (#DE/#UD/#DF/#GP/#PF)", not fatal_vectors),
            ("no kernel panic in serial output", "Kernel Panic!" not in clean and "ISR: #" not in clean),
            ("PCI scan completed", "Initializing Boot-Time Modules" in clean),
            ("PARTMGR module loaded", "PARTMGR Module" in clean),
            ("KIDM module loaded", "KIDM Storage Driver Module" in clean),
            ("KIFSM module loaded", "KIFSM Filesystem Driver Module" in clean),
            ("SYSINIT initialized kernel heap", "Initializing permanent kernel heap" in clean),
            ("exectest loaded at entry 08048080", "Returning entry at 08048080" in clean),
            ("pid 2 exited with code 3", "Exiting with code: 00000003 on pid 2" in clean),
            ("pid 3 exited with code 0", "Exiting with code: 00000000 on pid 3" in clean),
        ]

        failed = [name for name, ok in checks if not ok]
        if failed:
            print("REAL BOOT CHECKS FAILED:", ", ".join(failed))
            print("REAL BOOT RESULT: FAIL")
            return 1

        print("REAL BOOT RESULT: PASS")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
