// fat32.c — FAT32 драйвер (чтение + запись, AHCI + USB Mass Storage)
#include "fat32.h"
#include "uart.h"

/* ============================================================
 *  Вспомогательные
 * ============================================================ */
static inline u16 rd16(const u8* p) { return (u16)p[0] | ((u16)p[1] << 8); }
static inline u32 rd32(const u8* p) {
    return (u32)p[0] | ((u32)p[1] << 8) |
           ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static int read_sector(fat32_fs_t* fs, u64 lba, void* buf) {
    if (fs->usb_dev) return xhci_msc_read(fs->usb_dev, fs->partition_lba + lba, 1, buf);
    return ahci_read(fs->disk, fs->partition_lba + lba, 1, buf);
}
static int read_sectors(fat32_fs_t* fs, u64 lba, u32 count, void* buf) {
    if (fs->usb_dev) return xhci_msc_read(fs->usb_dev, fs->partition_lba + lba, count, buf);
    return ahci_read(fs->disk, fs->partition_lba + lba, count, buf);
}
static int write_sector(fat32_fs_t* fs, u64 lba, const void* buf) {
    if (fs->usb_dev) return xhci_msc_write(fs->usb_dev, fs->partition_lba + lba, 1, buf);
    return ahci_write(fs->disk, fs->partition_lba + lba, 1, buf);
}
static int write_sectors(fat32_fs_t* fs, u64 lba, u32 count, const void* buf) {
    if (fs->usb_dev) return xhci_msc_write(fs->usb_dev, fs->partition_lba + lba, count, buf);
    return ahci_write(fs->disk, fs->partition_lba + lba, count, buf);
}

/* ============================================================
 *  Монтирование (AHCI и USB)
 * ============================================================ */
static int fat32_mount_internal(fat32_fs_t* fs, ahci_disk_t* disk,
                                xhci_usb_dev_t* usb_dev, int disk_index,
                                u64 partition_lba)
{
    u8 bpb[512];

    for (int i = 0; i < (int)sizeof(fat32_fs_t); i++) ((u8*)fs)[i] = 0;

    int rc = usb_dev
           ? xhci_msc_read(usb_dev, partition_lba, 1, bpb)
           : ahci_read(disk, partition_lba, 1, bpb);
    if (rc != 0) {
        return -1;
    }

    /* Сигнатура */
    if (bpb[510] != 0x55 || bpb[511] != 0xAA) return -1;

    /* Быстрый отсев NTFS/exFAT */
    if (bpb[3] == 'N' && bpb[4] == 'T' && bpb[5] == 'F' && bpb[6] == 'S')
        return -1;
    if (bpb[3] == 'E' && bpb[4] == 'X' && bpb[5] == 'F' && bpb[6] == 'A')
        return -1;

    u16 bytes_per_sector    = rd16(bpb + BPB_BYTES_PER_SECTOR);
    u8  sectors_per_cluster = bpb[BPB_SECTORS_PER_CLUSTER];
    u16 reserved_sectors    = rd16(bpb + BPB_RESERVED_SECTORS);
    u8  num_fats            = bpb[BPB_NUM_FATS];
    u16 total16             = rd16(bpb + BPB_TOTAL_SECTORS_16);
    u16 fat_size_16         = rd16(bpb + BPB_FAT_SIZE_16);
    u32 total32             = rd32(bpb + BPB_TOTAL_SECTORS_32);
    u32 fat_size_32         = rd32(bpb + BPB_FAT_SIZE_32);
    u32 root_cluster        = rd32(bpb + BPB_ROOT_CLUSTER);

    if (fat_size_16 != 0 || root_cluster < 2) return -1;
    if (bytes_per_sector != 512 && bytes_per_sector != 1024 &&
        bytes_per_sector != 2048 && bytes_per_sector != 4096) return -1;
    if (sectors_per_cluster == 0 ||
        (sectors_per_cluster & (sectors_per_cluster - 1)) != 0) return -1;
    if (num_fats == 0 || num_fats > 4) return -1;
    if (fat_size_32 == 0) return -1;

    fs->present             = 1;
    fs->disk                = disk;
    fs->usb_dev             = usb_dev;
    fs->disk_index          = disk_index;
    fs->partition_lba       = partition_lba;
    fs->bytes_per_sector    = bytes_per_sector;
    fs->sectors_per_cluster = sectors_per_cluster;
    fs->reserved_sectors    = reserved_sectors;
    fs->num_fats            = num_fats;
    fs->fat_size_sectors    = fat_size_32;
    fs->sectors_per_fat     = fat_size_32;
    fs->total_sectors       = total16 ? total16 : total32;
    fs->root_cluster        = root_cluster;
    fs->first_fat_sector    = reserved_sectors;
    fs->first_data_sector   = reserved_sectors + num_fats * fat_size_32;
    fs->fat_cache_sector    = 0xFFFFFFFF;

    u32 data_sectors = fs->total_sectors - fs->first_data_sector;
    fs->cluster_count = data_sectors / sectors_per_cluster;

    fs->fs_info_sector   = rd16(bpb + BPB_FS_INFO);
    fs->total_size_bytes = (u64)fs->total_sectors * bytes_per_sector;

    for (int i = 0; i < 11; i++) fs->label[i] = (char)bpb[BPB_VOL_LABEL + i];
    fs->label[11] = 0;
    for (int i = 10; i >= 0 && fs->label[i] == ' '; i--) fs->label[i] = 0;

    /* FSInfo */
    fs->free_size_bytes = 0;
    if (fs->fs_info_sector != 0 && fs->fs_info_sector < fs->total_sectors) {
        u8 fsinfo[512];
        if (read_sector(fs, fs->fs_info_sector, fsinfo) == 0) {
            if (rd32(fsinfo + 0) == 0x41615252 &&
                rd32(fsinfo + 484) == 0x61417272) {
                u32 free_clusters = rd32(fsinfo + 488);
                if (free_clusters != 0xFFFFFFFF) {
                    fs->free_size_bytes =
                        (u64)free_clusters *
                        sectors_per_cluster * bytes_per_sector;
                }
            }
        }
    }

    uart_write_string("[fat32] mounted: bps=");
    uart_write_dec(bytes_per_sector);
    uart_write_string(" spc=");
    uart_write_dec(sectors_per_cluster);
    uart_write_string(" reserved=");
    uart_write_dec(reserved_sectors);
    uart_write_string(" num_fats=");
    uart_write_dec(num_fats);
    uart_write_string(" fat_size=");
    uart_write_dec(fat_size_32);
    uart_write_string(" root_clus=");
    uart_write_dec(root_cluster);
    uart_write_string(" clusters=");
    uart_write_dec(fs->cluster_count);
    uart_write_string("\n");

    return 0;
}

int fat32_mount(fat32_fs_t* fs, ahci_disk_t* disk, int disk_index,
                u64 partition_lba)
{
    return fat32_mount_internal(fs, disk, 0, disk_index, partition_lba);
}

int fat32_mount_usb(fat32_fs_t* fs, xhci_usb_dev_t* usb_dev, int disk_index,
                    u64 partition_lba)
{
    return fat32_mount_internal(fs, 0, usb_dev, disk_index, partition_lba);
}

void fat32_unmount(fat32_fs_t* fs) { fs->present = 0; }

/* ============================================================
 *  FAT
 * ============================================================ */
static int fat_read_entry_raw(fat32_fs_t* fs, u32 cluster, u32* out_next) {
    u32 fat_offset = cluster * 4;
    u32 fat_sector = fs->first_fat_sector + (fat_offset / fs->bytes_per_sector);
    u32 ent_offset = fat_offset % fs->bytes_per_sector;

    if (fs->fat_cache_sector != fat_sector) {
        if (read_sector(fs, fat_sector, fs->fat_cache) != 0) return -1;
        fs->fat_cache_sector = fat_sector;
    }
    *out_next = rd32(fs->fat_cache + ent_offset) & 0x0FFFFFFF;
    return 0;
}

u32 fat32_next_cluster(fat32_fs_t* fs, u32 cluster) {
    u32 next = 0;
    if (fat_read_entry_raw(fs, cluster, &next) != 0) return 0;
    if (next >= FAT32_EOF_MIN && next <= FAT32_EOF_MAX) return 0;
    if (next == FAT32_BAD || next == FAT32_FREE) return 0;
    if (next < 2 || next >= fs->cluster_count + 2) return 0;
    return next;
}

/* ============================================================
 *  Кластеры
 * ============================================================ */
static u64 cluster_to_lba(fat32_fs_t* fs, u32 cluster) {
    return (u64)fs->first_data_sector +
           (u64)(cluster - 2) * fs->sectors_per_cluster;
}

int fat32_read_cluster(fat32_fs_t* fs, u32 cluster, void* buf) {
    if (cluster < 2 || cluster >= fs->cluster_count + 2) return -1;
    u64 lba = cluster_to_lba(fs, cluster);
    return read_sectors(fs, lba, fs->sectors_per_cluster, buf);
}

long fat32_read_chain(fat32_fs_t* fs, u32 cluster,
                      u8* buffer, u64 max_bytes)
{
    u64 copied = 0;
    u32 cluster_size = fs->sectors_per_cluster * fs->bytes_per_sector;
    u32 cur = cluster;

    while (cur >= 2 && cur < fs->cluster_count + 2) {
        if (copied >= max_bytes) break;

        u64 to_copy = cluster_size;
        if (copied + to_copy > max_bytes) to_copy = max_bytes - copied;

        if (to_copy == cluster_size) {
            if (fat32_read_cluster(fs, cur, buffer + copied) != 0) return -1;
        } else {
            u64 lba = cluster_to_lba(fs, cur);
            u32 sectors = (u32)((to_copy + fs->bytes_per_sector - 1) /
                                fs->bytes_per_sector);
            if (read_sectors(fs, lba, sectors, buffer + copied) != 0)
                return -1;
        }
        copied += to_copy;

        u32 next = fat32_next_cluster(fs, cur);
        if (next == 0) break;
        cur = next;
    }
    return (long)copied;
}

/* ============================================================
 *  Имена
 * ============================================================ */
void fat32_parse_short_name(const fat_dir_entry_t* de, char* out) {
    int o = 0;
    u8 case_flags = de->ntres;

    if (de->name[0] == 0x05) out[o++] = (char)0xE5;
    else if (de->name[0] != ' ') {
        char c = (char)de->name[0];
        if ((case_flags & 0x08) && (c >= 'A' && c <= 'Z')) c = c - 'A' + 'a';
        out[o++] = c;
    }

    for (int i = 1; i < 8; i++) {
        if (de->name[i] == ' ') break;
        char c = (char)de->name[i];
        if ((case_flags & 0x08) && (c >= 'A' && c <= 'Z')) c = c - 'A' + 'a';
        out[o++] = c;
    }

    int has_ext = 0;
    for (int i = 8; i < 11; i++) if (de->name[i] != ' ') { has_ext = 1; break; }

    if (has_ext) {
        out[o++] = '.';
        for (int i = 8; i < 11; i++) {
            if (de->name[i] == ' ') break;
            char c = (char)de->name[i];
            if ((case_flags & 0x10) && (c >= 'A' && c <= 'Z')) c = c - 'A' + 'a';
            out[o++] = c;
        }
    }
    out[o] = 0;
}

int fat32_lfn_to_name(const u16* lfn, int lfn_len, char* out, int out_max) {
    if (!lfn || !out || out_max <= 0) return 0;
    int o = 0;
    for (int i = 0; i < lfn_len && o < out_max - 4; i++) {
        u16 c = lfn[i];
        if (c == 0x0000 || c == 0xFFFF) break;
        if (c < 0x80) {
            out[o++] = (char)c;
        } else if (c < 0x800) {
            out[o++] = (char)(0xC0 | (c >> 6));
            out[o++] = (char)(0x80 | (c & 0x3F));
        } else {
            out[o++] = (char)(0xE0 | (c >> 12));
            out[o++] = (char)(0x80 | ((c >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (c & 0x3F));
        }
    }
    out[o] = 0;
    return o;
}

static int is_dot_entry(const u8 name[11]) {
    if (name[0] == '.' && name[1] == ' ') return 1;
    if (name[0] == '.' && name[1] == '.' && name[2] == ' ') return 1;
    return 0;
}

/* ============================================================
 *  Поиск в каталоге
 * ============================================================ */
int fat32_find_in_dir(fat32_fs_t* fs, u32 dir_cluster,
                      const char* name, fat_dir_entry_t* out_entry)
{
    if (!fs || !name || !out_entry) return -1;

    int want_dot    = (name[0] == '.' && name[1] == 0);
    int want_dotdot = (name[0] == '.' && name[1] == '.' && name[2] == 0);

    u32 cluster_size = fs->sectors_per_cluster * fs->bytes_per_sector;
    static u8 s_dirbuf[128 * 1024];
    if (cluster_size > sizeof(s_dirbuf)) return -1;

    u32 cur = dir_cluster ? dir_cluster : fs->root_cluster;

    u8 short83[11];
    for (int k = 0; k < 11; k++) short83[k] = ' ';

    if (!want_dot && !want_dotdot) {
        char upper[FAT32_MAX_NAME];
        int i = 0;
        while (name[i] && i < FAT32_MAX_NAME - 1) {
            char c = name[i];
            if (c >= 'a' && c <= 'z') c = c - 'a' + 'A';
            upper[i] = c;
            i++;
        }
        upper[i] = 0;

        const char* p = upper;
        int pos = 0;
        while (*p && *p != '.' && pos < 8) short83[pos++] = (u8)*p++;
        while (*p && *p != '.') p++;
        if (*p == '.') {
            p++; pos = 8;
            while (*p && pos < 11) short83[pos++] = (u8)*p++;
        }
    } else if (want_dot) {
        short83[0] = '.';
    } else if (want_dotdot) {
        short83[0] = '.'; short83[1] = '.';
    }

    while (cur >= 2 && cur < fs->cluster_count + 2) {
        if (fat32_read_cluster(fs, cur, s_dirbuf) != 0) return -1;

        u32 entries = cluster_size / 32;
        u16 lfn_buf[FAT32_MAX_NAME];
        int lfn_len = 0;
        int lfn_valid = 0;

        for (u32 e = 0; e < entries; e++) {
            u8* p = s_dirbuf + e * 32;
            u8 first = p[0];
            u8 attr  = p[11];

            if (first == 0x00) return 0;
            if (first == 0xE5) { lfn_len = 0; lfn_valid = 0; continue; }

            if (attr == FAT_ATTR_LFN) {
                fat_lfn_entry_t* lfn = (fat_lfn_entry_t*)p;
                if (lfn->ord & 0x40) {
                    for (int k = 0; k < FAT32_MAX_NAME; k++) lfn_buf[k] = 0;
                    lfn_len = 0;
                }
                u8 ord = lfn->ord & 0x3F;
                if (ord == 0 || ord > 20) {
                    lfn_len = 0; lfn_valid = 0;
                    continue;
                }
                int base = (ord - 1) * 13;
                for (int k = 0; k < 5; k++)
                    if (base + k < FAT32_MAX_NAME) lfn_buf[base + k] = lfn->name1[k];
                for (int k = 0; k < 6; k++)
                    if (base + 5 + k < FAT32_MAX_NAME) lfn_buf[base + 5 + k] = lfn->name2[k];
                for (int k = 0; k < 2; k++)
                    if (base + 11 + k < FAT32_MAX_NAME) lfn_buf[base + 11 + k] = lfn->name3[k];

                int new_len = base + 13;
                if (new_len > lfn_len) lfn_len = new_len;
                lfn_valid = 1;
                continue;
            }

            if (attr & FAT_ATTR_VOLUME_ID) {
                lfn_len = 0; lfn_valid = 0;
                continue;
            }

            fat_dir_entry_t* de = (fat_dir_entry_t*)p;

            if (want_dot || want_dotdot) {
                if (de->name[0] == short83[0] &&
                    de->name[1] == short83[1]) {
                    for (int k = 0; k < 32; k++)
                        ((u8*)out_entry)[k] = p[k];
                    return 1;
                }
                lfn_len = 0; lfn_valid = 0;
                continue;
            }

            if (is_dot_entry(de->name)) {
                lfn_len = 0; lfn_valid = 0;
                continue;
            }

            if (lfn_valid && lfn_len > 0) {
                char human[FAT32_MAX_NAME];
                fat32_lfn_to_name(lfn_buf, lfn_len, human, sizeof(human));

                int match = 1;
                int j = 0;
                for (; human[j] && name[j]; j++) {
                    char a = human[j];
                    char b = name[j];
                    if (a >= 'a' && a <= 'z') a = a - 'a' + 'A';
                    if (b >= 'a' && b <= 'z') b = b - 'a' + 'A';
                    if (a != b) { match = 0; break; }
                }
                if (human[j] || name[j]) match = 0;

                if (match) {
                    for (int k = 0; k < 32; k++)
                        ((u8*)out_entry)[k] = p[k];
                    return 1;
                }
            }

            {
                int eq = 1;
                for (int k = 0; k < 11; k++) {
                    if (de->name[k] != short83[k]) { eq = 0; break; }
                }
                if (eq) {
                    for (int k = 0; k < 32; k++)
                        ((u8*)out_entry)[k] = p[k];
                    return 1;
                }
            }

            lfn_len = 0; lfn_valid = 0;
        }

        u32 next = fat32_next_cluster(fs, cur);
        if (next == 0) break;
        cur = next;
    }
    return 0;
}

/* ============================================================
 *  Чтение файла
 * ============================================================ */
long fat32_read_file(fat32_fs_t* fs, u32 first_cluster,
                     u32 file_size, u8* buffer, u64 max_bytes)
{
    if (file_size == 0) return 0;
    u64 to_read = file_size;
    if (to_read > max_bytes) to_read = max_bytes;
    if (first_cluster < 2) return 0;
    return fat32_read_chain(fs, first_cluster, buffer, to_read);
}

int fat_write_entry_raw(fat32_fs_t* fs, u32 cluster, u32 next_value) {
    u32 fat_offset = cluster * 4;
    u32 fat_sector = fs->first_fat_sector + (fat_offset / fs->bytes_per_sector);
    u32 ent_offset = fat_offset % fs->bytes_per_sector;

    u8 sector_buf[512];
    if (read_sector(fs, fat_sector, sector_buf) != 0) {
        uart_write_string("[fat32] ERR fat_write_entry_raw: read_sector failed lba=");
        uart_write_dec(fs->partition_lba + fat_sector);
        uart_write_string("\n");
        return -1;
    }

    u32 current_val = rd32(sector_buf + ent_offset);
    next_value = (next_value & 0x0FFFFFFF) | (current_val & 0xF0000000);

    sector_buf[ent_offset + 0] = (u8)(next_value & 0xFF);
    sector_buf[ent_offset + 1] = (u8)((next_value >> 8) & 0xFF);
    sector_buf[ent_offset + 2] = (u8)((next_value >> 16) & 0xFF);
    sector_buf[ent_offset + 3] = (u8)((next_value >> 24) & 0xFF);

    if (write_sector(fs, fat_sector, sector_buf) != 0) {
        uart_write_string("[fat32] ERR fat_write_entry_raw: write_sector failed lba=");
        uart_write_dec(fs->partition_lba + fat_sector);
        uart_write_string(" cluster=");
        uart_write_dec(cluster);
        uart_write_string("\n");
        return -1;
    }

    if (fs->fat_cache_sector == fat_sector) {
        fs->fat_cache_sector = 0xFFFFFFFF;
    }
    return 0;
}

u32 fat32_allocate_cluster(fat32_fs_t* fs, u32 last_cluster) {
    u8 sector_buf[512];
    u32 total_fat_sectors = fs->fat_size_sectors;

    for (u32 sector = 0; sector < total_fat_sectors; sector++) {
        u32 fat_sector = fs->first_fat_sector + sector;
        if (read_sector(fs, fat_sector, sector_buf) != 0) {
            return 0;
        }

        for (u32 off = 0; off < fs->bytes_per_sector; off += 4) {
            u32 cluster = (sector * fs->bytes_per_sector + off) / 4;
            if (cluster < 2 || cluster >= fs->cluster_count + 2) continue;
            u32 val = rd32(sector_buf + off) & 0x0FFFFFFF;
            if (val == FAT32_FREE) {
                if (fat_write_entry_raw(fs, cluster, 0x0FFFFFFF) != 0) return 0;
                if (last_cluster >= 2) {
                    if (fat_write_entry_raw(fs, last_cluster, cluster) != 0) return 0;
                }
                return cluster;
            }
        }
    }
    uart_write_string("[fat32] Носитель заполнен (нет свободных кластеров)\n");
    return 0;
}

int fat32_write_cluster(fat32_fs_t* fs, u32 cluster, const void* buf) {
    if (cluster < 2 || cluster >= fs->cluster_count + 2) return -1;
    u64 lba = fs->first_data_sector + (u64)(cluster - 2) * fs->sectors_per_cluster;
    return write_sectors(fs, lba, fs->sectors_per_cluster, buf);
}

static int prepare_83_name(const char* src, u8* dst_name, u8* out_ntres) {
    for (int i = 0; i < 11; i++) dst_name[i] = ' ';
    *out_ntres = 0;

    int len = 0;
    while (src[len]) len++;
    if (len == 0 || len > 12) return -1;

    int dot_pos = -1;
    for (int i = 0; i < len; i++) {
        if (src[i] == '.') { dot_pos = i; break; }
    }
    int name_len = (dot_pos == -1) ? len : dot_pos;
    int ext_len = (dot_pos == -1) ? 0 : (len - dot_pos - 1);
    if (name_len > 8 || ext_len > 3) return -1;

    int has_lower_name = 0, has_upper_name = 0;
    for (int i = 0; i < name_len; i++) {
        if (src[i] >= 'a' && src[i] <= 'z') has_lower_name = 1;
        if (src[i] >= 'A' && src[i] <= 'Z') has_upper_name = 1;
    }
    int has_lower_ext = 0, has_upper_ext = 0;
    for (int i = 0; i < ext_len; i++) {
        char c = src[dot_pos + 1 + i];
        if (c >= 'a' && c <= 'z') has_lower_ext = 1;
        if (c >= 'A' && c <= 'Z') has_upper_ext = 1;
    }

    if ((has_lower_name && has_upper_name) || (has_lower_ext && has_upper_ext))
        return -1;

    if (has_lower_name) *out_ntres |= 0x08;
    if (has_lower_ext)  *out_ntres |= 0x10;

    for (int i = 0; i < name_len; i++) {
        char c = src[i];
        if (c >= 'a' && c <= 'z') c = c - 'a' + 'A';
        dst_name[i] = (u8)c;
    }
    for (int i = 0; i < ext_len; i++) {
        char c = src[dot_pos + 1 + i];
        if (c >= 'a' && c <= 'z') c = c - 'a' + 'A';
        dst_name[8 + i] = (u8)c;
    }
    return 0;
}

int fat32_add_entry_in_dir(fat32_fs_t* fs, u32 dir_cluster,
                           const u8 name83[11], u8 attr, u8 ntres,
                           u32 first_cluster)
{
    u32 cluster_size = fs->sectors_per_cluster * fs->bytes_per_sector;
    static u8 dir_buf[32 * 1024] __attribute__((aligned(4096)));
    u32 cur_cluster = dir_cluster ? dir_cluster : fs->root_cluster;
    u32 prev_cluster = 0;

    uart_write_string("[fat32] add_entry: dir_clus=");
    uart_write_dec(cur_cluster);
    uart_write_string(" first_clus=");
    uart_write_dec(first_cluster);
    uart_write_string("\n");

    while (cur_cluster >= 2 && cur_cluster < fs->cluster_count + 2) {
        if (fat32_read_cluster(fs, cur_cluster, dir_buf) != 0) {
            uart_write_string("[fat32] ERR add_entry: read_cluster failed clus=");
            uart_write_dec(cur_cluster);
            uart_write_string("\n");
            return -1;
        }

        u32 entries_per_cluster = cluster_size / 32;
        for (u32 e = 0; e < entries_per_cluster; e++) {
            u8* entry_ptr = dir_buf + e * 32;
            u8 first_byte = entry_ptr[0];
            if (first_byte == 0x00 || first_byte == 0xE5) {
                fat_dir_entry_t* de = (fat_dir_entry_t*)entry_ptr;
                for (int i = 0; i < 11; i++) de->name[i] = name83[i];
                de->attr = attr;
                de->ntres = ntres;
                de->crt_time_tenth = 0;
                de->crt_time = 0; de->crt_date = 0; de->lst_acc_date = 0;
                de->wrt_time = 0; de->wrt_date = 0;
                de->fst_clus_hi = (u16)((first_cluster >> 16) & 0xFFFF);
                de->fst_clus_lo = (u16)(first_cluster & 0xFFFF);
                de->file_size = 0;
                if (fat32_write_cluster(fs, cur_cluster, dir_buf) != 0) {
                    uart_write_string("[fat32] ERR add_entry: write_cluster failed clus=");
                    uart_write_dec(cur_cluster);
                    uart_write_string("\n");
                    return -1;
                }
                uart_write_string("[fat32] add_entry: OK in clus=");
                uart_write_dec(cur_cluster);
                uart_write_string(" slot=");
                uart_write_dec(e);
                uart_write_string("\n");
                return 0;
            }
        }
        prev_cluster = cur_cluster;
        cur_cluster = fat32_next_cluster(fs, cur_cluster);
    }

    uart_write_string("[fat32] add_entry: expanding dir after clus=");
    uart_write_dec(prev_cluster);
    uart_write_string("\n");

    u32 new_dir_cluster = fat32_allocate_cluster(fs, prev_cluster);
    if (new_dir_cluster == 0) {
        uart_write_string("[fat32] ERR add_entry: allocate_cluster for dir failed\n");
        return -1;
    }

    for (u32 i = 0; i < cluster_size; i++) dir_buf[i] = 0;
    fat_dir_entry_t* de = (fat_dir_entry_t*)dir_buf;
    for (int i = 0; i < 11; i++) de->name[i] = name83[i];
    de->attr = attr; de->ntres = ntres;
    de->fst_clus_hi = (u16)((first_cluster >> 16) & 0xFFFF);
    de->fst_clus_lo = (u16)(first_cluster & 0xFFFF);
    de->file_size = 0;
    int wrc = fat32_write_cluster(fs, new_dir_cluster, dir_buf);
    if (wrc != 0) {
        uart_write_string("[fat32] ERR add_entry: write new_dir_cluster failed clus=");
        uart_write_dec(new_dir_cluster);
        uart_write_string("\n");
    }
    return wrc;
}

int fat32_create_file(fat32_fs_t* fs, u32 dir_cluster,
                      const char* name, u8 attr)
{
    uart_write_string("[fat32] create_file: name=");
    uart_write_string(name);
    uart_write_string(" usb=");
    uart_write_dec(fs->usb_dev ? 1 : 0);
    uart_write_string("\n");

    fat_dir_entry_t old_de;
    int find_rc = fat32_find_in_dir(fs, dir_cluster, name, &old_de);
    if (find_rc == 1) {
        uart_write_string("[fat32] ERR create_file: already exists (-2)\n");
        return -2;
    }
    if (find_rc < 0) {
        uart_write_string("[fat32] ERR create_file: find_in_dir I/O error (-1)\n");
        return -1;
    }

    u8 name83[11];
    u8 ntres = 0;
    if (prepare_83_name(name, name83, &ntres) != 0) {
        uart_write_string("[fat32] ERR create_file: bad 8.3 name (-1)\n");
        return -1;
    }

    u32 first_cluster = fat32_allocate_cluster(fs, 0);
    if (first_cluster == 0) {
        uart_write_string("[fat32] ERR create_file: allocate_cluster failed (-3)\n");
        return -3;
    }

    int add_rc = fat32_add_entry_in_dir(fs, dir_cluster, name83, attr, ntres,
                                        first_cluster);
    if (add_rc != 0) {
        uart_write_string("[fat32] ERR create_file: add_entry_in_dir failed\n");
    }
    return add_rc;
}

long fat32_write_file(fat32_fs_t* fs, u32 dir_cluster, const char* name,
                      const u8* buffer, u32 size, int append)
{
    u32 cur_dir_cluster = dir_cluster ? dir_cluster : fs->root_cluster;
    static u8 dir_buf[32 * 1024];
    u32 cluster_size = fs->sectors_per_cluster * fs->bytes_per_sector;

    u32 file_entry_cluster = 0;
    u32 file_entry_index = 0;
    fat_dir_entry_t* target_de = 0;
    u32 temp_cluster = cur_dir_cluster;
    int found = 0;

    while (temp_cluster >= 2 && temp_cluster < fs->cluster_count + 2) {
        if (fat32_read_cluster(fs, temp_cluster, dir_buf) != 0) return -1;

        u32 entries = cluster_size / 32;
        for (u32 e = 0; e < entries; e++) {
            u8* p = dir_buf + e * 32;
            if (p[0] == 0x00) break;
            if (p[0] == 0xE5 || p[11] == FAT_ATTR_LFN) continue;

            fat_dir_entry_t* de = (fat_dir_entry_t*)p;
            char human[512];
            fat32_parse_short_name(de, human);

            int match = 1;
            int j = 0;
            for (; human[j] && name[j]; j++) {
                char a = human[j]; char b = name[j];
                if (a >= 'a' && a <= 'z') a = a - 'a' + 'A';
                if (b >= 'a' && b <= 'z') b = b - 'a' + 'A';
                if (a != b) { match = 0; break; }
            }
            if (human[j] || name[j]) match = 0;

            if (match) {
                file_entry_cluster = temp_cluster;
                file_entry_index = e;
                target_de = de;
                found = 1;
                break;
            }
        }
        if (found) break;
        temp_cluster = fat32_next_cluster(fs, temp_cluster);
    }

    if (!found) return -1;

    u32 file_cluster = ((u32)target_de->fst_clus_hi << 16) | target_de->fst_clus_lo;
    u32 current_size = target_de->file_size;

    const u8* cluster_data = buffer;
    u32 bytes_written = 0;
    u32 bytes_left = size;
    u32 active_cluster = file_cluster;

    if (append && current_size > 0) {
        while (1) {
            u32 next = fat32_next_cluster(fs, active_cluster);
            if (next == 0) break;
            active_cluster = next;
        }
        active_cluster = fat32_allocate_cluster(fs, active_cluster);
    }

    static u8 write_buf[128 * 1024] __attribute__((aligned(4096)));
    if (cluster_size > sizeof(write_buf)) return -1;

    while (bytes_left > 0) {
        for (u32 i = 0; i < cluster_size; i++) write_buf[i] = 0;

        u32 to_write = (bytes_left > cluster_size) ? cluster_size : bytes_left;
        for (u32 i = 0; i < to_write; i++) {
            write_buf[i] = cluster_data[bytes_written + i];
        }

        if (fat32_write_cluster(fs, active_cluster, write_buf) != 0) return -1;
        bytes_written += to_write;
        bytes_left -= to_write;

        if (bytes_left > 0) {
            u32 next_cluster = fat32_allocate_cluster(fs, active_cluster);
            if (next_cluster == 0) return -1;
            active_cluster = next_cluster;
        }
    }

    if (fat32_read_cluster(fs, file_entry_cluster, dir_buf) != 0) return -1;
    target_de = (fat_dir_entry_t*)(dir_buf + file_entry_index * 32);

    if (append) target_de->file_size += bytes_written;
    else        target_de->file_size = bytes_written;

    if (fat32_write_cluster(fs, file_entry_cluster, dir_buf) != 0) return -1;

    return (long)bytes_written;
}