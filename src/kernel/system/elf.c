#include "elf.h"
#include "../shared/kstdlib.h"
#include "../shared/string.h"
#include "../shared/memory.h"
#include "vfs.h"

#define MODULE_NAME "ELFLOAD"

char *type[] = {"", "reloc", "exec", "shared", "core"};
char *flags[] = {"---", "X--", "-W-", "XW-", "--R", "X-R", "-WR", "XWR"};

void *load_segment_dynamic(program_entry_t entry, void *file_data, void *base_segment, uint32_t map_flags){
    (void)map_flags;
    // mlog("ELFLOAD", "p_addr: %d\n", MLOG_DEBUG, entry.paddr);
    // printf("Type: %x, Flags: %s, Vaddr: %x, Offset: %x, Size: %x, Align: %x\n", entry.type, flags[entry.flags], entry.paddr, entry.data_offset, entry.msize, entry.alignment);
    uint8_t *segment;
    // printf("Base: %x\n", base_segment);
    if(entry.type == PROG_ENT_LOAD){
        if(((elf_header_t *)(file_data))->type == ELF_TYPE_SHARED){
            segment = (uint8_t *)base_segment + entry.vaddr;
            memclr((char *)segment, entry.msize);

            for(uint32_t i = 0; i < entry.fsize; i++){
                segment[i] = ((uint8_t*)file_data)[i + entry.data_offset];
            }
        }
        else if(((elf_header_t *)(file_data))->type == ELF_TYPE_EXEC){
            //This is where Not shared objects and drivers will be loaded
            // I'll do this when I stop hyperfixating on the other parts of my operating system
        }
    }

    // printf("data_offset: %x\n", data_offset);
    return base_segment;
}

static int apply_dynamic_relocations(const program_entry_t *dyn_entry, const uint8_t *file_data, uint8_t *base_segment, uint32_t limit){
    if(dyn_entry->fsize == 0){
        return 0;
    }
    if(dyn_entry->data_offset > 0xffffffffu - dyn_entry->fsize){
        return -1;
    }

    const uint8_t *dyn_bytes = file_data + dyn_entry->data_offset;
    uint32_t dyn_size = dyn_entry->fsize;
    uint32_t rel_addr = 0;
    uint32_t rel_size = 0;
    uint32_t rel_ent = 0;
    int has_rel = 0;
    int has_relsz = 0;

    for(uint32_t off = 0; dyn_size - off >= sizeof(elf32_dyn_t); off += sizeof(elf32_dyn_t)){
        const elf32_dyn_t *dyn = (const elf32_dyn_t *)(dyn_bytes + off);
        if(dyn->d_tag == DT_NULL){
            break;
        }
        switch(dyn->d_tag){
            case DT_REL:
                rel_addr = dyn->d_un.d_ptr;
                has_rel = 1;
                break;
            case DT_RELSZ:
                rel_size = dyn->d_un.d_val;
                has_relsz = 1;
                break;
            case DT_RELENT:
                rel_ent = dyn->d_un.d_val;
                break;
            default:
                break;
        }
    }

    if(!has_rel && !has_relsz){
        return 0;
    }
    if(has_rel && !has_relsz){
        printf("ELFLOAD: DT_REL present without DT_RELSZ\n");
        return -1;
    }
    if(rel_size == 0){
        return 0;
    }
    if(!has_rel){
        printf("ELFLOAD: DT_RELSZ present without DT_REL\n");
        return -1;
    }
    if(rel_ent == 0){
        rel_ent = sizeof(elf32_rel_t);
    }
    if(rel_ent < sizeof(elf32_rel_t)){
        printf("ELFLOAD: invalid DT_RELENT %x\n", rel_ent);
        return -1;
    }
    if(rel_size % rel_ent != 0){
        printf("ELFLOAD: DT_RELSZ %x not a multiple of DT_RELENT %x\n", rel_size, rel_ent);
        return -1;
    }
    if(rel_addr > limit || rel_size > limit - rel_addr){
        printf("ELFLOAD: DT_REL table out of bounds (%x + %x > %x)\n", rel_addr, rel_size, limit);
        return -1;
    }
    if(limit < sizeof(uint32_t)){
        return -1;
    }

    const uint8_t *rel_table = base_segment + rel_addr;
    uint32_t load_base = (uint32_t)(uintptr_t)base_segment;
    for(uint32_t off = 0; rel_size - off >= rel_ent; off += rel_ent){
        const elf32_rel_t *rel = (const elf32_rel_t *)(rel_table + off);
        uint32_t r_type = ELF32_R_TYPE(rel->r_info);
        if(r_type == R_386_NONE){
            continue;
        }
        if(rel->r_offset > limit - sizeof(uint32_t)){
            printf("ELFLOAD: reloc offset out of bounds %x\n", rel->r_offset);
            return -1;
        }
        if(r_type == R_386_RELATIVE){
            uint32_t *slot = (uint32_t *)(base_segment + rel->r_offset);
            *slot += load_base;
        }
        else{
            printf("ELFLOAD: unsupported reloc type %x\n", r_type);
            return -1;
        }
    }

    return 0;
}

//returns entry address of elf file
void *load_elf_dynamic(void *file_data, uint32_t map_flags){
    if(!file_data){
        return 0;
    }
    elf_header_t *header = file_data;
    if(header->magic != ELF_SIG ||
       header->bits != ELF_BITS_32 ||
       header->endianness != ELF_ENDIAN_LITTLE ||
       header->type != ELF_TYPE_SHARED ||
       header->program_entry_size != sizeof(program_entry_t)){
        return 0;
    }
    program_entry_t *program_header = (program_entry_t *)((uint8_t *)file_data + header->program_header_offset);
    uint32_t program_header_count = header->program_entry_count;
    // mlog(MODULE_NAME, "PROGRAM ENTRIES: %d\n", MLOG_PRINT, program_header_count);
    uint32_t size_pages = 0;
    uint32_t limit = 0;
    int has_load = 0;
    program_entry_t *dyn_entry = 0;
    for(uint32_t i = 0; i < program_header_count; i++){
        program_entry_t *ph = &program_header[i];
        if(ph->type == PROG_ENT_LOAD){
            if(ph->fsize > ph->msize){
                return 0;
            }
            if(ph->data_offset > 0xffffffffu - ph->fsize){
                return 0;
            }
            if(ph->vaddr > 0xffffffffu - ph->msize){
                return 0;
            }
            limit = unsigned_max(limit, ph->vaddr + ph->msize);
            has_load = 1;
        }
        else if(ph->type == PROG_ENT_DYN){
            dyn_entry = ph;
        }
    }

    if(!has_load || limit == 0 || header->entry_offset >= limit){
        return 0;
    }
    if(limit > 0xffffffffu - (PAGE_SIZE_BYTES - 1)){
        return 0;
    }

    size_pages = (limit + PAGE_SIZE_BYTES - 1) / PAGE_SIZE_BYTES;

    void *base_segment = kmalloc(size_pages);
    if(!base_segment){
        return 0;
    }

    // Load all PT_LOAD segments before applying PT_DYNAMIC relocations
    for(uint32_t i = 0; i < program_header_count; i++){
        if(program_header[i].type == PROG_ENT_LOAD){
            base_segment = load_segment_dynamic(program_header[i], file_data, base_segment, map_flags);
        }
    }

    if(dyn_entry && apply_dynamic_relocations(dyn_entry, (const uint8_t *)file_data, (uint8_t *)base_segment, limit) != 0){
        kfree(base_segment);
        return 0;
    }

    return (uint8_t *)base_segment + header->entry_offset;
}

void load_segment_static(vfile_t *file, program_entry_t entry, uint32_t map_flags){
    (void)map_flags;
    // printf("entry type: %x, size in memory: %x, size in file: %x, vaddr: %x, Offset in file:%x\n", entry.type, entry.msize, entry.fsize, entry.vaddr, entry.data_offset);
    if(entry.type != PROG_ENT_LOAD || entry.msize == 0){
        return;
    }
    if(entry.fsize > entry.msize || entry.vaddr < 0x00400000u || entry.vaddr >= 0xc0000000u ||
       entry.msize > 0xc0000000u - entry.vaddr){
        return;
    }
    uint32_t page_off = entry.vaddr & (PAGE_SIZE_BYTES - 1);
    uint32_t base_vaddr = entry.vaddr & ~(PAGE_SIZE_BYTES - 1);
    uint32_t total_span = page_off + entry.msize;
    if(total_span < entry.msize || total_span > 0xffffffffu - (PAGE_SIZE_BYTES - 1)){
        return;
    }
    uint32_t size_pages = (total_span + PAGE_SIZE_BYTES - 1) / PAGE_SIZE_BYTES;
    uint32_t flags = PT_PRESENT | PT_USER | ((entry.flags & PROG_ENT_FLAGS_WRITE) ? PT_USER_RW : 0);

    for(uint32_t i = 0; i < size_pages; i++){
        uint32_t page_va = base_vaddr + i * PAGE_SIZE_BYTES;
        uint32_t existing_flags = get_pflags((void *)page_va);
        if(!(existing_flags & PT_PRESENT)){
            uint32_t frame = pm_alloc();
            if(!frame){
                return;
            }
            map((void *)page_va, (void *)frame, flags);
            memclr((char *)page_va, PAGE_SIZE_BYTES);
        }
        else if((existing_flags & flags) != flags){
            map((void *)page_va, (void *)get_paddr((void *)page_va), existing_flags | flags);
        }
    }
    if(entry.fsize > 0){
        fread(file, (void *)entry.vaddr, entry.data_offset, entry.fsize);
    }
    if(entry.msize > entry.fsize){
        memclr((char *)(entry.vaddr + entry.fsize), entry.msize - entry.fsize);
    }
}

//returns the entry point address to the loaded ELF file
void *load_elf(vfile_t *file, uint32_t map_flags){
    char *file_data = kmalloc(1);
    
    fread(file, file_data, 0, sizeof(elf_header_t));
    
    elf_header_t *header = file_data;
    
    if(header->magic != 0x464c457f || header->type == ELF_TYPE_CORE){
        kfree(file_data);
        return 0;
    }
    
    if(header->endianness == 2){
        kfree(file_data);
        return 0;
    }
    
#ifdef __i386__
    if(header->bits != ELF_BITS_32){
        kfree(file_data);
        return 0;
    }
#elifdef __x86_64__
    if(header->bits == 0 && header->bits > ELF_BITS_64){
        kfree(file_data);
        return 0;
    }
#endif
    
    uint32_t entry_count = header->program_entry_count;
    uint32_t entry_size = header->program_entry_size;
    
    program_entry_t *program_header = kmalloc((entry_count * entry_size + PAGE_SIZE_BYTES - 1)/PAGE_SIZE_BYTES);
    
    fread(file, program_header, header->program_header_offset, entry_count * entry_size);
    
    for(uint32_t i = 0; i < entry_count; i++){
        load_segment_static(file, program_header[i], map_flags);
    }
    
    // printf("Returning entry at %x\n", header->entry_offset);
    // printf("Code at entry offset: %x\n", *(uint32_t*)(header->entry_offset));
    
    return (void *)(header->entry_offset);
}