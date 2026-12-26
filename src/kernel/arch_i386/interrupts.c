#include "../shared/interrupts.h"
#include "../system/scheduler.h"
#include "../drivers/serial.h"
#include "../drivers/cpuio.h"
#include "../shared/kstdlib.h"
#include "../shared/memory.h"
#include "../shared/string.h"

#include "../system/modules.h"

#include <stdint.h>

uint8_t in_interrupt = 0;

uint8_t get_in_interrupt(){
    return in_interrupt;
}
void clear_in_interrupt(){
    in_interrupt = 0;
    return;
}

extern void _isr0();
extern void _isr1();
extern void _isr2();
extern void _isr3();
extern void _isr4();
extern void _isr5();
extern void _isr6();
extern void _isr7();
extern void _isr8();
extern void _isr9();
extern void _isr10();
extern void _isr11();
extern void _isr12();
extern void _isr13();
extern void _isr14();
extern void _isr15();
extern void _isr16();
extern void _isr17();
extern void _isr18();
extern void _isr19();
extern void _isr20();
extern void _isr21();
extern void _isr22();
extern void _isr23();
extern void _isr24();
extern void _isr25();
extern void _isr26();
extern void _isr27();
extern void _isr28();
extern void _isr29();
extern void _isr30();
extern void _isr31();


extern void _irq0();
extern void _irq1();
extern void _syscall();
extern void load_idt(void*);
typedef struct idt_entry{
    uint16_t offset_low;
    uint16_t code_seg;
    uint8_t reserved;
    uint8_t flags;
    uint16_t offset_high;
}__attribute__((packed)) idt_entry_t;

cpu_registers_t *(*volatile interrupt_handlers[16])(cpu_registers_t *regs) = {0};
idt_t idt_desc;

void *tss_vaddr = 0;
void *tss_esp0 = 0;

idt_entry_t idt_table[256];

inline void set_idt_entry(uint32_t index, void *ptr, uint8_t flags, uint16_t segment){
    uint32_t offset = (uint32_t) ptr;
    idt_table[index].offset_high = offset >> 16;
    idt_table[index].offset_low = offset & 0xffff;
    idt_table[index].code_seg = segment;
    idt_table[index].flags = flags | 0x80;
    // idt_table[index] = (segment << 16) | (offset & 0xffff);
    // idt_table[index+1] = (offset >> 16) | ((flags | 0x80) << 8);
    // idt_table[index] = ((uint64_t)(offset >> 16) << 48) | ((uint64_t)(flags | 0x80) << 40) | (segment << 16) | (offset & 0xffff);
}


cpu_registers_t *_irq_handler(cpu_registers_t *regs){
    in_interrupt = 1;
    regs->esp = (uint32_t)regs;
    uint32_t int_no = regs->int_no;
    if(int_no == 0x80){
        regs = syscall(regs);
        regs = schedule(regs);
    }
    else if(interrupt_handlers[int_no - 32])
    {
        // printf("found one for an int");
        // if(int_no - 32 > 0){
            // asm("sti");
        // }
        regs = interrupt_handlers[int_no - 32](regs);
        asm("cli");
        // if(int_no > 32 && interrupt_handlers[0]){
            // regs = interrupt_handlers[0](regs);
        // }
        // printf("returned;")
        // printf("eip: %x", regs->eip);
    }
    outb(0x20, 0x20);
    if(int_no >= 0x28){
        outb(0xa0, 0x20);
    }
    in_interrupt = 0;
    
    void *esp0 = get_pid_esp0(get_current_pid());
    if(esp0 && (uintptr_t)esp0 >= 0xc0000000u){
        reset_tss_stack(esp0);
    }
    // printf("Returning to process %d at EIP %x, in cr3 %x\n", get_current_pid(), regs->eip, get_pid_pd(get_current_pid()));
    return regs;
}

char *isr_error_strings[] = {"DE", "DB", "NMI", "BP", "OF", "BR", "UD", "NM", "DF", "CSO", "TS", "NP", "SS", "GP", "PF", "", "MF", "AC", "MC", "XM", "VE", "CP", "", "", "", "", "", "", "HV", "VC", "SX", ""};

void *_isr_handler(cpu_registers_t *regs){
    printf("ISR: #%s On pid: %d\n", isr_error_strings[regs->int_no], get_current_pid());
    if(regs->int_no != 0xa && regs->int_no != 0x8){
        uint32_t old_pid = get_current_pid();
        kill(get_current_pid(), -1);
        regs = schedule(regs);
        uint32_t new_pid = get_current_pid();
        
        // for(;;);
        void *esp0 = get_pid_esp0(get_current_pid());
        if(esp0 && (uintptr_t)esp0 >= 0xc0000000u){
            reset_tss_stack(esp0);
        }
        return regs;
    }
    printf("Kernel Panic!\n");
    printf("EAX: %x EBX: %x ECX: %x EDX: %x\n", regs->eax, regs->ebx, regs->ecx, regs->edx);
    printf("ESI: %x EDI: %x ESP: %x EBP: %x\n", regs->esi, regs->edi, regs->esp, regs->ebp);
    printf("EIP: %x CS: %x DS: %x SS: %x\n", regs->eip, regs->cs, regs->ds, regs->ss);
    printf("Error Code: %x\n", regs->pfa);
    if (regs->int_no == 14){
        volatile uint32_t cr2;
        asm volatile("mov %%cr2, %0": "=r"(cr2));
        volatile uint32_t pfa = cr2;
        printf("Address: %x\n", pfa);
        printf("Paddr and flags: %x, %x\n", get_paddr((void*)pfa), get_pflags((void*)pfa));
    }
    for(;;);
}

//validates path before sending it to resolve_relpath
static char *resolve_user_path(uint32_t user_path){
    if(user_path < 0x400000 || user_path > 0xc0000000 || !get_paddr((void *)user_path)){
        return 0;
    }
    volatile process_t *cproc = get_process(get_current_pid());
    char *cwd = cproc->cwd ? cproc->cwd : "/";
    return resolve_relpath((char *)user_path, cwd);
}

/*
 * Validates that a userspace argv array and each of its string pointers lie
 * within mapped user virtual memory. Returns 1 if valid (or argc == 0), else 0.
 */
static uint8_t validate_user_argv(uint32_t user_argv, uint32_t argc){
    if(argc == 0){
        return 1;
    }
    if(argc > 16384 || user_argv < 0x400000 || user_argv > 0xc0000000 || !get_paddr((void *)user_argv)){
        return 0;
    }

    char **oldargv = (char **)user_argv;
    for(uint32_t i = 0; i < argc; i++){
        if((uint32_t)&oldargv[i] < 0x400000 ||
           (uint32_t)&oldargv[i] + sizeof(char *) > 0xc0000000 ||
           !get_paddr(&oldargv[i])){
            return 0;
        }
        if((uint32_t)oldargv[i] < 0x400000 ||
           (uint32_t)oldargv[i] >= 0xc0000000 ||
           !get_paddr(oldargv[i])){
            return 0;
        }
    }

    return 1;
}

cpu_registers_t *syscall(cpu_registers_t *regs){
    volatile process_t *tproc;
    switch(regs->eax){
        case KOS_INT_EXIT:
            printf("Exiting with code: %x on pid %d\n", regs->ebx, get_current_pid());
            kill(get_current_pid(), regs->ebx & 0xff);
            // reset_tss_stack(regs);
            regs = schedule(0);
            break;
        case KOS_INT_OPEN:
            char *open_path = resolve_user_path(regs->ebx);
            if(!open_path){
                regs->eax = -1;
                break;
            }
            
            vfile_t *destfile = fopen(open_path);
            kfree(open_path);
            if(!destfile){
                regs->eax = -1;
                break;
            }
            
            regs->eax = allocate_file_descriptor(get_current_pid(), destfile);
            break;
        case KOS_INT_CLOSE:
            regs->eax = 0;
            close_file_descriptor(get_current_pid(), regs->ebx);
            break;
        case KOS_INT_READ:
            if(regs->ecx < 0x400000 || regs->ecx > 0xc0000000 || !get_paddr((void*)regs->ecx)){
                regs->eax = 0;
                break;
            }
            volatile process_t *cproc = get_process(get_current_pid());
            
            if(regs->ebx >= cproc->max_descriptors || !cproc->file_descriptors){
                regs->eax = 0;
                break;
            }
            destfile = cproc->file_descriptors[regs->ebx];
            if(!destfile){
                regs->eax = 0;
                break;
            }
            regs->eax = fread(destfile, (void *)regs->ecx, regs->edx, regs->esi);
            break;
        case KOS_INT_WRITE:
            if(regs->ecx < 0x400000 || regs->ecx > 0xc0000000 || !get_paddr((void*)regs->ecx)){
                regs->eax = 0;
                break;
            }
            cproc = get_process(get_current_pid());
            
            if(regs->ebx >= cproc->max_descriptors || !cproc->file_descriptors){
                regs->eax = 0;
                break;
            }
            destfile = cproc->file_descriptors[regs->ebx];
            if(!destfile){
                regs->eax = 0;
                break;
            }
            regs->eax = fwrite(destfile, (void *)regs->ecx, regs->edx, regs->esi);
            break;
        case KOS_INT_CREATE:
            char *create_path = resolve_user_path(regs->ebx);
            if(!create_path){
                regs->eax = -1;
                break;
            }
            fcreate(create_path, regs->ecx);
            kfree(create_path);
            break;
        case KOS_INT_REMOVE:
            char *remove_path = resolve_user_path(regs->ebx);
            if(!remove_path){
                regs->eax = -1;
                break;
            }
            fdelete(0, remove_path);
            kfree(remove_path);
            break;
        case KOS_INT_READDIR:
            if(regs->ecx < 0x400000 || regs->ecx > 0xc0000000 || !get_paddr((void*)regs->ecx)){
                regs->eax = 0;
                break;
            }
            cproc = get_process(get_current_pid());
            
            if(regs->ebx >= cproc->max_descriptors || !cproc->file_descriptors){
                regs->eax = 0;
                break;
            }
            destfile = cproc->file_descriptors[regs->ebx];
            if(!destfile){
                regs->eax = 0;
                break;
            }
            regs->eax = readdir(destfile, (void*)regs->ecx, regs->edx, regs->esi);
            break;
        case KOS_INT_STAT:
            if(regs->ecx < 0x400000 || regs->ecx > 0xc0000000 || !get_paddr((void*)regs->ecx)){
                regs->eax = 0;
                break;
            }
            cproc = get_process(get_current_pid());
            
            if(regs->ebx >= cproc->max_descriptors || !cproc->file_descriptors){
                regs->eax = 0;
                break;
            }
            destfile = cproc->file_descriptors[regs->ebx];
            if(!destfile){
                regs->eax = 0;
                break;
            }
            regs->eax = fstat(destfile, (void*)regs->ecx);
            break;
        case KOS_INT_CHDIR:
            cproc = get_process(get_current_pid());
            
            char *new_cwd = resolve_user_path(regs->ebx);
            
            
            if(!new_cwd){
                regs->eax = -1;
                break;
            }
            
            vfile_t *newpath = fopen(new_cwd);
            
            if(!newpath){
                regs->eax = -1;
                kfree(new_cwd);
                break;
            }
            if(!(newpath->flags & (FS_FILE_IS_DIR | FS_FILE_MOUNT))){
                regs->eax = -1;
                kfree(new_cwd);
                fclose(newpath);
                break;
            }
            
            fclose(newpath);
            
            if(cproc->cwd){
                kfree(cproc->cwd);
            }
            
            cproc->cwd = new_cwd;
            regs->eax = 0;
            break;
        case KOS_INT_FORK:
            fork(regs);
            break;
        case KOS_INT_EXEC:
            if(!validate_user_argv(regs->ecx, regs->edx)){
                regs->eax = -1;
                break;
            }
            char *exec_path = resolve_user_path(regs->ebx);
            if(!exec_path){
                regs->eax = -1;
                break;
            }
            regs->eax = exec(exec_path, (char **)regs->ecx, regs->edx, 1);
            break;
        case KOS_INT_KILL:
            tproc = get_process(regs->ebx);
            if(!tproc || !tproc->flags.present){
                regs->eax = -1;
                break;
            }
            kill(regs->ebx, 0);
            regs->eax = 0;
            break;
        case KOS_INT_WAITPID:
            if(!get_process(regs->ebx) || !get_process(regs->ebx)->flags.present){
                regs->eax = -1;
                break;
            }
            cproc = get_process(get_current_pid());
            cproc->waiting_on = regs->ebx;
            regs->eax = 0;
            break;
        case KOS_INT_MMAP:
            break;
        case KOS_INT_MALLOC:
            cproc = get_process(get_current_pid());
            regs->eax = (uint32_t)umalloc((regs->ebx + PAGE_SIZE_BYTES - 1) / PAGE_SIZE_BYTES, (void*)cproc);
            // printf("Return: %x\n", regs->eax);
            break;
        case KOS_INT_FREE:
            if(regs->ebx < 0x400000 || regs->ebx > 0xc0000000 || !get_paddr((void*)regs->ebx)){
                regs->eax = -1;
                break;
            }
            regs->eax = (intptr_t)kfree((void *)regs->ebx);
            break;
        case KOS_INT_DUP:
            regs->eax = duplicate_file_descriptor(get_current_pid(), regs->ebx, regs->ecx);
            break;
        case KOS_INT_MODLOAD:
            cproc = get_process(get_current_pid());
            if(regs->ebx >= cproc->max_descriptors || !cproc->file_descriptors){
                regs->eax = -1;
                break;
            }
            destfile = cproc->file_descriptors[regs->ebx];
            module_load(destfile);
            regs->eax = 0;
            break;
        case KOS_INT_MODKILL:
        default:
            printf("Unknown syscall: %d from process %d\n", regs->ebx, get_current_pid());
    }
    return regs;
}

extern void panic_hold(cpu_registers_t *regs);

void kernel_panic(char *message, cpu_registers_t *regs){
    printf("Kernel Panic!\nAn fatal error occured, and could not be recovered.\nError: ");
    printf(message);
    printf("System halting...\n");
    if(regs != 0) panic_hold(regs);
    // asm volatile ("jmp .");
    asm volatile ("int $0x0d");
}

void install_irq_handler(void (*handler)(), uint8_t irqno){
    // asm("cli");
    interrupt_handlers[irqno] = handler;
    // printf("called\n");
    // asm("sti");
}
void *get_irq_handler(uint8_t irqno){
    return interrupt_handlers[irqno];
}
void pit_reload(uint8_t mode, uint16_t reload){
    const uint16_t PIT_CMD = 0x43;
    const uint16_t PIT_DATA = 0x40;
    outb(PIT_CMD, 0b00110000 + mode); //channel 0, low/high byte, rate generator mode
    
    outb(PIT_DATA, reload & 0xff);
    outb(PIT_DATA, reload >> 8);
    return;
}
uint32_t pit_init(uint32_t freq){
    uint32_t reload_value = 0x10000;
    if(freq <= 18){
        pit_reload(0b100, reload_value);
        uint32_t ms = (reload_value * 3000)/3579545;
        return ms;
    }
    if(freq >= 1193181){
        pit_reload(0b100, reload_value >> 16);
        uint32_t ms = (reload_value * 3000)/3579545;
        return ms;
    }
    
    reload_value = ((3579545)/(freq));
    reload_value /= 3;
    pit_reload(0b100, reload_value);
    uint32_t ms = (reload_value * 3000)/3579545;
    return ms;
}

void *get_tss(){
    return tss_vaddr;
}

void reset_tss_stack(void *esp0){
    tss_entry_t *tss = get_tss();
    if(!tss || !esp0) return;
    tss->esp0 = (uint32_t)(uintptr_t)esp0;
    tss->ss0 = 0x18;
}

//Allocates space for TSS
void tss_init(uint32_t entry_no){
    mlog("KERNEL", "Setting Up TSS\n", MLOG_PRINT);
    
    tss_entry_t *tss = kmalloc(1);
    tss_vaddr = tss;
    
    gdt_desc_t *gdt_desc = get_gdt();
    
    gdt_entry_t *gdt = (void*)gdt_desc->ptr;
    
    gdt_entry_t *tss_entry = &gdt[entry_no];
    
    tss_entry->base_low = (uint32_t)(tss) & 0xffff;
    tss_entry->base_med = ((uint32_t)(tss) >> 16) & 0xff;
    tss_entry->base_high = ((uint32_t)(tss) >> 24) & 0xff;
    tss_entry->limit_low = (uint16_t)sizeof(tss_entry_t);
    tss_entry->limit = ((uint8_t)sizeof(tss_entry_t) >> 16);
    
    tss_entry->access.system_segment.sd_type = GDT_SYSSEG_TSS32A;
    tss_entry->access.system_segment.type = 0;
    tss_entry->access.system_segment.dpl=0;
    tss_entry->access.system_segment.present=1;
    tss_entry->flags = 0;
    
    memclr((char*)tss, sizeof(tss_entry_t));
    
    tss->ss0 = 0x18;
    void *kstack = kmalloc(16);
    if(kstack){
        tss->esp0 = (uint32_t)((uint8_t *)kstack + PAGE_SIZE_BYTES * 16 - 4);//stack grows down
    }
    // tss_esp0 = (void*)tss->esp0;
    
    load_tss(entry_no);
    // gdt_entry_t 
    
}

void idt_load(){
    // for(uint32_t i = 0; i < 32; i++){
    //     set_idt_entry(i, (_isr0 + ((_isr1 - _isr0) * i)), IDT_GATE_INT, 0x10);
    //     // printf("int %d: address: %x\n", i, _isr0 + (_isr1 - _isr0) * i);
    // }
    set_idt_entry(0, &_isr0, IDT_GATE_INT, 0x10);
    set_idt_entry(1, &_isr1, IDT_GATE_INT, 0x10);
    set_idt_entry(2, &_isr2, IDT_GATE_INT, 0x10);
    set_idt_entry(3, &_isr3, IDT_GATE_INT, 0x10);
    set_idt_entry(4, &_isr4, IDT_GATE_INT, 0x10);
    set_idt_entry(5, &_isr5, IDT_GATE_INT, 0x10);
    set_idt_entry(6, &_isr6, IDT_GATE_INT, 0x10);
    set_idt_entry(7, &_isr7, IDT_GATE_INT, 0x10);
    set_idt_entry(8, &_isr8, IDT_GATE_INT, 0x10);
    set_idt_entry(9, &_isr9, IDT_GATE_INT, 0x10);
    set_idt_entry(10, &_isr10, IDT_GATE_INT, 0x10);
    set_idt_entry(11, &_isr11, IDT_GATE_INT, 0x10);
    set_idt_entry(12, &_isr12, IDT_GATE_INT, 0x10);
    set_idt_entry(13, &_isr13, IDT_GATE_INT, 0x10);
    set_idt_entry(14, &_isr14, IDT_GATE_INT, 0x10);
    set_idt_entry(15, &_isr15, IDT_GATE_INT, 0x10);
    set_idt_entry(16, &_isr16, IDT_GATE_INT, 0x10);
    set_idt_entry(17, &_isr17, IDT_GATE_INT, 0x10);
    set_idt_entry(18, &_isr18, IDT_GATE_INT, 0x10);
    set_idt_entry(19, &_isr19, IDT_GATE_INT, 0x10);
    set_idt_entry(20, &_isr20, IDT_GATE_INT, 0x10);
    set_idt_entry(21, &_isr21, IDT_GATE_INT, 0x10);
    set_idt_entry(22, &_isr22, IDT_GATE_INT, 0x10);
    set_idt_entry(23, &_isr23, IDT_GATE_INT, 0x10);
    set_idt_entry(24, &_isr24, IDT_GATE_INT, 0x10);
    set_idt_entry(25, &_isr25, IDT_GATE_INT, 0x10);
    set_idt_entry(26, &_isr26, IDT_GATE_INT, 0x10);
    set_idt_entry(27, &_isr27, IDT_GATE_INT, 0x10);
    set_idt_entry(28, &_isr28, IDT_GATE_INT, 0x10);
    set_idt_entry(29, &_isr29, IDT_GATE_INT, 0x10);
    set_idt_entry(30, &_isr30, IDT_GATE_INT, 0x10);
    set_idt_entry(31, &_isr31, IDT_GATE_INT, 0x10);

    // printf("last ")
    for(uint32_t i = 0; i < 16; i++){
        set_idt_entry(i + 32, (&_irq0 + ((&_irq1 - &_irq0) * i)), IDT_GATE_INT, 0x10);
        // printf("int %d: address: %x\n", i + 32, _irq0 + (_irq1 - _irq0) * i);
    }
    tss_vaddr = 0;
    //set DPL to ring 3 to allow userspace to execute the syscall
    set_idt_entry(0x80, _syscall, IDT_GATE_INT | (3 << 5), 0x10);
    
    idt_desc.pointer = (uint32_t)&idt_table;
    idt_desc.size = sizeof(idt_entry_t) * 256 - 1;
    for(int i = 0; i < 16; i++){
        interrupt_handlers[i] = 0;
    }
    
    uint32_t hz_ms = pit_init(1000);
    // asm volatile("lidt (%0)" : : "m"(&idt_desc));
    // outb(0x20, 0x11 );
    // outb(0xa0, 0x11);
    // outb(0x21, 0x20);
    // outb(0xa1, 0x28);
    // outb(0x21, 4);
    // outb(0xa1, 2);
    // outb(0x21, 1);
    // outb(0xa1, 1);
    // outb(0x21, 0);
    // outb(0xa1, 0);
    
    //set pic masks
    // outb(0x21, 0);
    // outb(0xa1, 0);
    load_idt(&idt_desc);
}
