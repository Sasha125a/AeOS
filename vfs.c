// vfs.c — VFS-слой над FAT32 (AHCI + USB Mass Storage)
#include "vfs.h"
#include "ahci.h"
#include "xhci.h"
#include "uart.h"

static vfs_mount_t   g_mounts[VFS_MAX_FS];
static int           g_mount_count = 0;
static vfs_context_t g_ctx = { -1, 0, "" };

/* ============================================================
 *  Универсальное блочное чтение (AHCI или USB)
 * ============================================================ */
static int blk_read(ahci_disk_t* disk, xhci_usb_dev_t* usb,
                    u64 lba, u32 count, void* buf)
{
    if (usb) return xhci_msc_read(usb, lba, count, buf);
    return ahci_read(disk, lba, count, buf);
}

/* ============================================================
 *  MBR
 * ============================================================ */
static int parse_mbr_partitions_blk(ahci_disk_t* disk, xhci_usb_dev_t* usb,
                                    u64* partition_lbas, int max)
{
    u8 mbr[512];
    if (blk_read(disk, usb, 0, 1, mbr) != 0) return 0;
    if (mbr[510] != 0x55 || mbr[511] != 0xAA) return 0;
    if (mbr[446 + 4] == 0xEE) return -1;   /* GPT */

    int found = 0;
    for (int i = 0; i < 4 && found < max; i++) {
        u8* e = mbr + 446 + i * 16;
        u8  type = e[4];
        u32 lba  = (u32)e[8]  | ((u32)e[9]  << 8) |
                   ((u32)e[10] << 16) | ((u32)e[11] << 24);
        u32 size = (u32)e[12] | ((u32)e[13] << 8) |
                   ((u32)e[14] << 16) | ((u32)e[15] << 24);
        if (size == 0) continue;
        if (type == 0x0B || type == 0x0C || type == 0xEF) {
            partition_lbas[found++] = lba;
            uart_write_string("[vfs] MBR candidate at LBA ");
            uart_write_dec(lba);
            uart_write_string(" type=0x");
            uart_write_hex(type);
            uart_write_string("\n");
        }
    }
    return found;
}

/* ============================================================
 *  GPT
 * ============================================================ */
static int parse_gpt_partitions_blk(ahci_disk_t* disk, xhci_usb_dev_t* usb,
                                    u64* partition_lbas, int max)
{
    u8 hdr[512];
    if (blk_read(disk, usb, 1, 1, hdr) != 0) return 0;
    if (hdr[0] != 'E' || hdr[1] != 'F' ||
        hdr[2] != 'I' || hdr[3] != ' ') return 0;

    u64 part_lba  = *(u32*)(hdr + 72);
    u32 num_parts = *(u32*)(hdr + 80);
    u32 part_size = *(u32*)(hdr + 84);

    if (part_size < 128 || part_size > 4096) return 0;
    if (num_parts == 0 || num_parts > 128) num_parts = 128;

    static u8 entries_buf[128 * 128];
    u32 total_bytes = num_parts * part_size;
    if (total_bytes > sizeof(entries_buf)) total_bytes = sizeof(entries_buf);

    u32 sectors = (total_bytes + 511) / 512;
    if (blk_read(disk, usb, part_lba, sectors, entries_buf) != 0) return 0;

    int found = 0;
    for (u32 i = 0; i < num_parts && found < max; i++) {
        u8* entry = entries_buf + i * part_size;

        int all_zero = 1;
        for (int k = 0; k < 16; k++) {
            if (entry[k] != 0) { all_zero = 0; break; }
        }
        if (all_zero) continue;

        u64 first_lba = *(u64*)(entry + 32);
        u64 last_lba  = *(u64*)(entry + 40);
        if (last_lba <= first_lba) continue;

        partition_lbas[found++] = first_lba;
        uart_write_string("[vfs] GPT partition ");
        uart_write_dec(i);
        uart_write_string(" LBA=");
        uart_write_dec(first_lba);
        uart_write_string(" size=");
        uart_write_dec((last_lba - first_lba + 1) / 2048);
        uart_write_string(" MB\n");
    }
    return found;
}

static void vfs_register_mount(vfs_mount_t* m, int dev_idx, int part_idx,
                               u64 lba, int is_usb)
{
    m->in_use   = 1;
    m->fs_index = g_mount_count;

    char* p = m->name;
    p[0] = 'f'; p[1] = 's';
    int n = g_mount_count;
    char tmp[8]; int ti = 0;
    if (n == 0) tmp[ti++] = '0';
    else while (n > 0) { tmp[ti++] = '0' + (n % 10); n /= 10; }
    int pi = 2;
    while (ti > 0) p[pi++] = tmp[--ti];
    p[pi] = 0;

    for (int i = 0; i < 12; i++) m->label[i] = m->fat.label[i];

    uart_write_string("[vfs] mounted ");
    uart_write_string(m->name);
    uart_write_string(is_usb ? " (usb " : " (disk ");
    uart_write_dec(dev_idx);
    uart_write_string(" part ");
    uart_write_dec(part_idx);
    uart_write_string(" lba=");
    uart_write_dec(lba);
    uart_write_string(") label=\"");
    uart_write_string(m->label);
    uart_write_string("\" size=");
    uart_write_dec(m->fat.total_size_bytes / (1024 * 1024));
    uart_write_string(" MB\n");

    g_mount_count++;
}

/* ============================================================
 *  Init
 * ============================================================ */
int vfs_init(void) {
    uart_write_string("[vfs] init...\n");
    g_mount_count = 0;

    /* 1. Сканируем AHCI-диски */
    int disks = ahci_get_disk_count();
    for (int d = 0; d < disks; d++) {
        ahci_disk_t* disk = ahci_get_disk(d);
        if (!disk || !disk->present) continue;

        u64 part_lbas[16];
        int n_parts = parse_mbr_partitions_blk(disk, 0, part_lbas, 16);
        if (n_parts == -1) {
            uart_write_string("[vfs] disk ");
            uart_write_dec(d);
            uart_write_string(": GPT detected\n");
            n_parts = parse_gpt_partitions_blk(disk, 0, part_lbas, 16);
        }
        if (n_parts == 0) {
            uart_write_string("[vfs] disk ");
            uart_write_dec(d);
            uart_write_string(": no partition table, trying superfloppy\n");
            part_lbas[0] = 0;
            n_parts = 1;
        }

        for (int k = 0; k < n_parts; k++) {
            if (g_mount_count >= VFS_MAX_FS) break;

            vfs_mount_t* m = &g_mounts[g_mount_count];
            for (int i = 0; i < (int)sizeof(vfs_mount_t); i++) ((u8*)m)[i] = 0;

            if (fat32_mount(&m->fat, disk, d, part_lbas[k]) != 0) {
                uart_write_string("[vfs] part ");
                uart_write_dec(k);
                uart_write_string(" (lba=");
                uart_write_dec(part_lbas[k]);
                uart_write_string("): not FAT32\n");
                continue;
            }

            vfs_register_mount(m, d, k, part_lbas[k], 0);
        }
    }

    /* 2. Сканируем USB Mass Storage устройства из xHCI */
    int usb_cnt = xhci_get_device_count();
    for (int u = 0; u < usb_cnt; u++) {
        xhci_usb_dev_t* udev = xhci_get_device(u);
        if (!udev || !udev->present || !udev->is_msc) continue;

        u64 part_lbas[16];
        int n_parts = parse_mbr_partitions_blk(0, udev, part_lbas, 16);
        if (n_parts == -1) {
            uart_write_string("[vfs] usb ");
            uart_write_dec(u);
            uart_write_string(": GPT detected\n");
            n_parts = parse_gpt_partitions_blk(0, udev, part_lbas, 16);
        }
        if (n_parts == 0) {
            uart_write_string("[vfs] usb ");
            uart_write_dec(u);
            uart_write_string(": no partition table, trying superfloppy\n");
            part_lbas[0] = 0;
            n_parts = 1;
        }

        for (int k = 0; k < n_parts; k++) {
            if (g_mount_count >= VFS_MAX_FS) break;

            vfs_mount_t* m = &g_mounts[g_mount_count];
            for (int i = 0; i < (int)sizeof(vfs_mount_t); i++) ((u8*)m)[i] = 0;

            if (fat32_mount_usb(&m->fat, udev, u, part_lbas[k]) != 0) {
                uart_write_string("[vfs] usb part ");
                uart_write_dec(k);
                uart_write_string(" (lba=");
                uart_write_dec(part_lbas[k]);
                uart_write_string("): not FAT32\n");
                continue;
            }

            vfs_register_mount(m, u, k, part_lbas[k], 1);
        }
    }

    uart_write_string("[vfs] init done, mounts=");
    uart_write_dec(g_mount_count);
    uart_write_string("\n");
    return (g_mount_count > 0) ? 0 : -1;
}

int vfs_get_mount_count(void) { return g_mount_count; }
const vfs_mount_t* vfs_get_mount(int index) {
    if (index < 0 || index >= g_mount_count) return 0;
    if (!g_mounts[index].in_use) return 0;
    return &g_mounts[index];
}

/* ============================================================
 *  Вход/выход в ФС
 * ============================================================ */
int vfs_chdir_fs(int fs_index) {
    if (fs_index < 0 || fs_index >= g_mount_count) return -1;
    if (!g_mounts[fs_index].in_use) return -1;
    g_ctx.mount_index = fs_index;
    g_ctx.dir_cluster = g_mounts[fs_index].fat.root_cluster;
    g_ctx.cwd[0] = '/';
    g_ctx.cwd[1] = 0;
    return 0;
}

void vfs_leave_fs(void) {
    g_ctx.mount_index = -1;
    g_ctx.dir_cluster = 0;
    g_ctx.cwd[0] = 0;
}

vfs_context_t* vfs_get_context(void) { return &g_ctx; }
int vfs_in_fs(void) { return g_ctx.mount_index >= 0; }

static int is_dot_entry(const u8 name[11]) {
    if (name[0] == '.' && name[1] == ' ') return 1;
    if (name[0] == '.' && name[1] == '.' && name[2] == ' ') return 1;
    return 0;
}

/* ============================================================
 *  Список содержимого (ls)
 * ============================================================ */
int vfs_list(vfs_list_cb cb, void* user) {
    if (!cb) return -1;

    if (!vfs_in_fs()) {
        for (int i = 0; i < g_mount_count; i++) {
            if (!g_mounts[i].in_use) continue;

            char display[64];
            int p = 0;

            for (int k = 0; g_mounts[i].name[k]; k++)
                display[p++] = g_mounts[i].name[k];

            display[p++] = ' ';
            display[p++] = '(';

            int label_len = 0;
            for (int k = 0; g_mounts[i].label[k] && k < 11; k++) {
                char c = g_mounts[i].label[k];
                if (c >= ' ' && c < 127) {
                    display[p++] = c;
                    label_len++;
                }
            }
            if (label_len == 0) {
                const char* nl = "no label";
                for (int k = 0; nl[k]; k++) display[p++] = nl[k];
            }
            display[p++] = ')';
            display[p] = 0;
            cb(display, 1, g_mounts[i].fat.total_size_bytes, user);
        }
        return 0;
    }

    vfs_mount_t* m = &g_mounts[g_ctx.mount_index];
    fat32_fs_t* fs = &m->fat;
    u32 cluster_size = fs->sectors_per_cluster * fs->bytes_per_sector;

    static u8 s_dirbuf[128 * 1024];
    if (cluster_size > sizeof(s_dirbuf)) {
        uart_write_string("[vfs] cluster size too big\n");
        return -1;
    }

    u32 cur = g_ctx.dir_cluster ? g_ctx.dir_cluster : fs->root_cluster;

    while (cur >= 2 && cur < fs->cluster_count + 2) {
        if (fat32_read_cluster(fs, cur, s_dirbuf) != 0) {
            uart_write_string("[vfs] read cluster failed\n");
            return -1;
        }

        u32 entries = cluster_size / 32;
        u16 lfn_buf[FAT32_MAX_NAME];
        int lfn_len   = 0;
        int lfn_valid = 0;

        for (u32 e = 0; e < entries; e++) {
            u8* p    = s_dirbuf + e * 32;
            u8  first = p[0];
            u8  attr  = p[11];

            if (first == 0x00) return 0;
            if (first == 0xE5) {
                lfn_len   = 0;
                lfn_valid = 0;
                continue;
            }

            if (attr == FAT_ATTR_LFN) {
                fat_lfn_entry_t* lfn = (fat_lfn_entry_t*)p;
                if (lfn->ord & 0x40) {
                    for (int k = 0; k < FAT32_MAX_NAME; k++) lfn_buf[k] = 0;
                    lfn_len = 0;
                }
                u8 ord = lfn->ord & 0x3F;
                if (ord == 0 || ord > 20) {
                    lfn_len   = 0;
                    lfn_valid = 0;
                    continue;
                }
                int base = (ord - 1) * 13;
                for (int k = 0; k < 5; k++) {
                    if (base + k < FAT32_MAX_NAME) lfn_buf[base + k] = lfn->name1[k];
                }
                for (int k = 0; k < 6; k++) {
                    if (base + 5 + k < FAT32_MAX_NAME) lfn_buf[base + 5 + k] = lfn->name2[k];
                }
                for (int k = 0; k < 2; k++) {
                    if (base + 11 + k < FAT32_MAX_NAME) lfn_buf[base + 11 + k] = lfn->name3[k];
                }
                int new_len = base + 13;
                if (new_len > lfn_len) lfn_len = new_len;
                lfn_valid = 1;
                continue;
            }

            if (attr & FAT_ATTR_VOLUME_ID) {
                lfn_len   = 0;
                lfn_valid = 0;
                continue;
            }

            fat_dir_entry_t* de = (fat_dir_entry_t*)p;
            if (is_dot_entry(de->name)) {
                lfn_len   = 0;
                lfn_valid = 0;
                continue;
            }

            char human[FAT32_MAX_NAME];
            human[0] = 0;
            if (lfn_valid && lfn_len > 0) {
                fat32_lfn_to_name(lfn_buf, lfn_len, human, sizeof(human));
            }
            if (human[0] == 0) {
                fat32_parse_short_name(de, human);
            }

            int is_dir = (de->attr & FAT_ATTR_DIRECTORY) ? 1 : 0;
            u64 size = is_dir ? 0 : de->file_size;
            cb(human, is_dir, size, user);

            lfn_len   = 0;
            lfn_valid = 0;
        }

        u32 next = fat32_next_cluster(fs, cur);
        if (next == 0) break;
        cur = next;
    }
    return 0;
}

/* ============================================================
 *  chdir
 * ============================================================ */
int vfs_chdir(const char* name) {
    if (!vfs_in_fs()) return -1;
    if (!name || !name[0]) return -1;

    vfs_mount_t* m = &g_mounts[g_ctx.mount_index];
    fat32_fs_t* fs = &m->fat;

    if (name[0] == '.' && name[1] == '.' && name[2] == 0) {
        if (g_ctx.dir_cluster == fs->root_cluster) {
            g_ctx.cwd[0] = '/'; g_ctx.cwd[1] = 0;
            return 0;
        }

        fat_dir_entry_t de;
        int rc = fat32_find_in_dir(fs, g_ctx.dir_cluster, "..", &de);
        if (rc <= 0) {
            g_ctx.dir_cluster = fs->root_cluster;
            g_ctx.cwd[0] = '/'; g_ctx.cwd[1] = 0;
            return 0;
        }

        u32 parent = ((u32)de.fst_clus_hi << 16) | de.fst_clus_lo;
        if (parent < 2) parent = fs->root_cluster;
        g_ctx.dir_cluster = parent;

        int len = 0;
        while (g_ctx.cwd[len]) len++;
        while (len > 0 && g_ctx.cwd[len - 1] == '/') len--;
        while (len > 0 && g_ctx.cwd[len - 1] != '/') len--;
        while (len > 1 && g_ctx.cwd[len - 1] == '/') len--;
        if (len == 0) { g_ctx.cwd[0] = '/'; len = 1; }
        g_ctx.cwd[len] = 0;
        return 0;
    }

    fat_dir_entry_t de;
    int rc = fat32_find_in_dir(fs, g_ctx.dir_cluster, name, &de);
    if (rc <= 0) return -1;
    if (!(de.attr & FAT_ATTR_DIRECTORY)) return -1;

    u32 cluster = ((u32)de.fst_clus_hi << 16) | de.fst_clus_lo;
    if (cluster < 2) return -1;

    g_ctx.dir_cluster = cluster;

    int len = 0;
    while (g_ctx.cwd[len]) len++;
    if (len > 0 && g_ctx.cwd[len - 1] != '/') {
        if (len < VFS_MAX_PATH - 1) g_ctx.cwd[len++] = '/';
    }
    for (int i = 0; name[i] && len < VFS_MAX_PATH - 1; i++)
        g_ctx.cwd[len++] = name[i];
    g_ctx.cwd[len] = 0;

    return 0;
}

int vfs_create(const char* name) {
    if (!vfs_in_fs()) return -1;
    vfs_mount_t* m = &g_mounts[g_ctx.mount_index];
    return fat32_create_file(&m->fat, g_ctx.dir_cluster, name, 0x00);
}

int vfs_write(const char* name, const void* buf, u32 size, int append) {
    if (!vfs_in_fs()) return -1;
    vfs_mount_t* m = &g_mounts[g_ctx.mount_index];
    return fat32_write_file(&m->fat, g_ctx.dir_cluster, name,
                            (const u8*)buf, size, append);
}

long vfs_read_file_to_buf(const char* name, void* buf, u32 max_size) {
    if (!name || !name[0]) return -1;

    int target_mount = g_ctx.mount_index;
    u32 target_dir   = g_ctx.dir_cluster;
    const char* p    = name;

    // 1. Проверяем префикс диска вида "fs0:/...", "fs1:/...", "fs12:/..."
    if (p[0] == 'f' && p[1] == 's' && p[2] >= '0' && p[2] <= '9') {
        int idx = 0;
        int k = 2;
        while (p[k] >= '0' && p[k] <= '9') {
            idx = idx * 10 + (p[k] - '0');
            k++;
        }
        if (p[k] == ':') {
            if (idx < 0 || idx >= g_mount_count || !g_mounts[idx].in_use) return -1;
            target_mount = idx;
            target_dir   = g_mounts[idx].fat.root_cluster;
            p += k + 1;
            if (*p == '/') p++; // пропускаем первый слеш после двоеточия
        }
    } else if (*p == '/') {
        // Если путь начинается просто с '/', берём корень текущего раздела
        if (target_mount < 0) return -1;
        target_dir = g_mounts[target_mount].fat.root_cluster;
        p++;
    }

    if (target_mount < 0 || target_mount >= g_mount_count || !g_mounts[target_mount].in_use) {
        return -1;
    }

    fat32_fs_t* fs = &g_mounts[target_mount].fat;
    if (target_dir == 0) target_dir = fs->root_cluster;

    // 2. Проходим по всем подпапкам до последнего сегмента (имени файла)
    char part[FAT32_MAX_NAME];
    while (*p) {
        int len = 0;
        while (p[len] && p[len] != '/' && len < FAT32_MAX_NAME - 1) {
            part[len] = p[len];
            len++;
        }
        part[len] = 0;

        if (p[len] == '/') {
            // Это промежуточная папка — ищем её кластер
            fat_dir_entry_t dir_de;
            if (fat32_find_in_dir(fs, target_dir, part, &dir_de) <= 0) return -1;
            if (!(dir_de.attr & FAT_ATTR_DIRECTORY)) return -1;
            target_dir = ((u32)dir_de.fst_clus_hi << 16) | dir_de.fst_clus_lo;
            if (target_dir < 2) target_dir = fs->root_cluster;
            p += len + 1;
            while (*p == '/') p++; // пропускаем лишние слеши, если есть
        } else {
            // Это сам файл
            fat_dir_entry_t file_de;
            if (fat32_find_in_dir(fs, target_dir, part, &file_de) <= 0) return -1;
            if (file_de.attr & FAT_ATTR_DIRECTORY) return -1;

            u32 cluster = ((u32)file_de.fst_clus_hi << 16) | file_de.fst_clus_lo;
            return fat32_read_file(fs, cluster, file_de.file_size, (u8*)buf, max_size);
        }
    }

    return -1;
}

void vfs_refresh(void) {
    if (!xhci_poll_hotplug()) {
        return; /* Состав USB-устройств не менялся */
    }

    /* Если пользователь сейчас находится внутри USB-раздела, выходим в корень,
       чтобы не обращаться к недействительному указателю usb_dev */
    if (g_ctx.mount_index >= 0 && g_ctx.mount_index < g_mount_count) {
        if ((g_mounts + g_ctx.mount_index)->fat.usb_dev != 0) {
            vfs_leave_fs();
        }
    }

    /* Очищаем таблицу монтирования (включая fat_cache в fat32_fs_t) и сканируем заново */
    for (int i = 0; i < VFS_MAX_FS; i++) {
        u8* ptr = (u8*)(g_mounts + i);
        for (int b = 0; b < (int)sizeof(vfs_mount_t); b++) *(ptr + b) = 0;
    }
    g_mount_count = 0;

    vfs_init();
}