#!/usr/bin/env python3
"""Strict zero-exclusion test for Issue #2: Kernel .bss and NOBITS tail zero-init.

Boots the REAL src/bootloader/main.s and REAL kernel.elf in QEMU with its
built-in GDB stub (-S -gdb unix:...) and checks EVERY SINGLE BYTE with zero
skipped stack bytes:
  1. At _start (before entry.s runs any instruction):
     - Every byte in [_eh_frame, _end) is 0x00 (proves bootloader main.s alone).
     - Every byte in [_data, _eh_frame) matches kernel.elf on disk (.data intact).
  2. Pre-dirty every byte of [_bss, _end) with 0xA5 at _start, continue to
     entry.s's .bss_done (mov esp, stack_top, before push/call), and verify:
     - Every byte in [_bss, _end) is 0x00 (proves entry.s alone).
"""

import os
import re
import shutil
import socket
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from common import REPO_ROOT, get_toolchain, make_temp_dir


class GdbRspClient:
    def __init__(self, sock_path, timeout=10.0):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(timeout)
        deadline = time.time() + timeout
        while True:
            try:
                self.sock.connect(str(sock_path))
                break
            except (FileNotFoundError, ConnectionRefusedError):
                if time.time() >= deadline:
                    raise
                time.sleep(0.02)
        self.buf = bytearray()

    def close(self):
        self.sock.close()

    def _send_packet(self, payload: bytes):
        chk = sum(payload) & 0xff
        pkt = b"$" + payload + b"#" + f"{chk:02x}".encode("ascii")
        self.sock.sendall(pkt)
        while True:
            b = self._recv_byte()
            if b == b"+":
                return
            if b == b"-":
                self.sock.sendall(pkt)

    def _recv_byte(self) -> bytes:
        if not self.buf:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise EOFError("GDB stub closed connection")
            self.buf.extend(chunk)
        b = bytes(self.buf[:1])
        del self.buf[:1]
        return b

    def _recv_packet(self) -> bytes:
        while self._recv_byte() != b"$":
            pass
        data = bytearray()
        while True:
            c = self._recv_byte()
            if c == b"#":
                break
            data.extend(c)
        self._recv_byte()
        self._recv_byte()
        self.sock.sendall(b"+")
        return bytes(data)

    def cmd(self, payload: str) -> bytes:
        self._send_packet(payload.encode("ascii"))
        return self._recv_packet()

    def set_hw_bp(self, addr: int):
        resp = self.cmd(f"Z1,{addr:x},1")
        if resp != b"OK":
            raise RuntimeError(f"Failed to set hw breakpoint at {hex(addr)}: {resp!r}")

    def remove_hw_bp(self, addr: int):
        resp = self.cmd(f"z1,{addr:x},1")
        if resp != b"OK":
            raise RuntimeError(f"Failed to remove hw breakpoint at {hex(addr)}: {resp!r}")

    def cont(self) -> bytes:
        return self.cmd("c")

    def read_mem(self, addr: int, length: int, chunk=512) -> bytes:
        out = bytearray()
        pos = 0
        while pos < length:
            n = min(chunk, length - pos)
            resp = self.cmd(f"m{addr + pos:x},{n:x}")
            if resp.startswith(b"E"):
                raise RuntimeError(f"Memory read failed at {hex(addr + pos)} len={n}: {resp!r}")
            out.extend(bytes.fromhex(resp.decode("ascii")))
            pos += n
        return bytes(out)

    def write_mem(self, addr: int, data: bytes, chunk=512):
        pos = 0
        while pos < len(data):
            part = data[pos : pos + chunk]
            resp = self.cmd(f"M{addr + pos:x},{len(part):x}:{part.hex()}")
            if resp != b"OK":
                raise RuntimeError(f"Memory write failed at {hex(addr + pos)} len={len(part)}: {resp!r}")
            pos += len(part)


def run_sh(cmd, cwd, env=None):
    proc = subprocess.run(
        cmd,
        cwd=str(cwd),
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )
    if proc.returncode != 0:
        raise RuntimeError(f"Command failed ({proc.returncode}): {cmd}\n{proc.stdout}")
    return proc.stdout


def parse_symbols(tc, kernel_elf):
    out = run_sh([tc["readelf"], "-s", "-W", str(kernel_elf)], kernel_elf.parent)
    syms = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 8:
            name = parts[7]
            if name in ("_start", "_data", "_eh_frame", "_bss", "_end"):
                syms[name] = int(parts[1], 16)
    for req in ("_start", "_data", "_eh_frame", "_bss", "_end"):
        if req not in syms:
            raise RuntimeError(f"Symbol {req} not found in kernel.elf")
    return syms


def find_bss_done_addr(tc, kernel_elf, start_addr):
    # Locate `mov esp, stack_top` inside _start (opcode 0xbc) after zeroing and before push/call.
    out = run_sh(
        [
            tc["objdump"], "-d",
            f"--start-address={hex(start_addr)}",
            f"--stop-address={hex(start_addr + 0x40)}",
            str(kernel_elf),
        ],
        kernel_elf.parent,
    )
    for line in out.splitlines():
        m = re.match(r"\s*([0-9a-fA-F]+):\s+bc\s+.*mov\s+\$0x[0-9a-fA-F]+,%esp", line)
        if m:
            return int(m.group(1), 16)
    raise RuntimeError(f"Could not find 'mov $stack_top, %esp' in _start:\n{out}")


def read_elf_section_bytes(tc, kernel_elf, name):
    out = run_sh([tc["readelf"], "-S", "-W", str(kernel_elf)], kernel_elf.parent)
    for line in out.splitlines():
        m = re.search(rf"(?:^|\s){re.escape(name)}\s+PROGBITS\s+([0-9a-fA-F]+)\s+([0-9a-fA-F]+)\s+([0-9a-fA-F]+)", line)
        if m:
            vaddr, off, size = (int(x, 16) for x in m.groups())
            raw = kernel_elf.read_bytes()
            return vaddr, raw[off : off + size]
    raise RuntimeError(f"PROGBITS section {name} not found in kernel.elf")


def find_first_nonzero(buf: bytes):
    for i, b in enumerate(buf):
        if b != 0:
            return i, b, sum(1 for x in buf if x != 0)
    return None


def main():
    tc = get_toolchain()
    tmp = make_temp_dir("kimisos-i2-")
    qemu = None
    rsp = None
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

        run_sh(["make", "bootloader", "kernel"], build_dir, env=env)
        run_sh([tc["host_cc"], "tools/diskwrite.c", "-o", "diskwrite"], build_dir)

        kernel_elf = build_dir / "kernel.elf"
        syms = parse_symbols(tc, kernel_elf)
        bss_done_addr = find_bss_done_addr(tc, kernel_elf, syms["_start"])
        data_vaddr, expected_data = read_elf_section_bytes(tc, kernel_elf, ".data")

        # Confirm real kernel.elf still puts non-zero debug bytes after p_filesz.
        ph = run_sh([tc["readelf"], "-l", str(kernel_elf)], build_dir)
        m = re.search(
            r"LOAD\s+0x([0-9a-fA-F]+)\s+0x([0-9a-fA-F]+)\s+0x[0-9a-fA-F]+\s+"
            r"0x([0-9a-fA-F]+)\s+0x([0-9a-fA-F]+)",
            ph,
        )
        if not m:
            raise RuntimeError(f"Failed to parse PT_LOAD:\n{ph}")
        p_offset, p_vaddr, p_filesz, p_memsz = (int(x, 16) for x in m.groups())
        raw_elf = kernel_elf.read_bytes()
        assert p_memsz > p_filesz and any(raw_elf[p_offset + p_filesz : p_offset + min(p_memsz, len(raw_elf) - p_offset)])

        image_bin = build_dir / "image.bin"
        shutil.copyfile(build_dir / "bin/bootloader.bin", image_bin)
        with open(image_bin, "r+b") as f:
            f.truncate(64 * 1024 * 1024)
        run_sh(["./diskwrite", "kernel.elf", "-o", "image.bin"], build_dir)

        sock_path = tmp / "gdb.sock"
        qemu = subprocess.Popen(
            [
                tc["qemu"],
                "-display", "none",
                "-serial", "none",
                "-monitor", "none",
                "-no-reboot",
                "-m", "256m",
                "-drive", f"format=raw,file={image_bin},if=ide,index=0",
                "-S",
                "-gdb", f"unix:{sock_path},server,nowait",
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
        )

        rsp = GdbRspClient(sock_path, timeout=15.0)
        rsp.set_hw_bp(syms["_start"])
        stop = rsp.cont()
        if not stop.startswith(b"T") and not stop.startswith(b"S"):
            raise RuntimeError(f"Did not stop at _start breakpoint: {stop!r}")
        rsp.remove_hw_bp(syms["_start"])

        eh_to_end_size = syms["_end"] - syms["_eh_frame"]
        bss_size = syms["_end"] - syms["_bss"]
        print(
            f"TEST #2: _start={hex(syms['_start'])} bss_done={hex(bss_done_addr)} "
            f"_data={hex(data_vaddr)} (len={hex(len(expected_data))}) "
            f"_eh_frame={hex(syms['_eh_frame'])} _bss={hex(syms['_bss'])} _end={hex(syms['_end'])}"
        )

        # Check 1 (bootloader main.s alone, zero skipped bytes):
        actual_data = rsp.read_mem(data_vaddr, len(expected_data))
        if actual_data != expected_data:
            print("FAIL: real .data section was corrupted before _start")
            print("ISSUE #2 RESULT: FAIL")
            return 1

        nobits_buf = rsp.read_mem(syms["_eh_frame"], eh_to_end_size)
        nz = find_first_nonzero(nobits_buf)
        if nz is not None:
            off, val, cnt = nz
            print(
                f"FAIL (bootloader main.s): [_eh_frame, _end) has {cnt} non-zero bytes; "
                f"first at {hex(syms['_eh_frame'] + off)} (off={hex(off)}) val={hex(val)}"
            )
            print("ISSUE #2 RESULT: FAIL")
            return 1
        print(f"CHECK 1 PASS (main.s alone at _start): all {eh_to_end_size} bytes in [_eh_frame, _end) == 0, .data intact")

        # Check 2 (entry.s alone, zero skipped bytes): pre-dirty ALL of [_bss, _end) with 0xA5.
        if bss_done_addr == syms["_start"]:
            print("FAIL (entry.s): _start has no BSS-clearing instructions before mov esp, stack_top")
            print("ISSUE #2 RESULT: FAIL")
            return 1

        rsp.write_mem(syms["_bss"], b"\xa5" * bss_size)
        dirty_check = rsp.read_mem(syms["_bss"], 16)
        if dirty_check != b"\xa5" * 16:
            raise RuntimeError("Failed to pre-dirty .bss before entry.s check")

        rsp.set_hw_bp(bss_done_addr)
        stop = rsp.cont()
        if not stop.startswith(b"T") and not stop.startswith(b"S"):
            raise RuntimeError(f"Did not stop at bss_done breakpoint: {stop!r}")
        rsp.remove_hw_bp(bss_done_addr)

        after_entry = rsp.read_mem(syms["_bss"], bss_size)
        nz2 = find_first_nonzero(after_entry)
        if nz2 is not None:
            off, val, cnt = nz2
            print(
                f"FAIL (entry.s alone): [_bss, _end) has {cnt} non-zero bytes after pre-dirty; "
                f"first at {hex(syms['_bss'] + off)} val={hex(val)}"
            )
            print("ISSUE #2 RESULT: FAIL")
            return 1
        print(f"CHECK 2 PASS (entry.s alone at bss_done): all {bss_size} bytes in [_bss, _end) == 0")

        print("ISSUE #2 RESULT: PASS")
        return 0
    finally:
        if rsp:
            try:
                rsp.close()
            except Exception:
                pass
        if qemu:
            qemu.kill()
            qemu.wait(timeout=5)
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
