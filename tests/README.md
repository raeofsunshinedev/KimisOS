# KimisOS Deterministic Regression Tests

Headless, `sudo`-free QEMU (`qemu-system-i386`) regression tests verifying the fixes in this PR:

- **Real OS boot** (`test_real_boot.py`): Builds the real `bin/bootloader.bin`, `kernel.elf`, `idm.elf`, `ifsm.elf`, `part_mgr.elf`, `initrd.rd`, and unmodified `resources/exectest.s` into a raw disk image using `diskwrite` (no `sudo`, no stubs, no test hooks). Verifies zero triple faults or fatal CPU exceptions, PCI scan completion, all 3 modules loaded, `SYSINIT` heap init, `EXEC /sys/exectest`, and both `Exiting with code: 00000003 on pid 2` and `Exiting with code: 00000000 on pid 3`.
- **Issue #2** (`test_issue_2_bss.py`): Boots the real `bin/bootloader.bin` and real `kernel.elf` under QEMU's GDB stub with zero skipped bytes: verifies every byte in `[_eh_frame, _end)` is `0x00` and `.data` matches `kernel.elf` at `_start` (proving `main.s` alone), then pre-dirties every byte in `[_bss, _end)` with `0xA5` and verifies all bytes are `0x00` at `entry.s`'s `.bss_done` before `mov esp, stack_top` (proving `entry.s` alone).
- **Issue #34** (`test_issue_34_spinlock.py`): Verifies `src/kernel/shared/spinlock.h` saves EFLAGS, clears `IF` before spinning, restores prior `IF` on release, handles nested LIFO locks, and survives real PIT IRQ0 preemption on `-smp 1` (single-CPU only; KimisOS does not bring up secondary AP CPUs yet).
- **Issue #35** (`test_issue_35_tss.py`): Verifies `tss_init()`, `reset_tss_stack()`, `_irq_handler()`, and `schedule()` keep `tss->esp0` in shared kernel virtual memory (`>= 0xc0000000`), writable, and updated per task across Ring 3 <-> Ring 0 context switches.
- **Issue #90** (`test_issue_90_elf_reloc.py`): Verifies `load_elf_dynamic()` parses `PT_DYNAMIC` (`DT_REL`/`DT_RELSZ`/`DT_RELENT`) and applies `R_386_RELATIVE` relocations on both a synthetic PIE module (executed directly) and the real `idm.elf`, `ifsm.elf`, and `part_mgr.elf` modules, and verifies `module_start()` logs an error and returns cleanly on a rejected ELF instead of jumping to `0x0`.
- **Issue #100** (`test_issue_100_exec.py`): Verifies `exec()` preserves physical page 0 and shared kernel PD `0x10000`, handles `!program` and `!entry` errors cleanly without leaking kernel mappings or touching recursive paging, calls `fclose()`, allocates a fresh per-process PD before `load_elf()`, and maps a writable `esp0` in shared kernel space (`>= 0xc0000000`).
- **FAT sleeping mutex** (`test_fat_mutex.py`): Verifies `fs_driver.c`'s `fat_mutex_t` keeps `IF=1`, blocks contended waiters via `MODULE_API_BLOCK_PID`, yields via `int $32`, and hands off ownership (`locked == 1`) via `MODULE_API_UNBLOCK_PID` so a barging third task cannot steal the lock.

## Usage

Requires `i686-elf-gcc` (or `gcc -m32`), `i686-elf-ld` (or `ld`), `i686-elf-readelf`, `i686-elf-objdump`, `nasm`, `qemu-system-i386`, a host C compiler, and `python3`.

```sh
python3 tests/run_all.py
```

Run a single test by substring:

```sh
python3 tests/run_all.py real_boot
```
