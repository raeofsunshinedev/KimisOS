#include "vfs.h"
#include "ramfs.h"
#include "../shared/kstdlib.h"
#include "../shared/memory.h"
#include "../shared/string.h"
#define MODULE_NAME "RAMFS"

fileops_t ramfs_ops = 
{
    ramfs_create,
    ramfs_delete,
    ramfs_write,
    ramfs_read,
    // ramfs_open,
    ramfs_close,
    ramfs_rfopen,
    ramfs_readdir,
    ramfs_stat,
};

vfile_t root_dir = {"/", FS_FILE_IS_DIR | FS_FILE_SYSTEM, &ramfs_ops, 0};

void ramfs_init(){
    mlog(MODULE_NAME, "Initializing VFS\n", MLOG_PRINT);
    root_dir.private = 0;
    root_dir.size = 0;
}

vfile_t *search_dir(char *subname, vfile_t *directory){
    if(!directory || !(directory->flags & FS_FILE_IS_DIR)) return 0;
    vfile_t **children = (vfile_t **)directory->private;
    if(!children){
        return 0;
    }
    for(int i = 0; i < directory->size / sizeof(vfile_t *); i++){
        if(children[i] && !strcmp(children[i]->name, subname)){
            return children[i];
        }
    }
    
    return 0;
}

//resolves the path relative to start
vfile_t *resolve_path(char *pathname, vfile_t *start, uint32_t get_last_child){
    const uint32_t MAX_TOKENS = PAGE_SIZE_BYTES/4;
    
    if(!start){
        return 0;
    }
    char *path = kmalloc(1);
    strcpy(pathname, path);
    char *current_path = pathname;
    if(pathname[0] == '/'){
        path++;
        current_path++;
    }
    // Strip a single trailing '/' so directory paths resolve without an empty token.
    uint32_t path_len = strlen(path);
    if(path_len > 0 && path[path_len - 1] == '/'){
        path[path_len - 1] = 0;
    }
    char **path_tokens = kmalloc(1);
    uint32_t pathname_entries = 0;
    char *pathtok = path;
    char *i = path;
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
    
    // vfile_t **buffer = (vfile_t **)start->private;
    vfile_t *entry = start;
    for(int i = 0; i < pathname_entries; i++){
        entry = search_dir(path_tokens[i], entry);
        current_path += strlen(path_tokens[i]);
        current_path += (current_path[0] == '/');
        if(!entry){
            break;
        }
        if(entry->flags & FS_FILE_MOUNT){
            if(!get_last_child){
                entry = 0;
                break;
            }
            if(!entry->fileops || !entry->fileops->rfopen){
                if(i != pathname_entries - 1 || current_path[0] != 0){
                    entry = 0;
                }
                break;
            }
            entry = entry->fileops->rfopen(current_path, entry);
            break;
        }
    }
    kfree(path);
    kfree(path_tokens);
    return entry;
}

char *get_filename(char *path){
    char *filename = path + strlen(path) - 1;//get last character in pathname
    while(*filename != path[0] && (*filename != '/' || filename == path)) filename--;
    filename += filename != path;//if the new filename is at the beginning of the path, don't adjust for '/' character
    return filename;
}

uint32_t ramfs_resize(vfile_t *file, uint64_t new_size_bytes){
    if(new_size_bytes == file->size) return new_size_bytes;
    
    if(new_size_bytes > 0xfffff000ULL){
        //first off, why so big? Who needs a 4GiB temp file living entirely in memory?
        //secondly, this'll overflow the page count.
        //Will get fully fixed when porting to 64 bit.
        return 0;
    }
    
    uint32_t new_size_pages = (new_size_bytes + PAGE_SIZE_BYTES - 1)/PAGE_SIZE_BYTES;
    uint32_t old_size_pages = (file->size + PAGE_SIZE_BYTES - 1)/PAGE_SIZE_BYTES;
    do{
        if(old_size_pages == new_size_pages){
            break;
        }
        
        if(new_size_bytes == 0 && file->private){
            kfree(file->private);
            file->private = 0;
            break;
        }
        
        void *new_ptr = kmalloc(new_size_pages);
        if(!new_ptr){
            mlog(MODULE_NAME, "Failed to allocate memory for virtual file!\n", MLOG_PRINT);
            return 0;
        }
        if(file->private){
            memcpy((uint32_t *)file->private, (uint32_t*)new_ptr, new_size_bytes < file->size ? new_size_bytes : file->size);
            kfree(file->private);
        }
        file->private = new_ptr;
    }while(0);
    
    file->size = new_size_bytes;
    return new_size_bytes;
}

vfile_t *ramfs_create(vfile_t *root, char *path, FS_FILE_FLAGS flags){
    if(!path){
        return 0;
    }
    if(path[0] == '/') path++;
    // vfile_t *parent = resolve_path(path, root, false);
    vfile_t *parent = root;
    if(!parent || !(parent->flags & FS_FILE_IS_DIR)){
        mlog(MODULE_NAME, "Could not locate parent directory for %s\n", MLOG_PRINT, path);
        path--;
        return 0;
    }
    char *new_name = path;
    vfile_t **dirents = (vfile_t **)parent->private;
    uint32_t insert_index = 0;
    for(uint32_t i = 0; i < parent->size/sizeof(vfile_t *); i++){
        if(dirents[i]){
            continue;
        }
        //Empty dirent, can insert
        vfile_t *new_file = kmalloc(1);
        *new_file = (vfile_t){0};
        // new_file->name = new_name;
        strcpy(new_name, new_file->name);
        new_file->flags = flags;
        dirents[i] = new_file;
        new_file->fileops = &ramfs_ops;
        path--;
        return new_file;
    }
    //no empty dirents, must resize
    if( !ramfs_resize(parent, parent->size + 4)) return 0;
    dirents = parent->private;
    vfile_t *new_file = kmalloc(1);
    if(!new_file) return 0;
    *new_file = (vfile_t){0};
    strcpy(new_name, new_file->name);
    new_file->flags = flags;
    dirents[parent->size/(sizeof(vfile_t*)) - 1] = new_file;
    new_file->fileops = &ramfs_ops;
    new_file->block_size_bytes = 1;
    path--;
    return new_file;
}

int ramfs_translate_dir(vfile_t *file, void *buffer, uint64_t offset, uint64_t count){
    uint32_t dirents_requested = count / sizeof(vfile_t);
    uint32_t dirents_availible = file->size / sizeof(vfile_t *);
    // printf("Translate called! %x, %x", dirents_availible, dirents_requested);
    uint32_t to_copy = unsigned_min(dirents_availible, dirents_requested);
    vfile_t **dirents = (vfile_t **)file->private;
    for(uint32_t i = 0; i < to_copy; i++){
        memcpy(dirents[i + offset], buffer + i * sizeof(vfile_t), sizeof(vfile_t));
    }
    return to_copy * sizeof(vfile_t);
}

/*
 * Populates out with metadata from a RAMFS vfile_t. For directories, out->size
 * is the count of active (non-NULL) child entries; for regular files, it is
 * the byte size. Returns 0 on success, -1 on invalid arguments.
 */
int ramfs_stat(vfile_t *file, dirent_t *out){
    if(!file || !out){
        return -1;
    }
    memclr((char *)out, sizeof(dirent_t));
    uint32_t name_len = strlen(file->name);
    if(name_len >= sizeof(out->name)){
        name_len = sizeof(out->name) - 1;
    }
    memcpy(file->name, out->name, name_len);
    out->name[name_len] = 0;

    if((file->flags & FS_FILE_IS_DIR) && !(file->flags & FS_FILE_MOUNT)){
        uint32_t active_entries = 0;
        if(file->private){
            vfile_t **dirents = (vfile_t **)file->private;
            uint32_t slot_count = file->size / sizeof(vfile_t *);
            for(uint32_t i = 0; i < slot_count; i++){
                if(dirents[i]){
                    active_entries++;
                }
            }
        }
        out->size = active_entries;
    }
    else{
        out->size = file->size;
    }

    out->flags = file->flags;
    out->permissions = file->permissions;
    out->owner_uid = file->owner_uid;
    out->owner_gid = file->owner_gid;
    return 0;
}

/*
 * Reads up to count directory entries from a RAMFS directory starting at
 * valid entry index offset. Returns the number of entries copied, or -1.
 */
int ramfs_readdir(vfile_t *file, dirent_t *buffer, uint32_t offset, uint32_t count){
    if(!file || !buffer || !(file->flags & FS_FILE_IS_DIR)){
        return -1;
    }
    if(count == 0 || !file->private){
        return 0;
    }
    vfile_t **dirents = (vfile_t **)file->private;
    uint32_t slot_count = file->size / sizeof(vfile_t *);
    uint32_t seen = 0;
    uint32_t written = 0;
    for(uint32_t i = 0; i < slot_count && written < count; i++){
        if(!dirents[i]){
            continue;
        }
        if(seen < offset){
            seen++;
            continue;
        }
        seen++;
        fstat(dirents[i], &buffer[written]);
        written++;
    }
    return (int)written;
}

/*
 * Deletes child from a RAMFS directory, descending across subdirectories and
 * delegating into mounted filesystems. Refuses to delete mounts, non-empty
 * directories, or files with active references. Returns 0 on success, -1 on error.
 */
int ramfs_delete(vfile_t *parent, char *child){
    if(!parent || !child || !child[0] || !(parent->flags & FS_FILE_IS_DIR)){
        return -1;
    }
    char *copy = kmalloc((strlen(child) + 4096) / 4096);
    if(!copy){
        return -1;
    }
    strcpy(child, copy);
    char *rel = copy;
    if(rel[0] == '/'){
        rel++;
    }
    uint32_t len = strlen(rel);
    if(len > 0 && rel[len - 1] == '/'){
        rel[len - 1] = 0;
    }
    if(!rel[0]){
        kfree(copy);
        return -1;
    }

    uint32_t slash = 0;
    while(rel[slash] && rel[slash] != '/'){
        slash++;
    }
    if(rel[slash] == '/'){
        rel[slash] = 0;
        char *rest = rel + slash + 1;
        vfile_t *next = search_dir(rel, parent);
        if(!next){
            kfree(copy);
            return -1;
        }
        int res = -1;
        if(next->flags & FS_FILE_MOUNT){
            if(next->fileops && next->fileops->delete){
                res = next->fileops->delete(next, rest);
            }
        }
        else{
            res = ramfs_delete(next, rest);
        }
        kfree(copy);
        return res;
    }

    vfile_t **children = (vfile_t **)parent->private;
    if(!children){
        kfree(copy);
        return -1;
    }
    uint32_t slot_count = parent->size / sizeof(vfile_t *);
    int res = -1;
    for(uint32_t i = 0; i < slot_count; i++){
        vfile_t *target = children[i];
        if(!target || strcmp(target->name, rel)){
            continue;
        }
        if(target->flags & FS_FILE_MOUNT){
            break;
        }
        if(target->refcount > 0){
            break;
        }
        if(target->flags & FS_FILE_IS_DIR){
            uint8_t non_empty = 0;
            vfile_t **sub = (vfile_t **)target->private;
            if(sub){
                uint32_t sub_slots = target->size / sizeof(vfile_t *);
                for(uint32_t j = 0; j < sub_slots; j++){
                    if(sub[j]){
                        non_empty = 1;
                        break;
                    }
                }
            }
            if(non_empty){
                break;
            }
        }
        if(target->private){
            kfree(target->private);
        }
        kfree(target);
        children[i] = 0;
        res = 0;
        break;
    }
    kfree(copy);
    return res;
}
int ramfs_write(vfile_t *file, char *buffer, uint64_t offset, uint64_t count){
    //file->private can be null here, as ramfs_resize will handle assigning if it is not already assigned
    if(!file || !buffer || (file->flags & (FS_FILE_READ_ONLY | FS_FILE_IS_DIR | FS_FILE_MOUNT))) return 0;
    if(count+offset > file->size && !ramfs_resize(file, count + offset)) return 0;
    memcpy(buffer, file->private + offset, count);
    return count;
}
int ramfs_read(vfile_t *file, char *buffer, uint64_t offset, uint64_t count){
    if(!file || !buffer || !file->private || file->flags & (FS_FILE_MOUNT)) return 0;
    if(file->flags & FS_FILE_IS_DIR){
        return ramfs_translate_dir(file, buffer, offset, count);
    }
    memcpy(file->private + offset, buffer, count);
    return count;
}
// vfile_t *ramfs_open(char *path){
//     return 0;
// }
void ramfs_close(vfile_t *file){
    if(file && file->refcount > 0){
        file->refcount--;
    }
    return;
}
vfile_t *ramfs_rfopen(char *name, vfile_t *parent){
    vfile_t *returnable = resolve_path(name, parent, true);
    // for(;;);
    return returnable;
}

vfile_t *get_root_dir(){
    return &root_dir;
}