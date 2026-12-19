# Kimi's OS

A totally FR Operating System made by yours truly!

## AI disclaimer

AI may be used in this project to speed up development alongside human programmers and reviewers. The vast majority of the code is lovingly handmade by me : )

AI usage otherwise undisclaimed within `docs/ai.md` may include:

Bug reviews, opening issues, diagnosing crashes when all other methods fail, and writing documentation.

## Details

Kimi's OS is an x86 32-bit Modular operating system created as a hobby project. It uses a custom-made bootloader also made by me. 

My goal for this project is to make something modular in design that can be swapped out as it's running with other or updated modules without a full reboot. Sadly, updating the kernel will still require a full restart.

I'm focused on making this as stable as possible, and (eventually) secure. Right now there's not many security features, but it's a work in progress. If anyone that knows anything about cybersecurity has any suggestions on how to implement security features, please open an issue!

## Boot Process

When control is passed to the kernel:

- The IDT is loaded and initialized
- The ramfs is loaded
- Serial output on COM0 is initialized
- The VFS is initialized
- The following directories are created:
    - `/tmp` for temporary files that will not persist across reboots
    - `/dev` for device interfaces
    - `/boot` for boot files, requiring `initrc.conf` and including any drivers or modules that must be loaded to load the the main partition.
- The scheduler is initalized, and the idle process and init process are spawned
- Interrupts are enabled
- PCI devices are discovered, and written to `/dev/pci/`
- The initramdisk `initrd.rd` is mounted onto the VFS at `/boot`
- `initrc.conf` is read and executed in accordance to docs/boot.md


## Instructions

Developers making use of AI coding agents must first read and understand the restrictions, limitations, and workflow outlined in `AGENTS.md`. Any code that violates those restrictions will be rejected. If you have suggestions for changes to these restrictions, create an issue.

All AI usage must be disclosed in your pull request. If AI usage is suspected and not disclosed, the pull request will be denied.

So far, I only officially support using an emulator.

To build and run, first you must run 

`make init`

to create necesary folders and files, followed by 

`make`

to build and run in qemu. Running will ask you for your `sudo` password, this is because of this line in the makefile: `sudo mount image.bin mount`. This line will simply mount the kernel image to a LOCAL directory made by `make init` called `mount`. It will not override anything outside of the root directory OF THIS PROJECT. When this project is more mature and supports bare metal better (Tested with a machine I can test on), I'll offer pre-compiled images on the github releases tab.