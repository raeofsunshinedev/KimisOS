#pragma once
#include <stdint.h>
#include "../shared/spinlock.h"
typedef enum fs_flags{
    FS_FILE_READ_ONLY = 1,
    FS_FILE_HIDDEN = 2,
    FS_FILE_SYSTEM = 4,
    FS_FILE_IS_DIR = 0x10,
    FS_FILE_ARCHIVE = 0x20,
    FS_FILE_PIPE = 0x40,
    FS_FILE_LINK = 0x80,
    FS_FILE_MOUNT = 0x100, // MUST be assigned to any file that represents a physical filesystem or physical device.
}FS_FILE_FLAGS;

typedef struct dirent_s{
    char name[256];
    uint64_t size;
    uint16_t flags;
    uint16_t permissions;
    uint8_t owner_uid;
    uint8_t owner_gid;
} dirent_t;

typedef struct fileops{
    struct virtual_file *(*create)(struct virtual_file *parent, char *path, FS_FILE_FLAGS flags);
    int (*delete)(struct virtual_file *parent, char *child);
    int (*write)(struct virtual_file *file_entry, void *data, uint64_t offset, uint64_t count);
    int (*read)(struct virtual_file *file_entry, void *data, uint64_t offset, uint64_t count);
    // struct virtual_file *(*open)(char *path);
    void (*close)(struct virtual_file *file);
    // int (*readdir)(struct virtual_file* file, struct virtual_file *buffer, uint32_t count, uint32_t offset);
    struct virtual_file *(*rfopen)(char *name, struct virtual_file *parent);
    int (*readdir)(struct virtual_file *file, dirent_t *buffer, uint32_t offset, uint32_t count);
    int (*stat)(struct virtual_file *file, dirent_t *out);
} fileops_t;

//note: this is EXACTLY 256 bytes. This is for simplicity's sake.
//PLEASE if you MUST reorganize or add fields, try and keep it to a power of 2?
typedef struct virtual_file{
    char name[76];
    uint16_t flags;
    fileops_t *fileops;
    uint32_t refcount; //filesystem MUST remain operational until all child refcounts == 0
    
    uint32_t id;//for use in drivers
    void *private; //also for use in drivers
    uint64_t size; //should be in bytes
    uint64_t offset; //for use in drivers
    
    uint16_t block_size_bytes;
    
    uint8_t owner_uid;
    uint8_t owner_gid;
    uint32_t last_modified;
    uint32_t created;
    uint16_t permissions; //same format as linux
    spinlock_t lock;
}vfile_t;

void vfs_init();

// vfile_t *rfopen(char *name, vfile_t dir);
vfile_t *fcreate(char *path, FS_FILE_FLAGS flags);
int fdelete(vfile_t *parent, char *child);
int fwrite(vfile_t *file_entry, void *byte_array, uint64_t offset, uint64_t count);
int fread(vfile_t *file_entry, void *byte_array, uint64_t offset, uint64_t count);
int readdir(vfile_t *file, dirent_t *buffer, uint32_t offset, uint32_t count);
int fstat(vfile_t *file, dirent_t *out);

char *resolve_relpath(char *restrict relpath, char *restrict cwd);

vfile_t *vfcreate(vfile_t *parent, char *relpath, FS_FILE_FLAGS flags);
vfile_t *rfopen(char *name, vfile_t *dir);
vfile_t *fclose(vfile_t *);
vfile_t *fopen(char *path);