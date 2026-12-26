#include <stdint.h>
#include "modlib.h"
#include "fs_driver.h"
#include "../kernel/shared/string.h"
#include "../kernel/shared/spinlock.h"
#include "stdarg.h"
#define MODULE_NAME "KIFSM"

#define FAT32_EOC_MIN 0x0FFFFFF8
#define FAT32_EOC 0x0FFFFFFF

KOS_MAPI_FP api;

void init(KOS_MAPI_FP module_api, uint32_t api_version);

const uint32_t FAT_CACHE_SIZE_ENTRIES = 16384;
const uint32_t MAX_MOUNT_COUNT = 64;
fat_mount_t *fat32_mounts;

fileops_t fat32_fileops = {0};

uint32_t first_free_open_file_index = 0;
uint32_t open_file_cache_size;
fat_open_file_t **open_file_cache;

module_t module_data = {
    0,
    0xfae00001,
    MODULE_NAME,
    0,
    0,
    0,
};

uint32_t fat32_cache_open(fat_open_file_t *file){
    for(uint32_t i = first_free_open_file_index; i < open_file_cache_size; i++){
        if(open_file_cache[i]){
            continue;
        }
        first_free_open_file_index = i;
        open_file_cache[i] = file;
        return i;
    }
    //failed to add to list, realloc and try again.
    uint32_t used_pages = (open_file_cache_size * sizeof(fat_open_file_t *) + PAGE_SIZE_BYTES - 1)/PAGE_SIZE_BYTES;
    uint32_t new_pages = used_pages + 4;
    // api(MODULE_API_PRINT, MODULE_NAME, "Failed to add to list: Need pages: %d | Used pages: %d\n", new_pages, used_pages);
    fat_open_file_t **new_cache = malloc(api, new_pages);
    if(!new_cache){
        return -1;
    }
    for(uint32_t i = 0; i < new_pages * PAGE_SIZE_BYTES / sizeof(uint32_t); i++){
        new_cache[i] = 0;
    }
    
    // api(MODULE_API_PRINT, MODULE_NAME, "New cache size: %x\n", open_file_cache_size);
    if(open_file_cache){
        memcpy(open_file_cache, new_cache, open_file_cache_size * sizeof(fat_open_file_t **));
        free(api, open_file_cache);
    }
    open_file_cache_size = (new_pages * PAGE_SIZE_BYTES)/sizeof(fat_open_file_t **);
    open_file_cache = new_cache;
    
    return fat32_cache_open(file);
}

uint8_t fat32_check_valid(fat32_bpb_t *bpb){
    return bpb->signature == 0x28 || bpb->signature == 0x29;
}
uint8_t fat32_check_fsinfo(fsinfo_t *info){
    return (info->lead_sig == FAT32_FSINFO_LEAD_SIG && info->sig2 == FAT32_FSINFO_SIG2 && info->trail_sig == FAT32_FSINFO_TRAIL_SIG);
}

inline uint32_t translate_fat32_flags_to_vfile(uint32_t fat32_flags){
    return fat32_flags & 0x37;
}
inline uint32_t translate_vfile_flags_to_fat32(uint32_t vfile_flags){
    return vfile_flags & 0x3f;
}

/*
 * Sleeping mutex for FAT mount operations that may block on disk I/O.
 * Uses an IRQ-safe spinlock only to protect lock state and the waiter ring.
 */
static void fat_mutex_init(fat_mutex_t *mutex){
    spinlock_init(&mutex->guard);
    mutex->locked = 0;
    mutex->head = 0;
    mutex->tail = 0;
    mutex->count = 0;
}

static void fat_mutex_lock(fat_mutex_t *mutex){
    for(;;){
        uint32_t lock_flags = spinlock_acquire(&mutex->guard);
        if(!mutex->locked){
            mutex->locked = 1;
            spinlock_release(&mutex->guard, lock_flags);
            return;
        }
        if(mutex->count < FAT_MUTEX_MAX_WAITERS && !is_interrupt(api)){
            uint32_t cpid = api(MODULE_API_GET_CPID);
            mutex->waiters[mutex->tail] = cpid;
            mutex->tail = (mutex->tail + 1) % FAT_MUTEX_MAX_WAITERS;
            mutex->count++;
            // Block while holding guard so unlock cannot miss this waiter.
            api(MODULE_API_BLOCK_PID, cpid);
            spinlock_release(&mutex->guard, lock_flags);
            asm volatile("int $32" ::: "memory");
            // Ownership is transferred directly on wake (locked remains 1).
            return;
        }
        spinlock_release(&mutex->guard, lock_flags);
        if(!is_interrupt(api)){
            asm volatile("int $32" ::: "memory");
        }
    }
}

static void fat_mutex_unlock(fat_mutex_t *mutex){
    uint32_t next_pid = 0;
    uint8_t wake_next = 0;

    uint32_t lock_flags = spinlock_acquire(&mutex->guard);
    if(mutex->count > 0){
        next_pid = mutex->waiters[mutex->head];
        mutex->head = (mutex->head + 1) % FAT_MUTEX_MAX_WAITERS;
        mutex->count--;
        wake_next = 1;
        // Keep mutex->locked == 1 to hand ownership directly to next_pid.
    }
    else{
        mutex->locked = 0;
    }
    spinlock_release(&mutex->guard, lock_flags);

    if(wake_next){
        api(MODULE_API_UNBLOCK_PID, next_pid);
    }
}

/*
 * Computes the 64-bit byte offset on the backing device for a FAT32 cluster.
 */
static inline uint64_t fat32_cluster_to_offset(const fat_mount_t *mount, uint32_t cluster){
    uint64_t cluster_size = (uint64_t)mount->bpb->bytes_per_sector * mount->bpb->sectors_per_cluster;
    uint64_t data_start = (uint64_t)mount->data_start_sector * mount->bpb->bytes_per_sector;
    return data_start + ((uint64_t)(cluster - 2) * cluster_size);
}

/*
 * Flushes the dirty cached FAT window to every FAT copy on disk, clamped to
 * FAT1's byte size so writes never overrun past a FAT copy.
 * Caller must serialize access to mount.
 */
static void fat32_flush_fat_cache_unlocked(fat_mount_t *mount){
    if(!mount || !mount->bpb || !mount->mount_src || !mount->fat_cache || !mount->flags.cache_dirty){
        return;
    }
    uint32_t sector_bytes = mount->bpb->bytes_per_sector;
    uint64_t fat_bytes = (uint64_t)mount->bpb->sectors_per_fat * sector_bytes;
    uint64_t window_off = (uint64_t)mount->fat_cache_start * sizeof(uint32_t);
    uint64_t window_bytes = (uint64_t)mount->fat_cache_size * sizeof(uint32_t);
    if(window_off < fat_bytes && window_bytes > 0){
        if(window_bytes > fat_bytes - window_off){
            window_bytes = fat_bytes - window_off;
        }
        for(uint8_t f = 0; f < mount->bpb->fat_count; f++){
            uint64_t fat_copy_start = ((uint64_t)mount->fat_start_sector + (uint64_t)f * mount->bpb->sectors_per_fat) * sector_bytes;
            fwrite(api, mount->mount_src, (char *)mount->fat_cache, fat_copy_start + window_off, window_bytes);
        }
    }
    mount->flags.cache_dirty = 0;
}

/*
 * Flushes the single FAT sector containing entry index to every FAT copy on
 * disk, clamped to FAT1's byte size, and clears cache_dirty.
 * Caller must serialize access to mount.
 */
static void fat32_flush_fat_sector_unlocked(fat_mount_t *mount, uint32_t index){
    if(!mount || !mount->bpb || !mount->mount_src || !mount->fat_cache || !mount->flags.cache_dirty){
        return;
    }
    if(index < mount->fat_cache_start || index >= mount->fat_cache_start + mount->fat_cache_size){
        fat32_flush_fat_cache_unlocked(mount);
        return;
    }
    uint32_t sector_bytes = mount->bpb->bytes_per_sector;
    uint64_t fat_bytes = (uint64_t)mount->bpb->sectors_per_fat * sector_bytes;
    uint32_t local_byte_off = (index - mount->fat_cache_start) * sizeof(uint32_t);
    uint32_t local_sector_off = local_byte_off & ~(sector_bytes - 1u);
    uint64_t entry_sector_off = ((uint64_t)mount->fat_cache_start * sizeof(uint32_t)) + local_sector_off;
    if(entry_sector_off < fat_bytes){
        uint64_t write_len = sector_bytes;
        if(write_len > fat_bytes - entry_sector_off){
            write_len = fat_bytes - entry_sector_off;
        }
        for(uint8_t f = 0; f < mount->bpb->fat_count; f++){
            uint64_t fat_copy_start = ((uint64_t)mount->fat_start_sector + (uint64_t)f * mount->bpb->sectors_per_fat) * sector_bytes;
            fwrite(api, mount->mount_src, (char *)mount->fat_cache + local_sector_off, fat_copy_start + entry_sector_off, write_len);
        }
    }
    mount->flags.cache_dirty = 0;
}

/*
 * Writes updated free-cluster count and next-free hint back to the on-disk
 * FSInfo sector when dirty and valid. Caller must serialize access to mount.
 */
static void fat32_flush_fsinfo_unlocked(fat_mount_t *mount){
    if(!mount || !mount->bpb || !mount->mount_src || !mount->flags.fs_info_dirty){
        return;
    }
    uint16_t fsinfo_sector = mount->bpb->fsinfo_sector;
    if(fsinfo_sector == 0 || fsinfo_sector >= mount->bpb->reserved_sectors){
        mount->flags.fs_info_dirty = 0;
        return;
    }
    fsinfo_t *fsinfo = malloc(api, 1);
    if(!fsinfo){
        return;
    }
    uint64_t fsinfo_offset = (uint64_t)fsinfo_sector * mount->bpb->bytes_per_sector;
    fread(api, mount->mount_src, (char *)fsinfo, fsinfo_offset, sizeof(fsinfo_t));
    if(fat32_check_fsinfo(fsinfo)){
        fsinfo->last_free_cluster_count = mount->last_free_cluster_count;
        fsinfo->first_free_cluster = mount->fat_search_start;
        fwrite(api, mount->mount_src, (char *)fsinfo, fsinfo_offset, sizeof(fsinfo_t));
    }
    free(api, fsinfo);
    mount->flags.fs_info_dirty = 0;
}

/*
 * Loads the FAT cache window containing cluster entry index, flushing any
 * dirty window first and clamping reads to FAT1's byte size.
 */
void recache_fat32_table(uint32_t index, uint32_t size, uint32_t mount_index){
    (void)size;
    fat_mount_t *mount = &fat32_mounts[mount_index];
    if(!mount->bpb || !mount->mount_src){
        return;
    }
    uint32_t cache_bytes = FAT_CACHE_SIZE_ENTRIES * sizeof(uint32_t);
    uint8_t new_allocation = 0;
    if(!mount->fat_cache){
        new_allocation = 1;
        mount->fat_cache = malloc(api, (cache_bytes + PAGE_SIZE_BYTES - 1) / PAGE_SIZE_BYTES);
        if(!mount->fat_cache){
            mount->fat_cache_size = 0;
            return;
        }
    }

    if(!new_allocation && mount->flags.cache_dirty){
        fat32_flush_fat_cache_unlocked(mount);
    }

    // Clear the lower bits; FAT_CACHE_SIZE_ENTRIES should be a power of two.
    uint32_t min_fat_index = index & -FAT_CACHE_SIZE_ENTRIES;
    uint64_t fat_start = (uint64_t)mount->fat_start_sector * mount->bpb->bytes_per_sector;
    uint64_t fat_bytes = (uint64_t)mount->bpb->sectors_per_fat * mount->bpb->bytes_per_sector;
    uint64_t window_off = (uint64_t)min_fat_index * sizeof(uint32_t);

    mount->fat_cache_start = min_fat_index;
    mount->flags.cache_dirty = 0;
    if(window_off >= fat_bytes){
        memclr((char *)mount->fat_cache, cache_bytes);
        mount->fat_cache_size = 0;
        return;
    }

    uint64_t read_bytes = cache_bytes;
    if(read_bytes > fat_bytes - window_off){
        read_bytes = fat_bytes - window_off;
    }
    fread(api, mount->mount_src, (char *)mount->fat_cache, fat_start + window_off, read_bytes);
    if(read_bytes < cache_bytes){
        memclr((char *)mount->fat_cache + (uint32_t)read_bytes, cache_bytes - (uint32_t)read_bytes);
    }
    mount->fat_cache_size = (uint32_t)(read_bytes / sizeof(uint32_t));
}
//returns zero if OOB, returns 1 if in bounds
uint8_t fat32_check_bounds(uint32_t index, uint32_t mount_index){
    if(!fat32_mounts[mount_index].fat_cache_size){
        return 0;
    }
    uint32_t min_fat_index = fat32_mounts[mount_index].fat_cache_start;
    uint32_t max_fat_index = min_fat_index + fat32_mounts[mount_index].fat_cache_size;
    if(index < min_fat_index || index >= max_fat_index){
        return 0;
    }
    
    return 1;
}

/*
 * Updates FAT entry index to value, updates free-cluster tracking, and
 * immediately flushes the modified FAT sector (to all FAT copies) and FSInfo.
 */
void fat32_set_next_cluster(uint32_t index, uint32_t value, uint32_t mount_index){
    fat_mount_t *mount = &fat32_mounts[mount_index];
    if(!fat32_check_bounds(index, mount_index)){
        recache_fat32_table(index, FAT_CACHE_SIZE_ENTRIES, mount_index);
    }
    if(!fat32_check_bounds(index, mount_index)){
        return;
    }
    uint32_t min_fat_index = mount->fat_cache_start;
    uint32_t prev = mount->fat_cache[index - min_fat_index];
    mount->fat_cache[index - min_fat_index] = value;
    mount->flags.cache_dirty = 1;

    if(index >= 2){
        if(prev == 0 && value != 0){
            if(mount->last_free_cluster_count != 0xFFFFFFFFu && mount->last_free_cluster_count > 0){
                mount->last_free_cluster_count--;
            }
            if(mount->fat_search_start == index){
                mount->fat_search_start = index + 1;
            }
            mount->flags.fs_info_dirty = 1;
        }
        else if(prev != 0 && value == 0){
            if(mount->last_free_cluster_count != 0xFFFFFFFFu){
                mount->last_free_cluster_count++;
            }
            if(index < mount->fat_search_start){
                mount->fat_search_start = index;
            }
            mount->flags.fs_info_dirty = 1;
        }
    }

    // Write-through: persist dirty FAT sector to all FAT copies and sync FSInfo.
    fat32_flush_fat_sector_unlocked(mount, index);
    fat32_flush_fsinfo_unlocked(mount);
}

uint32_t fat32_get_next_cluster(uint32_t index, uint32_t mount_index){
    if(!fat32_check_bounds(index, mount_index)){
        recache_fat32_table(index, FAT_CACHE_SIZE_ENTRIES, mount_index);
    }
    if(!fat32_check_bounds(index, mount_index)){
        return FAT32_EOC;
    }
    uint32_t min_fat_index = fat32_mounts[mount_index].fat_cache_start;
    return fat32_mounts[mount_index].fat_cache[index - min_fat_index];
}

uint32_t fat32_get_free_cluster(uint32_t mount_index){
    fat_mount_t *mount = &fat32_mounts[mount_index];
    uint32_t sector_count = mount->bpb->sector_count - mount->bpb->reserved_sectors - (mount->bpb->fat_count * mount->bpb->sectors_per_fat);
    uint32_t entry_count = sector_count / mount->bpb->sectors_per_cluster;
    if(entry_count == 0){
        return 0;
    }
    uint32_t search_start = mount->fat_search_start;
    if(search_start < 2 || search_start >= entry_count + 2){
        search_start = 2;
    }
    for(uint32_t i = 0; i < entry_count; i++){
        uint32_t cluster = 2 + ((search_start - 2 + i) % entry_count);
        if(!fat32_get_next_cluster(cluster, mount_index)){
            mount->fat_search_start = cluster;
            return cluster;
        }
    }
    return 0;
}

uint32_t fat32_read_dirent(fat_dirent_t *dirent, char *buffer, uint32_t mount_index){
    uint32_t cluster = fat32_mounts[mount_index].bpb->root_dir_cluster;
    if(dirent && dirent->name[0] != 0){
        cluster = dirent->cluster_high << 16 | dirent->cluster_low;
    }
    fat_mount_t *mount = &(fat32_mounts[mount_index]);
    // api(MODULE_API_PRINT, MODULE_NAME, "Data Offset: %x\n", mount->data_start_sector * mount->bpb->bytes_per_sector);
    uint32_t cluster_number = 0;
    while(cluster < FAT32_EOC_MIN){
        // api(MODULE_API_PRINT, MODULE_NAME, "Cluster: %x\n", cluster);
        
        uint64_t cluster_offset_start = fat32_cluster_to_offset(mount, cluster);
        
        // api(MODULE_API_PRINT, MODULE_NAME, "Data Offset: %x\n", cluster_offset_start);
        // api(MODULE_API_PRINT, MODULE_NAME, "Mount_src->id: %d\n", mount->mount_src->id);
        
        fread(api, mount->mount_src, buffer + cluster_number * mount->bpb->sectors_per_cluster * mount->bpb->bytes_per_sector, cluster_offset_start, mount->bpb->bytes_per_sector * mount->bpb->sectors_per_cluster);
        // api(MODULE_API_PRINT, MODULE_NAME, "Mount_src->id: %s\n", mount->mount_src->id);
        
        cluster_number++;
        
        // api(MODULE_API_PRINT, MODULE_NAME, "Pre new cluster\n");
        cluster = fat32_get_next_cluster(cluster, mount_index);
    }
    return 0;
}

uint32_t fat32_build_filename_long(uint32_t start_index, char *filename, fat_dirent_t *dir_data, uint32_t entry_count){
    const uint32_t LFN_ENTRY_CHAR_COUNT = 13;
    const uint32_t LFN_MAX_ENTRY_NO = 19;
    if(!dir_data || !filename || start_index >= entry_count || dir_data[start_index].flags != FAT32_LONG_FILE_NAME){
        return start_index;
    }
    uint32_t index = start_index;
    while(index < entry_count && dir_data[index].flags == FAT32_LONG_FILE_NAME && dir_data[index].name[0] && (uint8_t)dir_data[index].name[0] != 0xe5){
        fat_lfn_t *lfn_ent = (fat_lfn_t *)&(dir_data[index]);
        uint32_t seq = lfn_ent->entry_no & 0x3fu; //Strip `last entry` flag
        if(seq == 0 || seq > LFN_MAX_ENTRY_NO){
            index++;
            continue;
        }
        uint32_t filename_index_start = (seq - 1u) * LFN_ENTRY_CHAR_COUNT;
        
        uint32_t i = 0;
        uint32_t j = 0;
        for(j = 0; j < sizeof(lfn_ent->name0)/sizeof(uint16_t); i++, j++){
            if(lfn_ent->name0[j] == 0xffff || lfn_ent->name0[j] == 0x0000) break;
            if(i + filename_index_start < 255u) filename[i + filename_index_start] = lfn_ent->name0[j];
        }
        for(j = 0; j < sizeof(lfn_ent->name1)/sizeof(uint16_t); i++, j++){
            if(lfn_ent->name1[j] == 0xffff || lfn_ent->name1[j] == 0x0000) break;
            if(i + filename_index_start < 255u) filename[i + filename_index_start] = lfn_ent->name1[j];
        }
        for(j = 0; j < sizeof(lfn_ent->name2)/sizeof(uint16_t); i++, j++){
            if(lfn_ent->name2[j] == 0xffff || lfn_ent->name2[j] == 0x0000) break;
            if(i + filename_index_start < 255u) filename[i + filename_index_start] = lfn_ent->name2[j];
        }
        index++;
    }
    filename[255] = 0;
    return index;
}

/*
 * Converts an ASCII character to uppercase for case-insensitive FAT32 comparisons.
 */
static char fat32_to_upper(char c){
    if(c >= 'a' && c <= 'z'){
        return c - ('a' - 'A');
    }
    return c;
}

/*
 * Compares two ASCII strings without case sensitivity.
 * Returns 0 when equal, non-zero otherwise.
 */
static int fat32_stricmp(const char *a, const char *b){
    while(*a && fat32_to_upper(*a) == fat32_to_upper(*b)){
        a++;
        b++;
    }
    return fat32_to_upper(*a) - fat32_to_upper(*b);
}

/*
 * Returns 1 if c is allowed in an uppercase FAT32 8.3 short filename.
 */
static uint8_t fat32_is_valid_sfn_char(char c){
    if((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')){
        return 1;
    }
    const char *special = "$%'-_@~`!(){}^#&";
    for(uint32_t i = 0; special[i]; i++){
        if(c == special[i]){
            return 1;
        }
    }
    return 0;
}

/*
 * Validates that name fits strictly in uppercase FAT32 8.3 format and writes
 * the 11-byte space-padded short name into out_sfn.
 * Returns 1 on success, 0 if an LFN entry is required.
 */
static uint8_t fat32_try_build_sfn(const char *name, char out_sfn[11]){
    for(uint32_t i = 0; i < 11; i++){
        out_sfn[i] = ' ';
    }
    if(!name || name[0] == 0){
        return 0;
    }

    uint32_t pos = 0;
    uint32_t base_len = 0;
    while(name[pos] && name[pos] != '.'){
        if(base_len >= 8 || !fat32_is_valid_sfn_char(name[pos])){
            return 0;
        }
        out_sfn[base_len++] = name[pos++];
    }
    if(base_len == 0){
        return 0;
    }

    if(name[pos] == '.'){
        pos++;
        uint32_t ext_len = 0;
        while(name[pos]){
            if(ext_len >= 3 || !fat32_is_valid_sfn_char(name[pos])){
                return 0;
            }
            out_sfn[8 + ext_len++] = name[pos++];
        }
        if(ext_len == 0){
            return 0;
        }
    }

    return 1;
}

/*
 * Decodes an 11-byte FAT32 8.3 directory entry name into a null-terminated
 * string, trimming trailing spaces and omitting the dot for empty extensions.
 */
void fat32_copy_short_filename(uint32_t index, char *filename, fat_dirent_t *dir_data){
    uint32_t base_len = 8;
    while(base_len > 0 && (dir_data[index].name[base_len - 1] == ' ' || dir_data[index].name[base_len - 1] == 0)){
        base_len--;
    }

    uint32_t out = 0;
    for(uint32_t i = 0; i < base_len; i++){
        filename[out++] = dir_data[index].name[i];
    }

    uint32_t ext_len = 3;
    while(ext_len > 0 && (dir_data[index].name[8 + ext_len - 1] == ' ' || dir_data[index].name[8 + ext_len - 1] == 0)){
        ext_len--;
    }
    if(ext_len > 0){
        filename[out++] = '.';
        for(uint32_t i = 0; i < ext_len; i++){
            filename[out++] = dir_data[index].name[8 + i];
        }
    }
    filename[out] = 0;
}

fat_dirent_t *fat32_search_dir(char *path, fat_dirent_t *dir_data, uint32_t entry_count, uint32_t *dirent_index){
    if(!path || !dir_data || !dirent_index){
        return 0;
    }
    uint32_t i = 0;
    while(i < entry_count && dir_data[i].name[0]){
        if((uint8_t)dir_data[i].name[0] == 0xe5){
            i++;
            continue;
        }
        char filename[256] = {0};
        if(dir_data[i].flags == FAT32_LONG_FILE_NAME){
            i = fat32_build_filename_long(i, filename, dir_data, entry_count);
            if(i >= entry_count || !dir_data[i].name[0]){
                break;
            }
            if((uint8_t)dir_data[i].name[0] == 0xe5){
                i++;
                continue;
            }
        }
        else{
            fat32_copy_short_filename(i, filename, dir_data);
        }
        // api(MODULE_API_PRINT, MODULE_NAME, "filename: %s\n", filename);
        if(!strcmp(path, filename)){
            // api(MODULE_API_PRINT, MODULE_NAME, "Found file: %s | Short: %s\n", filename, dir_data[i].name);
            *dirent_index = i;
            return &dir_data[i];
        }
        i++;
    }
    return 0;
}

static fat_dirent_t *fat32_read_dir_chain(uint32_t start_cluster, uint32_t mount_index, uint32_t *out_clusters);

/*
 * Resolves a FAT32 path relative to parent, starting traversal from
 * parent->private->first_cluster when available (or root_dir_cluster otherwise).
 * Returns a newly allocated fat_open_file_t on success, or NULL if not found.
 */
fat_open_file_t *resolve_path(char *path, vfile_t *parent){
    const uint32_t MAX_TOKENS = PAGE_SIZE_BYTES/4;
    //resolve path and get cluster
    if(!parent || parent->id >= MAX_MOUNT_COUNT || !fat32_mounts[parent->id].bpb){
        return 0;
    }
    if(!path || path[0] == 0){
        // api(MODULE_API_PRINT, MODULE_NAME, "Parent name: %s\n", parent->name);
        return 0;
    }
    fat_mount_t const *mount = &fat32_mounts[parent->id];
    uint32_t initial_cluster = mount->bpb->root_dir_cluster;
    if(parent->private){
        fat_open_file_t *parent_of = (fat_open_file_t *)parent->private;
        if(parent_of->first_cluster >= 2 && parent_of->first_cluster < FAT32_EOC_MIN){
            initial_cluster = parent_of->first_cluster;
        }
        else if(parent_of->dirent_cluster != 0){
            // Empty subdirectory with no allocated cluster cannot contain children.
            return 0;
        }
    }

    uint32_t path_index = 0;
    // api(MODULE_API_PRINT, MODULE_NAME, "Path: %s\n", pathname);
    
    char *pathname_buf = malloc(api, 1);
    if(!pathname_buf){
        return 0;
    }
    strcpy(path, pathname_buf);
    char *pathname = pathname_buf;
    if(pathname[0] == '/') pathname++;
    // Strip a single trailing '/' so directory paths resolve without an empty token.
    uint32_t pathname_len = strlen(pathname);
    if(pathname_len > 0 && pathname[pathname_len - 1] == '/'){
        pathname[pathname_len - 1] = 0;
    }
    char **path_tokens = malloc(api, 1);
    if(!path_tokens){
        free(api, pathname_buf);
        return 0;
    }
    uint32_t pathname_entries = 0;
    char *pathtok = pathname;
    char *i = pathname;
    
    uint8_t err_in_search = 0;
    while (*i != '\0') {
        if (*i == '/') {
            *i = '\0';
            if (pathname_entries < MAX_TOKENS) {
                path_tokens[pathname_entries++] = pathtok;
            }
            pathtok = i + 1;
        }
        i++;
    }
    if (pathname_entries < MAX_TOKENS) {
        path_tokens[pathname_entries++] = pathtok;
    }
    fat_dirent_t parent_dir = {0};
    uint32_t dirent_index = 0;
    uint32_t search_cluster = initial_cluster;
    uint32_t found_dir_cluster = initial_cluster;
    uint32_t cluster_size_bytes = mount->bpb->sectors_per_cluster * mount->bpb->bytes_per_sector;
    for(uint32_t i = 0; i < pathname_entries; i++){
        if(search_cluster < 2 || search_cluster >= FAT32_EOC_MIN){
            err_in_search = 1;
            break;
        }
        // Size dir_data to the actual directory cluster chain length.
        uint32_t cluster_count = 0;
        fat_dirent_t *dir_data = fat32_read_dir_chain(search_cluster, parent->id, &cluster_count);
        if(!dir_data || cluster_count == 0){
            if(dir_data){
                free(api, dir_data);
            }
            err_in_search = 1;
            break;
        }
        uint32_t entry_count = (cluster_count * cluster_size_bytes) / sizeof(fat_dirent_t);
        fat_dirent_t *result = fat32_search_dir(path_tokens[i], dir_data, entry_count, &dirent_index);
        
        if(!result){
            free(api, dir_data);
            err_in_search = 1;
            break;
        }
        found_dir_cluster = search_cluster;
        parent_dir = *result;
        search_cluster = ((uint32_t)parent_dir.cluster_high << 16) | parent_dir.cluster_low;
        free(api, dir_data);
    }
    //check if a reference is open
    //return reference
    free(api, pathname_buf);
    free(api, path_tokens);
    if(err_in_search){
        return 0;
    }
    fat_open_file_t *returnable = malloc(api, 1);
    if(!returnable){
        return 0;
    }
    uint32_t path_length = strlen(path);
    uint32_t copy_count = path_length >= 100 ? 100 : path_length;
    memcpy(path, returnable->filename, copy_count);
    
    returnable->first_cluster = ((uint32_t)parent_dir.cluster_high << 16) | parent_dir.cluster_low;
    returnable->dirent_cluster = found_dir_cluster;
    returnable->dirent_offset = dirent_index;
    returnable->file_flags = parent_dir.flags;
    returnable->mount_index = parent->id;
    returnable->size_bytes = parent_dir.size;
    returnable->size_clusters = (parent_dir.size + cluster_size_bytes - 1)/cluster_size_bytes;
    
    //construct fat_open_file_t *and retur
    // puts(api, MODULE_NAME, "Returning!\n");
    return returnable;
}

vfile_t *fat32_open(char *path, vfile_t *parent){
    // puts(api, MODULE_NAME, "Called!\n");
    // api(MODULE_API_PRINT, MODULE_NAME, "Path to open: %s\n", path);
    fat_open_file_t *file = resolve_path(path, parent);
    if(!file){
        if(path && !path[0]){
            if(!parent || parent->id >= MAX_MOUNT_COUNT || !fat32_mounts[parent->id].bpb){
                return 0;
            }
            file = malloc(api, 1);
            if(!file){
                return 0;
            }
            if(parent->private){
                // Keep the parent directory's cluster and metadata instead of resetting to root.
                memcpy((char *)parent->private, (char *)file, sizeof(fat_open_file_t));
                file->refcount = 1;
            }
            else{
                file->file_flags = parent->flags;
                file->dirent_cluster = 0;
                file->dirent_offset = 0;
                strcpy(parent->name, file->filename);
                file->mount_index = parent->id;
                fat_mount_t mount = fat32_mounts[parent->id];
                file->refcount = 1;
                file->first_cluster = mount.bpb->root_dir_cluster;
                file->size_clusters = -1;
                file->size_bytes = 0;
            }
        }else{
            puts(api, MODULE_NAME, "Error: File not found\n");
            return 0;
        }
    }
    vfile_t *to_return = malloc(api, 1);
    to_return->fileops = &fat32_fileops;
    to_return->flags = translate_fat32_flags_to_vfile(file->file_flags);
    to_return->id = file->mount_index;
    //cache entry
    
    uint32_t cache_index = fat32_cache_open(file);
    
    if(cache_index == -1){
        free(api, to_return);
        free(api, file);
        return 0;
    }
    to_return->offset = cache_index;
    
    to_return->private = file;
    to_return->block_size_bytes = 0;
    to_return->refcount = 1;
    to_return->size = file->size_bytes;
    memclr(to_return->name, sizeof(to_return->name));
    uint32_t name_len = strlen(file->filename);
    if(name_len >= sizeof(to_return->name)){
        name_len = sizeof(to_return->name) - 1;
    }
    memcpy(file->filename, to_return->name, name_len);
    to_return->name[name_len] = 0;
    // api(MODULE_API_PRINT, MODULE_NAME, "to return: %x\n", to_return);
    return to_return;
}

uint8_t lfn_checksum(const uint8_t sfn[11])
{
    uint8_t sum = 0;

    for (int i = 0; i < 11; i++)
        sum = ((sum & 1) ? 0x80 : 0) + (sum >> 1) + sfn[i];

    return sum;
}

vfile_t *fat32_create(vfile_t *parent, char *path, FS_FILE_FLAGS flags){
    fat_mount_t *mount = &fat32_mounts[parent->id];
    
    uint32_t cluster_size_bytes = (mount->bpb->bytes_per_sector * mount->bpb->sectors_per_cluster);
    
    if(path[0] == 0){
        return 0;
    }
    //normally use ceiling division in the form of (n + x - 1)/x, but as i need to allocate space
    //for n + 1 bytes, the -1 cancels out
    char *trunc_path = malloc(api, (strlen(path) + PAGE_SIZE_BYTES )/PAGE_SIZE_BYTES);
    
    if(!trunc_path){
        return 0;
    }
    
    if(path[0] == '/') path++; //remove preceding '/'
    strcpy(path, trunc_path);
    char *file_to_create = trunc_path + strlen(trunc_path) - 1;
    if(file_to_create[0] == '/') file_to_create[0] = 0; //remove following '/' when creating dirs.
    
    while(*file_to_create != '/' && file_to_create > trunc_path){
        file_to_create--;
    }
    if(file_to_create[0] == '/'){
        //split string at '/' and set ptr to next char
        file_to_create[0] = 0;
        file_to_create++;
    }
    
    vfile_t *parent_dir = parent;
    if(file_to_create != trunc_path){
        //if the file to create is not the entire path that has been passed, try and find the proper directory
        parent_dir = fat32_open(trunc_path, parent);
    }
    if(!parent_dir){
        api(MODULE_API_PRINT, MODULE_NAME, "Failed to create file: Could not find parent dir %s\n", trunc_path);
        free(api, trunc_path);
        return 0;
    }
    
    uint32_t filename_len = strlen(file_to_create);
    /*if(file_to_create == trunc_path)
    then trunc_path is the file to create, and parent is the correct parent directory
    */
    const uint32_t CHARS_PER_LFN = 13;
    uint32_t lfn_count = (filename_len + CHARS_PER_LFN - 1) / CHARS_PER_LFN;
    
    uint32_t cluster_count = 0;
    fat_open_file_t *parent_dir_of = parent_dir->private;
    if(!parent_dir_of){
        free(api, trunc_path);
        return 0;
    }
    uint32_t cluster = parent_dir_of->first_cluster;
    uint32_t last_cluster = 0;
    fat_dirent_t *buffer = 0;
    if(cluster == 0){
        cluster = fat32_get_free_cluster(parent->id);
        last_cluster = cluster;
        if(!cluster){
            free(api, trunc_path);
            return 0;
        }
        fat32_set_next_cluster(cluster, FAT32_EOC, parent->id);
        cluster_count = 1;
        
        buffer = malloc(api, (cluster_size_bytes + PAGE_SIZE_BYTES - 1)/PAGE_SIZE_BYTES);
        if(!buffer){
            free(api, trunc_path);
            return 0;
        }
        for(uint32_t i = 0; i < cluster_size_bytes / sizeof(uint32_t); i++){
            ((uint32_t *)buffer)[i] = 0;
        }
    }
    else{
        while(cluster < FAT32_EOC_MIN){
            cluster_count++;
            last_cluster = cluster;
            cluster = fat32_get_next_cluster(cluster, parent->id);
        }
        buffer = malloc(api, ((cluster_size_bytes * cluster_count) + PAGE_SIZE_BYTES - 1)/PAGE_SIZE_BYTES);
        if(!buffer){
            free(api, trunc_path);
            return 0;
        }
        fat32_read(parent_dir, buffer, 0, cluster_count * cluster_size_bytes);
    }
    uint32_t dir_entry_count = (cluster_size_bytes * cluster_count) / sizeof(fat_dirent_t);
    char sfn_name[11];
    uint8_t needs_lfn = !fat32_try_build_sfn(file_to_create, sfn_name);
    for(uint32_t i = 0; i < dir_entry_count && buffer[i].name[0]; i++){
        if((uint8_t)buffer[i].name[0] == 0xe5){
            continue;
        }
        char existing_name[256] = {0};
        if(buffer[i].flags == FAT32_LONG_FILE_NAME){
            i = fat32_build_filename_long(i, existing_name, buffer, dir_entry_count);
            if(i >= dir_entry_count || !buffer[i].name[0]){
                break;
            }
            if((uint8_t)buffer[i].name[0] == 0xe5){
                continue;
            }
        }
        else{
            fat32_copy_short_filename(i, existing_name, buffer);
        }
        if(!strcmp(file_to_create, existing_name)){
            api(MODULE_API_PRINT, MODULE_NAME, "Failed to create file: %s already exists\n", file_to_create);
            free(api, buffer);
            free(api, trunc_path);
            return 0;
        }
        if(!fat32_stricmp(file_to_create, existing_name)){
            // Same name with different case: preserve it via an LFN entry.
            needs_lfn = 1;
        }
    }

    if(!needs_lfn){
        lfn_count = 0;
    }
    uint32_t total_dirents = lfn_count + 1; //account for the dirent

    uint32_t found = 0;
    uint32_t free_index = (uint32_t)-1;
    char short_filename[11];
    for(uint32_t i = 0; i < 11; i++){
        short_filename[i] = ' ';
    }
    uint32_t short_filename_matches = 0;
    for(uint32_t i = 0; i < dir_entry_count; i++){
        found = 1;
        for(uint32_t j = 0; j < total_dirents; j++){
            if(i+j >= dir_entry_count){
                found = 0;
                break;
            }
            if(buffer[i+j].name[0] == 0){
                break;
            }
            if((uint8_t)buffer[i+j].name[0] != 0xe5){
                found = 0;
                i += j;
                break;
            }
        }
        if(buffer[i].name[0] == 0){
            found = 1;
            free_index = i;
            break;
        }
        if(buffer[i].name[0] == file_to_create[0]){
            short_filename_matches++;
        }
        if(found == 0){
            continue;
        }
        if(i < free_index){
            free_index = i;
        }
    }
    
    if(!found ||(free_index + total_dirents) > dir_entry_count){
        uint32_t new_cluster = fat32_get_free_cluster(parent->id);
        if(!new_cluster){
            free(api, buffer);
            free(api, trunc_path);
            return 0;
        }
        fat32_set_next_cluster(new_cluster, FAT32_EOC, parent->id);
        fat32_set_next_cluster(last_cluster, new_cluster, parent->id);
        void *old_buffer = buffer;
        buffer = malloc(api, ((cluster_count + 1) * cluster_size_bytes + PAGE_SIZE_BYTES - 1)/PAGE_SIZE_BYTES);
        if(!buffer){
            free(api, old_buffer);
            free(api, trunc_path);
            return 0;
        }
        memcpy(old_buffer, buffer, cluster_count * cluster_size_bytes);
        memclr((char *)buffer + cluster_count * cluster_size_bytes, cluster_size_bytes);
        cluster_count++;
        if(!found){
            free_index = dir_entry_count;
        }
        dir_entry_count += cluster_size_bytes/sizeof(fat_dirent_t);
        free(api, old_buffer);
    }
    
    fat_dirent_t *dirents_to_write = malloc(api, (total_dirents * sizeof(fat_dirent_t) + PAGE_SIZE_BYTES - 1)/PAGE_SIZE_BYTES);
    uint32_t name_pos = 0;

    if(needs_lfn){
        short_filename[0] = file_to_create[0];
        short_filename[1] = '~';
        //cannot fit in 6 digits, cannot make sfn
        //(why are there 100,000 files with the same sfn in the same directory???)
        if(short_filename_matches > 999999){
            free(api, buffer);
            free(api, trunc_path);
            free(api, dirents_to_write);
            return 0;
        }
        char num_buf[12] = {0};
        itoa(short_filename_matches, num_buf, 10);
        uint32_t num_len = strlen(num_buf);
        if(num_len > 6){
            num_len = 6;
        }
        memcpy(num_buf, short_filename + 2, num_len);

        uint32_t ext_index = 0;
        while(ext_index < filename_len && file_to_create[ext_index] != '.'){
            ext_index++;
        }
        if(ext_index < filename_len){
            ext_index++;
            for(uint32_t k = 0; k < 3 && file_to_create[ext_index + k]; k++){
                short_filename[8 + k] = file_to_create[ext_index + k];
            }
        }
    }
    else{
        memcpy(sfn_name, short_filename, 11);
    }
    uint32_t checksum = lfn_checksum((const uint8_t *)short_filename);
    
    for(int i = 0; i < total_dirents; i++){
        if(i == total_dirents - 1){
            //the *real* dirent
            fat_dirent_t *dirent = &dirents_to_write[i];
            *dirent = (fat_dirent_t){0};

            memcpy(short_filename, dirent->name, 11);
            
            dirent->flags = flags & 0x2f;
            dirent->size = 0;
            dirent->cluster_high = 0;
            dirent->cluster_low = 0;
            break;
        }
        fat_lfn_t *lfn_ent = (fat_lfn_t*)(&dirents_to_write[i]);
        *lfn_ent = (fat_lfn_t){0};
        for(uint32_t j = 0; j < 5 && file_to_create[name_pos]; j++){
            lfn_ent->name0[j] = file_to_create[name_pos++];
        }
        for(uint32_t j = 0; j < 6 && file_to_create[name_pos]; j++){
            lfn_ent->name1[j] = file_to_create[name_pos++];
        }
        for(uint32_t j = 0; j < 2 && file_to_create[name_pos]; j++){
            lfn_ent->name2[j] = file_to_create[name_pos++];
        }
        lfn_ent->entry_no = i + 1;
        lfn_ent->checksum = checksum;
        lfn_ent->attribute = 0xf;
        if(i == total_dirents - 2){
            lfn_ent->entry_no |= 0x40;
        }
    }
    for(uint32_t i = 0; i < total_dirents; i++){
        if(i == total_dirents - 1){
            //write final dirent
            buffer[i + free_index] = dirents_to_write[total_dirents - 1];
            break;
        }
        buffer[i + free_index] = dirents_to_write[total_dirents - 2 - i];
    }
    fat32_write(parent_dir, buffer, 0, cluster_size_bytes * cluster_count);
    
    free(api, trunc_path);
    free(api, buffer);
    free(api, dirents_to_write);
    
    return fat32_open(path, parent);
}

/*
 * Reads an entire FAT32 directory cluster chain into a newly allocated buffer.
 * Writes the cluster count to *out_clusters. Returns NULL on error or empty chain.
 */
static fat_dirent_t *fat32_read_dir_chain(uint32_t start_cluster, uint32_t mount_index, uint32_t *out_clusters){
    fat_mount_t *mount = &fat32_mounts[mount_index];
    uint32_t cluster_size_bytes = mount->bpb->bytes_per_sector * mount->bpb->sectors_per_cluster;
    uint32_t cluster_count = 0;
    uint32_t cluster = start_cluster;
    while(cluster >= 2 && cluster < FAT32_EOC_MIN){
        cluster_count++;
        cluster = fat32_get_next_cluster(cluster, mount_index);
    }
    if(cluster_count == 0){
        *out_clusters = 0;
        return 0;
    }
    uint32_t total_bytes = cluster_count * cluster_size_bytes;
    fat_dirent_t *buffer = malloc(api, (total_bytes + PAGE_SIZE_BYTES - 1) / PAGE_SIZE_BYTES);
    if(!buffer){
        *out_clusters = 0;
        return 0;
    }
    cluster = start_cluster;
    uint32_t idx = 0;
    while(cluster >= 2 && cluster < FAT32_EOC_MIN && idx < cluster_count){
        uint64_t read_offset = fat32_cluster_to_offset(mount, cluster);
        fread(api, mount->mount_src, (char *)buffer + idx * cluster_size_bytes, read_offset, cluster_size_bytes);
        cluster = fat32_get_next_cluster(cluster, mount_index);
        idx++;
    }
    *out_clusters = cluster_count;
    return buffer;
}

/*
 * Counts active entries in a FAT32 directory cluster chain, matching
 * fat32_readdir() filtering: skips deleted (0xE5), LFN, volume ID, "." and
 * ".." entries. Returns the active entry count, or 0 on error/empty chain.
 */
static uint32_t fat32_count_dir_entries(uint32_t start_cluster, uint32_t mount_index){
    if(mount_index >= MAX_MOUNT_COUNT || !fat32_mounts[mount_index].bpb){
        return 0;
    }
    uint32_t cluster_count = 0;
    fat_dirent_t *dir_data = fat32_read_dir_chain(start_cluster, mount_index, &cluster_count);
    if(!dir_data){
        return 0;
    }

    fat_mount_t *mount = &fat32_mounts[mount_index];
    uint32_t cluster_size_bytes = mount->bpb->bytes_per_sector * mount->bpb->sectors_per_cluster;
    uint32_t entry_count = (cluster_count * cluster_size_bytes) / sizeof(fat_dirent_t);
    uint32_t active = 0;

    for(uint32_t i = 0; i < entry_count; i++){
        if(dir_data[i].name[0] == 0){
            break;
        }
        if((uint8_t)dir_data[i].name[0] == 0xe5 ||
           dir_data[i].flags == FAT32_LONG_FILE_NAME ||
           dir_data[i].flags == FAT32_VOLUME_ID){
            continue;
        }

        char entry_name[256] = {0};
        fat32_copy_short_filename(i, entry_name, dir_data);
        if(!strcmp(entry_name, ".") || !strcmp(entry_name, "..")){
            continue;
        }

        active++;
    }

    free(api, dir_data);
    return active;
}

/*
 * Populates out with metadata for an open FAT32 file or directory. For
 * directories, out->size is the count of active entries (excluding ".", "..",
 * deleted, LFN, and volume ID entries); for regular files, it is byte size.
 * Returns 0 on success, -1 on error.
 */
int fat32_stat(vfile_t *file, dirent_t *out){
    if(!file || !out || !file->private){
        return -1;
    }
    fat_open_file_t *open_file = (fat_open_file_t *)file->private;
    memclr((char *)out, sizeof(dirent_t));

    const char *src_name = open_file->filename[0] ? open_file->filename : file->name;
    uint32_t max_src = open_file->filename[0] ? (sizeof(open_file->filename) - 1) : (sizeof(file->name) - 1);
    uint32_t len = 0;
    while(len < max_src && len < sizeof(out->name) - 1 && src_name[len]){
        out->name[len] = src_name[len];
        len++;
    }
    out->name[len] = 0;

    if(open_file->dirent_cluster == 0){
        out->flags = FS_FILE_IS_DIR | FS_FILE_MOUNT;
    }
    else{
        out->flags = translate_fat32_flags_to_vfile(open_file->file_flags);
    }

    uint8_t is_dir = (open_file->dirent_cluster == 0) ||
                     (file->flags & (FS_FILE_IS_DIR | FS_FILE_MOUNT)) ||
                     (open_file->file_flags & FAT32_DIRECTORY);
    if(is_dir){
        if(open_file->mount_index < MAX_MOUNT_COUNT && fat32_mounts[open_file->mount_index].bpb){
            fat_mount_t *mount = &fat32_mounts[open_file->mount_index];
            uint32_t start_cluster = open_file->first_cluster ? open_file->first_cluster : mount->bpb->root_dir_cluster;
            out->size = fat32_count_dir_entries(start_cluster, open_file->mount_index);
        }
        else{
            out->size = 0;
        }
    }
    else{
        out->size = open_file->size_bytes;
    }

    out->permissions = file->permissions;
    out->owner_uid = file->owner_uid;
    out->owner_gid = file->owner_gid;
    return 0;
}

/*
 * Reads up to count directory entries from a FAT32 directory starting at valid
 * entry index offset. Decodes both LFN and 8.3 short entries, skips "." and
 * "..", and sets size to active entry count for child directories.
 * Returns the number of entries written to buffer, or -1 on error.
 */
int fat32_readdir(vfile_t *file, dirent_t *buffer, uint32_t offset, uint32_t count){
    if(!file || !buffer || !file->private){
        return -1;
    }
    fat_open_file_t *open_file = (fat_open_file_t *)file->private;
    if(!(file->flags & (FS_FILE_IS_DIR | FS_FILE_MOUNT)) &&
       !(open_file->file_flags & FAT32_DIRECTORY) &&
       open_file->dirent_cluster != 0){
        return -1;
    }
    if(count == 0){
        return 0;
    }

    uint32_t mount_index = open_file->mount_index;
    fat_mount_t *mount = &fat32_mounts[mount_index];
    if(!mount->bpb){
        return -1;
    }
    uint32_t start_cluster = open_file->first_cluster ? open_file->first_cluster : mount->bpb->root_dir_cluster;
    uint32_t cluster_count = 0;
    fat_dirent_t *dir_data = fat32_read_dir_chain(start_cluster, mount_index, &cluster_count);
    if(!dir_data){
        return 0;
    }

    uint32_t cluster_size_bytes = mount->bpb->bytes_per_sector * mount->bpb->sectors_per_cluster;
    uint32_t entry_count = (cluster_count * cluster_size_bytes) / sizeof(fat_dirent_t);
    uint32_t seen = 0;
    uint32_t written = 0;

    for(uint32_t i = 0; i < entry_count && written < count; i++){
        if(dir_data[i].name[0] == 0){
            break;
        }
        if((uint8_t)dir_data[i].name[0] == 0xe5){
            continue;
        }

        char entry_name[256] = {0};
        if(dir_data[i].flags == FAT32_LONG_FILE_NAME){
            i = fat32_build_filename_long(i, entry_name, dir_data, entry_count);
            if(i >= entry_count || dir_data[i].name[0] == 0){
                break;
            }
            if((uint8_t)dir_data[i].name[0] == 0xe5){
                continue;
            }
        }
        else{
            fat32_copy_short_filename(i, entry_name, dir_data);
        }

        if(dir_data[i].flags == FAT32_VOLUME_ID){
            continue;
        }
        if(!strcmp(entry_name, ".") || !strcmp(entry_name, "..")){
            continue;
        }

        if(seen < offset){
            seen++;
            continue;
        }
        seen++;

        dirent_t *dst = &buffer[written];
        memclr((char *)dst, sizeof(dirent_t));
        uint32_t len = strlen(entry_name);
        if(len >= sizeof(dst->name)){
            len = sizeof(dst->name) - 1;
        }
        memcpy(entry_name, dst->name, len);
        dst->name[len] = 0;
        if(dir_data[i].flags & FAT32_DIRECTORY){
            uint32_t child_cluster = ((uint32_t)dir_data[i].cluster_high << 16) | dir_data[i].cluster_low;
            dst->size = (child_cluster >= 2 && child_cluster < FAT32_EOC_MIN)
                ? fat32_count_dir_entries(child_cluster, mount_index)
                : 0;
        }
        else{
            dst->size = dir_data[i].size;
        }
        dst->flags = translate_fat32_flags_to_vfile(dir_data[i].flags);
        dst->permissions = 0;
        dst->owner_uid = 0;
        dst->owner_gid = 0;
        written++;
    }

    free(api, dir_data);
    return (int)written;
}

/*
 * Deletes a file or empty directory inside a FAT32 directory.
 * Marks the directory entry and any preceding LFN entries as 0xE5, writes the
 * directory back, and frees the entry's FAT cluster chain.
 * Returns 0 on success, -1 on error.
 */
int fat32_delete(vfile_t *file, char *child){
    if(!file || !child || !child[0] || !file->private){
        return -1;
    }

    char *copy = malloc(api, (strlen(child) + PAGE_SIZE_BYTES) / PAGE_SIZE_BYTES);
    if(!copy){
        return -1;
    }
    char *rel = child;
    if(rel[0] == '/'){
        rel++;
    }
    strcpy(rel, copy);
    uint32_t copy_len = strlen(copy);
    if(copy_len > 0 && copy[copy_len - 1] == '/'){
        copy[copy_len - 1] = 0;
    }
    if(!copy[0]){
        free(api, copy);
        return -1;
    }

    char *leaf = copy + strlen(copy) - 1;
    while(leaf > copy && *leaf != '/'){
        leaf--;
    }
    vfile_t *parent_dir = file;
    if(*leaf == '/'){
        *leaf = 0;
        leaf++;
        parent_dir = fat32_open(copy, file);
        if(!parent_dir || !parent_dir->private){
            free(api, copy);
            return -1;
        }
    }

    if(!strcmp(leaf, ".") || !strcmp(leaf, "..")){
        free(api, copy);
        return -1;
    }

    fat_open_file_t *parent_of = (fat_open_file_t *)parent_dir->private;
    uint32_t mount_index = parent_of->mount_index;
    fat_mount_t *mount = &fat32_mounts[mount_index];
    if(!mount->bpb){
        free(api, copy);
        return -1;
    }
    uint32_t cluster_size_bytes = mount->bpb->bytes_per_sector * mount->bpb->sectors_per_cluster;
    uint32_t start_cluster = parent_of->first_cluster ? parent_of->first_cluster : mount->bpb->root_dir_cluster;

    uint32_t cluster_count = 0;
    fat_dirent_t *dir_data = fat32_read_dir_chain(start_cluster, mount_index, &cluster_count);
    if(!dir_data){
        free(api, copy);
        return -1;
    }

    uint32_t entry_count = (cluster_count * cluster_size_bytes) / sizeof(fat_dirent_t);
    int result = -1;

    for(uint32_t i = 0; i < entry_count; i++){
        if(dir_data[i].name[0] == 0){
            break;
        }
        if((uint8_t)dir_data[i].name[0] == 0xe5){
            continue;
        }

        uint32_t lfn_start = i;
        char entry_name[256] = {0};
        if(dir_data[i].flags == FAT32_LONG_FILE_NAME){
            i = fat32_build_filename_long(i, entry_name, dir_data, entry_count);
            if(i >= entry_count || dir_data[i].name[0] == 0){
                break;
            }
            if((uint8_t)dir_data[i].name[0] == 0xe5){
                continue;
            }
        }
        else{
            fat32_copy_short_filename(i, entry_name, dir_data);
        }

        if(dir_data[i].flags == FAT32_VOLUME_ID){
            continue;
        }

        if(strcmp(entry_name, leaf)){
            continue;
        }

        uint32_t target_cluster = ((uint32_t)dir_data[i].cluster_high << 16) | dir_data[i].cluster_low;
        if((dir_data[i].flags & FAT32_DIRECTORY) && target_cluster >= 2 && target_cluster < FAT32_EOC_MIN){
            uint32_t sub_clusters = 0;
            fat_dirent_t *sub_data = fat32_read_dir_chain(target_cluster, mount_index, &sub_clusters);
            if(sub_data){
                uint32_t sub_entries = (sub_clusters * cluster_size_bytes) / sizeof(fat_dirent_t);
                uint8_t non_empty = 0;
                for(uint32_t j = 0; j < sub_entries; j++){
                    if(sub_data[j].name[0] == 0){
                        break;
                    }
                    if((uint8_t)sub_data[j].name[0] == 0xe5 || sub_data[j].flags == FAT32_VOLUME_ID || sub_data[j].flags == FAT32_LONG_FILE_NAME){
                        continue;
                    }
                    char sub_name[256] = {0};
                    fat32_copy_short_filename(j, sub_name, sub_data);
                    if(strcmp(sub_name, ".") && strcmp(sub_name, "..")){
                        non_empty = 1;
                        break;
                    }
                }
                free(api, sub_data);
                if(non_empty){
                    break;
                }
            }
        }

        for(uint32_t k = lfn_start; k <= i; k++){
            dir_data[k].name[0] = (char)0xe5;
        }

        uint32_t wcluster = start_cluster;
        uint32_t idx = 0;
        while(wcluster >= 2 && wcluster < FAT32_EOC_MIN && idx < cluster_count){
            uint64_t write_offset = fat32_cluster_to_offset(mount, wcluster);
            fwrite(api, mount->mount_src, (char *)dir_data + idx * cluster_size_bytes, write_offset, cluster_size_bytes);
            wcluster = fat32_get_next_cluster(wcluster, mount_index);
            idx++;
        }

        if(target_cluster >= 2 && target_cluster < FAT32_EOC_MIN){
            fat_mutex_lock(&mount->mutex);
            uint32_t c = target_cluster;
            while(c >= 2 && c < FAT32_EOC_MIN){
                uint32_t next = fat32_get_next_cluster(c, mount_index);
                fat32_set_next_cluster(c, 0, mount_index);
                c = next;
            }
            fat_mutex_unlock(&mount->mutex);
        }

        result = 0;
        break;
    }

    free(api, dir_data);
    free(api, copy);
    return result;
}

/*
 * Writes updated size, starting cluster, and flags for an open file back to
 * its parent directory entry on disk.
 * Returns 0 on success, -1 on error.
 */
int dirent_writeback(vfile_t *file){
    if(!file || !file->private){
        return -1;
    }
    fat_open_file_t *open_file = file->private;
    if(open_file->mount_index >= MAX_MOUNT_COUNT){
        return -1;
    }
    fat_mount_t *mount = &fat32_mounts[open_file->mount_index];
    if(!mount->bpb || !mount->mount_src){
        return -1;
    }
    uint32_t cluster_size_bytes = (uint32_t)mount->bpb->bytes_per_sector * mount->bpb->sectors_per_cluster;
    if(cluster_size_bytes < sizeof(fat_dirent_t)){
        return -1;
    }

    size_t dirents_per_cluster = cluster_size_bytes / sizeof(fat_dirent_t);
    uint32_t dirent_index = open_file->dirent_offset;
    uint32_t target_cluster_step = dirent_index / dirents_per_cluster;

    uint32_t cluster = open_file->dirent_cluster;
    if(cluster == 0){
        // Root directory has no parent directory entry to write back.
        return 0;
    }
    if(cluster < 2 || cluster >= FAT32_EOC_MIN){
        puts(api, MODULE_NAME, "Error: Invalid starting cluster for dirent writeback\n");
        return -1;
    }
    for(uint32_t i = 0; i < target_cluster_step; i++){
        cluster = fat32_get_next_cluster(cluster, open_file->mount_index);
        if(cluster < 2 || cluster >= FAT32_EOC_MIN){
            puts(api, MODULE_NAME, "Error: Reached end of cluster chain before reaching dirent's cluster\n");
            api(MODULE_API_PRINT, MODULE_NAME, "Cluster Index: %x, Dirent Index: %x, #%d in chain\n", target_cluster_step, dirent_index, i);
            puts(api, MODULE_NAME, "Data is malformed, Or memory corruption has occured (or there's a bug in the code). Please report this bug at https://github.com/raeofsunshinedev/kimisos \n");
            return -1;
        }
    }

    uint32_t dir_pages = (cluster_size_bytes + PAGE_SIZE_BYTES - 1) / PAGE_SIZE_BYTES;
    fat_dirent_t *dir = malloc(api, dir_pages);
    if(!dir){
        return -1;
    }
    uint64_t cluster_offset_bytes = fat32_cluster_to_offset(mount, cluster);
    fread(api, mount->mount_src, (char *)dir, cluster_offset_bytes, cluster_size_bytes);
    uint32_t index_adj = dirent_index % dirents_per_cluster;

    dir[index_adj].size = open_file->size_bytes;
    dir[index_adj].cluster_high = (open_file->first_cluster >> 16);
    dir[index_adj].cluster_low = (open_file->first_cluster & 0xffff);
    dir[index_adj].flags = open_file->file_flags;
    //TODO: Put creation time in here (eventually)
    fwrite(api, mount->mount_src, (char *)dir, cluster_offset_bytes, cluster_size_bytes);
    free(api, dir);
    return 0;
}

int fat32_write(vfile_t *file, void *buffer, uint64_t offset, uint64_t count){
    fat_open_file_t *open_file = file->private;
    fat_mount_t *mount = &fat32_mounts[open_file->mount_index];
    uint32_t first_cluster = open_file->first_cluster;
    if(first_cluster == 0){
        first_cluster = fat32_get_free_cluster(file->id);
        if(!first_cluster){
            return 0;
        }
        fat32_set_next_cluster(first_cluster, FAT32_EOC, file->id);
        open_file->first_cluster = first_cluster;
    }
    uint32_t cluster_size_bytes = (mount->bpb->bytes_per_sector * mount->bpb->sectors_per_cluster);
#ifdef __i386__
    // api(MODULE_API_PRINT, MODULE_NAME, "Test %x\n", udiv64(8, 2));
    uint64_t clusters_until_start = udiv64(offset, cluster_size_bytes);
    uint64_t clusters_to_write = udiv64(count + cluster_size_bytes - 1, cluster_size_bytes);
#else
    uint64_t clusters_until_start = offset / cluster_size_bytes;
    uint64_t clusters_to_write = (count + cluster_size_bytes - 1)/ cluster_size_bytes;
#endif
    uint32_t current_cluster = first_cluster;
    uint32_t last_cluster = 0;
    // uint32_t free = fat32_get_free_cluster(open_file->mount_index);
    for(uint64_t i = 0; i < clusters_until_start; i++){
        // api(MODULE_API_PRINT, MODULE_NAME, "Getting cluster: %x\n", free);
        last_cluster = current_cluster;
        current_cluster = fat32_get_next_cluster(current_cluster, open_file->mount_index);
        if(current_cluster >= FAT32_EOC_MIN){
            fat_mutex_lock(&(mount->mutex));
            uint32_t new_cluster = fat32_get_free_cluster(open_file->mount_index);
            if(!new_cluster){
                api(MODULE_API_PRINT, MODULE_NAME, "Failed to allocate new cluster!\n");
                fat_mutex_unlock(&(mount->mutex));
                return 0;
            }
            fat32_set_next_cluster(last_cluster, new_cluster, open_file->mount_index);
            fat32_set_next_cluster(new_cluster, FAT32_EOC, open_file->mount_index);
            fat_mutex_unlock(&(mount->mutex));
            //write zeros to the newly allocated cluster;
            uint32_t *cleared = malloc(api, (cluster_size_bytes + PAGE_SIZE_BYTES - 1)/PAGE_SIZE_BYTES);
            if(!cleared){
                return 0;
            }
            for(uint32_t j = 0; j < cluster_size_bytes / sizeof(uint32_t); j++){
                cleared[j] = 0;
            }
            uint64_t write_offset = fat32_cluster_to_offset(mount, new_cluster);
            fwrite(api, mount->mount_src, (char *)cleared, write_offset, cluster_size_bytes);
            free(api, cleared);
            current_cluster = new_cluster;
        }
    }
    
    uint64_t remaining_count = count;
    
    if(offset & (cluster_size_bytes - 1)){
        uint32_t offset_in_cluster = offset & (cluster_size_bytes - 1);
        uint64_t write_offset = fat32_cluster_to_offset(mount, current_cluster);
        fwrite(api, mount->mount_src, buffer, write_offset + offset_in_cluster, ((cluster_size_bytes - offset_in_cluster) > count ? count : cluster_size_bytes - offset_in_cluster));
        if((cluster_size_bytes - offset_in_cluster) > count){
            return count;
        }
        buffer += cluster_size_bytes - offset_in_cluster;
        current_cluster = fat32_get_next_cluster(current_cluster, open_file->mount_index);
        remaining_count -= (cluster_size_bytes - offset_in_cluster);
        if(current_cluster >= FAT32_EOC_MIN){
            return count - remaining_count;
        }
    }
    uint32_t i = 0;
    while(remaining_count > 0){
        // api(MODULE_API_PRINT, MODULE_NAME, "Cluster: %x\n", current_cluster);
        uint64_t write_offset = fat32_cluster_to_offset(mount, current_cluster);
        if((remaining_count < cluster_size_bytes)){
            fwrite(api, mount->mount_src, buffer + i * cluster_size_bytes, write_offset, remaining_count);
            remaining_count = 0;
        }
        else{
            fwrite(api, mount->mount_src, buffer + i * cluster_size_bytes, write_offset, cluster_size_bytes);
            remaining_count -= cluster_size_bytes;
        }
        
        last_cluster = current_cluster;
        current_cluster = fat32_get_next_cluster(current_cluster, open_file->mount_index);
        if(current_cluster >= FAT32_EOC_MIN && remaining_count > 0){
            fat_mutex_lock(&(mount->mutex));
            uint32_t new_cluster = fat32_get_free_cluster(open_file->mount_index);
            
            if(!new_cluster){
                fat_mutex_unlock(&(mount->mutex));
                api(MODULE_API_PRINT, MODULE_NAME, "Failed to allocate new cluster!\n");
                return i * cluster_size_bytes;
            }
            fat32_set_next_cluster(last_cluster, new_cluster, open_file->mount_index);
            fat32_set_next_cluster(new_cluster, FAT32_EOC, open_file->mount_index);
            fat_mutex_unlock(&(mount->mutex));
            current_cluster = new_cluster;
        }
        i++;
    }
    
    if(open_file->dirent_cluster == 0){
        return count;
    }
    
    if((offset + count) > open_file_cache[file->offset]->size_bytes){
        open_file_cache[file->offset]->size_bytes = offset + count;
    }
    if(dirent_writeback(file) < 0){
        return -1;
    }
    return count;
}

int fat32_read(vfile_t *file, void *buffer, uint64_t offset, uint64_t count){
    // puts(api, MODULE_NAME, "Read called!\n");
    fat_open_file_t *open_file = file->private;
    fat_mount_t *mount = &fat32_mounts[open_file->mount_index];
    uint32_t first_cluster = open_file->first_cluster;
    uint32_t cluster_size_bytes = (mount->bpb->bytes_per_sector * mount->bpb->sectors_per_cluster);
#ifdef __i386__
    // api(MODULE_API_PRINT, MODULE_NAME, "Test %x\n", udiv64(8, 2));
    uint64_t clusters_until_start = udiv64(offset, cluster_size_bytes);
    uint64_t clusters_to_read = udiv64(count + cluster_size_bytes - 1, cluster_size_bytes);
#else
    uint64_t clusters_until_start = offset / cluster_size_bytes;
    uint64_t clusters_to_read = (count + cluster_size_bytes - 1)/ cluster_size_bytes;
#endif
    // api(MODULE_API_PRINT, MODULE_NAME, "File name: %s | First cluster: %x | Clusters until start: %x | Clusters to read: %x\n", open_file->filename, first_cluster, clusters_until_start, clusters_to_read);
    uint32_t current_cluster = first_cluster;
    for(uint64_t i = 0; i < clusters_until_start; i++){
        // api(MODULE_API_PRINT, MODULE_NAME, "Getting cluster: %x\n", )
        current_cluster = fat32_get_next_cluster(current_cluster, open_file->mount_index);
        if(current_cluster >= FAT32_EOC_MIN){
            return 0;
        }
    }
    
    uint64_t remaining_count = count;
    
    if(offset & (cluster_size_bytes - 1)){
        uint32_t offset_in_cluster = offset & (cluster_size_bytes - 1);
        uint64_t read_offset = fat32_cluster_to_offset(mount, current_cluster);
        fread(api, mount->mount_src, buffer, read_offset + offset_in_cluster, ((cluster_size_bytes - offset_in_cluster) > count ? count : cluster_size_bytes - offset_in_cluster));
        if((cluster_size_bytes - offset_in_cluster) > count){
            return count;
        }
        buffer += cluster_size_bytes - offset_in_cluster;
        current_cluster = fat32_get_next_cluster(current_cluster, open_file->mount_index);
        remaining_count -= (cluster_size_bytes - offset_in_cluster);
        if(current_cluster >= FAT32_EOC_MIN){
            return count - remaining_count;
        }
    }
    // api(MODULE_API_PRINT, MODULE_NAME, "Starting on cluster: %x\n", current_cluster);
    uint32_t i = 0;
    while(remaining_count > 0){
        uint64_t read_offset = fat32_cluster_to_offset(mount, current_cluster);
        uint32_t offset_in_cluster = 0;
        // api(MODULE_API_PRINT, MODULE_NAME, "Reading cluster: %x, offset at %x\n", current_cluster, read_offset);
        if((remaining_count < cluster_size_bytes)){
            // puts(api, MODULE_NAME, "Last Cluster!\n");
            // fread(api, mount->mount_src, buffer + i * cluster_size_bytes, read_offset + (offset & (cluster_size_bytes - 1)), count & (cluster_size_bytes - 1) - (offset & (cluster_size_bytes - 1)));
            fread(api, mount->mount_src, buffer + i * cluster_size_bytes, read_offset, remaining_count);
            remaining_count = 0;
        }
        else{
            fread(api, mount->mount_src, buffer + i * cluster_size_bytes, read_offset, cluster_size_bytes);
            remaining_count -= cluster_size_bytes;
        }
        current_cluster = fat32_get_next_cluster(current_cluster, open_file->mount_index);
        if(current_cluster >= FAT32_EOC_MIN && i < (clusters_to_read - 1)){
            return (i + 1) * cluster_size_bytes;
        }
        i++;
    }
    return count;
}

/*
 * Flushes any pending dirty FAT cache or FSInfo state for the file's mount.
 */
void fat32_close(vfile_t *file){
    if(!file || !file->private){
        return;
    }
    fat_open_file_t *open_file = (fat_open_file_t *)file->private;
    if(open_file->mount_index >= MAX_MOUNT_COUNT){
        return;
    }
    fat_mount_t *mount = &fat32_mounts[open_file->mount_index];
    if(!mount->bpb){
        return;
    }
    fat_mutex_lock(&mount->mutex);
    fat32_flush_fat_cache_unlocked(mount);
    fat32_flush_fsinfo_unlocked(mount);
    fat_mutex_unlock(&mount->mutex);
}

uint32_t fat32_mount(vfile_t *dev_file, char *destination, uint32_t offset){
    if(!dev_file){
        return -1;
    }
    
    char *bpb_buffer = malloc(api, 1);
    if(!bpb_buffer){
        return -1;
    }
    memclr(bpb_buffer, 512);
    fread(api, dev_file, bpb_buffer, offset, 512);
    
    fat32_bpb_t *bpb = bpb_buffer;
    
    // api(MODULE_API_PRINT, MODULE_NAME, "Sizeof struct: %d, sig: %x, boot sig: %x\n", sizeof(fat32_bpb_t), bpb->signature, bpb->bootable_sig);
    // Reject non-FAT, FAT12/FAT16, or malformed BPBs before dividing by BPB fields.
    if(!fat32_check_valid(bpb) ||
       bpb->bootable_sig != 0xAA55 ||
       bpb->sectors_small > 0 ||
       bpb->sectors_per_fat_16 != 0 ||
       bpb->root_dir_entries != 0 ||
       bpb->bytes_per_sector < 512 ||
       bpb->bytes_per_sector > 4096 ||
       (bpb->bytes_per_sector & (bpb->bytes_per_sector - 1)) != 0 ||
       bpb->sectors_per_cluster == 0 ||
       (bpb->sectors_per_cluster & (bpb->sectors_per_cluster - 1)) != 0 ||
       bpb->reserved_sectors == 0 ||
       bpb->fat_count == 0 ||
       bpb->sectors_per_fat == 0 ||
       (uint64_t)bpb->sector_count < (uint64_t)bpb->reserved_sectors + (uint64_t)bpb->fat_count * (uint64_t)bpb->sectors_per_fat + (uint64_t)bpb->sectors_per_cluster){
        api(MODULE_API_PRINT, MODULE_NAME, "Error: No valid BPB\n");
        free(api, bpb_buffer);
        return -1;
    }
    
    uint32_t index = 0;
    for(uint32_t i = 0; i < MAX_MOUNT_COUNT; i++){
        if(fat32_mounts[i].bpb){
            continue;
        }
        index = i;
        break;
    }
    
    fat_mount_t *mount = &(fat32_mounts[index]);
    
    *mount = (fat_mount_t){0};
    
    mount->bpb = bpb;
    mount->mount_src = dev_file;
    mount->max_clusters = bpb->sector_count/bpb->sectors_per_cluster;
    mount->data_start_sector = bpb->reserved_sectors + (bpb->fat_count * bpb->sectors_per_fat);
    mount->fat_start_sector = bpb->reserved_sectors;
    mount->fat_cache = 0;
    mount->fat_cache_size = 0;
    mount->fat_cache_start = 0;
    
    uint64_t filesize = ((uint64_t)bpb->sector_count - ((uint64_t)bpb->reserved_sectors + (uint64_t)bpb->fat_count * bpb->sectors_per_fat)) * bpb->bytes_per_sector;
    
    uint64_t fsinfo_offset = (uint64_t)bpb->fsinfo_sector * bpb->bytes_per_sector;
    
    fsinfo_t *fsinfo = malloc(api, 1);
    fread(api, dev_file, fsinfo, fsinfo_offset, sizeof(fsinfo_t));
    
    if(fat32_check_fsinfo(fsinfo)){
        mount->fat_search_start = fsinfo->first_free_cluster;
        
        mount->last_free_cluster_count = fsinfo->last_free_cluster_count;
    }
    
    uint32_t data_sectors = bpb->sector_count - (bpb->reserved_sectors + bpb->fat_count * bpb->sectors_per_fat);
    uint32_t data_clusters = data_sectors / bpb->sectors_per_cluster;
    if(mount->fat_search_start < 2 || mount->fat_search_start >= data_clusters + 2){
        mount->fat_search_start = 2;
    }
    
    vfile_t *mountfile = fcreate(api, destination, FS_FILE_MOUNT);
    
    if(!mountfile){
        puts(api, MODULE_NAME, "Failed to create mountfile\n");
        free(api, bpb);
        free(api, fsinfo);
        *mount = (fat_mount_t){0};
        return -1;
    }
    
    fat_open_file_t *root_dir = malloc(api, 1);
    memclr((char *)root_dir, sizeof(fat_open_file_t));
    root_dir->first_cluster = bpb->root_dir_cluster;
    root_dir->mount_index = index;
    root_dir->file_flags = FAT32_DIRECTORY;
    root_dir->dirent_cluster = 0;
    root_dir->size_bytes = 0;
    strcpy(mountfile->name, root_dir->filename);
    
    mountfile->fileops = &fat32_fileops;
    mountfile->id = index;
    mountfile->size = filesize;
    mountfile->block_size_bytes = bpb->bytes_per_sector * bpb->sectors_per_cluster;
    mountfile->private = root_dir;
    
    fat_mutex_init(&(mount->mutex));
    
    if(mount->last_free_cluster_count == 0xFFFFFFFF){
        uint32_t total_free_clusters = 0;
        for (uint32_t i = 2; i < data_clusters + 2; i++){
            if(!fat32_get_next_cluster(i, index)){
                total_free_clusters++;
            }
        }
        mount->last_free_cluster_count = total_free_clusters;
    }
    
    free(api, fsinfo);
    
    return 0;
}

/*
 * Unmounts a FAT32 mountfile: flushes the dirty FAT cache to disk, frees mount
 * resources, clears the mount slot, and detaches mountfile->fileops.
 * Returns 0 on success, -1 on error.
 */
int32_t fat32_unmount(vfile_t *mountfile){
    if(!mountfile || mountfile->fileops != &fat32_fileops){
        return -1;
    }
    uint32_t index = mountfile->id;
    if(index >= MAX_MOUNT_COUNT || !fat32_mounts[index].bpb){
        return -1;
    }
    fat_mount_t *mount = &fat32_mounts[index];

    fat_mutex_lock(&mount->mutex);
    fat32_flush_fat_cache_unlocked(mount);
    fat32_flush_fsinfo_unlocked(mount);
    if(mount->fat_cache){
        free(api, mount->fat_cache);
        mount->fat_cache = 0;
    }
    if(mount->bpb){
        free(api, mount->bpb);
        mount->bpb = 0;
    }
    fat_mutex_unlock(&mount->mutex);

    if(mountfile->private){
        free(api, mountfile->private);
        mountfile->private = 0;
    }
    mountfile->fileops = 0;
    *mount = (fat_mount_t){0};
    return 0;
}
    
int32_t message_handler(uint32_t message, ...){
    va_list args;
    va_start(args, message);
    
    if(message == MESSAGE_MOUNT_FS){
        vfile_t *device = va_arg(args, vfile_t *);
        char *dest = va_arg(args, char *);
        uint32_t offset = va_arg(args, uint32_t);
        return fat32_mount(device, dest, offset);
    }
    if(message == MESSAGE_UNMOUNT_FS){
        vfile_t *mountfile = va_arg(args, vfile_t *);
        return fat32_unmount(mountfile);
    }
    return -1;
}

void init(KOS_MAPI_FP module_api, uint32_t api_version){
    api = module_api;
    if(api_version != 0){
        api(MODULE_API_PRINT, MODULE_NAME, "Unsupported API version! Required: 0.0.0 | Reported: %d.%d.%d", api_version >> 16, (api_version >> 8) & 0xff, api_version & 0xff);
    }
    api(MODULE_API_PRINT, MODULE_NAME, "KIFSM Filesystem Driver Module v0.1.0\nSupported Filesystems:\nFAT32\n");
    int32_t status = api(MODULE_API_REGISTER, &module_data);
    
    api(MODULE_MESSAGE_HANDLER, module_data.key, message_handler);
    // api(MODULE_API_PRINT, MODULE_NAME, "Sizeof: %x\n", MAX_MOUNT_COUNT);
    
    fat32_mounts = malloc(api,( MAX_MOUNT_COUNT * sizeof(fat_mount_t) + PAGE_SIZE_BYTES - 1)/PAGE_SIZE_BYTES);
    for(uint32_t i = 0; i < sizeof(fat_mount_t) * MAX_MOUNT_COUNT; i++){
        ((uint8_t *)fat32_mounts)[i] = 0;
    }
    
    fat32_fileops = (fileops_t){
        fat32_create,
        fat32_delete,
        fat32_write,
        fat32_read,
        fat32_close,
        fat32_open,
        fat32_readdir,
        fat32_stat
    };
    
    return;
}