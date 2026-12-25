segment .text

global _start

_start:
    mov eax, 1
    mov ebx, file
    int 0x80
    mov ebx, eax
    mov ecx, dat
    mov edx, 0
    mov esi, 20
    mov eax, 3
    int 0x80
    
    mov ebx, dat
    mov eax, 4
    int 0x80
    
    ; mov eax, 10
    ; mov ebx, 1000
    ; int 0x80
    
    ; mov [eax], 0x55aa
    
    mov ebx, eax
    mov eax, 0
    int 0x80
    
    
    jmp $
segment .data

string: db "Hello, World! ", 0x0

file: db "/sys/hellofat.txt", 0x0


segment .bss
dat: resb 4096
resb 4096
