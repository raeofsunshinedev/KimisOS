#pragma once
#include <stdint.h>
#include "vfs.h"
#include "../shared/interrupts.h"

#define DEFAULT_FD_MAX 1024
#define ABSOLUT_FD_MAX 65536

typedef struct{
    char name[32];
    char **argv;
    uint32_t argc;
    cpu_registers_t cpuregs;
    void *page_dir;
    struct pflags{
        uint8_t blocked :1;
        uint8_t system  :1;
        uint8_t cpu_lvl :1;
        uint8_t priority:2;
        uint8_t present :1;
        uint8_t ran     :1;
        uint8_t exited  :1;
    }flags;
    
    void **file_descriptors;
    
    char *cwd;
    uint32_t cwd_len;
    
    uint32_t max_descriptors;
    
    uint32_t waiting_on;
    
    uint32_t exit_value;
    uint32_t thread_id;
    uint32_t parent;
    uint32_t uid;
    uint32_t gid;
    intptr_t brk;
    intptr_t stack_start;
    void* esp0;
}process_t;

#define PROCESS_COUNT 0x1000

cpu_registers_t* schedule(cpu_registers_t *regs);
void scheduler_init();
uint32_t thread_start(void (*function)());
void thread_join(uint32_t thread_id, uint32_t *exit_code);
void thread_exit(uint32_t exit_code);
void set_pid_blocked(uint32_t pid);
void set_pid_unblocked(uint32_t pid);
uint32_t get_current_pid();

void *get_pid_esp0(uint32_t pid);

uint32_t get_pid_pd(uint32_t pid);

int exec(char *filename, char **argv, uint32_t argc, uint8_t free_path);
void kill(uint32_t pid, uint32_t exit_code);
void fork(cpu_registers_t *oldregs);
uint32_t wait_pid(uint32_t waiter, uint32_t waiting_on);

volatile process_t *get_process(uint32_t pid);

int32_t close_file_descriptor(uint32_t pid, int32_t fd);
int32_t allocate_file_descriptor(uint32_t pid, vfile_t *file);
int32_t duplicate_file_descriptor(uint32_t pid, int32_t src, int32_t dest);