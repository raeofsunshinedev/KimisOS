#!/usr/bin/env python3
"""Deterministic test for Issue #100: exec() must not wipe page 0, leak mappings, mutate kernel PD 0x10000, or crash on load_elf() failure."""

import shutil
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from common import (
    EXIT_PASS,
    REPO_ROOT,
    compile_kernel_obj,
    compile_nasm,
    get_toolchain,
    make_temp_dir,
    run_cmd,
    run_qemu,
)

TEST_C = r'''
#include <stdint.h>
#include <stdarg.h>
#include "test_io.h"
#include "shared/memory.h"
#include "shared/kstdlib.h"
#include "shared/interrupts.h"
#include "shared/string.h"
#include "system/scheduler.h"
#include "system/vfs.h"

extern volatile process_t *processes;
extern volatile uint32_t current_pid;

/* Minimal setjmp/longjmp so jump_usermode stub can return to test_main */
typedef uint32_t t_jmpbuf[6];
extern int t_setjmp(t_jmpbuf buf);
extern void __attribute__((noreturn)) t_longjmp(t_jmpbuf buf, int val);

static t_jmpbuf exec_jmp;
static vfile_t fake_file;
static int fopen_should_succeed = 0;
static void *load_elf_return = 0;
static uint32_t fclose_count = 0;
static uint32_t load_elf_count = 0;
static uint32_t load_elf_cr3 = 0;
static uint32_t jump_count = 0;
static uint32_t jump_stack = 0;
static uint32_t jump_entry = 0;
static uint32_t jump_cr3 = 0;
static uint32_t jump_esp0 = 0;

/* Stubs for external calls from scheduler.c */
vfile_t *fopen(char *name) {
    (void)name;
    return fopen_should_succeed ? &fake_file : 0;
}

vfile_t *fclose(vfile_t *f) {
    if (f == &fake_file) fclose_count++;
    return 0;
}

void *load_elf(vfile_t *f, uint32_t flags) {
    (void)f; (void)flags;
    load_elf_count++;
    load_elf_cr3 = t_read_cr3();
    if (load_elf_return) {
        /* Map the fake user entry page into the current PD (simulating real load_elf) */
        map(load_elf_return, (void *)pm_alloc(), PT_PRESENT | PT_USER | PT_USER_RW);
    }
    return load_elf_return;
}

void install_irq_handler(void (*handler)(), uint8_t irqno) {
    (void)handler; (void)irqno;
}

void reset_tss_stack(void *esp0) {
    (void)esp0;
}

void mlog(char *mod, char *str, uint32_t type, ...) {
    (void)mod; (void)str; (void)type;
}

void printf(char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    t_vprintf(fmt, ap);
    va_end(ap);
}

void kernel_panic(char *msg, cpu_registers_t *regs) {
    (void)regs;
    t_printf("PANIC: %s\n", msg);
    t_fail("kernel panic during exec() test");
}

void jump_usermode(void *esp, void *eip) {
    jump_count++;
    jump_stack = (uint32_t)esp;
    jump_entry = (uint32_t)eip;
    jump_cr3 = t_read_cr3();
    jump_esp0 = (uint32_t)get_pid_esp0(get_current_pid());
    t_longjmp(exec_jmp, 1);
}

static uint32_t page0_snapshot[1024];
static uint32_t kpd_snapshot[1024];
static mmap_entry_t fake_mmap[1];
static kernel_info_t fake_kinfo;

static void check_page0_intact(const char *label) {
    const uint32_t *p0 = (const uint32_t *)0x00000000u;
    for (uint32_t i = 0; i < 1024; i++) {
        if (p0[i] != page0_snapshot[i]) {
            t_printf("%s: physical page 0 corrupted at word %u (off=%x): got=%x exp=%x\n",
                     label, i, i * 4, p0[i], page0_snapshot[i]);
            t_fail("exec() corrupted physical page 0 (IVT/BDA)");
        }
    }
}

static void check_kpd_intact(const char *label) {
    const uint32_t *kpd = (const uint32_t *)0x00010000u;
    for (uint32_t i = 0; i < 768; i++) {
        if (kpd[i] != kpd_snapshot[i]) {
            t_printf("%s: kernel PD 0x10000 mutated at PDE[%u]: got=%x exp=%x\n",
                     label, i, kpd[i], kpd_snapshot[i]);
            t_fail("exec() mutated shared kernel page directory 0x10000");
        }
    }
    if (kpd[1023] != kpd_snapshot[1023]) {
        t_printf("%s: kernel PD[1023] mutated: got=%x exp=%x\n",
                 label, kpd[1023], kpd_snapshot[1023]);
        t_fail("exec() corrupted kernel PD recursive entry PDE[1023]");
    }
}

static uint32_t count_mapped_kernel_pages(void) {
    uint32_t *pd = (uint32_t *)0xfffff000u;
    uint32_t count = 0;
    for (uint32_t pdi = (0xc0000000u >> 22); pdi < 1023; pdi++) {
        if (!(pd[pdi] & PD_PRESENT)) continue;
        uint32_t *pt = (uint32_t *)(0xffc00000u + pdi * 0x1000u);
        for (uint32_t pti = 0; pti < 1024; pti++) {
            if (pt[pti] & PT_PRESENT) count++;
        }
    }
    return count;
}

static void reset_counters(void) {
    fclose_count = 0;
    load_elf_count = 0;
    load_elf_cr3 = 0;
    jump_count = 0;
    jump_stack = 0;
    jump_entry = 0;
    jump_cr3 = 0;
    jump_esp0 = 0;
}

void test_main(void) {
    t_serial_init();
    t_puts("TEST #100: verifying exec() page-0 safety, PD isolation, leak freedom, and error paths\n");

    fake_mmap[0].entry_base = 0x00400000ULL;
    fake_mmap[0].entry_length = 0x07c00000ULL;
    fake_mmap[0].type = BIOS_MMAP_USABLE;
    fake_mmap[0].extended_bitflags = 1;
    fake_kinfo.mmap_ptr = fake_mmap;
    fake_kinfo.mmap_entry_count = 1;

    pm_init(&fake_kinfo);
    /* Mirror initrc.conf boot order: SYSINIT runs heap_init before EXEC.
       Size must exceed PROCESS_COUNT * sizeof(process_t) (~6.4 MiB). */
    heap_init(0x01000000u);
    scheduler_init();

    /* Fill physical page 0 with deterministic canary pattern and snapshot both page 0 and kernel PD */
    uint32_t *p0 = (uint32_t *)0x00000000u;
    for (uint32_t i = 0; i < 1024; i++) {
        p0[i] = 0xA5000000u ^ (i * 0x0101u);
        page0_snapshot[i] = p0[i];
    }
    const uint32_t *kpd = (const uint32_t *)0x00010000u;
    for (uint32_t i = 0; i < 1024; i++) {
        kpd_snapshot[i] = kpd[i];
    }

    /* Setup PID 1 sharing kernel PD 0x10000 (exact state of sysinit before EXEC) */
    current_pid = 1;
    processes[1].flags.present = 1;
    processes[1].page_dir = (void *)0x10000u;
    processes[1].esp0 = 0;

    /* Subtest A: missing file (!program) */
    reset_counters();
    fopen_should_succeed = 0;
    uint32_t mapped_before = count_mapped_kernel_pages();
    int rc = exec("/missing", 0, 0);
    uint32_t mapped_after = count_mapped_kernel_pages();
    t_printf("Subtest A (!program): rc=%d mapped_delta=%u jump=%u\n",
             (uint32_t)rc, mapped_after - mapped_before, jump_count);
    T_ASSERT(rc == -1, "exec(!program) must return -1");
    T_ASSERT(jump_count == 0, "exec(!program) must not call jump_usermode");
    T_ASSERT(mapped_after == mapped_before, "exec(!program) leaked kernel virtual mappings");
    check_page0_intact("Subtest A");
    check_kpd_intact("Subtest A");

    /* Subtest B: load_elf() returns NULL */
    reset_counters();
    fopen_should_succeed = 1;
    load_elf_return = 0;
    mapped_before = count_mapped_kernel_pages();
    rc = exec("/badelf", 0, 0);
    mapped_after = count_mapped_kernel_pages();
    t_printf("Subtest B (!entry): rc=%d fclose=%u mapped_delta=%u jump=%u\n",
             (uint32_t)rc, fclose_count, mapped_after - mapped_before, jump_count);
    T_ASSERT(rc == -1, "exec(!entry) must return -1");
    T_ASSERT(jump_count == 0, "exec(!entry) must not call jump_usermode");
    T_ASSERT(fclose_count == 1, "exec(!entry) must fclose(program)");
    T_ASSERT(mapped_after == mapped_before, "exec(!entry) leaked kernel virtual mappings");
    T_ASSERT(t_read_cr3() == 0x10000u, "exec(!entry) must restore original CR3 on failure");
    check_page0_intact("Subtest B");
    check_kpd_intact("Subtest B");

    /* Subtest C: successful exec() on PID 1 (initially sharing kernel PD 0x10000) */
    reset_counters();
    fopen_should_succeed = 1;
    load_elf_return = (void *)0x00800000u;
    mapped_before = count_mapped_kernel_pages();
    if (t_setjmp(exec_jmp) == 0) {
        exec("/good", 0, 0);
        t_fail("exec(/good) returned instead of calling jump_usermode");
    }
    mapped_after = count_mapped_kernel_pages();
    t_printf("Subtest C (ok): cr3=%x load_cr3=%x entry=%x stack=%x esp0=%x fclose=%u mapped_delta=%u\n",
             jump_cr3, load_elf_cr3, jump_entry, jump_stack, jump_esp0,
             fclose_count, mapped_after - mapped_before);
    T_ASSERT(jump_count == 1, "exec(/good) must call jump_usermode once");
    T_ASSERT(fclose_count == 1, "exec(/good) must fclose(program)");
    T_ASSERT(jump_entry == 0x00800000u, "exec(/good) entry mismatch");
    T_ASSERT(jump_cr3 != 0x10000u, "exec(/good) must allocate a fresh PD instead of mutating 0x10000");
    T_ASSERT(load_elf_cr3 == jump_cr3, "exec(/good) must switch to new PD before calling load_elf");
    T_ASSERT((uint32_t)processes[1].page_dir == jump_cr3, "processes[1].page_dir must match new CR3");
    T_ASSERT(jump_stack >= 0x00400000u && jump_stack < 0xc0000000u,
             "exec(/good) user stack must lie in user address space");
    uint32_t ustack_flags = get_pflags((void *)(jump_stack & ~0xfffu));
    T_ASSERT((ustack_flags & (PT_PRESENT | PT_USER | PT_USER_RW)) == (PT_PRESENT | PT_USER | PT_USER_RW),
             "exec(/good) user stack must be mapped present, user, RW");
    T_ASSERT(jump_esp0 >= 0xc0000000u,
             "exec(/good) esp0 must reside in shared kernel space (>= 0xc0000000)");
    uint32_t esp0_flags = get_pflags((void *)((jump_esp0 - 4) & ~0xfffu));
    T_ASSERT((esp0_flags & PT_PRESENT) != 0, "exec(/good) esp0 must be mapped present");
    T_ASSERT((esp0_flags & PT_USER_RW) != 0, "exec(/good) esp0 must be mapped writable (PT_USER_RW)");
    T_ASSERT((mapped_after - mapped_before) <= 32,
             "exec(/good) leaked temporary kernel virtual mappings (expected <= 32 new pages)");
    check_page0_intact("Subtest C");
    check_kpd_intact("Subtest C");

    /* Subtest D: second exec() on a process that already has its own PD with mapped user pages */
    uint32_t first_cr3 = jump_cr3;
    reset_counters();
    fopen_should_succeed = 1;
    load_elf_return = (void *)0x00804000u;
    mapped_before = count_mapped_kernel_pages();
    if (t_setjmp(exec_jmp) == 0) {
        exec("/good2", 0, 0);
        t_fail("exec(/good2) returned instead of calling jump_usermode");
    }
    mapped_after = count_mapped_kernel_pages();
    t_printf("Subtest D (re-exec): prev_cr3=%x new_cr3=%x mapped_delta=%u\n",
             first_cr3, jump_cr3, mapped_after - mapped_before);
    T_ASSERT(jump_count == 1 && jump_entry == 0x00804000u, "second exec failed");
    T_ASSERT(jump_cr3 != 0x10000u, "second exec mutated into kernel PD 0x10000");
    T_ASSERT((mapped_after - mapped_before) <= 16,
             "second exec leaked kernel virtual mappings");
    check_page0_intact("Subtest D");
    check_kpd_intact("Subtest D");

    t_pass("exec() preserves page 0 and kernel PD, handles errors cleanly, and avoids leaks");
}
'''

JMP_S = r'''
bits 32
global t_setjmp
global t_longjmp

t_setjmp:
    mov eax, [esp + 4]
    mov [eax + 0], ebx
    mov [eax + 4], esi
    mov [eax + 8], edi
    mov [eax + 12], ebp
    lea ecx, [esp + 4]
    mov [eax + 16], ecx
    mov ecx, [esp]
    mov [eax + 20], ecx
    xor eax, eax
    ret

t_longjmp:
    mov edx, [esp + 4]
    mov eax, [esp + 8]
    test eax, eax
    jnz .ok
    mov eax, 1
.ok:
    mov ebx, [edx + 0]
    mov esi, [edx + 4]
    mov edi, [edx + 8]
    mov ebp, [edx + 12]
    mov esp, [edx + 16]
    jmp [edx + 20]
'''


def main():
    tc = get_toolchain()
    tmp = make_temp_dir("kimisos-i100-")
    try:
        boot_o = tmp / "boot.o"
        compile_nasm(tc, REPO_ROOT / "tests/harness/boot.s", boot_o, fmt="elf32")

        jmp_s = tmp / "jmp.s"
        jmp_s.write_text(JMP_S)
        jmp_o = tmp / "jmp.o"
        compile_nasm(tc, jmp_s, jmp_o, fmt="elf32")

        sched_o = tmp / "scheduler.o"
        compile_kernel_obj(tc, REPO_ROOT / "src/kernel/system/scheduler.c", sched_o)
        mem_o = tmp / "memory.o"
        compile_kernel_obj(tc, REPO_ROOT / "src/kernel/arch_i386/memory.c", mem_o)
        str_o = tmp / "string.o"
        compile_kernel_obj(tc, REPO_ROOT / "src/kernel/system/string.c", str_o)

        test_c = tmp / "test_exec.c"
        test_c.write_text(TEST_C)
        test_o = tmp / "test_exec.o"
        run_cmd([
            tc["cc"], "-g", "-c", "-m32", "-fno-pie", "-mno-sse", "-O2",
            "-ffreestanding", "-nostdlib", "-fno-stack-protector",
            "-I", str(REPO_ROOT / "tests/harness"),
            "-I", str(REPO_ROOT / "src/kernel"),
            str(test_c), "-o", str(test_o),
        ])

        elf = tmp / "test_exec.elf"
        run_cmd([
            tc["ld"], "-T", str(REPO_ROOT / "tests/harness/harness.ld"),
            str(boot_o), str(jmp_o), str(sched_o), str(mem_o), str(str_o), str(test_o),
            "-melf_i386", "-o", str(elf), "-static",
        ])

        rc, out, timed_out = run_qemu(["-kernel", str(elf), "-m", "128m"], timeout=10)
        print(out)
        if timed_out:
            print("ISSUE #100 RESULT: FAIL (QEMU timed out)")
            return 1
        if rc == EXIT_PASS and "TEST_RESULT=PASS" in out:
            print("ISSUE #100 RESULT: PASS")
            return 0
        print(f"ISSUE #100 RESULT: FAIL (rc={rc})")
        return 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
