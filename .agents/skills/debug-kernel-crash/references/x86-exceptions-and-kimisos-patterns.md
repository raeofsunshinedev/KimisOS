# x86 Exceptions and kimisOS Crash Patterns

Reference tables for the `debug-kernel-crash` skill. Load when decoding CPU
exceptions, error codes, address ranges, or checking kimisOS-specific root
causes.

## x86 Exception Vectors (`isr_error_strings` in `src/kernel/arch_i386/interrupts.c`)

| Vector | Hex | Mnemonic | Error Code? | Typical Cause |
|---|---|---|---|---|
| 0 | `0x00` | `#DE` | No | Integer divide by zero or quotient overflow |
| 1 | `0x01` | `#DB` | No | Debug exception |
| 2 | `0x02` | `NMI` | No | Non-maskable interrupt |
| 3 | `0x03` | `#BP` | No | Breakpoint (`int3`) |
| 4 | `0x04` | `#OF` | No | Overflow (`into`) |
| 5 | `0x05` | `#BR` | No | Bound range exceeded |
| 6 | `0x06` | `#UD` | No | Invalid opcode (bad jump/call target, corrupted stack return address, or accidental SSE/MMX instruction) |
| 7 | `0x07` | `#NM` | No | Device not available (FPU/SSE instruction with CR0.TS/EM) |
| 8 | `0x08` | `#DF` | Yes (`0`) | Double fault (exception while delivering an exception, often kernel stack overflow or bad IDT/handler) |
| 10 | `0x0a` | `#TS` | Yes | Invalid TSS selector |
| 11 | `0x0b` | `#NP` | Yes | Segment not present |
| 12 | `0x0c` | `#SS` | Yes | Stack-segment fault |
| 13 | `0x0d` | `#GP` | Yes | General protection fault (bad segment selector, privilege violation, null/non-canonical descriptor, or explicit `kernel_panic()` `int $0x0d`) |
| 14 | `0x0e` | `#PF` | Yes | Page fault (see `#PF` error code bits below; read `CR2` from `intlog.txt`) |
| 16 | `0x10` | `#MF` | No | x87 floating-point exception |
| 17 | `0x11` | `#AC` | Yes | Alignment check |

## `#PF` (Vector 14) Error Code Bitfield

| Bit | Mask | `0` Means | `1` Means |
|---|---|---|---|
| 0 (`P`) | `0x01` | Non-present page | Page-level protection violation |
| 1 (`W/R`) | `0x02` | Read access | Write access |
| 2 (`U/S`) | `0x04` | Supervisor (ring 0) | User (ring 3) |
| 3 (`RSVD`) | `0x08` | Normal | Reserved bit set in page entry |
| 4 (`I/D`) | `0x10` | Data access | Instruction fetch |

Common `#PF` values:
- `0x0` (`P=0, R, K`): Kernel read from unmapped address (often null pointer dereference when `CR2 < 0x1000`).
- `0x2` (`P=0, W, K`): Kernel write to unmapped address (null write, heap overrun, or unmapped MMIO).
- `0x3` (`P=1, W, K`): Kernel write to read-only page.
- `0x4` / `0x6` (`P=0, U`): Userland read/write to unmapped address.
- `0x7` (`P=1, W, U`): Userland write to read-only page.

## `#GP` (Vector 13) Error Code

- `0x0`: Not tied to a specific segment selector (e.g., privileged instruction in ring 3, or `kernel_panic()` executing `int $0x0d`).
- Non-zero: Selector error code: bit 0 = external event, bits 1–2 = table (`00` GDT, `01`/`11` IDT, `10` LDT), bits 3–15 = selector index.

## kimisOS Memory Map and GDT Selectors

- **Kernel ELF (`kernel.elf`):** Linked at `0xc0000000` (`linker.ld`), higher-half kernel `.text`, `.rodata`, `.data`, `.bss`.
- **Kernel heap (`kmalloc` / `heap_base`):** 4 KiB page-aligned allocations above the kernel image; PIE modules (`idm.elf`, `ifsm.elf`, `part_mgr.elf`) are loaded here by `load_elf_dynamic()`.
- **TSS kernel stack reset:** `0xc0000000 - 0x10000` (`0xbfff0000`) in `_irq_handler`.
- **Userland range:** `0x400000` to `0xc0000000` (checked in `KOS_INT_OPEN` in `interrupts.c`).
- **GDT selectors (`docs/boot.md`):**
  - `0x08`: Kernel Code (16-bit)
  - `0x10`: Kernel Code (32-bit)
  - `0x18`: Kernel Data (32-bit)
  - `0x20` (`0x23` with RPL 3): User Code (32-bit)
  - `0x28` (`0x2b` with RPL 3): User Data (32-bit)
  - `0x30`: TSS

## kimisOS-Specific Crash Checklist

Check these common causes early when analyzing a fault or hang:

1. **Compile-time function pointers in PIE modules:**
   - Initializing `fileops_t`, `module_t`, or callback tables statically instead of inside `init()` leaves unrelocated offsets.
   - *Signature:* `#PF` (often `CR2` is a small low address like `0x0000xxxx`) or `#UD` right when calling a module callback (`fileops->read`, `message_handler`, `fini`).

2. **ABI drift between `src/kmodules/modlib.h` and kernel headers (`vfs.h`, `modules.h`):**
   - Struct layout or enum mismatches (such as `vfile_t`, `fileops_t`, `module_t`, `MODULE_API_FUNCS`, or `MESSAGES`) silently corrupt arguments or call the wrong handler.
   - *Signature:* Garbage pointers/sizes in VFS or message handlers, wrong message dispatched, or `#PF` on struct field access.

3. **Stale `.o` files from `c_build_helper.sh`:**
   - `c_build_helper.sh` continues after a C file fails to compile, so `ld` can link an old `.o` built against an older header layout.
   - *Signature:* Disassembly in `kernel.elf` does not match current source code, or struct offsets differ across translation units.

4. **Missing `CR2` in serial `#PF` output:**
   - `_isr_handler` does not print `CR2` to serial and its inline assembly for reading `cr2` is inverted.
   - *Action:* Always get `CR2` from QEMU `intlog.txt`.

5. **Spinlock or interrupt-context deadlock:**
   - Acquiring a held `spinlock_t` twice on the same CPU (e.g., from an IRQ handler while the interrupted code holds the lock), or calling `MODULE_API_BLOCK_PID` while `MODULE_API_IS_INTERRUPT` is non-zero.
   - *Signature:* Silent hang after a log line; `intlog.txt` either repeats timer IRQs (`v=20`) at the same `EIP` inside spinlock wait code or stops receiving IRQs entirely if interrupts are masked (`IF=0` / `EFL` bit 9 clear).

6. **`vfile_t` / block-size / memory allocation mismatches:**
   - `MODULE_API_MALLOC` / `kmalloc` takes **4096-byte page counts**, not byte counts (passing bytes causes massive over-allocation or `0` return -> null `#PF`).
   - Hardcoding 512 instead of `block_size_bytes`, or reading/writing unaligned buffers or past partition bounds.
   - Modifying `vfile_t` without keeping a power-of-2 size (currently 256 bytes) or freeing/unmounting while `refcount > 0`.

7. **Boot-order / `initrc.conf` / `initrd.rd` mistakes:**
   - Module missing from `initrd.rd` tar command in `makefile`, wrong load order in `initrc.conf` (e.g., disk driver loaded before partition manager misses `MESSAGE_DEVICE_ADD`), or `diskwrite` skipped before mounting.
   - *Signature:* Bootloader error code (`1`–`5` in `docs/boot.md`), `Initrc could not be located!`, or missing `/dev/disk/*` devices.
