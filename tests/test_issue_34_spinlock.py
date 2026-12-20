#!/usr/bin/env python3
"""Deterministic test for Issue #34: Spinlocks must save EFLAGS, cli, and restore IF."""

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

TEST_C = r'''
#include <stdint.h>
#include "test_io.h"
#include "shared/spinlock.h"
#include "system/vfs.h"

_Static_assert(sizeof(spinlock_t) == 1, "spinlock_t must remain 1 byte");
_Static_assert(sizeof(vfile_t) == 128, "vfile_t must remain a power of 2 (128 bytes)");

#define EFLAGS_IF (1u << 9)

typedef struct {
    uint16_t offset_low;
    uint16_t code_seg;
    uint8_t reserved;
    uint8_t flags;
    uint16_t offset_high;
} __attribute__((packed)) t_idt_entry_t;

typedef struct {
    uint16_t size;
    uint32_t pointer;
} __attribute__((packed)) t_idt_desc_t;

static t_idt_entry_t t_idt[256];
static t_idt_desc_t t_idtd;

static spinlock_t irq_lock;
static volatile uint32_t irq_hits = 0;
static volatile uint32_t irq_saw_if_zero = 0;
static volatile uint32_t irq_if_after_release = 0;
static volatile uint32_t in_main_cs = 0;
static volatile uint32_t cs_violation = 0;

static void t_set_idt(uint32_t idx, void *fn) {
    uint32_t off = (uint32_t)fn;
    t_idt[idx].offset_low = off & 0xffff;
    t_idt[idx].code_seg = 0x10;
    t_idt[idx].reserved = 0;
    t_idt[idx].flags = 0x8e;
    t_idt[idx].offset_high = off >> 16;
}

extern void t_irq0_stub(void);

void t_irq0_c(void) {
    uint32_t f_entry = t_read_eflags();
    if ((f_entry & EFLAGS_IF) == 0) {
        irq_saw_if_zero++;
    }
    if (in_main_cs) {
        cs_violation++;
    }
    uint32_t fi = spinlock_acquire(&irq_lock);
    irq_hits++;
    spinlock_release(&irq_lock, fi);
    if ((t_read_eflags() & EFLAGS_IF) == 0) {
        irq_if_after_release++;
    }
    t_outb(0x20, 0x20);
}

static void t_pic_pit_init(void) {
    /* Remap PIC1 -> 0x20, PIC2 -> 0x28 */
    t_outb(0x20, 0x11);
    t_outb(0xa0, 0x11);
    t_outb(0x21, 0x20);
    t_outb(0xa1, 0x28);
    t_outb(0x21, 0x04);
    t_outb(0xa1, 0x02);
    t_outb(0x21, 0x01);
    t_outb(0xa1, 0x01);
    /* Only unmask IRQ0 (PIT timer) */
    t_outb(0x21, 0xfe);
    t_outb(0xa1, 0xff);

    /* Configure PIT channel 0 to ~1000 Hz (divisor 1193) */
    t_outb(0x43, 0x36);
    t_outb(0x40, (uint8_t)(1193 & 0xff));
    t_outb(0x40, (uint8_t)((1193 >> 8) & 0xff));
}

void test_main(void) {
    t_serial_init();
    t_puts("TEST #34: verifying spinlock interrupt save/disable/restore\n");

    spinlock_t lock_a, lock_b;
    spinlock_init(&lock_a);
    spinlock_init(&lock_b);
    spinlock_init(&irq_lock);

    /* Test 1: acquire with IF=1 clears IF; release restores IF=1 */
    asm volatile("sti");
    T_ASSERT((t_read_eflags() & EFLAGS_IF) != 0, "precondition IF=1");
    uint32_t f1 = spinlock_acquire(&lock_a);
    T_ASSERT((t_read_eflags() & EFLAGS_IF) == 0,
             "spinlock_acquire must disable interrupts (IF=0)");
    spinlock_release(&lock_a, f1);
    T_ASSERT((t_read_eflags() & EFLAGS_IF) != 0,
             "spinlock_release must restore IF=1 when caller had IF=1");

    /* Test 2: acquire with IF=0 keeps IF=0 through release */
    asm volatile("cli");
    T_ASSERT((t_read_eflags() & EFLAGS_IF) == 0, "precondition IF=0");
    uint32_t f2 = spinlock_acquire(&lock_a);
    T_ASSERT((t_read_eflags() & EFLAGS_IF) == 0,
             "spinlock_acquire must keep IF=0");
    spinlock_release(&lock_a, f2);
    T_ASSERT((t_read_eflags() & EFLAGS_IF) == 0,
             "spinlock_release must NOT enable IF when caller had IF=0");

    /* Test 3: nested LIFO locks preserve outer interrupt state */
    asm volatile("sti");
    uint32_t fa = spinlock_acquire(&lock_a);
    T_ASSERT((t_read_eflags() & EFLAGS_IF) == 0, "outer acquire IF=0");
    uint32_t fb = spinlock_acquire(&lock_b);
    T_ASSERT((t_read_eflags() & EFLAGS_IF) == 0, "inner acquire IF=0");
    spinlock_release(&lock_b, fb);
    T_ASSERT((t_read_eflags() & EFLAGS_IF) == 0,
             "inner release must keep IF=0 while outer lock is held");
    spinlock_release(&lock_a, fa);
    T_ASSERT((t_read_eflags() & EFLAGS_IF) != 0,
             "outer release must restore IF=1");

    /* Test 4: real PIT IRQ0 preemption deadlock & mutual-exclusion test */
    for (uint32_t i = 0; i < 256; i++) {
        t_idt[i].flags = 0;
    }
    t_set_idt(32, t_irq0_stub);
    t_idtd.size = sizeof(t_idt) - 1;
    t_idtd.pointer = (uint32_t)t_idt;
    asm volatile("lidt %0" : : "m"(t_idtd));
    t_pic_pit_init();

    asm volatile("sti");
    for (uint32_t iter = 0; iter < 50; iter++) {
        uint32_t fi = spinlock_acquire(&irq_lock);
        in_main_cs = 1;
        /* Hold lock long enough for PIT interrupts to arrive if IF were 1 */
        for (volatile uint32_t s = 0; s < 150000; s++) {}
        in_main_cs = 0;
        spinlock_release(&irq_lock, fi);
        T_ASSERT((t_read_eflags() & EFLAGS_IF) != 0,
                 "IF must remain 1 after releasing irq_lock");
        /* Brief window outside critical section so PIT IRQ0 can fire */
        for (volatile uint32_t s = 0; s < 100000; s++) {}
    }

    asm volatile("cli");
    t_printf("irq_hits=%u irq_saw_if_zero=%u irq_if_after_release=%u cs_violation=%u\n",
             irq_hits, irq_saw_if_zero, irq_if_after_release, cs_violation);
    T_ASSERT(cs_violation == 0, "IRQ0 entered critical section while lock held");
    T_ASSERT(irq_hits >= 3, "expected PIT IRQ0 to fire at least 3 times");
    T_ASSERT(irq_if_after_release == irq_hits,
             "IRQ0 release must keep IF=0 inside interrupt handler");

    t_pass("spinlock saves EFLAGS, disables IF, and prevents IRQ0 deadlock");
}
'''

IRQ_STUB_S = r'''
bits 32
global t_irq0_stub
extern t_irq0_c
t_irq0_stub:
    pushad
    call t_irq0_c
    popad
    iret
'''


def main():
    tc = get_toolchain()
    tmp = make_temp_dir("kimisos-i34-")
    try:
        boot_o = tmp / "boot.o"
        compile_nasm(tc, REPO_ROOT / "tests/harness/boot.s", boot_o, fmt="elf32")

        stub_s = tmp / "irq_stub.s"
        stub_s.write_text(IRQ_STUB_S)
        stub_o = tmp / "irq_stub.o"
        compile_nasm(tc, stub_s, stub_o, fmt="elf32")

        test_c = tmp / "test_spinlock.c"
        test_c.write_text(TEST_C)
        test_o = tmp / "test_spinlock.o"
        run_cmd([
            tc["cc"], "-g", "-c", "-m32", "-fno-pie", "-mno-sse", "-O3",
            "-ffreestanding", "-nostdlib", "-fno-stack-protector",
            "-I", str(REPO_ROOT / "tests/harness"),
            "-I", str(REPO_ROOT / "src/kernel"),
            str(test_c), "-o", str(test_o),
        ])

        elf = tmp / "test_spinlock.elf"
        run_cmd([
            tc["ld"], "-T", str(REPO_ROOT / "tests/harness/harness.ld"),
            str(boot_o), str(stub_o), str(test_o),
            "-melf_i386", "-o", str(elf), "-static",
        ])

        # Single-CPU only: KimisOS does not perform AP (secondary CPU) bring-up yet,
        # so running QEMU with -smp 2 would not actually execute code on a second CPU.
        rc, out, timed_out = run_qemu(
            ["-kernel", str(elf), "-m", "64m", "-smp", "1"],
            timeout=8,
        )
        print("--- -smp 1 (single-CPU IRQ safety; no AP bring-up in KimisOS) ---")
        print(out)
        if timed_out:
            print("ISSUE #34 RESULT: FAIL (QEMU timed out / deadlock on -smp 1)")
            return 1
        if rc != EXIT_PASS or "TEST_RESULT=PASS" not in out:
            print(f"ISSUE #34 RESULT: FAIL (rc={rc} on -smp 1)")
            return 1

        print("ISSUE #34 RESULT: PASS")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
