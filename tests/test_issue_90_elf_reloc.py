#!/usr/bin/env python3
"""Deterministic test for Issue #90: load_elf_dynamic() must parse PT_DYNAMIC and apply R_386_RELATIVE relocations."""

import re
import shutil
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from common import (
    EXIT_PASS,
    MODULE_CFLAGS,
    REPO_ROOT,
    compile_kernel_obj,
    compile_nasm,
    get_toolchain,
    make_temp_dir,
    run_cmd,
    run_qemu,
)

SYNTHETIC_MOD_C = r'''
#include <stdint.h>

static int helper_fn(void) {
    return 0x55667788;
}

int global_data = 0x11223344;
int *global_data_ptr = &global_data;
int (*global_fn_ptr)(void) = helper_fn;
const char *global_str_ptr = "REL_OK";
uint32_t mod_bss[64];

int mod_entry(void) {
    if (!global_data_ptr || *global_data_ptr != 0x11223344) {
        return 1;
    }
    if (!global_fn_ptr || global_fn_ptr() != 0x55667788) {
        return 2;
    }
    if (!global_str_ptr) {
        return 3;
    }
    const char *exp = "REL_OK";
    for (int i = 0; i < 7; i++) {
        if (global_str_ptr[i] != exp[i]) {
            return 4;
        }
    }
    if (mod_bss[0] != 0 || mod_bss[63] != 0) {
        return 5;
    }
    return 0xCAFE1234;
}
'''

TEST_C = r'''
#include <stdint.h>
#include <stdarg.h>
#include "test_io.h"
#include "shared/memory.h"
#include "shared/kstdlib.h"
#include "system/elf.h"
#include "system/modules.h"
#include "generated_mods.h"

/* Minimal stubs */
int fread(vfile_t *file, void *buf, uint64_t off, uint64_t count) {
    (void)file; (void)buf; (void)off; (void)count;
    return -1;
}
int fwrite(vfile_t *file, void *buf, uint64_t off, uint64_t count) {
    (void)file; (void)buf; (void)off; (void)count;
    return -1;
}
vfile_t *fopen(char *name) { (void)name; return 0; }
vfile_t *fcreate(char *path, FS_FILE_FLAGS flags) { (void)path; (void)flags; return 0; }
int fdelete(vfile_t *parent, char *child) { (void)parent; (void)child; return -1; }
void install_irq_handler(void (*handler)(), uint8_t irqno) { (void)handler; (void)irqno; }
uint8_t get_in_interrupt(void) { return 0; }
void set_pid_blocked(uint32_t pid) { (void)pid; }
void set_pid_unblocked(uint32_t pid) { (void)pid; }
uint32_t get_current_pid(void) { return 0; }
void vmlog(char *mod, char *str, uint32_t type, va_list vars) {
    (void)mod; (void)str; (void)type; (void)vars;
}
vector_t *init_vector(void *vecptr, uint32_t sz, uint32_t elems, void *init) {
    (void)vecptr; (void)sz; (void)elems; (void)init; return 0;
}
void *vector_get(uint32_t pos, vector_t *vec) { (void)pos; (void)vec; return 0; }
void vector_push(vector_t *vec, void *elem) { (void)vec; (void)elem; }
static uint32_t mlog_err_count = 0;
void mlog(char *mod, char *str, uint32_t type, ...) {
    (void)mod; (void)str;
    if (type == MLOG_ERR) mlog_err_count++;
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
    t_fail("kernel panic");
}

static mmap_entry_t fake_mmap[1];
static kernel_info_t fake_kinfo;

static uint32_t read_u32_at_vaddr(const uint8_t *elf, uint32_t vaddr) {
    const elf_header_t *eh = (const elf_header_t *)elf;
    const program_entry_t *ph = (const program_entry_t *)(elf + eh->program_header_offset);
    for (uint32_t i = 0; i < eh->program_entry_count; i++) {
        if (ph[i].type == PROG_ENT_LOAD &&
            vaddr >= ph[i].vaddr &&
            vaddr + 4 <= ph[i].vaddr + ph[i].fsize) {
            uint32_t off = ph[i].data_offset + (vaddr - ph[i].vaddr);
            return *(const uint32_t *)(elf + off);
        }
    }
    return 0xdeadbeefu;
}

static void check_real_module(
    const char *name,
    const uint8_t *elf_bytes,
    uint32_t elf_len,
    const uint32_t *rel_offsets,
    uint32_t rel_count
) {
    (void)elf_len;
    const elf_header_t *eh = (const elf_header_t *)elf_bytes;
    uint32_t entry_offset = eh->entry_offset;

    void *entry = load_elf_dynamic((void *)elf_bytes, PT_SYS);
    T_ASSERT(entry != 0, "load_elf_dynamic returned NULL for real module");

    uint32_t base = (uint32_t)entry - entry_offset;
    t_printf("Module %s: base=%x entry=%x rel_count=%u\n",
             name, base, (uint32_t)entry, rel_count);

    for (uint32_t i = 0; i < rel_count; i++) {
        uint32_t r_off = rel_offsets[i];
        uint32_t orig = read_u32_at_vaddr(elf_bytes, r_off);
        uint32_t actual = *(uint32_t *)(base + r_off);
        uint32_t expected = base + orig;
        if (actual != expected) {
            t_printf("RELOC MISMATCH %s[%u] r_off=%x orig=%x actual=%x expected=%x\n",
                     name, i, r_off, orig, actual, expected);
            t_fail("R_386_RELATIVE relocation not applied to real module");
        }
    }
}

void test_main(void) {
    t_serial_init();
    t_puts("TEST #90: verifying load_elf_dynamic() PT_DYNAMIC R_386_RELATIVE relocations\n");

    fake_mmap[0].entry_base = 0x00400000ULL;
    fake_mmap[0].entry_length = 0x07c00000ULL;
    fake_mmap[0].type = BIOS_MMAP_USABLE;
    fake_mmap[0].extended_bitflags = 1;
    fake_kinfo.mmap_ptr = fake_mmap;
    fake_kinfo.mmap_entry_count = 1;

    pm_init(&fake_kinfo);

    /* 1. Verify synthetic PIE module relocations by executing it */
    T_ASSERT(synth_mod_rel_count >= 2, "synthetic module must have R_386_RELATIVE entries");
    int (*synth_entry)(void) = (int (*)(void))load_elf_dynamic((void *)synth_mod_elf, PT_SYS);
    T_ASSERT(synth_entry != 0, "load_elf_dynamic returned NULL for synthetic module");
    int ret = synth_entry();
    t_printf("Synthetic module returned: %x\n", (uint32_t)ret);
    T_ASSERT((uint32_t)ret == 0xCAFE1234u, "synthetic PIE module relocation execution failed");

    /* Verify exact relocated values for synthetic module */
    const elf_header_t *seh = (const elf_header_t *)synth_mod_elf;
    uint32_t sbase = (uint32_t)synth_entry - seh->entry_offset;
    for (uint32_t i = 0; i < synth_mod_rel_count; i++) {
        uint32_t r_off = synth_mod_rel_offsets[i];
        uint32_t orig = read_u32_at_vaddr(synth_mod_elf, r_off);
        uint32_t actual = *(uint32_t *)(sbase + r_off);
        T_ASSERT(actual == sbase + orig, "synthetic R_386_RELATIVE slot mismatch");
    }

    /* 2. Verify ALL R_386_RELATIVE entries in real idm.elf, ifsm.elf, part_mgr.elf */
    check_real_module("idm.elf", idm_elf, sizeof(idm_elf), idm_rel_offsets, idm_rel_count);
    check_real_module("ifsm.elf", ifsm_elf, sizeof(ifsm_elf), ifsm_rel_offsets, ifsm_rel_count);
    check_real_module("part_mgr.elf", part_mgr_elf, sizeof(part_mgr_elf), part_mgr_rel_offsets, part_mgr_rel_count);

    /* 3. Verify module_start() rejects invalid ELF cleanly without calling NULL */
    uint8_t bad_elf[64];
    for (uint32_t i = 0; i < sizeof(bad_elf); i++) bad_elf[i] = 0;
    mlog_err_count = 0;
    module_start(bad_elf);
    T_ASSERT(mlog_err_count == 1, "module_start() must log MLOG_ERR and return when load_elf_dynamic() returns NULL");

    t_pass("load_elf_dynamic() applied all R_386_RELATIVE relocations and module_start() handles NULL");
}
'''


def parse_rel_dyn_offsets(tc, elf_path):
    out = run_cmd([tc["readelf"], "-r", str(elf_path)]).stdout
    offsets = []
    for line in out.splitlines():
        m = re.match(r"\s*([0-9a-fA-F]{8})\s+[0-9a-fA-F]+\s+R_386_RELATIVE", line)
        if m:
            offsets.append(int(m.group(1), 16))
    return offsets


def c_array(name, data):
    lines = [f"static const uint8_t {name}[] = {{"]
    for i in range(0, len(data), 16):
        chunk = ", ".join(f"0x{b:02x}" for b in data[i : i + 16])
        lines.append(f"    {chunk},")
    lines.append("};")
    return "\n".join(lines)


def c_u32_array(name, vals):
    items = ", ".join(f"0x{v:08x}u" for v in vals)
    return (
        f"static const uint32_t {name}[] = {{ {items} }};\n"
        f"static const uint32_t {name.replace('_offsets', '_count')} = {len(vals)}u;"
    )


def main():
    tc = get_toolchain()
    tmp = make_temp_dir("kimisos-i90-")
    try:
        # Build synthetic PIE module
        synth_c = tmp / "synth_mod.c"
        synth_c.write_text(SYNTHETIC_MOD_C)
        synth_o = tmp / "synth_mod.o"
        run_cmd([tc["cc"], str(synth_c), *MODULE_CFLAGS, "-o", str(synth_o)])
        synth_elf = tmp / "synth_mod.elf"
        run_cmd([
            tc["ld"], "-pie", str(synth_o),
            "-o", str(synth_elf), "-melf_i386", "-e", "mod_entry",
            "--no-dynamic-linker", "-static", "-nostdlib",
        ])

        # Build string.o and real kernel modules
        string_o = tmp / "string.o"
        compile_kernel_obj(tc, REPO_ROOT / "src/kernel/system/string.c", string_o)

        mod_specs = [
            ("idm", REPO_ROOT / "src/kmodules/disk_driver.c"),
            ("ifsm", REPO_ROOT / "src/kmodules/fs_driver.c"),
            ("part_mgr", REPO_ROOT / "src/kmodules/partition_mgr.c"),
        ]
        mod_hdr_parts = [
            "#pragma once",
            "#include <stdint.h>",
            c_array("synth_mod_elf", synth_elf.read_bytes()),
            c_u32_array("synth_mod_rel_offsets", parse_rel_dyn_offsets(tc, synth_elf)),
        ]
        for name, src in mod_specs:
            mod_o = tmp / f"{name}.o"
            mod_elf = tmp / f"{name}.elf"
            run_cmd([tc["cc"], str(src), *MODULE_CFLAGS, "-o", str(mod_o)])
            run_cmd([
                tc["ld"], "-pie", str(mod_o), str(string_o),
                "-o", str(mod_elf), "-melf_i386", "-e", "init",
                "--no-dynamic-linker", "-static", "-nostdlib",
            ])
            rels = parse_rel_dyn_offsets(tc, mod_elf)
            if not rels:
                raise RuntimeError(f"Expected R_386_RELATIVE entries in {name}.elf")
            mod_hdr_parts.append(c_array(f"{name}_elf", mod_elf.read_bytes()))
            mod_hdr_parts.append(c_u32_array(f"{name}_rel_offsets", rels))

        (tmp / "generated_mods.h").write_text("\n\n".join(mod_hdr_parts) + "\n")

        boot_o = tmp / "boot.o"
        compile_nasm(tc, REPO_ROOT / "tests/harness/boot.s", boot_o, fmt="elf32")

        elf_o = tmp / "elf.o"
        compile_kernel_obj(tc, REPO_ROOT / "src/kernel/system/elf.c", elf_o)
        mods_o = tmp / "modules.o"
        compile_kernel_obj(tc, REPO_ROOT / "src/kernel/system/modules.c", mods_o)
        mem_o = tmp / "memory.o"
        compile_kernel_obj(tc, REPO_ROOT / "src/kernel/arch_i386/memory.c", mem_o)

        test_c = tmp / "test_elf_reloc.c"
        test_c.write_text(TEST_C)
        test_o = tmp / "test_elf_reloc.o"
        run_cmd([
            tc["cc"], "-g", "-c", "-m32", "-fno-pie", "-mno-sse", "-O2",
            "-ffreestanding", "-nostdlib", "-fno-stack-protector",
            "-I", str(tmp),
            "-I", str(REPO_ROOT / "tests/harness"),
            "-I", str(REPO_ROOT / "src/kernel"),
            str(test_c), "-o", str(test_o),
        ])

        elf = tmp / "test_elf_reloc.elf"
        run_cmd([
            tc["ld"], "-T", str(REPO_ROOT / "tests/harness/harness.ld"),
            str(boot_o), str(elf_o), str(mods_o), str(mem_o), str(string_o), str(test_o),
            "-melf_i386", "-o", str(elf), "-static",
        ])

        rc, out, timed_out = run_qemu(["-kernel", str(elf), "-m", "128m"], timeout=10)
        print(out)
        if timed_out:
            print("ISSUE #90 RESULT: FAIL (QEMU timed out)")
            return 1
        if rc == EXIT_PASS and "TEST_RESULT=PASS" in out:
            print("ISSUE #90 RESULT: PASS")
            return 0
        print(f"ISSUE #90 RESULT: FAIL (rc={rc})")
        return 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
