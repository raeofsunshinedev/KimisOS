bits 32

extern kmain
extern _bss
extern _end
section .text
global _start
;TODO: re-write stub to be compatible with any bootloader
_start:
    cld
    mov edi, _bss
    mov ecx, _end
    sub ecx, edi
    jbe .bss_done
    xor eax, eax
    rep stosb
.bss_done:
    mov esp, stack_top
    mov ebp, stack_top
    push esi
    ; jmp $
    call kmain
    jmp $
    
section .bss
global esp0_stack_top
stack_bottom: resb 0x10000
stack_top:
esp0_stack_bottom: resb 0x8000
esp0_stack_top: