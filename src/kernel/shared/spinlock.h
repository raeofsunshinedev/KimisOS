#pragma once
#include <stdatomic.h>
#include <stdint.h>

typedef struct spinlock{
    atomic_flag lock;
}spinlock_t;

static inline void spinlock_init(spinlock_t *lock){
    atomic_flag_clear(&(lock->lock));
}

/*
 * Saves caller EFLAGS, disables interrupts before spinning, and returns the
 * saved EFLAGS for spinlock_release(). Keeps spinlock_t at 1 byte so vfile_t
 * remains a power of 2 (128 bytes).
 */
static inline uint32_t spinlock_acquire(spinlock_t *spinlock){
    uint32_t eflags;
    asm volatile(
        "pushfl\n\t"
        "popl %0\n\t"
        "cli"
        : "=r"(eflags)
        :
        : "memory"
    );
    while(atomic_flag_test_and_set_explicit(&(spinlock->lock), memory_order_acquire)){
        asm volatile("pause" ::: "memory");
    }
    return eflags;
}

static inline void spinlock_release(spinlock_t *spinlock, uint32_t eflags){
    atomic_flag_clear_explicit(&(spinlock->lock), memory_order_release);
    if(eflags & (1u << 9)){
        asm volatile("sti" ::: "memory");
    }
}
