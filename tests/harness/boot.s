bits 32

MB_MAGIC    equ 0x1BADB002
MB_FLAGS    equ 0x00000003
MB_CHECKSUM equ -(MB_MAGIC + MB_FLAGS)

section .multiboot
align 4
    dd MB_MAGIC
    dd MB_FLAGS
    dd MB_CHECKSUM

section .text
global _start
global test_gdt_desc
global test_gdt_table
extern test_main

_start:
    cli
    mov esp, stack_top
    mov ebp, stack_top

    ; Load GDT matching src/bootloader/main.s selectors:
    ; 0x00 null, 0x08 kcode16, 0x10 kcode32, 0x18 kdata32,
    ; 0x20 ucode32, 0x28 udata32, 0x30 tss, 0x38 phony
    lgdt [test_gdt_desc]
    jmp 0x10:.reload_cs
.reload_cs:
    mov ax, 0x18
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax

    ; Build initial page directory at physical 0x10000 (matches KimisOS)
    ; Zero all 1024 entries first.
    mov edi, 0x10000
    xor eax, eax
    mov ecx, 1024
    rep stosd

    ; PDE[0]: 4 MiB PSE identity map covering 0x00000000..0x003fffff
    mov dword [0x10000], 0x0000018b
    ; PDE[1023]: recursive paging mapping
    mov dword [0x10000 + 1023 * 4], 0x00010003

    ; Enable PSE (CR4.PSE = bit 4)
    mov eax, cr4
    or eax, 0x10
    mov cr4, eax

    ; Load CR3 = 0x10000 and enable paging (CR0.PG = bit 31)
    mov eax, 0x10000
    mov cr3, eax
    mov eax, cr0
    or eax, 0x80000000
    mov cr0, eax

    ; Call C test entry point
    call test_main

.hang:
    cli
    hlt
    jmp .hang

section .data
align 8
test_gdt_desc:
    dw test_gdt_end - test_gdt_table - 1
    dd test_gdt_table
align 8
test_gdt_table:
    ; 0x00 null
    dd 0, 0
    ; 0x08 kcode16
    dw 0xffff, 0x0000
    db 0x00, 0b10011010, 0b00001111, 0x00
    ; 0x10 kcode32
    dw 0xffff, 0x0000
    db 0x00, 0b10011010, 0b11001111, 0x00
    ; 0x18 kdata32
    dw 0xffff, 0x0000
    db 0x00, 0b10010010, 0b11001111, 0x00
    ; 0x20 ucode32
    dw 0xffff, 0x0000
    db 0x00, 0b11111010, 0b11001111, 0x00
    ; 0x28 udata32
    dw 0xffff, 0x0000
    db 0x00, 0b11110010, 0b11001111, 0x00
    ; 0x30 tss (filled by tss_init(6))
    dd 0, 0
    ; 0x38 phony
    dw 0xaa55
    dd 0
    dw 0x55aa
test_gdt_end:

section .bss
align 16
stack_bottom: resb 0x10000
stack_top:
