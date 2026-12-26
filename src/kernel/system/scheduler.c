#include "../shared/interrupts.h"
#include "scheduler.h"
#include "../shared/string.h"
#include "../shared/kstdlib.h"
#include "../shared/memory.h"
#include "../shared/spinlock.h"
#include "vfs.h"
#include "elf.h"

volatile process_t *processes;
volatile uint32_t process_queue[PROCESS_COUNT];
uint32_t volatile active_processes;
uint32_t volatile current_pid;
uint32_t volatile queue_length;
uint32_t volatile current_queue_index;

spinlock_t proc_lock;

volatile process_t *get_process(uint32_t pid){
    
    if(pid >= PROCESS_COUNT){
        return 0;
    }
    
    return &(processes[pid]);
}

void scheduler_init(){
    processes = kmalloc((PROCESS_COUNT * sizeof(process_t) + 4095) / 4096);
    
    if(!processes){
        PANIC("Could not allocate scheduler table\n");
        return;
    }
    
    for(uint32_t i = 0; i < PROCESS_COUNT; i++){
        processes[i].flags.present = 0;
        process_queue[i] = 0;
    }
    current_pid = 0;
    queue_length = 0;
    current_queue_index = 0;
    active_processes = 0;
    spinlock_init(&proc_lock);
    install_irq_handler(schedule, 0);
}
uint32_t timer = 0;

void add_process_queue_nolock(uint32_t pid){
    if(queue_length >= PROCESS_COUNT){
        return;
    }
    asm volatile ("" : : :"memory");
    process_queue[queue_length] = pid;
    queue_length++;
    return;
}

void add_process_queue(uint32_t pid){
    uint32_t lock_flags = spinlock_acquire(&proc_lock);
    add_process_queue_nolock(pid);
    spinlock_release(&proc_lock, lock_flags);
    return;
}
//Watch out for this function.
void remove_process_queue(uint32_t pid){
    uint32_t lock_flags = spinlock_acquire(&proc_lock);
    if(queue_length == 0){
        spinlock_release(&proc_lock, lock_flags);
        return;
    }
    uint32_t last_queue_index = queue_length - 1;
    uint32_t old_index = (uint32_t)-1;
    for(uint32_t i = 0; i <= last_queue_index; i++){
        if(process_queue[i] == pid){
            old_index = i;
            break;
        }
    }
    if(old_index == (uint32_t)-1){
        spinlock_release(&proc_lock, lock_flags);
        return;
    }
    queue_length--;
    if(old_index != last_queue_index){
        process_queue[old_index] = process_queue[last_queue_index];
    }
    process_queue[last_queue_index] = 0;
    if(current_queue_index >= queue_length && queue_length > 0){
        current_queue_index = 0;
    }
    spinlock_release(&proc_lock, lock_flags);
}

cpu_registers_t *schedule(cpu_registers_t *regs){
    if(queue_length == 0){
        printf("No active processes. Adding one\n");
        add_process_queue(0);
    }
    if (regs) processes[current_pid].cpuregs = *regs;
    
    uint32_t wait_count = 0;
    
    
    while(wait_count < queue_length){
        current_queue_index = (current_queue_index + 1) % queue_length;
        while(processes[process_queue[current_queue_index]].waiting_on){
            uint32_t result = wait_pid(process_queue[current_queue_index], processes[process_queue[current_queue_index]].waiting_on);
            wait_count += (result == -1);
            
            if(result <= UINT8_MAX){
                ((cpu_registers_t *)processes[process_queue[current_queue_index]].cpuregs.esp)->eax = result;
                break;
            }
            current_queue_index++;
            current_queue_index %= queue_length;
            if(wait_count == queue_length){
                current_pid = 0;
                break;
            }
            
            
        }
        
        
        // current_queue_index++;
        if(current_queue_index >= queue_length){
            current_queue_index = 0;
        }
        current_pid = process_queue[current_queue_index % queue_length];
        //if the queue length is more than one, do not run the idle process.
        if(queue_length > 1 && current_pid == 0){
            wait_count++;
            continue;
        }
        break;
    }
    if(wait_count >= queue_length){
        current_pid = 0;
    }
    asm volatile("mov %0, %%cr3" : : "r"(processes[current_pid].page_dir));
    if(processes[current_pid].esp0 && (uintptr_t)processes[current_pid].esp0 >= 0xc0000000u){
        reset_tss_stack(processes[current_pid].esp0);
    }
    cpu_registers_t *newregs = (cpu_registers_t*)processes[current_pid].cpuregs.esp;
    
    
    
    return newregs;
}

uint32_t spawn_new_process(cpu_registers_t defaultregs, char **argv, uint32_t argc, void *cr3){
    // asm("cli");
    uint32_t i = current_pid;
    uint32_t lock_flags = spinlock_acquire(&proc_lock);
    while(processes[i].flags.present){
        i++;
        if(i >= PROCESS_COUNT) i = 0;
        if(i == current_pid){
            spinlock_release(&proc_lock, lock_flags);
            return -1;
        }
    }
    // i += !active_processes;
    active_processes++;
    process_t new_proc = {0};
    //TODO: make sure these are pushed in a way which is friendly for processes in a different virtual address space
    new_proc.argc = argc;
    new_proc.argv = argv;
    new_proc.page_dir = cr3;
    new_proc.cpuregs = defaultregs;
    new_proc.parent = current_pid;
    new_proc.flags.present = 1;
    new_proc.flags.cpu_lvl = 1;
    new_proc.flags.priority = 0;
    new_proc.flags.system = processes[current_pid].flags.system;
    //allocate space for DEFAULT_FD_MAX file descriptors and zero the table
    new_proc.file_descriptors = kmalloc((DEFAULT_FD_MAX * sizeof(void *) + 4095)/4096);
    if(new_proc.file_descriptors){
        memclr((char *)new_proc.file_descriptors, DEFAULT_FD_MAX * sizeof(void *));
        new_proc.max_descriptors = DEFAULT_FD_MAX;
    }
    processes[i] = new_proc;
    add_process_queue_nolock(i);
    // asm("sti");
    spinlock_release(&proc_lock, lock_flags);
    // printf("Spawned pid %d at eip %x\n", i, defaultregs.eip);
    return i;
}

uintptr_t get_pid_pd(uint32_t pid){
    return (uintptr_t)processes[pid].page_dir;
}

int32_t duplicate_file_descriptor(uint32_t pid, int32_t src, int32_t dest){
    if(pid >= PROCESS_COUNT || src < 0 || dest < 0){
        return -1;
    }
    volatile process_t *proc = &processes[pid];
    vfile_t **file_descriptors = (vfile_t **)proc->file_descriptors;
    if(!file_descriptors){
        return -1;
    }
    if((uint32_t)src >= proc->max_descriptors || (uint32_t)dest >= proc->max_descriptors){
        return -1;
    }
    vfile_t *src_file = file_descriptors[src];
    if(!src_file){
        return -1;
    }
    if(src == dest){
        return dest;
    }
    if(file_descriptors[dest]){
        fclose(file_descriptors[dest]);
        file_descriptors[dest] = 0;
    }
    src_file->refcount++;
    file_descriptors[dest] = src_file;
    return dest;
}

int32_t allocate_file_descriptor(uint32_t pid, vfile_t *file){
    if(pid >= PROCESS_COUNT || !file){
        return -1;
    }
    volatile process_t *proc = &processes[pid];
    vfile_t **file_descriptors = (vfile_t **)proc->file_descriptors;
    if(!file_descriptors){
        return -1;
    }
    int32_t fd = -1;
    for(uint32_t i = 0; i < proc->max_descriptors; i++){
        if(!file_descriptors[i]){
            file_descriptors[i] = file;
            fd = (int32_t)i;
            break;
        }
    }
    return fd;
}

int32_t close_file_descriptor(uint32_t pid, int32_t fd){
    if(pid >= PROCESS_COUNT || fd < 0){
        return -1;
    }
    volatile process_t *proc = &processes[pid];
    vfile_t **file_descriptors = (vfile_t **)proc->file_descriptors;
    if(!file_descriptors){
        return -1;
    }
    if((uint32_t)fd >= proc->max_descriptors){
        return -1;
    }
    vfile_t *file = file_descriptors[fd];
    if(!file){
        return -1;
    }
    fclose(file);
    file_descriptors[fd] = 0;
    return 0;
}

#define FORK_KSTACK_PAGES 2

void fork(cpu_registers_t *oldregs){
    cpu_registers_t regs = {0};
    oldregs->eax = 0;
    regs = *oldregs;
    regs.eax = 0;

    // Allocate a dedicated 2-page (8 KiB) shared-kernel stack before mapdup_full
    // so any newly created kernel PDE is copied into the child address space.
    void *child_kstack = kmalloc(FORK_KSTACK_PAGES);
    if(!child_kstack || (uint32_t)child_kstack < 0xc0000000u ||
       (uint32_t)child_kstack > 0xffc00000u - FORK_KSTACK_PAGES * PAGE_SIZE_BYTES){
        if(child_kstack){
            kfree(child_kstack);
        }
        oldregs->eax = (uint32_t)-1;
        return;
    }

    uint32_t *cur_pd = (uint32_t *)0xfffff000u;
    for(uint32_t i = 0; i < FORK_KSTACK_PAGES; i++){
        uint32_t page_va = (uint32_t)child_kstack + i * PAGE_SIZE_BYTES;
        uint32_t paddr = get_paddr((void *)page_va);
        uint32_t pflags = get_pflags((void *)page_va);
        if(!(pflags & PT_PRESENT)){
            kfree(child_kstack);
            oldregs->eax = (uint32_t)-1;
            return;
        }
        cur_pd[page_va >> 22] |= PD_USER_RW;
        map((void *)page_va, (void *)paddr, pflags | PT_PRESENT | PT_USER_RW);
    }

    uint32_t child_esp0 = (uint32_t)child_kstack + FORK_KSTACK_PAGES * PAGE_SIZE_BYTES - 16u;
    cpu_registers_t *child_frame = (cpu_registers_t *)(child_esp0 - sizeof(cpu_registers_t));
    regs.esp = (uint32_t)child_frame;
    *child_frame = regs;

    uint32_t new_pd = pm_alloc();
    if(!new_pd){
        kfree(child_kstack);
        oldregs->eax = (uint32_t)-1;
        return;
    }
    intptr_t *new_pd_ptr = kmalloc_page_paddr(new_pd, 1);
    if(!new_pd_ptr){
        pm_free(new_pd);
        kfree(child_kstack);
        oldregs->eax = (uint32_t)-1;
        return;
    }

    mapdup_full(new_pd_ptr);
    unmap(new_pd_ptr);

    // Keep interrupts off from enqueue until child metadata and esp0 are complete.
    uint32_t eflags;
    asm volatile("pushfl\n\tpopl %0\n\tcli" : "=r"(eflags) :: "memory");
    uint32_t retpid = spawn_new_process(regs, 0, 0, (void *)new_pd);
    if(retpid == (uint32_t)-1){
        asm volatile("pushl %0\n\tpopfl" :: "r"(eflags) : "memory", "cc");
        pm_free(new_pd);
        kfree(child_kstack);
        oldregs->eax = (uint32_t)-1;
        return;
    }

    void **parent_fds = processes[current_pid].file_descriptors;
    uint32_t parent_max_fds = processes[current_pid].max_descriptors;
    void **child_fds = processes[retpid].file_descriptors;
    uint32_t child_max_fds = processes[retpid].max_descriptors;
    if(child_fds && parent_fds){
        uint32_t copy_count = parent_max_fds < child_max_fds ? parent_max_fds : child_max_fds;
        for(uint32_t fd = 0; fd < copy_count; fd++){
            child_fds[fd] = parent_fds[fd];
            if(child_fds[fd]){
                ((vfile_t *)child_fds[fd])->refcount++;
            }
        }
    }
    processes[retpid] = processes[current_pid];
    processes[retpid].cpuregs = regs;
    processes[retpid].parent = current_pid;
    processes[retpid].page_dir = (void *)new_pd;
    processes[retpid].file_descriptors = child_fds;
    processes[retpid].max_descriptors = child_max_fds;
    processes[retpid].esp0 = (void *)child_esp0;
    
    if(processes[current_pid].cwd){
        void *new_cwd = kmalloc((strlen(processes[current_pid].cwd) + PAGE_SIZE_BYTES)/PAGE_SIZE_BYTES);
        if(new_cwd){
            strcpy(processes[current_pid].cwd, new_cwd);
            processes[retpid].cwd = new_cwd;
        }
        else{
            processes[retpid].cwd = 0;
        }
    }
    
    asm volatile("pushl %0\n\tpopfl" :: "r"(eflags) : "memory", "cc");
    
    oldregs->eax = retpid;
    
    return;
}

void *get_pid_esp0(uint32_t pid){
    return (void*)processes[pid].esp0;
}

static inline uint32_t exec_read_cr3(void){
    uint32_t cr3;
    asm volatile("mov %%cr3, %0" : "=r"(cr3) :: "memory");
    return cr3;
}

static inline void exec_write_cr3(uint32_t cr3){
    asm volatile("mov %0, %%cr3" :: "r"(cr3) : "memory");
}

static inline uint32_t exec_irq_save(void){
    uint32_t eflags;
    asm volatile("pushfl\n\tpopl %0\n\tcli" : "=r"(eflags) :: "memory");
    return eflags;
}

static inline void exec_irq_restore(uint32_t eflags){
    asm volatile("pushl %0\n\tpopfl" :: "r"(eflags) : "memory", "cc");
}

static void free_current_user_space(void){
    uint32_t *pd = (uint32_t *)0xfffff000u;
    for(uint32_t i = (0x400000u >> 22); i < (0xc0000000u >> 22); i++){
        if(!(pd[i] & PD_PRESENT) || (pd[i] & PD_PAGE_SZ)){
            continue;
        }
        uint32_t pt_paddr = pd[i] & ~0xfffu;
        uint32_t *pt = (uint32_t *)(0xffc00000u + i * PAGE_SIZE_BYTES);
        for(uint32_t j = 0; j < 1024; j++){
            if(pt[j] & PT_PRESENT){
                uint32_t frame = pt[j] & ~0xfffu;
                if(frame != 0){
                    pm_free(frame);
                }
                pt[j] = 0;
            }
        }
        if(pt_paddr != 0){
            pm_free(pt_paddr);
        }
        pd[i] = 0;
    }
}

static uint8_t free_user_space_in_pd(uint32_t pd_paddr){
    uint32_t *pd_ptr = kmalloc_page_paddr(pd_paddr & ~0xfffu, 1);
    if(!pd_ptr){
        return 0;
    }
    uint8_t complete = 1;
    for(uint32_t i = (0x400000u >> 22); i < (0xc0000000u >> 22); i++){
        if(!(pd_ptr[i] & PD_PRESENT) || (pd_ptr[i] & PD_PAGE_SZ)){
            continue;
        }
        uint32_t pt_paddr = pd_ptr[i] & ~0xfffu;
        if(pt_paddr == 0){
            pd_ptr[i] = 0;
            continue;
        }
        uint32_t *pt_ptr = kmalloc_page_paddr(pt_paddr, 1);
        if(!pt_ptr){
            complete = 0;
            continue;
        }
        for(uint32_t j = 0; j < 1024; j++){
            if(pt_ptr[j] & PT_PRESENT){
                uint32_t frame = pt_ptr[j] & ~0xfffu;
                if(frame != 0){
                    pm_free(frame);
                }
                pt_ptr[j] = 0;
            }
        }
        unmap(pt_ptr);
        pm_free(pt_paddr);
        pd_ptr[i] = 0;
    }
    unmap(pd_ptr);
    return complete;
}

static uint8_t is_pd_in_use(uint32_t pd_paddr, uint32_t exclude_pid){
    for(uint32_t i = 0; i < PROCESS_COUNT; i++){
        if(i == exclude_pid){
            continue;
        }
        if(processes[i].flags.present && (uint32_t)processes[i].page_dir == pd_paddr){
            return 1;
        }
    }
    return 0;
}

static uint8_t is_valid_kernel_esp0(void *esp0, uint32_t pages){
    uint32_t addr = (uint32_t)esp0;
    if(addr < 0xc0000000u + 4u || addr >= 0xffc00000u){
        return 0;
    }
    uint32_t top_page = (addr - 4u) & ~0xfffu;
    if(top_page < 0xc0000000u + (pages - 1u) * PAGE_SIZE_BYTES){
        return 0;
    }
    uint32_t *cur_pd = (uint32_t *)0xfffff000u;
    for(uint32_t i = 0; i < pages; i++){
        uint32_t page_va = top_page - i * PAGE_SIZE_BYTES;
        if((cur_pd[page_va >> 22] & (PD_PRESENT | PD_USER_RW)) != (PD_PRESENT | PD_USER_RW)){
            return 0;
        }
        uint32_t pflags = get_pflags((void *)page_va);
        if((pflags & (PT_PRESENT | PT_USER_RW)) != (PT_PRESENT | PT_USER_RW)){
            return 0;
        }
    }
    return 1;
}

static void abort_new_pd(uint32_t new_pd, uint32_t old_pd, uint32_t old_cr3){
    free_current_user_space();
    uint32_t eflags = exec_irq_save();
    processes[current_pid].page_dir = (void *)old_pd;
    exec_write_cr3(old_cr3);
    exec_irq_restore(eflags);
    pm_free(new_pd);
}

int exec(char *filename, char **argv, uint32_t argc, uint8_t free_path){
    if(!filename){
        return -1;
    }

    vfile_t *program = fopen(filename);
    if(free_path){
        kfree(filename);
        filename = 0;
    }
    if(!program){
        return -1;
    }
    
    uint32_t stack_top = 0xbfff0000u;
    uint32_t stack_pages = 32;
    uint32_t stack_base = stack_top - stack_pages * PAGE_SIZE_BYTES;
    
    //Copy argv strings into a temporary kernel buffer before switching CR3.
    char *argv_buf = 0;
    uint32_t total_str_bytes = 0;
    uint32_t ptr_bytes = 0;
    if(argv && argc > 0){
        uint32_t max_arg_bytes = (stack_top - stack_base) / 2;
        if(argc > (max_arg_bytes / sizeof(uint32_t)) - 2){
            fclose(program);
            return -1;
        }

        for(uint32_t i = 0; i < argc; i++){
            if(!argv[i]){
                fclose(program);
                return -1;
            }
            uint32_t len = strlen(argv[i]) + 1;
            if(len > max_arg_bytes || total_str_bytes > max_arg_bytes - len){
                fclose(program);
                return -1;
            }
            total_str_bytes += len;
        }

        ptr_bytes = (argc + 2) * sizeof(uint32_t);
        if(ptr_bytes > max_arg_bytes - total_str_bytes){
            fclose(program);
            return -1;
        }

        uint32_t argv_pages = (total_str_bytes + PAGE_SIZE_BYTES - 1) / PAGE_SIZE_BYTES;
        argv_buf = kmalloc(argv_pages);
        if(!argv_buf){
            fclose(program);
            return -1;
        }

        char *dst = argv_buf;
        for(uint32_t i = 0; i < argc; i++){
            uint32_t len = strlen(argv[i]) + 1;
            memcpy(argv[i], dst, len);
            dst += len;
        }
    }
    
    uint32_t old_pd = (uint32_t)processes[current_pid].page_dir;
    uint32_t old_cr3 = exec_read_cr3();
    
    uint32_t new_pd = pm_alloc();
    if(!new_pd){
        if(argv_buf){
            kfree(argv_buf);
        }
        fclose(program);
        return -1;
    }
    
    uint32_t *new_pd_ptr = kmalloc_page_paddr(new_pd, 1);
    if(!new_pd_ptr){
        if(argv_buf){
            kfree(argv_buf);
        }
        pm_free(new_pd);
        fclose(program);
        return -1;
    }
    
    for(uint32_t i = 0; i < 1024; i++){
        new_pd_ptr[i] = 0;
    }
    // Copy identity PDE[0] and shared kernel PDEs after kmalloc_page_paddr so any
    // newly allocated kernel PT is included, then point PDE[1023] at new_pd.
    uint32_t *cur_pd = (uint32_t *)0xfffff000u;
    new_pd_ptr[0] = cur_pd[0];
    for(uint32_t i = (0xc0000000u >> 22); i < 1023; i++){
        new_pd_ptr[i] = cur_pd[i];
    }
    new_pd_ptr[1023] = new_pd | PD_PRESENT | PD_USER_RW;
    unmap(new_pd_ptr);
    
    uint32_t eflags = exec_irq_save();
    processes[current_pid].page_dir = (void *)new_pd;
    exec_write_cr3(new_pd);
    exec_irq_restore(eflags);
    
    void (*entry)() = load_elf(program, PT_PRESENT);
    fclose(program);
    
    uint32_t entry_addr = (uint32_t)entry;
    if(entry_addr < 0x00400000u || entry_addr >= 0xc0000000u){
        if(argv_buf){
            kfree(argv_buf);
        }
        abort_new_pd(new_pd, old_pd, old_cr3);
        return -1;
    }
    
    for(uint32_t i = 0; i < stack_pages; i++){
        uint32_t page_va = stack_base + i * PAGE_SIZE_BYTES;
        if(get_pflags((void *)page_va) & PT_PRESENT){
            if(argv_buf){
                kfree(argv_buf);
            }
            abort_new_pd(new_pd, old_pd, old_cr3);
            return -1;
        }
        uint32_t frame = pm_alloc();
        if(!frame){
            if(argv_buf){
                kfree(argv_buf);
            }
            abort_new_pd(new_pd, old_pd, old_cr3);
            return -1;
        }
        map((void *)page_va, (void *)frame, PT_USER_RW | PT_USER | PT_PRESENT);
    }
    
    //Copy argc and argv onto the top of the new user stack
    uint32_t user_esp = stack_top - 16u;
    if(argv_buf){
        uint32_t str_cursor = user_esp - total_str_bytes;
        uint32_t array_base = (str_cursor - ptr_bytes) & ~0xFu;
        
        uint32_t *user_stack = (uint32_t *)array_base;
        user_stack[0] = argc;
        char *src = argv_buf;
        for(uint32_t i = 0; i < argc; i++){
            uint32_t len = strlen(src) + 1;
            memcpy(src, (char *)str_cursor, len);
            user_stack[1 + i] = str_cursor;
            str_cursor += len;
            src += len;
        }
        user_stack[1 + argc] = 0;
        user_esp = array_base;
        
        kfree(argv_buf);
        argv_buf = 0;
    }
    else{
        user_esp = (user_esp - 2 * sizeof(uint32_t)) & ~0xFu;
        uint32_t *user_stack = (uint32_t *)user_esp;
        user_stack[0] = 0;
        user_stack[1] = 0;
    }
    
    uint32_t kstack_pages = 8;
    void *esp0 = (void *)processes[current_pid].esp0;
    if(!is_valid_kernel_esp0(esp0, kstack_pages)){
        void *kstack = kmalloc(kstack_pages);
        if(!kstack || (uint32_t)kstack < 0xc0000000u ||
           (uint32_t)kstack > 0xffc00000u - kstack_pages * PAGE_SIZE_BYTES){
            if(kstack){
                kfree(kstack);
            }
            abort_new_pd(new_pd, old_pd, old_cr3);
            return -1;
        }
        uint32_t *cur_pd_now = (uint32_t *)0xfffff000u;
        for(uint32_t i = 0; i < kstack_pages; i++){
            uint32_t page_va = (uint32_t)kstack + i * PAGE_SIZE_BYTES;
            uint32_t paddr = get_paddr((void *)page_va);
            uint32_t pflags = get_pflags((void *)page_va);
            if(!(pflags & PT_PRESENT)){
                kfree(kstack);
                abort_new_pd(new_pd, old_pd, old_cr3);
                return -1;
            }
            cur_pd_now[page_va >> 22] |= PD_USER_RW;
            map((void *)page_va, (void *)paddr, pflags | PT_PRESENT | PT_USER_RW);
        }
        esp0 = (uint8_t *)kstack + kstack_pages * PAGE_SIZE_BYTES - 16u;
    }
    
    processes[current_pid].esp0 = esp0;
    
    if(old_pd != 0 && old_pd != 0x10000u && old_pd != new_pd && !is_pd_in_use(old_pd, current_pid)){
        if(free_user_space_in_pd(old_pd)){
            pm_free(old_pd);
        }
    }
    clear_in_interrupt();
    jump_usermode((void *)user_esp, entry);
    return 0;
}

uint32_t wait_pid(uint32_t waiter, uint32_t waiting_on){
    
    if(waiter == 0 || waiter >= PROCESS_COUNT || waiting_on == 0 || waiting_on >= PROCESS_COUNT){
        return -1;
    }
    
    if(!processes[waiting_on].flags.exited || !processes[waiting_on].flags.present || memory_locked()){
        return -1;
    }
    
    //free cr3 and stack
    uint32_t pd = (uint32_t)processes[waiting_on].page_dir;
    // uint32_t *pd_ptr = kmalloc_page_paddr(pd, 1);
    
    if(pd != 0 && pd != 0x10000 && !is_pd_in_use(pd, waiting_on)){
        if(free_user_space_in_pd(pd)){
            pm_free(pd);
        }
    }
    
    //last 4 pages are id mapped
    // kfree(pd_ptr);
    uint32_t exit_code = processes[waiting_on].exit_value;
    
    
    // processes[waiting_on].flags.present = 0;
    processes[waiting_on].page_dir = 0;
    
    if(processes[waiting_on].esp0){
        kfree(processes[waiting_on].esp0);
        processes[waiting_on].esp0 = 0;
    }
    
    processes[waiting_on].flags = (struct pflags){0};
    
    processes[waiter].waiting_on = 0;
    return exit_code & 0xff;
}

void kill(uint32_t pid, uint32_t exit_code){
    
    if(pid >= PROCESS_COUNT){
        return;
    }
    
    if(!processes[pid].flags.present || processes[pid].flags.exited) return;
    
    processes[pid].flags.present = 1;
    processes[pid].flags.blocked = 1;
    processes[pid].flags.exited = 1;
    processes[pid].exit_value = exit_code;
    
    if(processes[pid].cwd) kfree(processes[pid].cwd);
    processes[pid].cwd = 0;
    
    vfile_t **files = processes[pid].file_descriptors;
    
    
    for(uint32_t i = 0; i < processes[pid].max_descriptors && files; i++){
        if(files[i] == 0){
            continue;
        }
        fclose(files[i]);
    }
    
    if(files) kfree(files);
    processes[pid].file_descriptors = 0;
    processes[pid].max_descriptors = 0;
    
    active_processes--;
    // printf("Removing from queue\n");
    remove_process_queue(pid);
    // printf("Returning!\n");
    return;
}

void set_pid_blocked(uint32_t pid){
    processes[pid].flags.blocked = 1;
    remove_process_queue(pid);
}
void set_pid_unblocked(uint32_t pid){
    processes[pid].flags.blocked = 0;
    add_process_queue(pid);
}
uint32_t get_current_pid(){
    return current_pid;
}
uint32_t thread_start(void (*function)()){
    cpu_registers_t regs = {0};
    regs.cs = 0x10;
    regs.ds = 0x18;
    regs.es = 0x18;
    regs.ss = 0x18;
    regs.eflags = 0x202;
    regs.eip = (uint32_t)function;
    
    intptr_t stack_base = (intptr_t)kmalloc(8);
    
    regs.esp = ((uint32_t)stack_base + PAGE_SIZE_BYTES * 8) - 4 - sizeof(regs);
    regs.ebp = regs.esp;
    memcpy((char *)&regs, (char*)regs.esp, sizeof(regs));
    uint32_t retpid = spawn_new_process(regs, 0, 0, (void *)0x10000);
    if(retpid == 0 || retpid == -1){
        kfree((void *)stack_base);
        processes[retpid].esp0 = (void*)(stack_base + PAGE_SIZE_BYTES * 8) - 4;
    }
    processes[retpid].parent = current_pid;
    return retpid;
}
void thread_join(uint32_t thread_id, uint32_t *exit_code){
    asm volatile ("" : : :"memory");
    set_pid_blocked(current_pid);
    asm("int $32");
    *exit_code = processes[thread_id].exit_value;
}
void thread_exit(uint32_t exit_code){
    processes[current_pid].flags.present = 0;
    processes[current_pid].exit_value = exit_code;
    remove_process_queue(current_pid);
    set_pid_unblocked(processes[current_pid].parent);
    asm volatile ("int $32");//call scheduler via interrupt
}
