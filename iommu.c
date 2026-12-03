// iommu.c — Реализация обнаружения и инициализации Intel VT-d и AMD-Vi
#include "iommu.h"
#include "paging.h"
#include "uart.h"

// ======================= Вспомогательные MMIO =======================
static inline u32 mmio_read32(u64 base, u32 off) {
    return *(volatile u32*)(uptr)(base + off);
}
static inline void mmio_write32(u64 base, u32 off, u32 val) {
    *(volatile u32*)(uptr)(base + off) = val;
}
static inline u64 mmio_read64(u64 base, u32 off) {
    u32 lo = *(volatile u32*)(uptr)(base + off);
    u32 hi = *(volatile u32*)(uptr)(base + off + 4);
    return ((u64)hi << 32) | lo;
}
static inline void mmio_write64(u64 base, u32 off, u64 val) {
    *(volatile u32*)(uptr)(base + off)     = (u32)(val & 0xFFFFFFFFULL);
    *(volatile u32*)(uptr)(base + off + 4) = (u32)(val >> 32);
}

static iommu_type_t g_iommu_type = IOMMU_TYPE_NONE;

// =====================================================================
//                         INTEL VT-d (ACPI DMAR)
// =====================================================================
#define VTD_REG_VER      0x00
#define VTD_REG_CAP      0x08
#define VTD_REG_ECAP     0x10
#define VTD_REG_GCMD     0x18
#define VTD_REG_GSTS     0x1C
#define VTD_REG_RTADDR   0x20
#define VTD_REG_CCMD     0x28
#define VTD_REG_FSTS     0x34
#define VTD_REG_FECTL    0x38

// GCMD / GSTS биты
#define VTD_GCMD_TE      (1U << 31)  // Translation Enable
#define VTD_GCMD_QIE     (1U << 26)  // Queued Invalidation Enable
#define VTD_GCMD_IRE     (1U << 25)  // Interrupt Remapping Enable
#define VTD_GCMD_SRTP    (1U << 30)  // Set Root Table Pointer
#define VTD_GCMD_WBF     (1U << 27)  // Write Buffer Flush

// GSTS биты
#define VTD_GSTS_TES     (1U << 31)  // Translation Enable Status
#define VTD_GSTS_RTPS    (1U << 30)  // Root Table Pointer Status
#define VTD_GSTS_WBFS    (1U << 27)  // Write Buffer Flush Status

// CCMD биты
#define VTD_CCMD_ICC         (1ULL << 63)
#define VTD_CCMD_CIRG_GLOBAL (1ULL << 61)

// IOTLB биты (в регистре инвалидации)
#define VTD_IOTLB_IVT        (1ULL << 63)
#define VTD_IOTLB_IIRG_GLOBAL (1ULL << 60)

// ---------------------------------------------------------------------
// Таблицы трансляции VT-d (Root + Context + Second-Level)
// ---------------------------------------------------------------------
typedef struct {
    u64 lo;
    u64 hi;
} __attribute__((packed)) vtd_entry_t;

#define MAX_VTD_UNITS 8
#define VTD_NUM_DEVICES 256   // упрощённо: 256 DeviceID для демонстрации

typedef struct {
    int   active;
    u8    flags;
    u16   segment;
    u64   reg_base;
    u64   cap;
    u64   ecap;
} vtd_unit_t;

static vtd_unit_t g_vtd_units[MAX_VTD_UNITS];
static int        g_vtd_count = 0;

static vtd_entry_t g_vtd_root_table[256]    __attribute__((aligned(4096)));
static vtd_entry_t g_vtd_context_table[256] __attribute__((aligned(4096)));

// 4-уровневая и 3-уровневая 1:1 таблицы страниц VT-d (на случай если ECAP.PT == 0)
static u64 g_vtd_sl_pml4[512] __attribute__((aligned(4096)));
static u64 g_vtd_sl_pdpt[512] __attribute__((aligned(4096)));

static void vtd_setup_tables(int support_pt, int use_39bit) {
    for (int i = 0; i < 512; i++) {
        g_vtd_sl_pml4[i] = 0;
        g_vtd_sl_pdpt[i] = 0;
    }

    // 1GB super-pages (Read | Write | SuperPage = 0x83) для первых 64 ГБ
    for (u64 i = 0; i < 64; i++) {
        g_vtd_sl_pdpt[i] = (i * 0x40000000ULL) | 0x83ULL;
    }
    g_vtd_sl_pml4[0] = ((u64)(uptr)g_vtd_sl_pdpt) | 0x3ULL;

    u64 sl_root = use_39bit ? (u64)(uptr)g_vtd_sl_pdpt : (u64)(uptr)g_vtd_sl_pml4;
    u64 aw_bits = use_39bit ? 0x1ULL : 0x2ULL; // 001b = 39-bit (3-level), 010b = 48-bit (4-level)

    for (int i = 0; i < 256; i++) {
        if (support_pt) {
            // Present (1) | TT=10b (Pass-Through)
            g_vtd_context_table[i].lo = 0x9ULL;
            g_vtd_context_table[i].hi = (1ULL << 8) | aw_bits;
        } else {
            // Present (1) | TT=00b | SLPTPTR
            g_vtd_context_table[i].lo = sl_root | 0x1ULL;
            g_vtd_context_table[i].hi = (1ULL << 8) | aw_bits;
        }

        g_vtd_root_table[i].lo = ((u64)(uptr)g_vtd_context_table) | 0x1ULL;
        g_vtd_root_table[i].hi = 0;
    }
}

static void vtd_wait_gsts(u64 base, u32 mask, int set) {
    for (int timeout = 0; timeout < 1000000; timeout++) {
        u32 st = mmio_read32(base, VTD_REG_GSTS);
        if (set) {
            if ((st & mask) == mask) return;
        } else {
            if ((st & mask) == 0) return;
        }
        __asm__ volatile ("pause");
    }
    uart_write_string("[iommu/vtd] timeout waiting GSTS mask=0x");
    uart_write_hex(mask);
    uart_write_string("\n");
}

static void vtd_flush_caches(u64 base, u64 cap, u64 ecap) {
    // 1. Write Buffer Flush (если CAP.RWBF == 1)
    if (cap & (1ULL << 4)) {
        u32 gsts = mmio_read32(base, VTD_REG_GSTS);
        mmio_write32(base, VTD_REG_GCMD, gsts | VTD_GCMD_WBF);
        vtd_wait_gsts(base, VTD_GSTS_WBFS, 0);
    }

    // 2. Global Context Cache Invalidation
    mmio_write64(base, VTD_REG_CCMD, VTD_CCMD_ICC | VTD_CCMD_CIRG_GLOBAL);
    for (int t = 0; t < 1000000; t++) {
        if (!(mmio_read64(base, VTD_REG_CCMD) & VTD_CCMD_ICC)) break;
        __asm__ volatile ("pause");
    }

    // 3. Global IOTLB Invalidation
    u32 iro = (u32)((ecap >> 8) & 0x3FF) * 16;
    if (iro > 0 && iro < 0x1000) {
        mmio_write64(base, iro + 8, VTD_IOTLB_IVT | VTD_IOTLB_IIRG_GLOBAL);
        for (int t = 0; t < 1000000; t++) {
            if (!(mmio_read64(base, iro + 8) & VTD_IOTLB_IVT)) break;
            __asm__ volatile ("pause");
        }
    }
}

static int vtd_init_unit(vtd_unit_t* u) {
    paging_map_4k(u->reg_base, u->reg_base, PTE_PRESENT | PTE_WRITABLE | PTE_NOCACHE);

    u32 ver  = mmio_read32(u->reg_base, VTD_REG_VER);
    u->cap   = mmio_read64(u->reg_base, VTD_REG_CAP);
    u->ecap  = mmio_read64(u->reg_base, VTD_REG_ECAP);

    int support_pt = (u->ecap & (1ULL << 6)) != 0; // ECAP.PT (Pass-Through)
    int sagaw      = (int)((u->cap >> 8) & 0x1F);
    int has_48bit  = (sagaw & (1 << 2)) != 0;
    int has_39bit  = (sagaw & (1 << 1)) != 0;
    int use_39bit  = !has_48bit && has_39bit;

    uart_write_string("[iommu/vtd] unit base=0x");
    uart_write_hex(u->reg_base);
    uart_write_string(" ver=");
    uart_write_dec((ver >> 4) & 0xF);
    uart_write_string(".");
    uart_write_dec(ver & 0xF);
    uart_write_string(" PT=");
    uart_write_dec(support_pt);
    uart_write_string(" SAGAW=0x");
    uart_write_hex(sagaw);
    uart_write_string("\n");

    if (!support_pt && !has_48bit && !has_39bit) {
        uart_write_string("[iommu/vtd] unsupported SAGAW, disabling translation\n");
        u32 gsts = mmio_read32(u->reg_base, VTD_REG_GSTS);
        if (gsts & VTD_GSTS_TES) {
            mmio_write32(u->reg_base, VTD_REG_GCMD, gsts & ~VTD_GCMD_TE);
            vtd_wait_gsts(u->reg_base, VTD_GSTS_TES, 0);
        }
        return 0;
    }

    // Строим таблицы (Pass-Through или 1:1 SLPT 39/48-bit)
    vtd_setup_tables(support_pt, use_39bit);

    // Сбрасываем старые ошибки в FSTS (write-1-to-clear)
    u32 fsts = mmio_read32(u->reg_base, VTD_REG_FSTS);
    if (fsts) mmio_write32(u->reg_base, VTD_REG_FSTS, fsts);

    // Записываем адрес Root Table
    mmio_write64(u->reg_base, VTD_REG_RTADDR, (u64)(uptr)g_vtd_root_table);

    u32 gcmd = mmio_read32(u->reg_base, VTD_REG_GSTS);
    // Сохраняем только валидные статус-биты для записи в GCMD
    gcmd &= (VTD_GCMD_TE | VTD_GCMD_QIE | VTD_GCMD_IRE);

    mmio_write32(u->reg_base, VTD_REG_GCMD, gcmd | VTD_GCMD_SRTP);
    vtd_wait_gsts(u->reg_base, VTD_GSTS_RTPS, 1);

    // Инвалидируем кэши контекста и IOTLB
    vtd_flush_caches(u->reg_base, u->cap, u->ecap);

    // Включаем DMA Remapping (Translation Enable)
    mmio_write32(u->reg_base, VTD_REG_GCMD, gcmd | VTD_GCMD_TE);
    vtd_wait_gsts(u->reg_base, VTD_GSTS_TES, 1);

    uart_write_string("[iommu/vtd] DMA remapping enabled (");
    uart_write_string(support_pt ? "Pass-Through" : "1:1 Identity SLPT");
    uart_write_string(")\n");
    return 0;
}

static int parse_dmar(u64 dmar_phys) {
    const u8* dmar = (const u8*)(uptr)dmar_phys;
    u32 length = *(const u32*)(dmar + 4);
    u8  haw    = dmar[36] + 1;
    u8  flags  = dmar[37];

    uart_write_string("[iommu] ACPI DMAR found: HAW=");
    uart_write_dec(haw);
    uart_write_string(" flags=0x");
    uart_write_hex(flags);
    uart_write_string("\n");

    u32 off = 48; // Заголовок DMAR = 48 байт
    while (off + 4 <= length) {
        u16 type = *(const u16*)(dmar + off);
        u16 len  = *(const u16*)(dmar + off + 2);
        if (len < 4 || off + len > length) break;

        // Type 0: DRHD (DMA Remapping Hardware Unit Definition)
        if (type == 0 && len >= 16 && g_vtd_count < MAX_VTD_UNITS) {
            vtd_unit_t* u = &g_vtd_units[g_vtd_count++];
            u->active   = 1;
            u->flags    = dmar[off + 4];
            u->segment  = *(const u16*)(dmar + off + 6);
            u->reg_base = *(const u64*)(dmar + off + 8);
            vtd_init_unit(u);
        }
        off += len;
    }

    if (g_vtd_count > 0) {
        g_iommu_type = IOMMU_TYPE_INTEL_VTD;
        return 0;
    }
    return -1;
}

// =====================================================================
//                          AMD-Vi (ACPI IVRS)
// =====================================================================
#define AMDVI_REG_DEVTAB_BASE  0x0000
#define AMDVI_REG_CMDBUF_BASE  0x0008
#define AMDVI_REG_EVTBUF_BASE  0x0010
#define AMDVI_REG_CONTROL      0x0018
#define AMDVI_REG_STATUS       0x2020

// Device Table Entry (32 байта на каждый DeviceID: 65536 * 32 = 2 MB)
typedef struct {
    u64 data[4];
} __attribute__((packed)) amdvi_dte_t;

// Выравнивание 4KB; 2 МБ выделяем через paging_alloc_kernel_page при наличии AMD-Vi
static amdvi_dte_t* g_amdvi_devtab    = 0;
static u64          g_amdvi_mmio_base = 0;

static int amdvi_init_unit(u64 mmio_base) {
    g_amdvi_mmio_base = mmio_base;

    // AMD-Vi MMIO занимает 16 КБ (4 страницы)
    for (u64 p = 0; p < 0x4000; p += 0x1000) {
        paging_map_4k(mmio_base + p, mmio_base + p,
                      PTE_PRESENT | PTE_WRITABLE | PTE_NOCACHE);
    }

    // Выделяем 2 МБ (512 страниц) для Device Table (65536 записей * 32 байта)
    g_amdvi_devtab = (amdvi_dte_t*)paging_alloc_kernel_page(512);
    if (!g_amdvi_devtab) {
        uart_write_string("[iommu/amdvi] failed to allocate Device Table\n");
        return -1;
    }

    // Настраиваем все 65536 записей в режим Pass-Through:
    //   Bit 0 (V  = 1): запись валидна
    //   Bit 1 (TV = 0): трансляция адресов отключена (1:1 DMA разрешён)
    for (u32 i = 0; i < 65536; i++) {
        g_amdvi_devtab[i].data[0] = 0x1ULL; // V=1, TV=0
        g_amdvi_devtab[i].data[1] = 0;
        g_amdvi_devtab[i].data[2] = 0;
        g_amdvi_devtab[i].data[3] = 0;
    }

    // Отключаем IOMMU перед перенастройкой
    u64 ctrl = mmio_read64(mmio_base, AMDVI_REG_CONTROL);
    ctrl &= ~1ULL; // IommuEn = 0
    mmio_write64(mmio_base, AMDVI_REG_CONTROL, ctrl);

    // Записываем базовый адрес Device Table и размер (Size = 0x1FF -> 2 MB)
    u64 devtab_reg = ((u64)(uptr)g_amdvi_devtab) | 0x1FFULL;
    mmio_write64(mmio_base, AMDVI_REG_DEVTAB_BASE, devtab_reg);

    // Включаем IOMMU (IommuEn = 1)
    ctrl |= 1ULL;
    mmio_write64(mmio_base, AMDVI_REG_CONTROL, ctrl);

    uart_write_string("[iommu/amdvi] enabled at base=0x");
    uart_write_hex(mmio_base);
    uart_write_string(" (Pass-Through mode)\n");
    return 0;
}

static int parse_ivrs(u64 ivrs_phys) {
    const u8* ivrs = (const u8*)(uptr)ivrs_phys;
    u32 length = *(const u32*)(ivrs + 4);

    uart_write_string("[iommu] ACPI IVRS found (AMD-Vi)\n");

    u32 off = 48; // Заголовок IVRS = 48 байт
    while (off + 4 <= length) {
        u8  type = ivrs[off];
        u16 len  = *(const u16*)(ivrs + off + 2);
        if (len < 4 || off + len > length) break;

        // IVHD типы: 0x10, 0x11, 0x40
        if ((type == 0x10 || type == 0x11 || type == 0x40) && len >= 24) {
            u64 mmio_base = *(const u64*)(ivrs + off + 8);
            if (amdvi_init_unit(mmio_base) == 0) {
                g_iommu_type = IOMMU_TYPE_AMD_VI;
                return 0;
            }
        }
        off += len;
    }
    return -1;
}

// =====================================================================
//                         ПУБЛИЧНЫЙ API
// =====================================================================
int iommu_init(u64 dmar_phys, u64 ivrs_phys) {
    uart_write_string("[iommu] probing hardware IOMMU...\n");

    if (dmar_phys) {
        if (parse_dmar(dmar_phys) == 0) return 0;
    }
    if (ivrs_phys) {
        if (parse_ivrs(ivrs_phys) == 0) return 0;
    }

    uart_write_string("[iommu] no hardware IOMMU (DMAR/IVRS) detected\n");
    g_iommu_type = IOMMU_TYPE_NONE;
    return -1;
}

iommu_type_t iommu_get_type(void) {
    return g_iommu_type;
}

void iommu_poll_faults(void) {
    if (g_iommu_type == IOMMU_TYPE_INTEL_VTD) {
        for (int i = 0; i < g_vtd_count; i++) {
            if (!g_vtd_units[i].active) continue;
            u64 base = g_vtd_units[i].reg_base;
            u32 fsts = mmio_read32(base, VTD_REG_FSTS);
            if (fsts & 0x7F) {
                uart_write_string("[iommu/vtd] FAULT on unit ");
                uart_write_dec(i);
                uart_write_string(" FSTS=0x");
                uart_write_hex(fsts);

                u32 fro = (u32)((g_vtd_units[i].cap >> 24) & 0x3FF) * 16;
                if (fro > 0 && fro < 0x1000) {
                    u64 frcd_lo = mmio_read64(base, fro);
                    u64 frcd_hi = mmio_read64(base, fro + 8);
                    uart_write_string(" addr=0x");
                    uart_write_hex(frcd_lo & ~0xFFFULL);
                    uart_write_string(" info=0x");
                    uart_write_hex(frcd_hi);
                    // Сброс fault bit (бит 63 в frcd_hi)
                    mmio_write64(base, fro + 8, frcd_hi | (1ULL << 63));
                }
                uart_write_string("\n");
                mmio_write32(base, VTD_REG_FSTS, fsts);
            }
        }
    } else if (g_iommu_type == IOMMU_TYPE_AMD_VI && g_amdvi_mmio_base) {
        u64 st = mmio_read64(g_amdvi_mmio_base, AMDVI_REG_STATUS);
        if (st & 0x7) {
            uart_write_string("[iommu/amdvi] STATUS=0x");
            uart_write_hex(st);
            uart_write_string("\n");
            mmio_write64(g_amdvi_mmio_base, AMDVI_REG_STATUS, st);
        }
    }
}

void iommu_dump(void) {
    uart_write_string("=== IOMMU dump ===\n");
    if (g_iommu_type == IOMMU_TYPE_INTEL_VTD) {
        uart_write_string("Type: Intel VT-d (units=");
        uart_write_dec(g_vtd_count);
        uart_write_string(")\n");
        for (int i = 0; i < g_vtd_count; i++) {
            u64 base = g_vtd_units[i].reg_base;
            uart_write_string("  unit[");
            uart_write_dec(i);
            uart_write_string("] base=0x");
            uart_write_hex(base);
            uart_write_string(" GSTS=0x");
            uart_write_hex(mmio_read32(base, VTD_REG_GSTS));
            uart_write_string(" FSTS=0x");
            uart_write_hex(mmio_read32(base, VTD_REG_FSTS));
            uart_write_string("\n");
        }
    } else if (g_iommu_type == IOMMU_TYPE_AMD_VI) {
        uart_write_string("Type: AMD-Vi base=0x");
        uart_write_hex(g_amdvi_mmio_base);
        uart_write_string(" CTRL=0x");
        uart_write_hex(mmio_read64(g_amdvi_mmio_base, AMDVI_REG_CONTROL));
        uart_write_string("\n");
    } else {
        uart_write_string("Type: None\n");
    }
    uart_write_string("=== end IOMMU ===\n");
}