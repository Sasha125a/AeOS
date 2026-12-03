#include "qca9377.h"
#include "pci.h"
#include "paging.h"
#include "vfs.h"
#include "uart.h"

// ============================================================================
// Регистры QCA9377
// ============================================================================
#define QCA9377_BAR0_MAP_SIZE          (2ULL * 1024 * 1024)

#define RTC_SOC_BASE_ADDRESS           0x00000800
#define RTC_STATE_V_MASK               0x00000007
#define RTC_STATE_V_ON                 3
#define CHIP_ID_ADDRESS                (RTC_SOC_BASE_ADDRESS + 0x000000f0)

#define SOC_CORE_BASE_ADDRESS          0x0003a000
#define FW_INDICATOR_ADDRESS           (SOC_CORE_BASE_ADDRESS + 0x00000030)
#define FW_IND_INITIALIZED             (1u << 1)

#define SOC_GLOBAL_RESET_ADDRESS       0x00000000
#define SOC_RESET_CONTROL_ADDRESS      (RTC_SOC_BASE_ADDRESS + 0x00000000)
#define SOC_RESET_CONTROL_CE_RST_MASK      0x00040000
#define SOC_RESET_CONTROL_CPU_WARM_RST_MASK 0x00000040

#define PCIE_LOCAL_BASE_ADDRESS        0x00080000
#define PCIE_SOC_WAKE_ADDRESS          (PCIE_LOCAL_BASE_ADDRESS + 0x0004)
#define PCIE_SOC_WAKE_V_MASK           0x00000001
#define PCIE_RTC_STATE_ADDRESS         (PCIE_LOCAL_BASE_ADDRESS + 0x00000000)
#define PCIE_SOC_RDY_STATUS_ADDRESS    (PCIE_LOCAL_BASE_ADDRESS + 0x00000008)
#define PCIE_SOC_RDY_STATUS_BAR_SRC    0x00000001

// ============================================================================
// CE (Copy Engine) регистры — CE7 (Diagnostic)
// ============================================================================
#define CE_BASE_ADDRESS                0x00000400
#define CE_CTRL_ADDRESS(ce)            (CE_BASE_ADDRESS + (ce) * 0x1000)
#define CE_SRC_RING_BASE_ADDR(ce)      (CE_CTRL_ADDRESS(ce) + 0x00)
#define CE_SRC_RING_SIZE(ce)           (CE_CTRL_ADDRESS(ce) + 0x04)
#define CE_SRC_RING_WRITE_IDX(ce)      (CE_CTRL_ADDRESS(ce) + 0x08)
#define CE_SRC_RING_READ_IDX(ce)       (CE_CTRL_ADDRESS(ce) + 0x0C)
#define CE_DEST_RING_BASE_ADDR(ce)     (CE_CTRL_ADDRESS(ce) + 0x10)
#define CE_DEST_RING_SIZE(ce)          (CE_CTRL_ADDRESS(ce) + 0x14)
#define CE_DEST_RING_WRITE_IDX(ce)     (CE_CTRL_ADDRESS(ce) + 0x18)
#define CE_DEST_RING_READ_IDX(ce)      (CE_CTRL_ADDRESS(ce) + 0x1C)
#define CE_CTRL1(ce)                   (CE_CTRL_ADDRESS(ce) + 0x20)
#define CE_CTRL1_DMAX_LENGTH_SET(n)    (((n) & 0xFFFF) << 16)

#define CE7_ID                        7
#define CE7_SRC_RING_SIZE              4      // 4 дескриптора
#define CE7_SRC_RING_DMAX              0x5000 // макс. размер трансфера
#define CE_DESC_SIZE                   8      // 64-bit descriptor
#define CE_DESC_RING_ALIGN             8

// ============================================================================
// SGMT формат
// ============================================================================
struct bmi_segmented_file_header {
    u32 magic_num;
    u32 file_flags;
    u8  data[];
} __attribute__((packed));

struct bmi_segmented_metadata {
    u32 addr;
    u32 length;
    u8  data[];
} __attribute__((packed));

#define BMI_SGMTFILE_MAGIC_NUM         0x544d4753  /* "SGMT" */
#define BMI_SGMTFILE_FLAG_COMPRESS     1
#define BMI_SGMTFILE_DONE              0xffffffff
#define BMI_SGMTFILE_BDDATA            0xfffffffe
#define BMI_SGMTFILE_BEGINADDR         0xfffffffd
#define BMI_SGMTFILE_EXEC              0xfffffffc

// ============================================================================
// CE дескриптор (64-bit)
// ============================================================================
struct ce_desc_64 {
    u32 addr_lo;
    u32 addr_hi;
    u16 nbytes;
    u16 flags;
    u32 toeplitz_hash_result;
} __attribute__((packed));

#define CE_DESC_FLAGS_GATHER           (1 << 0)
#define CE_DESC_FLAGS_BYTE_SWAP        (1 << 1)

#define PCI_CAP_ID_PM                  0x01
#define PCI_CAP_ID_EXP                 0x10
#define FW_MAX_FILE_SIZE               (1024 * 1024)
#define QCA_PATH_BUF_SIZE              256

static qca9377_dev_t g_wifi;

// CE7 состояние
static struct {
    void *desc_ring;          // физически непрерывная память для дескрипторов
    u64   desc_ring_phys;
    u32   write_idx;          // наш индекс записи
    u32   read_idx;           // прочитанный индекс target
    int   initialized;
} g_ce7;

// ============================================================================
// MMIO
// ============================================================================
static inline u32 qca_read32(u32 offset) {
    __asm__ volatile ("lfence" ::: "memory");
    return *(volatile u32*)(g_wifi.mmio + offset);
}

static inline void qca_write32(u32 offset, u32 val) {
    *(volatile u32*)(g_wifi.mmio + offset) = val;
    __asm__ volatile ("sfence" ::: "memory");
}

static void udelay_approx(u32 us) {
    for (u32 i = 0; i < us * 200; i++) __asm__ volatile ("pause");
}
static void msleep_approx(u32 ms) { udelay_approx(ms * 1000); }

// ============================================================================
// Сброс
// ============================================================================
static int qca9377_cold_reset(void) {
    u32 val = qca_read32(SOC_GLOBAL_RESET_ADDRESS);
    qca_write32(SOC_GLOBAL_RESET_ADDRESS, val | 1);
    msleep_approx(20);
    qca_write32(SOC_GLOBAL_RESET_ADDRESS, val & ~1u);
    msleep_approx(20);
    uart_write_string("[qca9377] cold reset complete\n");
    return 0;
}

static int qca9377_warm_reset(void) {
    u32 val = qca_read32(SOC_RESET_CONTROL_ADDRESS);
    qca_write32(SOC_RESET_CONTROL_ADDRESS, val | SOC_RESET_CONTROL_CE_RST_MASK);
    msleep_approx(10);
    qca_write32(SOC_RESET_CONTROL_ADDRESS, val & ~SOC_RESET_CONTROL_CE_RST_MASK);
    msleep_approx(10);
    val = qca_read32(SOC_RESET_CONTROL_ADDRESS);
    qca_write32(SOC_RESET_CONTROL_ADDRESS, val | SOC_RESET_CONTROL_CPU_WARM_RST_MASK);
    msleep_approx(100);
    uart_write_string("[qca9377] warm reset complete\n");
    return 0;
}

static int qca9377_chip_reset(void) {
    int ret = qca9377_cold_reset();
    if (ret) return ret;
    msleep_approx(50);
    ret = qca9377_warm_reset();
    if (ret) return ret;

    // КРИТИЧНО: ждём, пока RTC_STATE станет ON, прежде чем идти дальше
    for (int i = 0; i < 200; i++) {
        u32 rtc = qca_read32(PCIE_RTC_STATE_ADDRESS);
        if ((rtc & RTC_STATE_V_MASK) == RTC_STATE_V_ON) {
            uart_write_string("[qca9377] target RTC ready after reset\n");
            return 0;
        }
        msleep_approx(10);
    }
    uart_write_string("[qca9377] ERROR: RTC not ready after reset\n");
    return QCA9377_ERR_WAKE;
}

// ============================================================================
// PCI probe и BAR0 (без изменений)
// ============================================================================
static int qca9377_pci_probe(void) {
    for (u32 bus = 0; bus < 256; bus++) {
        for (u8 dev = 0; dev < 32; dev++) {
            if (pci_read16((u8)bus, dev, 0, 0x00) == 0xFFFF) continue;
            u8 hdr = pci_read8((u8)bus, dev, 0, 0x0E);
            u8 max_f = (hdr & 0x80) ? 8 : 1;
            for (u8 func = 0; func < max_f; func++) {
                u16 vendor = pci_read16((u8)bus, dev, func, 0x00);
                if (vendor == 0xFFFF) continue;
                u16 device = pci_read16((u8)bus, dev, func, 0x02);
                if (vendor == QCA9377_VENDOR_ID && device == QCA9377_DEVICE_ID) {
                    g_wifi.present = 1;
                    g_wifi.bus = (u8)bus; g_wifi.dev = dev; g_wifi.func = func;
                    g_wifi.rev_id = pci_read8((u8)bus, dev, func, 0x08);
                    uart_write_string("[qca9377] found PCI\n");
                    return 0;
                }
            }
        }
    }
    return QCA9377_ERR_NO_DEV;
}

static void pci_disable_aspm_on_func(u8 bus, u8 dev, u8 func) {
    u16 status = pci_read16(bus, dev, func, 0x06);
    if (!(status & (1u << 4))) return;
    u8 cap_ptr = pci_read8(bus, dev, func, 0x34) & 0xFC;
    int guard = 0;
    while (cap_ptr >= 0x40 && guard++ < 48) {
        u8 cap_id = pci_read8(bus, dev, func, cap_ptr);
        u8 next = pci_read8(bus, dev, func, (u8)(cap_ptr + 1)) & 0xFC;
        if (cap_id == PCI_CAP_ID_PM) {
            u16 pmcsr = pci_read16(bus, dev, func, (u8)(cap_ptr + 4));
            if ((pmcsr & 0x0003) != 0) {
                pci_write16(bus, dev, func, (u8)(cap_ptr + 4), pmcsr & ~0x0003u);
                udelay_approx(10000);
            }
        } else if (cap_id == PCI_CAP_ID_EXP) {
            u16 lnkctl = pci_read16(bus, dev, func, (u8)(cap_ptr + 0x10));
            if (lnkctl & 0x0003) pci_write16(bus, dev, func, (u8)(cap_ptr + 0x10), lnkctl & ~0x0003u);
        }
        cap_ptr = next;
    }
}

static int qca9377_setup_bar0(void) {
    pci_disable_aspm_on_func(g_wifi.bus, g_wifi.dev, g_wifi.func);
    pci_enable_device(g_wifi.bus, g_wifi.dev, g_wifi.func);

    u32 bar0_lo = pci_read32(g_wifi.bus, g_wifi.dev, g_wifi.func, 0x10);
    if (bar0_lo & 0x1) return QCA9377_ERR_BAR;

    int is_64bit = ((bar0_lo >> 1) & 0x3) == 0x2;
    u64 phys = (u64)(bar0_lo & ~0xFULL);
    if (is_64bit) {
        u32 bar0_hi = pci_read32(g_wifi.bus, g_wifi.dev, g_wifi.func, 0x14);
        phys |= ((u64)bar0_hi << 32);
    }
    if (phys == 0) return QCA9377_ERR_BAR;

    g_wifi.bar0_phys = phys;
    g_wifi.bar0_size = QCA9377_BAR0_MAP_SIZE;
    if (paging_map_mmio(phys, g_wifi.bar0_size,
                        PTE_PRESENT | PTE_WRITABLE | PTE_NOCACHE) != 0)
        return QCA9377_ERR_BAR;
    g_wifi.mmio = (volatile u8*)(uptr)phys;
    return 0;
}

// ============================================================================
// Пробуждение
// ============================================================================
static int qca9377_wake(void) {
    u32 rtc = qca_read32(PCIE_RTC_STATE_ADDRESS);
    if ((rtc & RTC_STATE_V_MASK) == RTC_STATE_V_ON) return 0;

    for (int i = 0; i < 3000; i++) {
        qca_write32(PCIE_SOC_WAKE_ADDRESS, PCIE_SOC_WAKE_V_MASK);
        (void)qca_read32(PCIE_SOC_WAKE_ADDRESS);
        rtc = qca_read32(PCIE_RTC_STATE_ADDRESS);
        if ((rtc & RTC_STATE_V_MASK) == RTC_STATE_V_ON) return 0;
        udelay_approx(100);
    }
    return QCA9377_ERR_WAKE;
}

// ============================================================================
// Преобразование адреса target CPU -> CE (QCA6174/QCA9377)
// ============================================================================
static u32 qca9377_targ_cpu_to_ce_addr(u32 addr) {
    u32 val = (qca_read32(SOC_CORE_BASE_ADDRESS + 0x0) & 0x7ff) << 21;
    val |= (addr >= 0x100000 ? 0x100000 : 0) | (addr & 0xfffff);
    return val;
}

// ============================================================================
// Инициализация CE7 source ring
// ============================================================================
static int qca9377_ce7_init(void) {
    // Выделяем физически непрерывную память под кольцо дескрипторов
    u64 pages = (CE7_SRC_RING_SIZE * sizeof(struct ce_desc_64) + 0xFFF) >> 12;
    void *ring = paging_alloc_kernel_page(pages);
    if (!ring) {
        uart_write_string("[ce7] ERROR: cannot allocate descriptor ring\n");
        return -1;
    }

    // Физический адрес (предполагаем identity mapping или получаем через paging)
    // В вашей системе paging_alloc_kernel_page должен возвращать VA, который
    // либо identity-mapped, либо имеет известный физический адрес.
    // Для простоты предполагаем identity mapping: PA = VA.
    u64 ring_phys = (u64)(uptr)ring;

    g_ce7.desc_ring = ring;
    g_ce7.desc_ring_phys = ring_phys;
    g_ce7.write_idx = 0;
    g_ce7.read_idx = 0;

    // Обнуляем кольцо
    for (u32 i = 0; i < CE7_SRC_RING_SIZE * sizeof(struct ce_desc_64); i++)
        ((u8*)ring)[i] = 0;

    // Программируем CE7
    u32 ce_base = CE_CTRL_ADDRESS(CE7_ID);

    // Размер кольца (в дескрипторах, должно быть степенью 2)
    qca_write32(ce_base + 0x04, CE7_SRC_RING_SIZE);

    // Базовый адрес кольца (младшие 32 бита)
    qca_write32(ce_base + 0x00, (u32)(ring_phys & 0xFFFFFFFF));

    // Для 64-bit адресации: старшие биты (если поддерживается)
    // QCA9377 CE использует 32-bit адреса в дескрипторах, но ring base может быть 64-bit
    // В большинстве реализаций достаточно младших 32 бит

    // Максимальный размер трансфера
    u32 ctrl1 = qca_read32(ce_base + 0x20);
    ctrl1 &= ~0xFFFF0000;
    ctrl1 |= CE_CTRL1_DMAX_LENGTH_SET(CE7_SRC_RING_DMAX);
    qca_write32(ce_base + 0x20, ctrl1);

    // Индекс записи = 0
    qca_write32(ce_base + 0x08, 0);

    g_ce7.initialized = 1;
    uart_write_string("[ce7] initialized, ring_phys=0x");
    uart_write_hex(ring_phys);
    uart_write_string("\n");
    return 0;
}

// ============================================================================
// CE7 диагностическая запись
// ============================================================================
static int qca9377_ce7_write(u32 target_addr, const void *src, u32 len) {
    if (!g_ce7.initialized) return -1;

    const u8 *p = (const u8*)src;
    u32 remaining = len;

    while (remaining > 0) {
        u32 chunk = (remaining > CE7_SRC_RING_DMAX) ? CE7_SRC_RING_DMAX : remaining;

        // Получаем физический адрес исходного буфера (identity mapping)
        u64 src_phys = (u64)(uptr)p;

        // Заполняем дескриптор
        struct ce_desc_64 *desc = &((struct ce_desc_64*)g_ce7.desc_ring)[g_ce7.write_idx];
        u32 ce_addr = qca9377_targ_cpu_to_ce_addr(target_addr);

        desc->addr_lo = (u32)(src_phys & 0xFFFFFFFF);
        desc->addr_hi = (u32)(src_phys >> 32);
        desc->nbytes = (u16)chunk;
        desc->flags = 0;  // без gather, без byte swap
        desc->toeplitz_hash_result = 0;

        // Барьер памяти перед обновлением write index
        __asm__ volatile ("sfence" ::: "memory");

        // Продвигаем write index
        g_ce7.write_idx = (g_ce7.write_idx + 1) % CE7_SRC_RING_SIZE;
        qca_write32(CE_CTRL_ADDRESS(CE7_ID) + 0x08, g_ce7.write_idx);

        // Ждём, пока target обработает дескриптор
        // В идеале нужно прерывание, но здесь polling read index
        int timeout = 100000;
        while (timeout-- > 0) {
            u32 hw_read = qca_read32(CE_CTRL_ADDRESS(CE7_ID) + 0x0C);
            if (hw_read == g_ce7.write_idx) break;
            udelay_approx(1);
        }
        if (timeout <= 0) {
            uart_write_string("[ce7] ERROR: transfer timeout\n");
            return -1;
        }

        target_addr += chunk;
        p += chunk;
        remaining -= chunk;
    }
    return 0;
}

// ============================================================================
// Загрузка SGMT через CE7
// ============================================================================
static int qca9377_load_fw_ce(void) {
    if (!g_wifi.fw_buf || g_wifi.fw_size == 0) return QCA9377_ERR_FW_FILE;

    u8 *buf = (u8*)g_wifi.fw_buf;
    u32 total = (u32)g_wifi.fw_size;

    // Проверка SGMT
    if (total < sizeof(struct bmi_segmented_file_header)) return QCA9377_ERR_FW_FILE;
    struct bmi_segmented_file_header *hdr = (struct bmi_segmented_file_header*)buf;
    if (hdr->magic_num != BMI_SGMTFILE_MAGIC_NUM) {
        uart_write_string("[qca9377] not SGMT, first 16 bytes: ");
        for (int i = 0; i < 16; i++) {
            uart_write_hex(((u8*)buf)[i]);
            uart_write_string(" ");
        }
        uart_write_string("\n");
        uart_write_string("[qca9377] magic_num read as: 0x");
        uart_write_hex(hdr->magic_num);
        uart_write_string("\n");
        return QCA9377_ERR_FW_FILE;
    }
    if (hdr->file_flags != 0) {
        uart_write_string("[qca9377] compressed SGMT not supported\n");
        return QCA9377_ERR_FW_FILE;
    }

    // Инициализация CE7
    if (qca9377_ce7_init() != 0) return QCA9377_ERR_FW_FILE;

    uart_write_string("[qca9377] loading SGMT via CE7...\n");

    u32 left = total - sizeof(*hdr);
    u8 *p = hdr->data;

    while (left >= sizeof(struct bmi_segmented_metadata)) {
        struct bmi_segmented_metadata *meta = (struct bmi_segmented_metadata*)p;
        u32 seg_addr = meta->addr;
        u32 seg_len = meta->length;

        if (seg_len == BMI_SGMTFILE_DONE) {
            uart_write_string("[qca9377] SGMT done\n");
            return 0;
        }
        if (seg_len == BMI_SGMTFILE_BEGINADDR) {
            uart_write_string("[qca9377] SGMT begin addr=0x");
            uart_write_hex(seg_addr);
            uart_write_string(" (skipped)\n");
            p += sizeof(*meta);
            left -= sizeof(*meta);
            continue;
        }
        if (seg_len == BMI_SGMTFILE_BDDATA || seg_len == BMI_SGMTFILE_EXEC) {
            uart_write_string("[qca9377] skip unsupported segment\n");
            p += sizeof(*meta) + seg_len;
            left -= sizeof(*meta) + seg_len;
            continue;
        }

        if (seg_len > left - sizeof(*meta)) return QCA9377_ERR_FW_FILE;

        uart_write_string("[qca9377] CE7 seg addr=0x");
        uart_write_hex(seg_addr);
        uart_write_string(" len=");
        uart_write_dec(seg_len);
        uart_write_string("\n");

        if (qca9377_ce7_write(seg_addr, meta->data, seg_len) != 0) {
            uart_write_string("[qca9377] CE7 segment failed\n");
            return QCA9377_ERR_FW_FILE;
        }

        p += sizeof(*meta) + seg_len;
        left -= sizeof(*meta) + seg_len;
    }

    uart_write_string("[qca9377] SGMT loaded via CE7\n");
    return 0;
}

// ============================================================================
// Загрузка файла прошивки
// ============================================================================
static int qca9377_load_fw_file(void) {
    static const char* candidates[] = {
        "firmware/fw5.bin", "fw5.bin",
        "ath10k/QCA9377/hw1.0/firmware-5.bin", 0
    };

    if (g_wifi.fw_buf && g_wifi.fw_size > 0) return 0;

    u64 pages = (FW_MAX_FILE_SIZE + 0xFFFULL) >> 12;
    void *dma_buf = paging_alloc_kernel_page(pages);
    if (!dma_buf) return QCA9377_ERR_NOMEM;

    int fs_count = vfs_get_mount_count();
    for (int fs = fs_count - 1; fs >= 0; fs--) {
        for (int c = 0; candidates[c] != 0; c++) {
            char path_buf[QCA_PATH_BUF_SIZE];
            int p = 0;
            path_buf[p++] = 'f'; path_buf[p++] = 's';
            if (fs >= 10) path_buf[p++] = (char)('0' + (fs / 10));
            path_buf[p++] = (char)('0' + (fs % 10));
            path_buf[p++] = ':'; path_buf[p++] = '/';
            const char* src = candidates[c];
            while (*src && p < (int)sizeof(path_buf) - 1) path_buf[p++] = *src++;
            path_buf[p] = '\0';

            long bytes = vfs_read_file_to_buf(path_buf, dma_buf, FW_MAX_FILE_SIZE);
            if (bytes > 0) {
                g_wifi.fw_buf = dma_buf;
                g_wifi.fw_size = (u64)bytes;
                g_wifi.fw_pages = pages;
                uart_write_string("[qca9377] loaded ");
                uart_write_string(path_buf);
                uart_write_string("\n");
                return 0;
            }
        }
    }
    paging_free_kernel_page(dma_buf, pages);
    return QCA9377_ERR_FW_FILE;
}

// ============================================================================
// Точка входа
// ============================================================================
int qca9377_init(void) {
    for (u64 i = 0; i < sizeof(g_wifi); i++) ((u8*)&g_wifi)[i] = 0;
    g_ce7.initialized = 0;

    uart_write_string("[qca9377] init via CE7...\n");

    int rc = qca9377_pci_probe();
    if (rc) return rc;

    rc = qca9377_setup_bar0();
    if (rc) return rc;

    rc = qca9377_wake();
    if (rc) { uart_write_string("[qca9377] wake failed\n"); return rc; }

    // ВАЖНО: сброс и ожидание готовности RTC
    rc = qca9377_chip_reset();
    if (rc) { uart_write_string("[qca9377] reset failed\n"); return rc; }

    // Дополнительная задержка для стабилизации target
    msleep_approx(200);

    // Проверяем CHIP_ID
    g_wifi.chip_id = qca_read32(CHIP_ID_ADDRESS);
    uart_write_string("[qca9377] CHIP_ID=0x");
    uart_write_hex(g_wifi.chip_id);
    uart_write_string("\n");

    if (g_wifi.chip_id == 0 || g_wifi.chip_id == 0xFFFFFFFF) {
        uart_write_string("[qca9377] invalid CHIP_ID\n");
        return QCA9377_ERR_WAKE;
    }

    rc = qca9377_load_fw_file();
    if (rc) return rc;

    rc = qca9377_load_fw_ce();
    if (rc) return rc;

    uart_write_string("[qca9377] firmware loaded via CE7 successfully\n");
    return QCA9377_OK;
}

const qca9377_dev_t* qca9377_get_dev(void) { return &g_wifi; }