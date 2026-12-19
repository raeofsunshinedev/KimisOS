#!/usr/bin/env python3
"""Deterministic test for Issue #2: Kernel .bss is never zeroed and overlaps ELF debug sections."""

import re
import shutil
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from common import (
    EXIT_PASS,
    REPO_ROOT,
    compile_nasm,
    get_toolchain,
    make_temp_dir,
    run_cmd,
    run_qemu,
)

TEST_KMAIN_C = r'''
#include <stdint.h>
#include "test_io.h"

extern uint8_t _eh_frame[];
extern uint8_t _bss[];
extern uint8_t _end[];
extern uint8_t _data[];
extern uint8_t esp0_stack_top[];

/* Non-page-aligned initialized .data so p_filesz is not a multiple of 4096,
   mirroring the real kernel.elf where .eh_frame/.bss follow .data and .debug_*
   immediately follows p_filesz in the ELF file. */
volatile uint32_t data_sentinels[6] = {
    0xDEADBEEFu, 0xCAFEBABEu, 0x12345678u,
    0xA55A5AA5u, 0x0F1E2D3Cu, 0x87654321u,
};
volatile uint8_t data_tail_pad[13] = {
    0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
    0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD,
};

/* Large multi-page .bss buffers matching real KimisOS kernel globals */
volatile uint8_t bss_early[256];
volatile uint8_t bss_large[0x12000];
volatile uint32_t bss_late_word;

void kmain(void *kernel_info) {
    (void)kernel_info;
    t_serial_init();
    t_puts("TEST #2: verifying kernel .bss zero-init and .data integrity\n");

    /* 1. Verify .data sentinels were NOT clobbered */
    const uint32_t expected[6] = {
        0xDEADBEEFu, 0xCAFEBABEu, 0x12345678u,
        0xA55A5AA5u, 0x0F1E2D3Cu, 0x87654321u,
    };
    for (uint32_t i = 0; i < 6; i++) {
        if (data_sentinels[i] != expected[i]) {
            t_printf("DATA CORRUPT idx=%u got=%x expected=%x\n",
                     i, data_sentinels[i], expected[i]);
            t_fail(".data sentinel corrupted");
        }
    }
    for (uint32_t i = 0; i < 13; i++) {
        uint8_t exp = (uint8_t)((i + 1) * 0x11);
        if (data_tail_pad[i] != exp) {
            t_printf("DATA TAIL CORRUPT idx=%u got=%x expected=%x\n",
                     i, (uint32_t)data_tail_pad[i], (uint32_t)exp);
            t_fail(".data tail byte corrupted");
        }
    }

    /* 2. Verify every byte of [_bss, _end) is zero, excluding only kmain's live
       call stack window inside entry.s's .bss stack ([esp - 0x200, stack_top)).
       In src/kernel/entry.s, esp0_stack_bottom sits immediately at stack_top
       and is 0x8000 bytes below esp0_stack_top. */
    uint32_t stack_top = (uint32_t)esp0_stack_top - 0x8000u;
    uint32_t cur_esp;
    asm volatile("mov %%esp, %0" : "=r"(cur_esp));
    uint32_t live_stack_lo = (cur_esp > 0x200u) ? (cur_esp - 0x200u) : 0u;
    if (live_stack_lo < stack_top - 0x10000u) {
        live_stack_lo = stack_top - 0x10000u;
    }

    uint32_t bss_size = (uint32_t)(_end - _bss);
    t_printf("BSS range: %x .. %x (size=%x), live stack skip: %x .. %x\n",
             (uint32_t)_bss, (uint32_t)_end, bss_size, live_stack_lo, stack_top);
    T_ASSERT(bss_size >= sizeof(bss_large), "bss_size sanity");

    uint32_t nonzero_count = 0;
    uint32_t first_off = 0;
    uint8_t first_val = 0;
    for (uint32_t i = 0; i < bss_size; i++) {
        uint32_t addr = (uint32_t)(_bss + i);
        if (addr >= live_stack_lo && addr < stack_top) {
            continue;
        }
        if (_bss[i] != 0) {
            if (nonzero_count == 0) {
                first_off = i;
                first_val = _bss[i];
            }
            nonzero_count++;
        }
    }
    if (nonzero_count > 0) {
        t_printf("BSS NONZERO: count=%u first_off=%x addr=%x val=%x\n",
                 nonzero_count, first_off, (uint32_t)(_bss + first_off),
                 (uint32_t)first_val);
        t_fail("kernel .bss contains non-zero bytes");
    }

    /* 3. Verify NOBITS gap between .data/.eh_frame and _bss is also zeroed */
    for (uint8_t *p = _eh_frame; p < _bss; p++) {
        if (*p != 0) {
            t_printf("EH_FRAME/NOBITS NONZERO: addr=%x val=%x\n", (uint32_t)p, (uint32_t)*p);
            t_fail("[p_filesz .. _bss) NOBITS region contains non-zero bytes");
        }
    }

    /* 4. Double-check named uninitialized globals */
    T_ASSERT(bss_early[0] == 0 && bss_early[255] == 0, "bss_early non-zero");
    T_ASSERT(bss_large[0] == 0 && bss_large[0x9000] == 0 && bss_large[0x11fff] == 0,
             "bss_large non-zero");
    T_ASSERT(bss_late_word == 0, "bss_late_word non-zero");

    t_pass("kernel .bss and NOBITS tail are zeroed and .data is intact");
}
'''


def main():
    tc = get_toolchain()
    tmp = make_temp_dir("kimisos-i2-")
    try:
        # Build real bootloader from src/bootloader/main.s
        bootloader_bin = tmp / "bootloader.bin"
        compile_nasm(tc, REPO_ROOT / "src/bootloader/main.s", bootloader_bin, fmt="bin")

        # Build host diskwrite tool
        diskwrite = tmp / "diskwrite"
        run_cmd([tc["host_cc"], REPO_ROOT / "tools/diskwrite.c", "-o", diskwrite])

        # Build test kernel using real src/kernel/entry.s and real linker.ld
        entry_o = tmp / "entry.o"
        compile_nasm(tc, REPO_ROOT / "src/kernel/entry.s", entry_o, fmt="elf32")

        kmain_c = tmp / "kmain.c"
        kmain_c.write_text(TEST_KMAIN_C)
        kmain_o = tmp / "kmain.o"
        run_cmd([
            tc["cc"], "-g", "-c", "-m32", "-fno-pie", "-mno-sse", "-O2",
            "-ffreestanding", "-nostdlib", "-fno-stack-protector",
            "-I", str(REPO_ROOT / "tests/harness"),
            str(kmain_c), "-o", str(kmain_o),
        ])

        kernel_elf = tmp / "kernel.elf"
        run_cmd([
            tc["ld"], "-T", str(REPO_ROOT / "linker.ld"),
            str(entry_o), str(kmain_o),
            "-melf_i386", "-o", str(kernel_elf), "-static",
        ])

        # Confirm test kernel mirrors real kernel.elf: non-page-aligned p_filesz,
        # p_memsz > p_filesz, and non-zero debug bytes immediately after p_filesz.
        ph = run_cmd([tc["readelf"], "-l", str(kernel_elf)]).stdout
        m = re.search(
            r"LOAD\s+0x([0-9a-fA-F]+)\s+0x([0-9a-fA-F]+)\s+0x[0-9a-fA-F]+\s+"
            r"0x([0-9a-fA-F]+)\s+0x([0-9a-fA-F]+)",
            ph,
        )
        if not m:
            raise RuntimeError(f"Could not parse LOAD header:\n{ph}")
        p_offset, p_vaddr, p_filesz, p_memsz = (int(x, 16) for x in m.groups())
        if p_memsz <= p_filesz or (p_filesz % 4096) == 0:
            raise RuntimeError(
                f"Test ELF layout unexpected: offset={hex(p_offset)} filesz={hex(p_filesz)} memsz={hex(p_memsz)}"
            )
        raw_elf = kernel_elf.read_bytes()
        trailing = raw_elf[p_offset + p_filesz : min(len(raw_elf), p_offset + p_memsz)]
        if not any(trailing):
            raise RuntimeError("Test ELF has no non-zero debug/symbol bytes after p_filesz")

        # Create 64 MiB FAT32 raw disk image without sudo using diskwrite
        image_bin = tmp / "image.bin"
        shutil.copyfile(bootloader_bin, image_bin)
        with open(image_bin, "r+b") as f:
            f.truncate(64 * 1024 * 1024)
        # diskwrite expects basename with extension (writes kernel.elf -> root dir)
        run_cmd([diskwrite, "kernel.elf", "-o", image_bin], cwd=tmp)

        rc, out, timed_out = run_qemu(
            ["-drive", f"format=raw,file={image_bin},if=ide,index=0", "-m", "256m"],
            timeout=10,
        )
        print(out)
        if timed_out:
            print("ISSUE #2 RESULT: FAIL (QEMU timed out)")
            return 1
        if rc == EXIT_PASS and "TEST_RESULT=PASS" in out:
            print("ISSUE #2 RESULT: PASS")
            return 0
        print(f"ISSUE #2 RESULT: FAIL (rc={rc})")
        return 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
