---
name: debug-kernel-crash
description: >-
  Diagnoses kimisOS kernel crashes, CPU exceptions (#PF, #GP, #DF, #UD),
  kernel_panic() halts, triple faults, and boot hangs/deadlocks using serial
  logs, QEMU intlog.txt, and binutils (addr2line, objdump, readelf, nm) without
  GDB. Use this skill when kimisOS panics, faults, reboots unexpectedly, or
  hangs during boot or module execution.
---

# Debug Kernel Crash

Follow this 2-tier runbook to isolate the root cause of a kimisOS crash or hang
and produce a structured diagnosis report with a fix plan. Do not use GDB and do
not edit source files until the user approves a plan.

For exception tables, error-code bitfields, memory map ranges, and common
kimisOS failure patterns, read
[x86-exceptions-and-kimisos-patterns.md](./references/x86-exceptions-and-kimisos-patterns.md).

## Step 1: Collect Existing Logs and Check Artifact Freshness

1. Inspect any serial output provided by the user and check `intlog.txt` if it
   exists.
2. Check whether `kernel.elf`, `idm.elf`, `ifsm.elf`, `part_mgr.elf`, and
   `image.bin` are newer than recently modified source files (`stat` or
   `ls -lt`). Remember that `c_build_helper.sh` does not stop on compile
   errors, so stale `.o` files can silently remain linked into `kernel.elf`.
3. In `intlog.txt`, skip early real-mode BIOS and SMM lines at the top of the
   file. Search from the bottom up for post-boot exceptions (where `CR0` has bit
   31 set, e.g., `CR0=8...`) or resets:
   ```bash
   grep -nE "check_exception|Triple fault|CPU Reset|v=0[0-9a-f]|v=1[0-5]" intlog.txt | tail -n 40
   ```
4. Read the full register block immediately after the matching exception line
   in `intlog.txt`.
   - **Important:** `_isr_handler` in `src/kernel/arch_i386/interrupts.c` does
     not print `CR2` on `#PF` (and its inline `mov` does not populate `cr2`).
     Always read `CR2=` from `intlog.txt` for page faults.

## Step 2: Reproduce in Headless Timed QEMU (If Logs Are Missing or Stale)

If fresh logs are needed and `image.bin` already exists, reproduce without
`sudo` using a bounded headless QEMU run:

```bash
timeout 10s qemu-system-i386 \
  -hda image.bin -hdb test.bin \
  --no-reboot --no-shutdown \
  -m 256m -smp 2 \
  -display none \
  -serial stdio \
  -D intlog.txt -d int,cpu_reset,guest_errors
```

- `_isr_handler` ends in `for(;;);`, so a panic will wait until `timeout` stops
  QEMU (exit code `124` is expected).
- Capture both stdout (serial log) and `intlog.txt`.
- If `image.bin` must be rebuilt with `sudo`, stop and ask for permission in a
  plan first.

## Step 3: Classify the Failure Mode and Extract Key State

Determine which failure mode occurred and record the exact values:

- **CPU Exception (`ISR: #<EX> On pid: <pid>`):** Record exception name/vector,
  `PID`, `EIP`, `CS`, `ESP`, `EBP`, `Error Code`, and `CR2` (from `intlog.txt`).
- **Explicit Panic (`Kernel Panic!` from `kernel_panic()`):** Record the panic
  message and preceding serial lines (`kernel_panic()` triggers `int $0x0d` /
  `#GP` or `panic_hold()`).
- **Triple Fault / Unexpected Reset:** Inspect `Triple fault` or `CPU Reset`
  entries in `intlog.txt` and examine the *first* exception in the cascade
  (e.g., `#PF` -> `#DF` -> triple fault).
- **Boot Hang / Deadlock:** Record the last `mlog(...)` line printed to serial
  and check the tail of `intlog.txt` to see whether IRQs (`v=20` timer, etc.)
  are still firing (infinite loop or spinlock with interrupts enabled) or have
  stopped completely (`cli` deadlock or halted CPU).

## Step 4: Resolve `EIP` and Context to Source Code

Check where `EIP` falls:

1. **Kernel ELF (`EIP >= 0xc0000000` within `kernel.elf`):**
   Confirm `EIP` is inside `kernel.elf` (`readelf -l kernel.elf` or `nm -n kernel.elf | tail`), then resolve to file, function, and disassembly:
   ```bash
   addr2line -e kernel.elf -f -i -p 0x<EIP>
   objdump -d -S --start-address=0x<EIP_MINUS_0x40> --stop-address=0x<EIP_PLUS_0x40> kernel.elf
   ```
   Because `kernel.elf` is compiled with `-O3`, always cross-check `addr2line`
   against `objdump -d -S` to account for inlining and code motion.

2. **PIE Module (`EIP` in kernel heap, outside `kernel.elf` `_start.._end`):**
   `load_elf_dynamic()` allocates module memory via `kmalloc()`, which is
   4 KiB-aligned (`base & 0xfff == 0`), so the low 12 bits of `EIP` match the
   link-time ELF offset (`EIP & 0xfff == elf_vaddr & 0xfff`):
   - Check the last serial `mlog` tag (`PARTMGR`, `IDE`, `FAT`, etc.) to identify
     the active module (`idm.elf`, `ifsm.elf`, `part_mgr.elf`).
   - Match the page offset against module disassembly and symbols:
     ```bash
     objdump -d -S <module>.elf | grep -E "^\s*[0-9a-f]*<LOW_3_HEX_DIGITS>:"
     nm -n <module>.elf
     ```
   - Confirm the candidate instruction matches the fault behavior (e.g., memory
     dereference matching `CR2`, indirect call/jump matching a bad function
     pointer, or privileged instruction for `#GP`).

3. **Userland ELF (`EIP < 0xc0000000`, e.g., `bin/shell/exectest`):**
   Userland binaries are loaded statically at their ELF `vaddr`:
   ```bash
   addr2line -e bin/shell/<binary> -f -i -p 0x<EIP>
   objdump -d --start-address=0x<EIP_MINUS_0x40> --stop-address=0x<EIP_PLUS_0x40> bin/shell/<binary>
   ```

## Step 5: Match Against kimisOS Crash Patterns

Open
[x86-exceptions-and-kimisos-patterns.md](./references/x86-exceptions-and-kimisos-patterns.md)
and check the decoded exception/error code against kimisOS-specific causes
(compile-time function pointers in PIE modules, `modlib.h` vs.
`vfs.h`/`modules.h` ABI drift, `vfile_t` layout/refcount/spinlock bugs,
unaligned block I/O, or blocking in interrupt context).

## Step 6: Validate Before Reporting

Verify all three before writing the final report:

- The failing instruction in `objdump` is consistent with the exception type,
  error code, registers, and `CR2` (if `#PF`).
- The resolved source file and line exist in the current workspace and match the
  compiled `.elf` binary.
- If non-invasive logs, `intlog.txt`, and `EIP & 0xfff` offset matching cannot
  uniquely isolate a PIE module crash or silent hang, **do not guess and do not
  edit files**. State what remains unknown and propose minimal temporary serial
  instrumentation (e.g., logging module base in `elf.c` or checkpoint prints) in
  the plan for user approval.

## Step 7: Output the Crash Report

Present the diagnosis in plain ASD-STE100 simplified technical English using
this structure, then stop and wait for approval before making any code changes:

1. **Failure Mode:** Exception/panic/triple fault/hang, PID, and boot stage.
2. **Fault Address and Source Location:** `EIP`, `CR2` (if `#PF`), error code
   (decoded), and resolved symbol/file:line (or candidate PIE module offsets).
3. **Evidence:** Relevant serial lines, `intlog.txt` register/exception excerpt,
   and key disassembly instructions.
4. **Likely Root Cause:** Clear explanation tied directly to the evidence.
5. **Proposed Fix Plan (or Diagnostic Plan):** Ordered steps in ASD-STE100
   English, noting any required permissions (`sudo`, core boot files, or
   temporary test hooks).
