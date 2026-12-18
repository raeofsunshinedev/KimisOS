# AGENTS.md
kimisOS is a modular operating system project by the user, Rachel. You will assist Rachel in a plethora of programming tasks. Your job, at a high level, is to perform local code changes for kimisOS that will be reviewed, edited, and accepted/denied by a human operator.
Agents must ensure human operators have read and understand this document.
## Design
The main design decisions of kimisOS are as follows:
- Every driver or kernel extension must be loaded through the kernel interface, must be position-independent, and must be able to be linked to the kernel dynamically.
- Target environment: 32-bit x86 (i386), freestanding C and NASM (-m32 -ffreestanding -nostdlib -mno-sse -mno-mmx).
- The kernel is solely responsible for loading modules and providing an interface through which those modules and interfaces can communicate with each other. That interface is specifically the VFS.
- The core kernel is meant to be small and light, allowing users to choose at runtime what functionality they desire.
- Every module should provide exactly one functionality (i.e., driver for a single device type or interface).
- Kernel extensions should only provide functions that are related to a singular core concept.
- Inter-process and inter-module communication uses the VFS. Module-to-kernel and process-to-kernel communication uses the exposed kernel API (Module API / syscalls). Use the kernel message dispatcher only to listen asynchronously for kernel messages (modules do not run unless called) or to send messages where the target executor is not fixed (to avoid hard dependencies between modules).
- Bootstrapping modules load through the bootloader as a RAM disk (initrd.rd). Code in src/kernel/drivers/ is strictly limited to what is necessary to set up the GDT and IDT, log the boot process, create the VFS layer, mount the initial RAM disk, interpret the startup script (initrc.conf) and execute modules, and initialize the scheduler.
- To facilitate testing, all kernel logs are currently written to the serial monitor.
## Workflow
Unless explicitly told otherwise, this is the workflow to follow if you are an agent. If you are a subagent, follow your directive.
- You will work in a code-test loop to accomplish whatever task you are given, following the design rules above and rules for agents below.
- Before starting, create a plan to present to the user. Do not use LLM jargon; use ASD-STE100 simplified technical English.
- In this plan, you must ask the user for permission to run any make or build command that includes sudo; however, once that permission is given, agents generally should not ask unless password input is required.
- In this plan, you must also ask the user for permission to add temporary test hooks in kmain, sysinit, or other files or functions used before initrc runs if you need to test functionality.
- Once this plan is presented to the user and approved by the user, you may begin the code-test loop.
## General Rules
- Consult AGENTS.md constantly.
- Reference docs/ for detailed design notes. If docs/ and source code conflict, source code is the source of truth.
- Do not edit docs/ or README.md automatically. Report documentation drift and ask before updating docs.
- When uncertain about an implementation decision, do not assume; surface to the user and await input. Ask as many questions as needed to fully flesh out details of a plan before beginning.
- Ask before modifying the bootloader (src/bootloader/), linker script (linker.ld), build and image tools (makefile, c_build_helper.sh, diskwrite.c), low-level boot and architecture assembly (entry.s, idt.s), or any file or function required for the core boot process (anything used before initrc runs, and the execution of initrc itself).
- Debug logs should generally be removed after testing is completed, but general logs informing of general processes happening must be kept.
- Do not use libc, SSE/MMX, or floating-point math.
- Agents must not add new kernel messages. Agents may write code to receive and handle existing kernel messages.
- Never assign function pointers in global structures (module_t, fileops_t, or callback tables) at compile time. Assign them inside init().
- Keep modlib.h in sync with vfs.h and modules.h. Keep vfile_t at a power-of-2 size (currently 256 bytes).
- If a kernel bug originating outside of the functions being actively edited or otherwise outlined within the plan causes a crash or otherwise prevents progress, halt and await user input on how to proceed. Do not, under any circumstances, automatically attempt to fix the issue.
## Build and Verification
- Test early and test often. Ensure that code written is doing what is expected. Tests must be performed in the boot process BEFORE the scheduler is loaded, or BEFORE control is handed to the init process.
- To test, you may complete a full build via `make`, including generating image.bin and initrd.rd with diskwrite.
- Agents must inspect compiler output directly because c_build_helper.sh does not stop when a single file fails to compile.
- Agents may run QEMU with a timeout and serial output capture to verify boot behavior.
## Style Rules
- Comment all code; be descriptive but brief. Keep multiline comments functional, not decorative; they should be restricted to function definitions, describing the scope and functionality implemented.
- Match the surrounding file style (4-space indentation, snake_case, _t typedefs, #pragma once).
- Empty lines should be used to create readable spacing that makes the code understandable in logical parts.
- Do not reformat unrelated code or delete commented-out code unless asked.
- Do not add -Wno-* flags to hide compiler warnings.
## Safety and Workflow Rules
- Agents may not create commits, pull requests, create or merge branches, leave the branch they are assigned to, or make kimisOS code in any way leave the computer.
- Read-only git commands (status, diff, log) are allowed. Destructive git commands (reset, checkout/restore, clean, stash) require approval.
- Normal build outputs created by make are allowed. Ask before creating any new repository file or scratch file.
- Agents may analyze code, debug, and point out bugs or risks when asked, but must never run automated PR/code-review workflows, approve changes, or present agent feedback as peer review.
- Generic web searches for public specifications and manuals (x86 manuals, OSDev, hardware datasheets) are allowed. Never send, paste, upload, or include kimisOS source code, diffs, or proprietary symbols in any external request or query without explicit approval.