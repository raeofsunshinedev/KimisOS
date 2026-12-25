#include "vfs.h"
#include "ramfs.h"
#include "../shared/kstdlib.h"
#include "../shared/memory.h"
#include "../shared/string.h"
#define MODULE_NAME "KVFS"

// !TODO: Modify code to become thread-safe
// 3 months later: does this count?


// void add_file(vfile_t *vfile, vfile_t *current_dir){
//     return;
// }

spinlock_t vfs_lock;

void vfs_init(){
    spinlock_init(&vfs_lock);
}

//Resolves "." and ".." symbols, and concatenates path with cwd.
//char *cwd MUST be a path resolving to a directory
//Allocates memory, caller is responsible for freeing.
char *resolve_relpath(char *restrict relpath, char *restrict cwd){
    
    if(!relpath || !cwd){
        return 0;
    }
    
    uint32_t max_size = strlen(relpath) + strlen(cwd) + 2;
    uint32_t max_size_pages = (max_size + PAGE_SIZE_BYTES - 1)/PAGE_SIZE_BYTES;
    
    char *final = kmalloc(max_size_pages);
    if(!final){
        return 0;
    }
    
    char *tmppath = kmalloc(max_size_pages + 1);
    if(!tmppath){
        kfree(final);
        return 0;
    }
    
    uint32_t j = 0;
    
    if(relpath[0] == '/' || !strlen(cwd)){
        tmppath[0] = '/';
        tmppath[1] = 0;
        relpath++;
        j = 1;
    }
    else{
        strcpy(cwd, tmppath);
        j = strlen(cwd);
    }
    
    uint32_t i = 0;
    
    while(relpath[i]){
        
        while(relpath[i] == '/'){
            i++;
            if(relpath[i] == 0){
                break;
            }
        }
        
        if(relpath[i] == '.' && (relpath[i+1] == '/' || relpath[i+1] == 0)){
            if(relpath[i + 1] != 0){
                i += 2;
            }else{
                i += 1;
            }
            continue;
        }
        else if(relpath[i] == '.' && relpath[i+1] == '.' && (relpath[i+2] == '/' || relpath[i+2] == 0)){
            if(relpath[i+2] != 0){
                i += 3;
            }else{
                i += 2;
            }
            if(j != 1) j--;
            while(j > 1 && (tmppath[j-1] != '/')){
                j--;
            }
            // printf("%s\n", relpath + i);
            continue;
        }
        else{
            if(tmppath[j-1] != '/'){
                tmppath[j] = '/';
                j++;
                tmppath[j] = 0;
            }
            
            uint32_t old_j = j;
            uint32_t old_i = i;
            
            while(relpath[i] && relpath[i] != '/'){
                // printf("%c", relpath[i]);
                tmppath[j] = relpath[i];
                i++;
                j++;
            }
            
            if(relpath[i] == 0){
                // printf("Found End\n");
                tmppath[old_j] = 0;
                j = old_j;
                i = old_i;
                break;
            }
            
            // printf("\n");
            tmppath[j] = '/';
            j++;
            tmppath[j] = 0;
        }
        i++;
    }
    
    memcpy(tmppath, final, j);
    strcpy(relpath + i, final + j);
    
    kfree(tmppath);
    return final;
}

vfile_t *fcreate(char *path, FS_FILE_FLAGS flags){
    // return 0;
    uint32_t lock_flags = spinlock_acquire(&vfs_lock);
    vfile_t *returnable = vfcreate(get_root_dir(), path, flags);
    spinlock_release(&vfs_lock, lock_flags);
    return returnable;
}

vfile_t *vfcreate(vfile_t *parent_dir, char *relpath, FS_FILE_FLAGS flags){
    if(!relpath){
        return 0;
    }
    
    char *name = kmalloc((strlen(relpath) + 4095)/4096);//don't make modifications to the original string
    strcpy(relpath, name);
    if(name[0] == '/') name++;//first slash just indicates that it's an absolute path, we don't want to include that into the filename.
    uint32_t name_length = strlen(name);
    if(name[name_length-1] == '/') name[name_length - 1] = 0;
    uint32_t name_index = 0;
    uint32_t subpath_start = 0;
    
    vfile_t *new_file = 0;
    
    subpath_start = name_index;
    while(name[name_index] && name[name_index] != '/'){//split the string at directories
        name_index++;
    }
    name[name_index] = 0;
    
    if(name_index >= name_length){//if there is no other directory
        if(parent_dir && parent_dir->fileops && parent_dir->fileops->create){
            new_file = parent_dir->fileops->create(parent_dir, name, flags);
        }
        else{
            new_file = 0;
        }
    }
    else{
        vfile_t *new_parent = rfopen(name, parent_dir);
        if(!new_parent){
            printf("No new parent found from name: %s!\n", name);
            kfree(name);
            return 0;
        }
        new_file = vfcreate(new_parent, name+name_index+1, flags);
        fclose(new_parent);
    }
    kfree(name);
    return new_file;
    // return 0;
}

int fdelete(vfile_t *parent, char *child){
    uint32_t lock_flags = spinlock_acquire(&vfs_lock);
    if(!parent) parent = get_root_dir();
    if(!parent->fileops || !parent->fileops->delete || !child){
        spinlock_release(&vfs_lock, lock_flags);
        return 0;
    }
    int return_value = parent->fileops->delete(parent, child);
    spinlock_release(&vfs_lock, lock_flags);
    return return_value;
}
//Is expected to overwrite, not append if it is an actual file
//Devices and anything Not A File is exempt (i.e. Blockdevs, chardevs, etc)
int fwrite(vfile_t *file_entry, void *byte_array, uint64_t offset, uint64_t count){
    if(!file_entry || !file_entry->fileops || !file_entry->fileops->write ||!byte_array || count == 0){
        return 0;
    }
    return file_entry->fileops->write(file_entry, byte_array, offset, count);
}

int fread(vfile_t *file_entry, void *byte_array, uint64_t offset, uint64_t count){
    if(!file_entry || !file_entry->fileops || !file_entry->fileops->read || !byte_array || count == 0){
        printf("fentry: %x, fileops: %x, fread: %x, buffer: %x\n", file_entry, 0, 0, byte_array);
        return 0;
    }
    return file_entry->fileops->read(file_entry, byte_array, offset, count);
}

//fopen but relative to *dir
vfile_t *rfopen(char *name, vfile_t *dir){
    if(!dir || !name || !dir->fileops || !dir->fileops->rfopen){
        return 0;
    }
    return dir->fileops->rfopen(name, dir);
}

/*
 * Reads up to count directory entries from file starting at entry index offset.
 * Returns the number of entries written to buffer, or -1 on error.
 */
int readdir(vfile_t *file, dirent_t *buffer, uint32_t offset, uint32_t count){
    if(!file || !buffer || !file->fileops || !file->fileops->readdir){
        return -1;
    }
    return file->fileops->readdir(file, buffer, offset, count);
}

/*
 * Populates out with metadata for file. Uses the driver's stat callback when
 * present, and falls back to the vfile_t fields otherwise (e.g. device files).
 * Returns 0 on success, -1 on error.
 */
int fstat(vfile_t *file, dirent_t *out){
    if(!file || !out){
        return -1;
    }
    if(file->fileops && file->fileops->stat){
        return file->fileops->stat(file, out);
    }
    memclr((char *)out, sizeof(dirent_t));
    uint32_t name_len = strlen(file->name);
    if(name_len >= sizeof(out->name)){
        name_len = sizeof(out->name) - 1;
    }
    memcpy(file->name, out->name, name_len);
    out->name[name_len] = 0;
    out->size = file->size;
    out->flags = file->flags;
    out->permissions = file->permissions;
    out->owner_uid = file->owner_uid;
    out->owner_gid = file->owner_gid;
    return 0;
}

vfile_t *fopen(char *name){
    if(!name){
        return 0;
    }
    vfile_t *root = get_root_dir();
    if(!strcmp(name, "/")){
        return root;
    }
    return root->fileops->rfopen(name + (name[0] == '/'), root);
}

vfile_t *fclose(vfile_t *file){
    if(!file || !file->fileops || !file->fileops->close) return 0;
    file->fileops->close(file);
    return 0;
}