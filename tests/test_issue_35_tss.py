#!/usr/bin/env python3
"""Deterministic test for Issue #35: Per-process TSS esp0 must stay >= 0xc0000000 and update on context switch."""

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
#include "shared/interrupts.h"
#include "shared/memory.h"
#include "shared/kstdlib.h"
#include "shared/string.h"
#include "system/scheduler.h"
#include "drivers/pic.h"

extern uint32_t _test_end;
uint32_t _start_sym_dummy = 0;

extern volatile process_t *processes;
extern volatile uint32_t current_pid;
extern volatile uint32_t queue_length;

/* Minimal stubs for unrelated subsystems referenced by scheduler.c / interrupts.c */
vfile_t *fopen(char *name) { (void)name; return 0; }
vfile_t *fclose(vfile_t *f) { (void)f; return 0; }
void *load_elf(vfile_t *f, uint32_t flags) { (void)f; (void)flags; return 0; }

void mlog(char *mod, char *str, uint32_t type, ...) {
    (void)mod; (void)str; (void)type;
}

void printf(char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    t_vprintf(fmt, ap);
    va_end(ap);
}

/* Override gdt lookup to point at harness GDT */
extern gdt_desc_t test_gdt_desc;

static mmap_entry_t fake_mmap[1];
static kernel_info_t fake_kinfo;

static volatile uint32_t user1_pid = 0;
static volatile uint32_t user2_pid = 0;
static volatile uint32_t kern_pid = 0;
static volatile uint32_t user1_hits = 0;
static volatile uint32_t user2_hits = 0;
static volatile uint32_t kern_hits = 0;
static volatile uint32_t test_failed = 0;
static volatile uint32_t last_seen_tss_esp0 = 0;

/* Shared user counter page mapped RW into user tasks so we can observe Ring 3 execution.
   NOTE: In kernel PD, 0x00800000 is unmapped; each user task maps 0x00800000 (code),
   0x00801000 (data/counter), and 0x00802000 (user stack). */
#define USER_CODE_VA  0x00800000u
#define USER_DATA_VA  0x00801000u
#define USER_STACK_VA 0x00802000u

/* Tiny position-independent Ring 3 loop:
   increments dword at [USER_DATA_VA] forever, and writes stack sentinel at [esp].
   Machine code:
     mov eax, 0x00801000   ; b8 00 10 80 00
     push dword 0x5a5a1234 ; 68 34 12 5a 5a
   .loop:
     inc dword [eax]       ; ff 00
     jmp .loop             ; eb fc
*/
static const uint8_t user_loop_code[] = {
    0xb8, 0x00, 0x10, 0x80, 0x00,
    0x68, 0x34, 0x12, 0x5a, 0x5a,
    0xff, 0x00,
    0xeb, 0xfc,
};

static uint32_t *user1_data_kva = 0;
static uint32_t *user2_data_kva = 0;

static void pit_set_1000hz(void) {
    t_outb(0x43, 0x36);
    t_outb(0x40, (uint8_t)(1193 & 0xff));
    t_outb(0x40, (uint8_t)((1193 >> 8) & 0xff));
}

static void idle_thread(void) {
    for (;;) {
        asm volatile("hlt");
    }
}

static void kernel_checker_thread(void) {
    for (;;) {
        tss_entry_t *tss = (tss_entry_t *)get_tss();
        uint32_t cur_esp0 = tss->esp0;
        uint32_t expected_esp0 = (uint32_t)get_pid_esp0(get_current_pid());
        last_seen_tss_esp0 = cur_esp0;

        if (cur_esp0 < 0xc0000000u) {
            t_printf("KERNEL THREAD SAW LOW tss->esp0=%x\n", cur_esp0);
            t_fail("tss->esp0 is below 0xc0000000 during kernel thread");
        }
        if (cur_esp0 != expected_esp0) {
            t_printf("TSS MISMATCH on pid=%u: tss->esp0=%x expected=%x\n",
                     get_current_pid(), cur_esp0, expected_esp0);
            t_fail("tss->esp0 not updated to active task's esp0 on context switch");
        }

        kern_hits++;
        if (kern_hits >= 15 && *user1_data_kva >= 100 && *user2_data_kva >= 100) {
            /* Verify each user task's esp0 is in shared kernel space and distinct */
            uint32_t e1 = (uint32_t)get_pid_esp0(user1_pid);
            uint32_t e2 = (uint32_t)get_pid_esp0(user2_pid);
            t_printf("kern_hits=%u user1_cnt=%u user2_cnt=%u u1_esp0=%x u2_esp0=%x\n",
                     kern_hits, *user1_data_kva, *user2_data_kva, e1, e2);
            T_ASSERT(e1 >= 0xc0000000u && e2 >= 0xc0000000u,
                     "user task esp0 must reside in shared kernel space (>= 0xc0000000)");
            T_ASSERT(e1 != e2, "each user task must have its own kernel esp0 stack");
            t_pass("TSS esp0 stays in >= 0xc0000000 and switches cleanly across Ring 3 <-> Ring 0");
        }

        /* Yield so Ring 3 tasks run */
        for (volatile uint32_t i = 0; i < 50000; i++) {}
    }
}

static uint32_t create_user_task(uint32_t **data_kva_out, uint32_t slot_idx) {
    uint32_t pd_phys = pm_alloc();
    T_ASSERT(pd_phys != 0, "pm_alloc user PD");
    uint32_t *pd_kva = (uint32_t *)kmalloc_page_paddr(pd_phys, 1);
    T_ASSERT(pd_kva != 0, "map user PD");
    for (uint32_t i = 0; i < 1024; i++) pd_kva[i] = 0;

    /* Copy identity PDE[0] and shared kernel PDE[768..1022] from kernel PD 0x10000 */
    uint32_t *kpd = (uint32_t *)0x10000;
    pd_kva[0] = kpd[0];
    for (uint32_t i = (0xc0000000u >> 22); i < 1023; i++) {
        pd_kva[i] = kpd[i];
    }
    pd_kva[1023] = pd_phys | PT_PRESENT | PT_USER_RW;

    /* Allocate user code, data, and stack frames */
    uint32_t code_pa = pm_alloc();
    uint32_t data_pa = pm_alloc();
    uint32_t stack_pa = pm_alloc();
    T_ASSERT(code_pa && data_pa && stack_pa, "pm_alloc user pages");

    uint8_t *code_kva = (uint8_t *)kmalloc_page_paddr(code_pa, 1);
    uint8_t *data_kva = (uint8_t *)kmalloc_page_paddr(data_pa, 1);
    uint8_t *stack_kva = (uint8_t *)kmalloc_page_paddr(stack_pa, 1);
    for (uint32_t i = 0; i < PAGE_SIZE_BYTES; i++) {
        code_kva[i] = 0;
        data_kva[i] = 0;
        stack_kva[i] = 0;
    }
    for (uint32_t i = 0; i < sizeof(user_loop_code); i++) {
        code_kva[i] = user_loop_code[i];
    }
    /* Keep data page mapped in shared kernel space so kernel checker can read it */
    *data_kva_out = (uint32_t *)data_kva;
    unmap(code_kva);
    unmap(stack_kva);

    map_in_pd((void *)USER_CODE_VA, (void *)code_pa, PT_PRESENT | PT_USER | PT_USER_RW, pd_kva);
    map_in_pd((void *)USER_DATA_VA, (void *)data_pa, PT_PRESENT | PT_USER | PT_USER_RW, pd_kva);
    map_in_pd((void *)USER_STACK_VA, (void *)stack_pa, PT_PRESENT | PT_USER | PT_USER_RW, pd_kva);

    unmap(pd_kva);

    /* Allocate a dedicated per-task kernel stack in shared kernel space (>= 0xc0000000) */
    uint8_t *kstack = (uint8_t *)kmalloc(8);
    T_ASSERT((uint32_t)kstack >= 0xc0000000u, "kstack must be >= 0xc0000000");
    uint32_t kstack_top = (uint32_t)(kstack + 8 * PAGE_SIZE_BYTES - 16);

    /* Build initial Ring 3 iret frame at top of this task's kernel stack */
    uint32_t frame_addr = kstack_top - sizeof(cpu_registers_t);
    cpu_registers_t *r = (cpu_registers_t *)frame_addr;
    for (uint32_t i = 0; i < sizeof(cpu_registers_t); i++) ((uint8_t *)r)[i] = 0;
    r->gs = 0x2b;
    r->fs = 0x2b;
    r->es = 0x2b;
    r->ds = 0x2b;
    r->esp = frame_addr;
    r->eip = USER_CODE_VA;
    r->cs = 0x23;
    r->eflags = 0x202;
    r->useresp = USER_STACK_VA + PAGE_SIZE_BYTES - 16 - (slot_idx * 16);
    r->ss = 0x2b;

    /* Insert directly into scheduler without touching exec() (isolates #35 from #100) */
    extern uint32_t spawn_new_process(cpu_registers_t defaultregs, char **argv, uint32_t argc, void *cr3);
    uint32_t pid = spawn_new_process(*r, 0, 0, (void *)pd_phys);
    processes[pid].esp0 = (void *)kstack_top;
    processes[pid].flags.cpu_lvl = 0;
    return pid;
}

void test_main(void) {
    t_serial_init();
    t_puts("TEST #35: verifying TSS esp0 >= 0xc0000000 and per-task switch\n");

    fake_mmap[0].entry_base = 0x00400000ULL;
    fake_mmap[0].entry_length = 0x07c00000ULL;
    fake_mmap[0].type = BIOS_MMAP_USABLE;
    fake_mmap[0].extended_bitflags = 1;
    fake_kinfo.mmap_ptr = fake_mmap;
    fake_kinfo.mmap_entry_count = 1;

    pm_init(&fake_kinfo);
    idt_load();
    pic_init(0x20);
    /* Only unmask IRQ0 (PIT) */
    pic_setmask(0xfe, PIC1_DATA);
    pic_setmask(0xff, PIC2_DATA);
    pit_set_1000hz();

    tss_init(6);
    tss_entry_t *tss = (tss_entry_t *)get_tss();
    T_ASSERT(tss != 0, "TSS initialized");
    t_printf("After tss_init(6): tss->esp0=%x tss->ss0=%x\n", tss->esp0, tss->ss0);
    T_ASSERT(tss->esp0 >= 0xc0000000u,
             "tss->esp0 after tss_init(6) must be in shared kernel space (>= 0xc0000000)");
    T_ASSERT(tss->ss0 == 0x18, "tss->ss0 must be kernel data selector 0x18");
    T_ASSERT(get_paddr((void *)(tss->esp0 - 4)) != 0, "tss->esp0 top must be mapped");
    /* Confirm writable */
    *(volatile uint32_t *)(tss->esp0 - 4) = 0x12345678u;
    T_ASSERT(*(volatile uint32_t *)(tss->esp0 - 4) == 0x12345678u, "tss->esp0 must be writable");

    /* Verify reset_tss_stack updates esp0 and ss0 cleanly */
    uint32_t orig_esp0 = tss->esp0;
    uint32_t orig_ss = tss->ss;
    reset_tss_stack((void *)0xc0123ff0u);
    T_ASSERT(tss->esp0 == 0xc0123ff0u, "reset_tss_stack must update tss->esp0");
    T_ASSERT(tss->ss0 == 0x18, "reset_tss_stack must preserve/set tss->ss0 == 0x18");
    T_ASSERT(tss->ss == orig_ss, "reset_tss_stack must not clobber tss->ss");
    reset_tss_stack((void *)orig_esp0);

    scheduler_init();
    /* Spawn 4 runnable tasks so queue_length >= 4 (isolates #35 from #98) */
    thread_start(idle_thread);
    kern_pid = thread_start(kernel_checker_thread);
    user1_pid = create_user_task(&user1_data_kva, 0);
    user2_pid = create_user_task(&user2_data_kva, 1);

    t_printf("Spawned kern=%u user1=%u user2=%u (queue_len=%u)\n",
             kern_pid, user1_pid, user2_pid, queue_length);

    enable_interrupts();
    for (;;) {
        asm volatile("hlt");
    }
}
'''


def main():
    tc = get_toolchain()
    tmp = make_temp_dir("kimisos-i35-")
    try:
        boot_o = tmp / "boot.o"
        compile_nasm(tc, REPO_ROOT / "tests/harness/boot.s", boot_o, fmt="elf32")
        idt_s_o = tmp / "idt_s.o"
        compile_nasm(tc, REPO_ROOT / "src/kernel/arch_i386/idt.s", idt_s_o, fmt="elf32")

        objs = [boot_o, idt_s_o]
        for rel in [
            "src/kernel/arch_i386/interrupts.c",
            "src/kernel/arch_i386/memory.c",
            "src/kernel/system/scheduler.c",
            "src/kernel/system/string.c",
            "src/kernel/drivers/pic.c",
        ]:
            out = tmp / (Path(rel).stem + ".o")
            compile_kernel_obj(tc, REPO_ROOT / rel, out)
            objs.append(out)

        test_c = tmp / "test_tss.c"
        test_c.write_text(TEST_C)
        test_o = tmp / "test_tss.o"
        run_cmd([
            tc["cc"], "-g", "-c", "-m32", "-fno-pie", "-mno-sse", "-O2",
            "-ffreestanding", "-nostdlib", "-fno-stack-protector",
            "-I", str(REPO_ROOT / "tests/harness"),
            "-I", str(REPO_ROOT / "src/kernel"),
            str(test_c), "-o", str(test_o),
        ])
        objs.append(test_o)

        elf = tmp / "test_tss.elf"
        run_cmd([
            tc["ld"], "-T", str(REPO_ROOT / "tests/harness/harness.ld"),
            *objs,
            "-melf_i386", "-o", str(elf), "-static",
        ])

        rc, out, timed_out = run_qemu(["-kernel", str(elf), "-m", "128m"], timeout=10)
        print(out)
        if timed_out:
            print("ISSUE #35 RESULT: FAIL (QEMU timed out)")
            return 1
        if rc == EXIT_PASS and "TEST_RESULT=PASS" in out:
            print("ISSUE #35 RESULT: PASS")
            return 0
        print(f"ISSUE #35 RESULT: FAIL (rc={rc})")
        return 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
