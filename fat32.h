#ifndef FAT32_H
#define FAT32_H

#include "boot_info.h"
#include "ahci.h"
#include "xhci.h"

/* ---------- Атрибуты ---------- */
#define FAT_ATTR_READ_ONLY  0x01
#define FAT_ATTR_HIDDEN     0x02
#define FAT_ATTR_SYSTEM     0x04
#define FAT_ATTR_VOLUME_ID  0x08
#define FAT_ATTR_DIRECTORY  0x10
#define FAT_ATTR_ARCHIVE    0x20
#define FAT_ATTR_LFN        0x0F   /* 0x01|0x02|0x04|0x08 */

/* ---------- BPB offsets ---------- */
#define BPB_BYTES_PER_SECTOR    11
#define BPB_SECTORS_PER_CLUSTER 13
#define BPB_RESERVED_SECTORS    14
#define BPB_NUM_FATS            16
#define BPB_ROOT_ENTRIES        17
#define BPB_TOTAL_SECTORS_16    19
#define BPB_MEDIA               21
#define BPB_FAT_SIZE_16         22
#define BPB_SECTORS_PER_TRACK   24
#define BPB_NUM_HEADS           26
#define BPB_HIDDEN_SECTORS      28
#define BPB_TOTAL_SECTORS_32    32
#define BPB_FAT_SIZE_32         36
#define BPB_EXT_FLAGS           40
#define BPB_FS_VERSION          42
#define BPB_ROOT_CLUSTER        44
#define BPB_FS_INFO             48
#define BPB_BACKUP_BOOT         50
#define BPB_DRIVE_NUM           64
#define BPB_BOOT_SIG            66
#define BPB_VOL_ID              67
#define BPB_VOL_LABEL           71
#define BPB_FS_TYPE             82

#define FAT32_EOF               0x0FFFFFF8
#define FAT32_EOF_MIN           0x0FFFFFF8
#define FAT32_EOF_MAX           0x0FFFFFFF
#define FAT32_BAD               0x0FFFFFF7
#define FAT32_FREE              0x00000000

#define FAT32_MAX_PATH          512
#define FAT32_MAX_NAME          512

/* ---------- 8.3 directory entry (32 bytes) ---------- */
typedef struct {
    u8  name[11];
    u8  attr;
    u8  ntres;
    u8  crt_time_tenth;
    u16 crt_time;
    u16 crt_date;
    u16 lst_acc_date;
    u16 fst_clus_hi;
    u16 wrt_time;
    u16 wrt_date;
    u16 fst_clus_lo;
    u32 file_size;
} __attribute__((packed)) fat_dir_entry_t;

/* ---------- LFN entry (32 bytes) ---------- */
typedef struct {
    u8  ord;
    u16 name1[5];
    u8  attr;
    u8  type;
    u8  chksum;
    u16 name2[6];
    u16 fst_clus_lo;
    u16 name3[2];
} __attribute__((packed)) fat_lfn_entry_t;

/* ---------- Смонтированная ФС ---------- */
typedef struct {
    int             present;
    int             disk_index;
    ahci_disk_t*    disk;
    xhci_usb_dev_t* usb_dev;
    u64             partition_lba;

    u32             bytes_per_sector;
    u32             sectors_per_cluster;
    u32             reserved_sectors;
    u32             num_fats;
    u32             fat_size_sectors;
    u32             total_sectors;
    u32             root_cluster;
    u32             first_data_sector;
    u32             first_fat_sector;
    u32             cluster_count;
    u32             sectors_per_fat;
    u32             fs_info_sector;
    char            label[12];
    u64             total_size_bytes;
    u64             free_size_bytes;

    u32             fat_cache_sector;
    u8              fat_cache[512];
} fat32_fs_t;

/* ---------- API ---------- */
int  fat32_mount(fat32_fs_t* fs, ahci_disk_t* disk, int disk_index,
                 u64 partition_lba);
int  fat32_mount_usb(fat32_fs_t* fs, xhci_usb_dev_t* usb_dev, int disk_index,
                     u64 partition_lba);
void fat32_unmount(fat32_fs_t* fs);

int  fat32_read_cluster(fat32_fs_t* fs, u32 cluster, void* buf);
u32  fat32_next_cluster(fat32_fs_t* fs, u32 cluster);
long fat32_read_chain(fat32_fs_t* fs, u32 cluster,
                      u8* buffer, u64 max_bytes);

void fat32_parse_short_name(const fat_dir_entry_t* de, char* out);
int  fat32_lfn_to_name(const u16* lfn, int lfn_len, char* out, int out_max);

int  fat32_find_in_dir(fat32_fs_t* fs, u32 dir_cluster,
                       const char* name, fat_dir_entry_t* out_entry);

long fat32_read_file(fat32_fs_t* fs, u32 first_cluster,
                     u32 file_size, u8* buffer, u64 max_bytes);

int  fat_write_entry_raw(fat32_fs_t* fs, u32 cluster, u32 next_value);
u32  fat32_allocate_cluster(fat32_fs_t* fs, u32 last_cluster);
int  fat32_write_cluster(fat32_fs_t* fs, u32 cluster, const void* buf);
int  fat32_add_entry_in_dir(fat32_fs_t* fs, u32 dir_cluster,
                            const u8 name83[11], u8 attr, u8 ntres,
                            u32 first_cluster);
int  fat32_create_file(fat32_fs_t* fs, u32 dir_cluster,
                       const char* name, u8 attr);
long fat32_write_file(fat32_fs_t* fs, u32 dir_cluster, const char* name,
                      const u8* buffer, u32 size, int append);

#endif /* FAT32_H */