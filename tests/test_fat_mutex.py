#!/usr/bin/env python3
"""Deterministic QEMU test for fs_driver.c sleeping mutex (fat_mutex_t).

Links the real src/kmodules/fs_driver.c helpers with a real cooperative
int $32 scheduler stub to verify:
  1. Uncontended acquire/release keeps IF=1.
  2. Contended acquire blocks the caller PID (MODULE_API_BLOCK_PID), yields via
     int $32 with IF=1, and does NOT enter the critical section early.
  3. Unlock hands off ownership (locked stays 1) and calls MODULE_API_UNBLOCK_PID,
     preventing a barging third task from stealing the lock before the waiter runs.
"""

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
#include <stdarg.h>
#include "test_io.h"
#include "kmodules/fs_driver.c"

#define EFLAGS_IF (1u << 9)
#define NUM_TASKS 3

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

static fat_mutex_t test_mutex;
static volatile uint32_t cur_task = 0;
static volatile uint8_t task_blocked[NUM_TASKS];
static volatile uint8_t task_done[NUM_TASKS];
static volatile uint32_t task_esp[NUM_TASKS];
static uint8_t task_stacks[NUM_TASKS][8192];

static volatile uint32_t block_calls = 0;
static volatile uint32_t unblock_calls = 0;
static volatile uint32_t last_blocked_pid = 99;
static volatile uint32_t last_unblocked_pid = 99;
static volatile uint32_t holder_in_cs = 0;
static volatile uint32_t barge_ran_first = 0;
static volatile uint32_t b_acquired = 0;
static volatile uint32_t c_acquired = 0;
static volatile uint32_t yields_seen = 0;

/* Minimal fake module API supporting only the mutex hooks. */
static uint32_t fake_api(unsigned int fn, ...) {
    va_list ap;
    va_start(ap, fn);
    uint32_t ret = 0;
    switch (fn) {
        case MODULE_API_GET_CPID:
            ret = cur_task;
            break;
        case MODULE_API_IS_INTERRUPT:
            ret = 0;
            break;
        case MODULE_API_BLOCK_PID: {
            uint32_t pid = va_arg(ap, uint32_t);
            T_ASSERT(pid < NUM_TASKS, "BLOCK_PID out of range");
            task_blocked[pid] = 1;
            last_blocked_pid = pid;
            block_calls++;
            break;
        }
        case MODULE_API_UNBLOCK_PID: {
            uint32_t pid = va_arg(ap, uint32_t);
            T_ASSERT(pid < NUM_TASKS, "UNBLOCK_PID out of range");
            task_blocked[pid] = 0;
            last_unblocked_pid = pid;
            unblock_calls++;
            break;
        }
        default:
            t_fail("unexpected module API call in mutex test");
    }
    va_end(ap);
    return ret;
}

extern void t_yield_stub(void);

uint32_t t_yield_c(uint32_t esp) {
    yields_seen++;
    task_esp[cur_task] = esp;
    for (uint32_t step = 1; step <= NUM_TASKS; step++) {
        uint32_t next = (cur_task + step) % NUM_TASKS;
        if (!task_blocked[next] && !task_done[next]) {
            cur_task = next;
            return task_esp[next];
        }
    }
    t_fail("all tasks blocked or done (deadlock)");
    return esp;
}

static void init_task(uint32_t pid, void (*entry)(void)) {
    uint32_t *sp = (uint32_t *)(task_stacks[pid] + sizeof(task_stacks[pid]) - 16);
    /* Frame matching t_yield_stub: pushad (8), iret frame (eip, cs, eflags) */
    *(--sp) = 0x202u;          /* eflags: IF=1 */
    *(--sp) = 0x10u;           /* cs */
    *(--sp) = (uint32_t)entry; /* eip */
    for (int i = 0; i < 8; i++) {
        *(--sp) = 0;
    }
    task_esp[pid] = (uint32_t)sp;
    task_blocked[pid] = 0;
    task_done[pid] = 0;
}

static void task_b(void) {
    /* Task A currently holds test_mutex; B must block and yield with IF=1. */
    T_ASSERT((t_read_eflags() & EFLAGS_IF) != 0, "task_b precondition IF=1");
    fat_mutex_lock(&test_mutex);
    T_ASSERT(holder_in_cs == 0, "task_b entered CS while task_a held mutex");
    T_ASSERT((t_read_eflags() & EFLAGS_IF) != 0, "task_b must hold mutex with IF=1");
    b_acquired = 1;
    holder_in_cs = 2;
    asm volatile("int $32" ::: "memory");
    T_ASSERT(holder_in_cs == 2, "task_b CS corrupted across yield");
    holder_in_cs = 0;
    fat_mutex_unlock(&test_mutex);
    task_done[1] = 1;
    asm volatile("int $32" ::: "memory");
    for (;;) {}
}

static void task_c(void) {
    /* Task C runs immediately after A unlocks; B was woken via handoff, so C must block. */
    fat_mutex_lock(&test_mutex);
    if (!b_acquired) {
        barge_ran_first = 1;
    }
    T_ASSERT(holder_in_cs == 0, "task_c entered CS while another task held mutex");
    c_acquired = 1;
    fat_mutex_unlock(&test_mutex);
    task_done[2] = 1;
    asm volatile("int $32" ::: "memory");
    for (;;) {}
}

void test_main(void) {
    t_serial_init();
    t_puts("TEST fat_mutex: verifying sleeping mutex blocking, IF preservation, and handoff\n");

    api = fake_api;
    fat_mutex_init(&test_mutex);

    /* 1. Uncontended lock/unlock leaves IF=1 */
    asm volatile("sti");
    fat_mutex_lock(&test_mutex);
    T_ASSERT(test_mutex.locked == 1, "mutex should be locked after acquire");
    T_ASSERT((t_read_eflags() & EFLAGS_IF) != 0, "IF must remain 1 while holding sleeping mutex");
    fat_mutex_unlock(&test_mutex);
    T_ASSERT(test_mutex.locked == 0, "mutex should be unlocked after release");
    T_ASSERT((t_read_eflags() & EFLAGS_IF) != 0, "IF must remain 1 after unlock");

    /* Install int $32 cooperative scheduler stub */
    for (uint32_t i = 0; i < 256; i++) t_idt[i].flags = 0;
    uint32_t off = (uint32_t)t_yield_stub;
    t_idt[32].offset_low = off & 0xffff;
    t_idt[32].code_seg = 0x10;
    t_idt[32].reserved = 0;
    t_idt[32].flags = 0x8e;
    t_idt[32].offset_high = off >> 16;
    t_idtd.size = sizeof(t_idt) - 1;
    t_idtd.pointer = (uint32_t)t_idt;
    asm volatile("lidt %0" : : "m"(t_idtd));

    init_task(1, task_b);
    init_task(2, task_c);
    /* Start with C blocked until A hands off to B, so order is A -> B(blocks) -> A(unlocks) -> C(barges, blocks) -> B(runs). */
    task_blocked[2] = 1;

    /* Task A (pid 0) acquires mutex and yields simulating disk I/O wait. */
    cur_task = 0;
    fat_mutex_lock(&test_mutex);
    holder_in_cs = 1;
    asm volatile("int $32" ::: "memory");

    /* After B ran and blocked on the mutex, A still owns it. */
    T_ASSERT(block_calls == 1 && last_blocked_pid == 1, "task_b must have blocked via BLOCK_PID");
    T_ASSERT(holder_in_cs == 1 && b_acquired == 0, "task_b must not have entered CS early");

    /* Release lock: must hand off to B (locked stays 1) and unblock B. */
    holder_in_cs = 0;
    fat_mutex_unlock(&test_mutex);
    T_ASSERT(unblock_calls == 1 && last_unblocked_pid == 1, "unlock must wake task_b via UNBLOCK_PID");
    T_ASSERT(test_mutex.locked == 1, "unlock with waiter must keep locked=1 for handoff");

    /* Unblock C right now and yield directly to C so C attempts to barge in before B runs. */
    task_blocked[2] = 0;
    task_blocked[1] = 1;
    asm volatile("int $32" ::: "memory");
    /* Wait until C has also blocked, then let B and C finish. */
    T_ASSERT(block_calls >= 2 && last_blocked_pid == 2, "barging task_c must block instead of stealing lock");
    task_blocked[1] = 0;
    while (!task_done[1] || !task_done[2]) {
        asm volatile("int $32" ::: "memory");
    }

    t_printf("block_calls=%u unblock_calls=%u barge_ran_first=%u b=%u c=%u yields=%u\n",
             block_calls, unblock_calls, barge_ran_first, b_acquired, c_acquired, yields_seen);
    T_ASSERT(barge_ran_first == 0, "handoff violated: barging task_c acquired before woken task_b");
    T_ASSERT(b_acquired == 1 && c_acquired == 1, "both waiters must complete critical sections");
    T_ASSERT(test_mutex.locked == 0 && test_mutex.count == 0, "mutex must end unlocked with empty waiter ring");

    t_pass("fat_mutex sleeps waiters, keeps IF=1, and hands off ownership cleanly");
}
'''

YIELD_STUB_S = r'''
bits 32
global t_yield_stub
extern t_yield_c
t_yield_stub:
    pushad
    push esp
    call t_yield_c
    mov esp, eax
    popad
    iret
'''


def main():
    tc = get_toolchain()
    tmp = make_temp_dir("kimisos-mutex-")
    try:
        boot_o = tmp / "boot.o"
        compile_nasm(tc, REPO_ROOT / "tests/harness/boot.s", boot_o, fmt="elf32")

        stub_s = tmp / "yield_stub.s"
        stub_s.write_text(YIELD_STUB_S)
        stub_o = tmp / "yield_stub.o"
        compile_nasm(tc, stub_s, stub_o, fmt="elf32")

        str_o = tmp / "string.o"
        run_cmd([
            tc["cc"], "-g", "-c", "-m32", "-fno-pie", "-mno-sse", "-O2",
            "-ffreestanding", "-nostdlib", "-fno-stack-protector",
            str(REPO_ROOT / "src/kernel/system/string.c"), "-o", str(str_o),
        ])

        test_c = tmp / "test_fat_mutex.c"
        test_c.write_text(TEST_C)
        test_o = tmp / "test_fat_mutex.o"
        run_cmd([
            tc["cc"], "-g", "-c", "-m32", "-fno-pie", "-mno-sse", "-O2",
            "-ffreestanding", "-nostdlib", "-fno-stack-protector",
            "-Wno-int-to-pointer-cast", "-Wno-pointer-to-int-cast",
            "-Wno-incompatible-pointer-types", "-Wno-address-of-packed-member",
            "-Wno-discarded-qualifiers",
            "-I", str(REPO_ROOT / "tests/harness"),
            "-I", str(REPO_ROOT / "src"),
            "-I", str(REPO_ROOT / "src/kernel"),
            str(test_c), "-o", str(test_o),
        ])

        elf = tmp / "test_fat_mutex.elf"
        run_cmd([
            tc["ld"], "-T", str(REPO_ROOT / "tests/harness/harness.ld"),
            str(boot_o), str(stub_o), str(str_o), str(test_o),
            "-melf_i386", "-o", str(elf), "-static",
        ])

        rc, out, timed_out = run_qemu(["-kernel", str(elf), "-m", "64m", "-smp", "1"], timeout=8)
        print(out)
        if timed_out:
            print("FAT MUTEX RESULT: FAIL (QEMU timed out)")
            return 1
        if rc == EXIT_PASS and "TEST_RESULT=PASS" in out:
            print("FAT MUTEX RESULT: PASS")
            return 0
        print(f"FAT MUTEX RESULT: FAIL (rc={rc})")
        return 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
