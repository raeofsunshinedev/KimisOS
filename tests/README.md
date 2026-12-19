# KimisOS Deterministic Regression Tests

Headless, `sudo`-free QEMU (`qemu-system-i386`) regression tests verifying fixes for:

- **Issue #2** (`test_issue_2_bss.py`): Boots the real `src/bootloader/main.s` with a test kernel linked via `src/kernel/entry.s` and `linker.ld` (compiled with `-g` so `.debug_*` immediately follows non-page-aligned `p_filesz`), verifying `.bss` is zeroed and `.data` sentinels are intact.
- **Issue #34** (`test_issue_34_spinlock.py`): Verifies `src/kernel/shared/spinlock.h` saves EFLAGS, clears `IF` before spinning, restores prior `IF` on release, handles nested LIFO locks, and survives real PIT IRQ0 preemption on `-smp 1` and `-smp 2`.
- **Issue #35** (`test_issue_35_tss.py`): Verifies `tss_init()`, `reset_tss_stack()`, `_irq_handler()`, and `schedule()` keep `tss->esp0` in shared kernel virtual memory (`>= 0xc0000000`), writable, and updated per task across Ring 3 <-> Ring 0 context switches.
- **Issue #90** (`test_issue_90_elf_reloc.py`): Verifies `load_elf_dynamic()` parses `PT_DYNAMIC` (`DT_REL`/`DT_RELSZ`/`DT_RELENT`) and applies `R_386_RELATIVE` relocations on both a synthetic PIE module (executed directly) and the real `idm.elf`, `ifsm.elf`, and `part_mgr.elf` modules.
- **Issue #100** (`test_issue_100_exec.py`): Verifies `exec()` preserves physical page 0 and shared kernel PD `0x10000`, handles `!program` and `!entry` errors cleanly without leaking kernel mappings or touching recursive paging, calls `fclose()`, allocates a fresh per-process PD before `load_elf()`, and maps a writable `esp0` in shared kernel space (`>= 0xc0000000`).

## Usage

Requires `i686-elf-gcc` (or `gcc -m32`), `i686-elf-ld` (or `ld`), `i686-elf-readelf`, `nasm`, `qemu-system-i386`, a host C compiler, and `python3`.

```sh
python3 tests/run_all.py
```

Run a single test by substring:

```sh
python3 tests/run_all.py issue_34
```
