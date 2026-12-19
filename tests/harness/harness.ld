ENTRY(_start)
OUTPUT_FORMAT(elf32-i386)

SECTIONS {
    . = 0x00100000;
    .text ALIGN(4096) : {
        KEEP(*(.multiboot))
        *(.text*)
        *(.rodata*)
        . = ALIGN(4096);
    }
    .data ALIGN(4096) : {
        *(.data*)
        . = ALIGN(4096);
    }
    .bss ALIGN(4096) : {
        _test_bss = .;
        *(.bss*)
        *(COMMON)
        . = ALIGN(4096);
        _test_end = .;
    }
    /DISCARD/ : {
        *(.comment)
        *(.eh_frame)
    }
}
