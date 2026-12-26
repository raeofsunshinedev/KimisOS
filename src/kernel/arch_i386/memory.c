#include <stdint.h>
#include "../shared/memory.h"
#include "../shared/kstdlib.h"
#include "../shared/spinlock.h"
#include "../drivers/cpuio.h"
#include "../system/scheduler.h"
#include "../shared/string.h"
#define mmap_count 0x20000

uint8_t volatile pm_map[mmap_count];

uint32_t total_memory = 0;
uint32_t total_memory_unusable = 0;
uint32_t memory_limit = 0;
uint32_t volatile last_allocated = 0;
extern intptr_t _start;
extern uint32_t _end;
mmap_entry_t mmap;
uint32_t mmap_entry_c;

uint8_t *heap_map;
uint32_t heap_map_size;
void *heap_base;
uint32_t heap_first_free;

const uint32_t HEAP_ENTRY_SIZE_BITS = 4;
const uint32_t HEAP_ENTRIES_PER_INDEX = 2;

spinlock_t pm_lock;
spinlock_t page_lock;
spinlock_t heap_lock;

uint8_t memory_locked(){
    if(atomic_flag_test_and_set_explicit(&(pm_lock.lock), memory_order_relaxed)){
        return 1;
    }
    atomic_flag_clear_explicit(&(pm_lock.lock), memory_order_relaxed);
    if(atomic_flag_test_and_set_explicit(&(page_lock.lock), memory_order_relaxed)){
        return 1;
    }
    atomic_flag_clear_explicit(&(page_lock.lock), memory_order_relaxed);
    if(atomic_flag_test_and_set_explicit(&(heap_lock.lock), memory_order_relaxed)){
        return 1;
    }
    atomic_flag_clear_explicit(&(heap_lock.lock), memory_order_relaxed);
    return 0;
}

uint32_t pm_first_free = 0;

inline uint8_t get_heap_index(uint32_t index){
    if (index >= heap_map_size * HEAP_ENTRIES_PER_INDEX) return -1;
    return (heap_map[index / HEAP_ENTRIES_PER_INDEX] >> ((index % HEAP_ENTRIES_PER_INDEX) * HEAP_ENTRY_SIZE_BITS)) & ((1 << HEAP_ENTRY_SIZE_BITS) - 1);
}

inline void set_heap_index(uint32_t index, uint32_t flags){
    if(index >= heap_map_size * HEAP_ENTRIES_PER_INDEX) return;
    uint32_t byte = index / HEAP_ENTRIES_PER_INDEX;
    uint32_t shift = (index % HEAP_ENTRIES_PER_INDEX) * HEAP_ENTRY_SIZE_BITS;
    uint8_t mask = ((1 << HEAP_ENTRY_SIZE_BITS) - 1) << shift;
    
    heap_map[byte] =
        (heap_map[byte] & ~mask) |
        ((flags << shift) & mask);
}

inline void *heap_index_to_address(uint32_t index){
    return heap_base + index * PAGE_SIZE_BYTES;
}

inline uint32_t heap_address_to_index(void *address)
{
    if ((uint32_t)address >= (uint32_t)heap_base + heap_map_size * HEAP_ENTRIES_PER_INDEX * PAGE_SIZE_BYTES || (uint32_t)address < (uint32_t)heap_base){
        return (uint32_t)-1;
    }
    return ((uint32_t)address - (uint32_t)heap_base) / PAGE_SIZE_BYTES;
}

uint32_t heap_init(uint32_t size_bytes){
    spinlock_init(&heap_lock);
    uint32_t heap_pages = (size_bytes + PAGE_SIZE_BYTES - 1)/PAGE_SIZE_BYTES;
    heap_map_size = heap_pages/HEAP_ENTRIES_PER_INDEX;
    uint32_t heap_map_size_pages = (heap_map_size + PAGE_SIZE_BYTES - 1)/PAGE_SIZE_BYTES;
    mlog("KERNEL", "Heap map size: %d, %d\n", MLOG_PRINT, heap_map_size, heap_map_size_pages);
    heap_map = kmalloc(heap_map_size_pages);
    heap_base = kmalloc(heap_pages);
    heap_first_free = 0;
    
    for(uint32_t i = 0; i < heap_map_size; i++){
        heap_map[i] = 0;
    }
    
    if(heap_base == 0){
        PANIC("Not enough memory for heap!\n");
    }
    
    mlog("KERNEL", "Initializing permanent kernel heap. Base: %x, Size: %x, Pages: %d, Limit: %x\n", MLOG_PRINT, heap_base, size_bytes, heap_pages, heap_base + size_bytes);
    // heap_map[0] = 0xa5;
    // uint8_t heap_0 = get_heap_index(0);
    // uint8_t heap_1 = get_heap_index(1);
    // printf("Test: %x, %x\n", heap_0, heap_1);
    
    // set_heap_index(0, 0xa);
    // set_heap_index(1, 0x5);
    
    // heap_0 = get_heap_index(0);
    // heap_1 = get_heap_index(1);
    // printf("Test1: %x, %x\n", heap_0, heap_1);
    // printf("Test2: %x, %x\n", heap_index_to_address(0), heap_address_to_index(heap_index_to_address(2)));
    return 0;
}

void *umalloc(uint32_t size_pgs, void *cproc){
    process_t *proc = cproc;
    
    uint32_t i = 0x400000 >> 12; //4mb/4096 (start search at 1mb line)
    if(proc->brk > i){
        i = proc->brk;
    }
    while(i < (1 << 22)){
        
        // if(i + size_pgs * 0x1000 > 0xc0000000){
        //     return 0;
        // }
        
        uint8_t found = 1;
        for(uint32_t j = 0; j < size_pgs; j++){
            if(get_pflags((void *)((i + j) << 12))){
                found = 0;
                break;
            }
        }
        if(!found){
            i++;
            continue;
        }
        for(uint32_t j = 0; j < size_pgs; j++){
            uint32_t flags = PT_PRESENT  | (PT_LINK_L * (j != 0)) | (PT_LINK_N * (j < (size_pgs - 1)) | PT_USER | PT_USER_RW);
            uint32_t physaddr = pm_alloc();
            if(physaddr == 0){
                kfree((void *)(i<<22));
                return 0;
            }
            map((void *)((i + j) << 12), (void*)physaddr, flags);
            // printf("Mapping %x\n", (i + j) << 12);
        }
        // asm("sti");
        proc->brk = i;
        return (void*)(i << 12);
    }
    return 0;
}

void *heap_alloc(uint32_t size_pgs){
    
    if(size_pgs == 0){
        return 0;
    }
    
    uint32_t lock_flags = spinlock_acquire(&heap_lock);
    uint32_t max_index = heap_map_size * HEAP_ENTRIES_PER_INDEX;
    uint32_t start = 0;
    uint8_t found_run = 0;
    for(uint32_t i = heap_first_free; i < max_index; i++){
        uint32_t index_data = get_heap_index(i);
        uint8_t found = 1;
        for(uint32_t j = 0; j < size_pgs; j++){
            if(i + j >= max_index){
                spinlock_release(&heap_lock, lock_flags);
                return 0;
            }
            if(get_heap_index(i+j)){
                found = 0;
                i += j;
                break;
            }
        }
        if(found){
            start = i;
            found_run = 1;
            break;
        }
        
    }
    if(!found_run){
        spinlock_release(&heap_lock, lock_flags);
        return 0;
    }
    for(uint32_t i = 0; i < size_pgs; i++){
        uint32_t page_flags = KMALLOC_USED | (KMALLOC_LINK_LAST * (i > 0)) | (KMALLOC_LINK_NEXT * (i < size_pgs - 1));
        set_heap_index(start + i, page_flags);
        // printf("%d @ %d\n", page_flags, start + i);
    }
    spinlock_release(&heap_lock, lock_flags);
    return heap_base + start * PAGE_SIZE_BYTES;
}

void *heap_free(void* addr){
    uint32_t heap_index = (addr - heap_base) >> 12;
    if(heap_index > heap_map_size * HEAP_ENTRIES_PER_INDEX) return 0;
    uint32_t lock_flags = spinlock_acquire(&heap_lock);
    while(get_heap_index(heap_index) & KMALLOC_LINK_LAST){
        heap_index--;
    }
    while(1){
        uint8_t flags = get_heap_index(heap_index);
        set_heap_index(heap_index, 0);
        
        if (!(flags & KMALLOC_LINK_NEXT))
        break;
        
        heap_index++;
    }
    spinlock_release(&heap_lock, lock_flags);
    return 0;
}

uint32_t get_used_memory(){
    uint32_t count = 0;
    for(uint32_t i = 0; i < (memory_limit/PAGE_SIZE_BYTES/8); i++){
        for(int j = 0; j < 8; j++){
            if((pm_map[i] & (1 << j))){
                count++;
            }
        }
    }
    return count;
}
uint32_t checksum_pm_map(void)
{
    uint32_t sum = 0;
    
    for (uint32_t i = 0; i < mmap_count; i++)
        sum = (sum * 33) ^ pm_map[i];
    
    return sum;
}

uint32_t pm_alloc(){
    // asm("cli");
    uint32_t lock_flags = spinlock_acquire(&pm_lock);
    for(uint32_t i = pm_first_free; i < mmap_count; i++){
        for(int j = 0; j < 8; j++){
            if(!(pm_map[i] & (1 << j))){
                pm_map[i] |= (1 << j);
                if(i > pm_first_free){
                    pm_first_free = i;
                }
                spinlock_release(&pm_lock, lock_flags);
                return (i << 3 | j) << 12;
            }
        }
    }
    spinlock_release(&pm_lock, lock_flags);
    return 0;
    // asm("sti");
}
uint32_t pm_alloc_index(uint32_t index){
    // asm("cli");
    uint32_t lock_flags = spinlock_acquire(&pm_lock);
    for(uint32_t i = 0; i < 2; i++){
        for(int j = 0; j < 8; j++){
            // if(!(pm_map[i] & (1 << j))){
            pm_map[i + index] |= (1 << j);
                // }
        }
    }
    spinlock_release(&pm_lock, lock_flags);
    return (index << 3) << 12;
    // asm("sti");
}
uint32_t pm_alloc_64kaligned(){
    // asm("cli");
    uint32_t cont = 0;
    uint32_t current = 0;
    uint32_t lock_flags = spinlock_acquire(&pm_lock);
    for(uint32_t i = 0; i < mmap_count; i++){
        if(i & 1 && cont < 1){
            continue;
        }
        for(int j = 0; j < 8; j++){
            if(!(pm_map[i] & (1 << j))){
                continue;
            }else{
                // j++;
                cont = -1;
                break;
            }
        }
        if(cont == 1){
            spinlock_release(&pm_lock, lock_flags);
            return pm_alloc_index(current);
        }
        current = i;
        cont++;
    }
    spinlock_release(&pm_lock, lock_flags);
    return 0;
    // asm("sti");
}
void pm_free(uint32_t address){
    if(!address) return;
    uint32_t lock_flags = spinlock_acquire(&pm_lock);
    pm_map[address >> 15] &= ~(1 << ((address>>12) & 7));
    if((address >> 15) < pm_first_free){
        pm_first_free = address >> 15;
    }
    spinlock_release(&pm_lock, lock_flags);
}
void pm_reserve(uint32_t address){
    uint32_t lock_flags = spinlock_acquire(&pm_lock);
    pm_map[address >> 15] |= 1 << ((address>>12) & 7);
    pm_first_free = address >> 15;
    spinlock_release(&pm_lock, lock_flags);
}
int pm_init(kernel_info_t *kernel_info){
    spinlock_init(&pm_lock);
    spinlock_init(&page_lock);
    pm_first_free = 0;
    total_memory_unusable = 0;
    heap_base = 0;
    mmap_entry_t *mmap = (mmap_entry_t*)(kernel_info->mmap_ptr);
    for(uint32_t i = 0; i < mmap_count; i++){
        pm_map[i] = 0xff;
    }
    mlog("KERNEL", "   BASE  | LENGTH | TYPE\n           --------|--------|----\n", MLOG_PRINT);
    for(uint32_t i = 0; i < kernel_info->mmap_entry_count; i++){
        for(uint32_t j = 0; j < (mmap[i].entry_length >> 12); j++){
            if(i != 0 && mmap[i].entry_base + (j << 12) < mmap[i-1].entry_base + mmap[i-1].entry_length){
                continue;
            }
            if(mmap[i].type != BIOS_MMAP_USABLE){
                total_memory_unusable++;
                pm_map[(mmap[i].entry_base >> 15) + (j >> 3)] |= 1 << ((j & 7) + ((mmap[i].entry_base >> 12) & 7));
            }
            else{
                pm_map[(mmap[i].entry_base >> 15) + (j >> 3)] &= ~(1 << ((j & 7) + ((mmap[i].entry_base >> 12) & 7)));
            }
            // if(j % 8 == 7){
            //     printf("%d, %x, %d\n", j >> 3, pm_map[(mmap[i].entry_base >> 12 ) + (j >> 3)], mmap[i].type);
            // }
        }
        mlog("KERNEL", " %x|%x|%d\n", MLOG_PRINT, (uint32_t)mmap[i].entry_base, (uint32_t)mmap[i].entry_length, mmap[i].type);
    }
    for(uint32_t i = 0; i < 1024; i++){
        total_memory_unusable++;
        pm_reserve(i * 4096);
    }
    
    // printf("%x", pm_map);
    void *kernel_addr = &_start;
    while(get_paddr(kernel_addr)){
    
        pm_reserve(get_paddr(kernel_addr));
        kernel_addr += 0x1000;
    }

    if(kernel_info && kernel_info->initrd && kernel_info->initrd->ptr && kernel_info->initrd->size){
        uint32_t initrd_start = (uint32_t)kernel_info->initrd->ptr & ~0xfffu;
        uint32_t initrd_raw_start = (uint32_t)kernel_info->initrd->ptr;
        uint32_t initrd_size = kernel_info->initrd->size;
        uint32_t initrd_end = initrd_size > (0xffffffffu - initrd_raw_start)
            ? 0xffffffffu
            : initrd_raw_start + initrd_size;
        for(uint32_t addr = initrd_start; addr < initrd_end; addr += 0x1000){
            if(addr >= memory_limit){
                break;
            }
            pm_reserve(addr);
            if(addr >= 0xfffff000u){
                break;
            }
        }
    }
    return 0;
}
void map(void *vaddr, void *paddr, uint32_t flags){
    // asm("cli");
    uint32_t pd_index = (uint32_t)vaddr >> 22;
    uint32_t pt_index = (uint32_t)vaddr >> 12 & 0x3ff;
    
    uint32_t *pd = (uint32_t*)0xfffff000;
    uint32_t uflags = flags & PT_USER | flags & PT_USER_RW;
    // printf("Mapping %x to %x with flags %x\n", vaddr, paddr, flags);
    if(!pd[pd_index]){
        uint32_t new_pt = pm_alloc();
        if(!new_pt) return;
        pd[pd_index] = new_pt | 1;
        // printf("allocating %x\n", pd[pd_index]);
        asm volatile("invlpg (%0)" : : "b"(0xffc00000 + (pd_index * 0x1000)) : "memory");
        uint32_t *pt = (uint32_t *)(0xffc00000 + (pd_index * 0x1000));
        for(uint32_t i = 0; i < 0x400; i++)pt[i] = 0;
    }
    
    if((uflags & pd[pd_index]) != uflags && (uint32_t) vaddr < 0xc0000000){
        pd[pd_index] |= uflags;
        set_cr3(get_cr3());
    }
    
    uint32_t *pt = (uint32_t *)(0xffc00000 + (pd_index * 0x1000));
    // printf("%x %x\n", vaddr, paddr);
    pt[pt_index] = (uint32_t)paddr | flags;
    asm volatile("invlpg (%0)  " : : "b"(vaddr) : "memory");
    // asm("sti");
}
void unmap(void *vaddr){
    uint32_t pd_index = (uint32_t)vaddr >> 22;
    uint32_t pt_index = (uint32_t)vaddr >> 12 & 0x3ff;
    // printf("unmap called");
    uint32_t *pd = (uint32_t *)0xfffff000;
    if(!pd[pd_index]){
        return;
    }
    uint32_t *pt = (uint32_t *)(0xffc00000 + (pd_index * 0x1000));
    pt[pt_index] = 0;
    // uint32_t paddr = pt[pt_index];
    // paddr ^= (paddr & 0xfff);
    // pm_free(paddr);
    asm volatile("invlpg (%0)  " : : "b"(vaddr) : "memory");
    return;
}
void map_4mb(void *vaddr, void *paddr, uint32_t flags){
    //just wanted to get the prototype out
    //!TODO: Finish mapping and unmapping 4mb pages
}
uint32_t get_paddr(void *vaddr){
    //!TODO: Support 4mb pages
    
    uint32_t pd_index = (uint32_t)vaddr >> 22;
    uint32_t pt_index = (uint32_t)vaddr >> 12 & 0x3ff;
    // printf("unmap called");
    uint32_t *pd = (uint32_t *)0xfffff000;
    if(!pd[pd_index]){
        return 0;
    }
    uint32_t *pt = (uint32_t *)(0xffc00000 + (pd_index * 0x1000));
    return pt[pt_index] & 0xfffff000;
}
uint32_t get_paddr_in_pd(void *vaddr, void *pd){
    //!TODO: Support 4mb pages
    
    uint32_t pd_index = (uint32_t)vaddr >> 22;
    uint32_t pt_index = (uint32_t)vaddr >> 12 & 0x3ff;
    // printf("unmap called");
    uint32_t *pd_ptr = (uint32_t *)pd;
    // printf("Faulting? %x,%x\n", get_paddr(pd), get_cr3());
    if(!pd_ptr[pd_index]){
        return 0;
    }
    uint32_t *pt = kmalloc_page_paddr(pd_ptr[pd_index] & ~0xfff, 1);
    // printf("pd index: %d, %x\n", pd_index, vaddr);
    intptr_t ret = pt[pt_index] & ~0xfff;
    unmap(pt);
    // printf("Returning: %x\n", ret);
    return ret;
}
uint32_t get_pflags(void *vaddr){
    uint32_t pd_index = (uint32_t)vaddr >> 22;
    uint32_t pt_index = (uint32_t)vaddr >> 12 & 0x3ff;
    uint32_t *pd = (uint32_t *)0xfffff000;
    if(!pd[pd_index]){
        return 0;
    }
    uint32_t *pt = (uint32_t *)(0xffc00000 + (0x1000 * pd_index));
    return (pt[pt_index] & 0xfff);
}
void *get_new_page(uint32_t flags){
    uint32_t i = 0;
    uint32_t paddr = pm_alloc();
    while(get_paddr((void*)paddr + (i * 4096))){
        i++;
    }
    map((void *)paddr+(i*4096), (void *)paddr, flags);
    return (void *)(paddr+i*4096);
}
void *kmalloc(uint32_t size_pgs){
    // asm("cli");
    if(heap_base != 0){
        return heap_alloc(size_pgs);
    }
    uint32_t lock_flags = spinlock_acquire(&page_lock);
    uint32_t i = 0xc0000000 >> 12; //4mb/4096 (start search at 1mb line)
    while(i < (1 << 22)){
        uint8_t found = 1;
        for(uint32_t j = 0; j < size_pgs; j++){
            if(get_pflags((void *)((i + j) << 12))){
                found = 0;
                break;
            }
        }
        if(!found){
            i++;
            continue;
        }
        for(uint32_t j = 0; j < size_pgs; j++){
            uint32_t flags = PT_PRESENT  | (PT_LINK_L * (j != 0)) | (PT_LINK_N * (j < (size_pgs - 1)) | PT_PCD);
            uint32_t physaddr = pm_alloc();
            if(physaddr == 0){
                kfree((void *)(i<<22));
                spinlock_release(&page_lock, lock_flags);
                return 0;
            }
            map((void *)((i + j) << 12), (void*)physaddr, flags);
        }
        // asm("sti");
        spinlock_release(&page_lock, lock_flags);
        return (void*)(i << 12);
    }
    // asm("sti");
    spinlock_release(&page_lock, lock_flags);
    return 0;
}
void *kmalloc_page_paddr(uint32_t paddr, uint32_t size_pgs){
    uint32_t i = 0xc0000000 >> 12; //4mb/4096 (start search at 1mb line)
    uint32_t lock_flags = spinlock_acquire(&page_lock);
    while(i < (1 << 22)){
        uint8_t found = 1;
        for(uint32_t j = 0; j < size_pgs; j++){
            if(get_pflags((void *)((i + j) << 12))){
                found = 0;
                break;
            }
        }
        if(!found){
            i++;
            continue;
        }
        for(uint32_t j = 0; j < size_pgs; j++){
            uint32_t flags = PT_PRESENT | (PT_LINK_L * (j != 0)) | (PT_LINK_N * (j < (size_pgs - 1)) | PT_PCD);
            uint32_t physaddr = paddr + j * 4096;
            map((void *)((i + j) << 12), (void*)physaddr, flags);
        }
        spinlock_release(&page_lock, lock_flags);
        return (void*)(i << 12);
    }
    spinlock_release(&page_lock, lock_flags);
    return 0;
}
void *kfree(void *vaddr){
    if(heap_base != 0 && vaddr >= (void *)&_start){
        heap_free(vaddr);
        return 0;
    }
    if(!get_pflags(vaddr)){
        return 0;
    }
    uint32_t lock_flags = spinlock_acquire(&page_lock);
    uint32_t addr = (uint32_t)vaddr;
    addr &= ~0xfff;
    while(get_pflags((void *)addr)&PT_LINK_L) addr -= 0x1000;
    while (1) {
        uint32_t flags = get_pflags((void *)addr);
        uint32_t paddr = get_paddr((void *)addr);

        unmap((void *)addr);
        pm_free(paddr);

        if (!(flags & PT_LINK_N))
            break;

        addr += 0x1000;
    }
    spinlock_release(&page_lock, lock_flags);
    return 0;
}

void mapdup_full(void *pd){
    uint32_t *new_pd_ptr = pd;
    memclr(pd, PAGE_SIZE_BYTES);
    uint32_t *old_pd_ptr = (uint32_t*) 0xfffff000;
    for(uint32_t i = 1; i < (0xc0000000 >> 22); i++){
        // map(pt_ptr, (void *)pd_ptr[i], PT_PRESENT);
        uint32_t old_pd_flags = old_pd_ptr[i] & 0xfff;
        if(!(old_pd_flags & PD_PRESENT)){
            continue;
        }
        // printf("i: %x\n", i);
        new_pd_ptr[i] = pm_alloc() | old_pd_flags;
        
        if(new_pd_ptr[i] < PAGE_SIZE_BYTES){
            PANIC("Out of memory!\n");
        }
        
        // new_pd_ptr[i] = old_pd_ptr[i];
        uint32_t *old_pt_ptr = (uint32_t *)(0xffc00000 + (i * 0x1000));
        uint32_t *new_pt_ptr = kmalloc_page_paddr(new_pd_ptr[i], 1);
        for(uint32_t j = 0; j < 1024; j++){
            //screw copy on write (for now)
            uint32_t old_pt_flags = old_pt_ptr[j] & 0xfff;
            new_pt_ptr[j] = 0;
            if(old_pt_ptr[j] & PT_PRESENT){
                new_pt_ptr[j] = pm_alloc() | old_pt_flags;
                
                if(new_pt_ptr[j] < PAGE_SIZE_BYTES){
                    PANIC("Out of memory!\n");
                }
                // printf("?: o%x n%x\n", new_pt_ptr[j], old_pt_ptr[j]);
                void *cpy = kmalloc_page_paddr(new_pt_ptr[j] & ~0xfff, 1);
                void *addr = (void*)(i << 22 | j << 12);
                memcpy(addr, cpy, PAGE_SIZE_BYTES);
                unmap(cpy);
            }
            
            // new_pt_ptr[j] = old_pt_ptr[j] & ~PT_USER_RW;
        }
        unmap(new_pt_ptr);
    }
    for(int i = (0xc0000000 >> 22); i < 1024; i++){
        new_pd_ptr[i] = old_pd_ptr[i];
    }
    new_pd_ptr[0] = old_pd_ptr[0];
    new_pd_ptr[1023] = get_paddr(pd) | PT_PRESENT;
    return;
}

void map_in_pd(void *vaddr, void *paddr, uint32_t flags, void *pd){
    uint32_t pd_index = (uint32_t)vaddr >> 22;
    uint32_t pt_index = (uint32_t)vaddr >> 12 & 0x3ff;
    
    uint32_t *pd_ptr = pd;
    uint32_t *pt_ptr;
    if(!(pd_ptr[pd_index] & PD_PRESENT)){
        pd_ptr[pd_index] = pm_alloc() | (flags & 0x7f);
        pt_ptr = kmalloc_page_paddr(pd_ptr[pd_index], 1);
        for(uint32_t i = 0; i < 0x400; i++)pt_ptr[i] = 0;
    }
    else{
        pt_ptr = kmalloc_page_paddr(pd_ptr[pd_index], 1);
    }
    pt_ptr[pt_index] = ((uint32_t)paddr | flags);
    unmap(pt_ptr);
    return;
}