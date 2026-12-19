#pragma once
#include <stdatomic.h>
#include <stdint.h>

typedef struct spinlock{
    atomic_flag lock;
    uint32_t saved_eflags;
}spinlock_t;

static inline void spinlock_init(spinlock_t *lock){
    atomic_flag_clear(&(lock->lock));
    lock->saved_eflags = 0;
}

static inline void spinlock_acquire(spinlock_t *spinlock){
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
    spinlock->saved_eflags = eflags;
}

static inline void spinlock_release(spinlock_t *spinlock){
    uint32_t eflags = spinlock->saved_eflags;
    spinlock->saved_eflags = 0;
    atomic_flag_clear_explicit(&(spinlock->lock), memory_order_release);
    if(eflags & (1u << 9)){
        asm volatile("sti" ::: "memory");
    }
}
