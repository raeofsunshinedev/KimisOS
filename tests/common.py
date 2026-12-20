"""Shared build and QEMU runner utilities for KimisOS deterministic tests."""

import os
import shutil
import subprocess
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent


def find_tool(candidates):
    for name in candidates:
        path = shutil.which(name)
        if path:
            return path
    raise RuntimeError(f"Required tool not found; tried: {', '.join(candidates)}")


def get_toolchain():
    return {
        "cc": find_tool(["i686-elf-gcc", "i386-elf-gcc", "i686-linux-gnu-gcc", "gcc"]),
        "ld": find_tool(["i686-elf-ld", "i386-elf-ld", "ld"]),
        "readelf": find_tool(["i686-elf-readelf", "readelf"]),
        "objdump": find_tool(["i686-elf-objdump", "objdump"]),
        "nasm": find_tool(["nasm"]),
        "qemu": find_tool(["qemu-system-i386"]),
        "host_cc": find_tool(["cc", "clang", "gcc"]),
    }


KERNEL_CFLAGS = [
    "-g", "-c", "-m32", "-fno-pie", "-mno-sse", "-O3", "-D__bits__=32",
    "-Wall", "-Wno-pointer-sign", "-Wno-unused-parameter",
    "-Wno-unused-but-set-variable", "-Wno-unused-variable",
    "-Wno-sign-compare", "-Wno-int-to-pointer-cast",
    "-Wno-pointer-to-int-cast", "-Wno-incompatible-pointer-types",
    "-Wno-address-of-packed-member", "-Wno-discarded-qualifiers",
    "-fno-stack-protector", "-mno-red-zone", "-mno-sse2",
    "-ffreestanding", "-nostdlib", "-mno-mmx",
]

MODULE_CFLAGS = [
    "-g", "-c", "-m32", "-fpie", "-pie", "-mno-sse", "-O3", "-D__bits__=32",
    "-Wno-int-to-pointer-cast", "-Wno-pointer-to-int-cast",
    "-Wno-incompatible-pointer-types", "-Wno-address-of-packed-member",
    "-Wno-discarded-qualifiers", "-fno-stack-protector", "-mno-red-zone",
    "-mno-sse2", "-ffreestanding", "-nostdlib", "-mno-mmx",
]

# isa-debug-exit computes (value << 1) | 1
EXIT_PASS = (0x10 << 1) | 1  # 33
EXIT_FAIL = (0x11 << 1) | 1  # 35


def run_cmd(cmd, cwd=None, check=True, timeout=60):
    proc = subprocess.run(
        [str(c) for c in cmd],
        cwd=str(cwd) if cwd else None,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        timeout=timeout,
    )
    if check and proc.returncode != 0:
        raise RuntimeError(
            f"Command failed ({proc.returncode}): {' '.join(str(c) for c in cmd)}\n{proc.stdout}"
        )
    return proc


def run_qemu(args, timeout=8):
    tc = get_toolchain()
    cmd = [
        tc["qemu"],
        "-display", "none",
        "-serial", "stdio",
        "-monitor", "none",
        "-no-reboot",
        "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04",
        *args,
    ]
    try:
        proc = subprocess.run(
            [str(c) for c in cmd],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            timeout=timeout,
        )
        return proc.returncode, proc.stdout, False
    except subprocess.TimeoutExpired as exc:
        out = exc.stdout.decode("utf-8", errors="replace") if isinstance(exc.stdout, bytes) else (exc.stdout or "")
        return None, out, True


def compile_kernel_obj(tc, src_path, out_path, extra_flags=None):
    cmd = [tc["cc"], str(src_path), *KERNEL_CFLAGS]
    if extra_flags:
        cmd.extend(extra_flags)
    cmd.extend(["-o", str(out_path)])
    run_cmd(cmd)


def compile_nasm(tc, src_path, out_path, fmt="elf32"):
    run_cmd([tc["nasm"], "-f", fmt, str(src_path), "-o", str(out_path)])


def make_temp_dir(prefix="kimisos-test-"):
    return Path(tempfile.mkdtemp(prefix=prefix))
