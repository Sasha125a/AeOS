#ifndef VFS_H
#define VFS_H

#include "fat32.h"

#define VFS_MAX_FS    32
#define VFS_MAX_PATH  512

typedef struct {
    int in_use;
    int fs_index;
    char name[16];
    char label[12];
    fat32_fs_t fat;
} vfs_mount_t;

typedef struct {
    int mount_index;
    u32 dir_cluster;
    char cwd[VFS_MAX_PATH];
} vfs_context_t;

typedef void (*vfs_list_cb)(const char* name, int is_dir, u64 size, void* user);

int  vfs_init(void);
int  vfs_get_mount_count(void);
const vfs_mount_t* vfs_get_mount(int index);

int  vfs_chdir_fs(int fs_index);
void vfs_leave_fs(void);
vfs_context_t* vfs_get_context(void);
int  vfs_in_fs(void);

int  vfs_list(vfs_list_cb cb, void* user);
int  vfs_chdir(const char* name);
int  vfs_create(const char* name);
int  vfs_write(const char* name, const void* buf, u32 size, int append);
long vfs_read_file_to_buf(const char* name, void* buf, u32 max_size);
void vfs_refresh(void);

#endif /* VFS_H */