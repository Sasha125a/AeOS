// acpi.c — Драйвер поиска и разбора таблиц ACPI (RSDP, RSDT/XSDT, MADT, FADT и др.)
#include "acpi.h"
#include "uart.h"
#include "paging.h"

static acpi_rsdp_t*       g_rsdp       = 0;
static acpi_sdt_header_t* g_sdt        = 0;
static int                g_use_xsdt   = 0;
static int                g_acpi_ready = 0;

/* ==================== Вспомогательные функции ==================== */

static inline void outb_acpi(u16 port, u8 val) {
    __asm__ volatile ("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline void outw_acpi(u16 port, u16 val) {
    __asm__ volatile ("outw %0, %1" : : "a"(val), "Nd"(port));
}

static int acpi_checksum(const void* ptr, u32 len) {
    const u8* p = (const u8*)ptr;
    u8 sum = 0;
    for (u32 i = 0; i < len; i++) {
        sum = (u8)(sum + p[i]);
    }
    return sum == 0;
}

static int sig_eq(const char a[4], const char b[4]) {
    return a[0] == b[0] && a[1] == b[1] && a[2] == b[2] && a[3] == b[3];
}

static void uart_print_str_n(const char* s, int n) {
    for (int i = 0; i < n; i++) {
        char c = s[i];
        if (c < 32 || c > 126) c = '.';
        uart_write_char(c);
    }
}

/*
 * Гарантирует, что физический диапазон [phys, phys+size) доступен
 * для чтения/записи по своему физическому адресу (identity-mapped).
 * Уже замапленные 2MB huge pages не трогаем — это важно для MMIO
 * и framebuffer'а, у которых свои флаги (WC/NC).
 */
void acpi_ensure_mapped(u64 phys, u64 size) {
    if (size == 0) return;

    u64 start = phys & ~(PAGE_SIZE_2M - 1);
    u64 end   = (phys + size + PAGE_SIZE_2M - 1) & ~(PAGE_SIZE_2M - 1);

    for (u64 p = start; p < end; p += PAGE_SIZE_2M) {
        /* Если уже замаплено — не перезаписываем (сохраняем WC/NC у fb/MMIO). */
        if (paging_virt_to_phys(p) == p) continue;

        paging_map_2m(p, p, PTE_PRESENT | PTE_WRITABLE);
    }
}

/* ==================== Отключение Intel VT-d (IOMMU) через DMAR ==================== */

/* Регистры Intel VT-d DMA Remapping Unit */
#define VTD_CAP_REG     0x000   /* 64-bit Capability */
#define VTD_ECAP_REG    0x008   /* 64-bit Extended Capability */
#define VTD_GCMD_REG    0x018   /* 32-bit Global Command */
#define VTD_GSTS_REG    0x01C   /* 32-bit Global Status */
#define VTD_FSTS_REG    0x034   /* 32-bit Fault Status */

#define VTD_GCMD_TE     (1U << 31) /* Translation Enable */
#define VTD_GSTS_TES    (1U << 31) /* Translation Enable Status */

/* Маска одноразовых (one-shot) команд в GCMD_REG, которые нельзя случайно установить при записи */
#define VTD_GCMD_ONE_SHOT_MASK ((1U << 30) | (1U << 29) | (1U << 27) | (1U << 26) | (1U << 24))

static inline u32 vtd_read32(u64 base, u32 reg) {
    return *(volatile u32*)(uptr)(base + reg);
}

static inline void vtd_write32(u64 base, u32 reg, u32 val) {
    *(volatile u32*)(uptr)(base + reg) = val;
}

static int vtd_disable_unit(u64 reg_base, u16 segment, u8 flags) {
    if (!reg_base) return -1;

    /* Мапим 4 КБ регистров VT-d блока */
    acpi_ensure_mapped(reg_base, 0x1000);

    u32 gsts = vtd_read32(reg_base, VTD_GSTS_REG);
    uart_write_string("    [DMAR] DRHD @ 0x");
    uart_write_hex(reg_base);
    uart_write_string(" seg=");
    uart_write_dec(segment);
    uart_write_string(" flags=0x");
    uart_write_hex(flags);
    uart_write_string(" GSTS=0x");
    uart_write_hex(gsts);

    if (!(gsts & VTD_GSTS_TES)) {
        uart_write_string(" -> already disabled\n");
        return 0;
    }

    /* Текущее состояние постоянных битов берём из GSTS, убираем one-shot биты и сбрасываем TE */
    u32 cmd = gsts & ~VTD_GCMD_ONE_SHOT_MASK;
    cmd &= ~VTD_GCMD_TE;
    vtd_write32(reg_base, VTD_GCMD_REG, cmd);

    /* Ждём сброса бита TES (Translation Enable Status) в GSTS_REG */
    for (u32 timeout = 0; timeout < 1000000; timeout++) {
        if (!(vtd_read32(reg_base, VTD_GSTS_REG) & VTD_GSTS_TES)) {
            uart_write_string(" -> DISABLED OK\n");
            return 1;
        }
        __asm__ volatile ("pause");
    }

    uart_write_string(" -> TIMEOUT waiting for TES=0!\n");
    return -1;
}

int acpi_disable_iommu(void) {
    if (!g_acpi_ready) {
        uart_write_string("[acpi] IOMMU disable skipped: ACPI not initialized\n");
        return -1;
    }

    acpi_sdt_header_t* dmar = acpi_find_table("DMAR");
    if (!dmar) {
        uart_write_string("[acpi] DMAR table not found (IOMMU absent or disabled in BIOS)\n");
        return 0;
    }

    /* Заголовок DMAR: 36 байт SDT + 1 байт Host Address Width + 1 байт Flags + 10 байт Reserved = 48 байт */
    if (dmar->length < 48) {
        uart_write_string("[acpi] Invalid DMAR table length\n");
        return -1;
    }

    const u8* base = (const u8*)dmar;
    u8 haw   = base[36] + 1; /* Host Address Width */
    u8 flags = base[37];

    uart_write_string("[acpi] Found DMAR (HAW=");
    uart_write_dec(haw);
    uart_write_string("-bit, flags=0x");
    uart_write_hex(flags);
    uart_write_string(")\n");

    int disabled_count = 0;
    u32 off = 48;

    while (off + 4 <= dmar->length) {
        u16 type = *(const u16*)(base + off);
        u16 len  = *(const u16*)(base + off + 2);

        if (len < 4 || off + len > dmar->length) break;

        /* Type 0 = DRHD (DMA Remapping Hardware Unit Definition) */
        if (type == 0 && len >= 16) {
            u8  drhd_flags = base[off + 4];
            u16 segment    = *(const u16*)(base + off + 6);
            u64 reg_base   = *(const u64*)(base + off + 8);

            int res = vtd_disable_unit(reg_base, segment, drhd_flags);
            if (res > 0) disabled_count++;
        }

        off += len;
    }

    uart_write_string("[acpi] IOMMU units disabled: ");
    uart_write_dec((u32)disabled_count);
    uart_write_string("\n");

    return disabled_count;
}

/* ==================== Инициализация ==================== */

/* ==================== Инициализация ==================== */

/*
 * Парсинг RSDP по его физическому адресу.
 * Предполагается, что страница(ы) с RSDP уже замаплены через
 * acpi_ensure_mapped() — либо вызывающим кодом, либо здесь.
 */
static int acpi_parse_rsdp(u64 rsdp_phys) {
    if (!rsdp_phys) {
        uart_write_string("[acpi] ERROR: RSDP physical address is 0\n");
        return ACPI_ERR_NO_RSDP;
    }

    /* RSDP всегда умещается в 36 байт (ACPI 2.0+), мапим с запасом */
    acpi_ensure_mapped(rsdp_phys, sizeof(acpi_rsdp_t));
    acpi_rsdp_t* rsdp = (acpi_rsdp_t*)(uptr)rsdp_phys;

    static const char expected[8] = { 'R', 'S', 'D', ' ', 'P', 'T', 'R', ' ' };
    for (int i = 0; i < 8; i++) {
        if (rsdp->signature[i] != expected[i]) {
            uart_write_string("[acpi] ERROR: Invalid RSDP signature\n");
            return ACPI_ERR_BAD_RSDP;
        }
    }

    /* Базовая контрольная сумма (первые 20 байт — ACPI 1.0) */
    if (!acpi_checksum(rsdp, 20)) {
        uart_write_string("[acpi] ERROR: RSDP v1 checksum mismatch\n");
        return ACPI_ERR_BAD_RSDP;
    }

    u64 sdt_phys = 0;
    if (rsdp->revision >= 2) {
        u32 ext_len = rsdp->length;
        if (ext_len < sizeof(acpi_rsdp_t) || ext_len > 4096)
            ext_len = sizeof(acpi_rsdp_t);
        if (!acpi_checksum(rsdp, ext_len)) {
            uart_write_string("[acpi] ERROR: RSDP v2 extended checksum mismatch\n");
            return ACPI_ERR_BAD_RSDP;
        }
        sdt_phys   = rsdp->xsdt_address;
        g_use_xsdt = 1;
    } else {
        sdt_phys   = (u64)rsdp->rsdt_address;
        g_use_xsdt = 0;
    }

    if (!sdt_phys) {
        uart_write_string("[acpi] ERROR: RSDT/XSDT address is 0\n");
        return ACPI_ERR_NO_SDT;
    }

    /* Сначала мапим заголовок SDT (36 байт), чтобы узнать полную длину */
    acpi_ensure_mapped(sdt_phys, sizeof(acpi_sdt_header_t));
    acpi_sdt_header_t* sdt = (acpi_sdt_header_t*)(uptr)sdt_phys;

    if (sdt->length < sizeof(acpi_sdt_header_t) || sdt->length > 1024 * 1024) {
        uart_write_string("[acpi] ERROR: Invalid SDT length: ");
        uart_write_dec(sdt->length);
        uart_write_string("\n");
        return ACPI_ERR_BAD_SDT;
    }

    /* Мапим всю таблицу SDT целиком и проверяем контрольную сумму */
    acpi_ensure_mapped(sdt_phys, sdt->length);
    if (!acpi_checksum(sdt, sdt->length)) {
        uart_write_string("[acpi] ERROR: SDT checksum mismatch\n");
        return ACPI_ERR_BAD_SDT;
    }

    g_rsdp       = rsdp;
    g_sdt        = sdt;
    g_acpi_ready = 1;

    uart_write_string("[acpi] Initialized successfully (");
    uart_write_string(g_use_xsdt ? "XSDT" : "RSDT");
    uart_write_string(" @ 0x");
    uart_write_hex(sdt_phys);
    uart_write_string(", rev=");
    uart_write_dec(rsdp->revision);
    uart_write_string(")\n");

    return ACPI_OK;
}

/*
 * Публичная инициализация: принимает физический адрес RSDP
 * (обычно берётся из UEFI ConfigurationTable, GUID
 *  ACPI_TABLE_GUID / ACPI_20_TABLE_GUID).
 */
int acpi_init(u64 rsdp_phys) {
    return acpi_parse_rsdp(rsdp_phys);
}

int acpi_is_initialized(void) {
    return g_acpi_ready;
}

/* ==================== Поиск таблиц ==================== */

acpi_sdt_header_t* acpi_find_table(const char sig[4]) {
    if (!g_acpi_ready || !g_sdt) return 0;

    u32 entries_bytes = g_sdt->length - (u32)sizeof(acpi_sdt_header_t);
    u32 entry_size    = g_use_xsdt ? 8 : 4;
    u32 count         = entries_bytes / entry_size;
    const u8* ptr     = (const u8*)g_sdt + sizeof(acpi_sdt_header_t);

    for (u32 i = 0; i < count; i++) {
        u64 tbl_phys = 0;
        if (g_use_xsdt) {
            tbl_phys = *(const u64*)(ptr + i * 8);
        } else {
            tbl_phys = (u64)(*(const u32*)(ptr + i * 4));
        }

        if (!tbl_phys) continue;

        acpi_ensure_mapped(tbl_phys, sizeof(acpi_sdt_header_t));
        acpi_sdt_header_t* hdr = (acpi_sdt_header_t*)(uptr)tbl_phys;

        if (sig_eq(hdr->signature, sig)) {
            if (hdr->length >= sizeof(acpi_sdt_header_t) && hdr->length <= 1024 * 1024) {
                acpi_ensure_mapped(tbl_phys, hdr->length);
                if (acpi_checksum(hdr, hdr->length)) {
                    return hdr;
                }
            }
        }
    }
    return 0;
}

/* ==================== Детальный разбор содержимого таблиц ==================== */

/* Разбор MADT ("APIC") — контроллеры прерываний LAPIC и IOAPIC */
static void acpi_dump_madt(const acpi_sdt_header_t* hdr) {
    if (hdr->length < 44) return;
    const u8* base = (const u8*)hdr;
    u32 lapic_addr = *(const u32*)(base + 36);
    u32 flags      = *(const u32*)(base + 40);

    uart_write_string("    [MADT] LAPIC Phys=0x");
    uart_write_hex(lapic_addr);
    uart_write_string(" Flags=0x");
    uart_write_hex(flags);
    uart_write_string("\n");

    u32 off = 44;
    while (off + 2 <= hdr->length) {
        u8 type = base[off];
        u8 len  = base[off + 1];
        if (len < 2 || off + len > hdr->length) break;

        if (type == 0 && len >= 8) {
            /* Processor Local APIC */
            u8 acpi_uid = base[off + 2];
            u8 apic_id  = base[off + 3];
            u32 lflags  = *(const u32*)(base + off + 4);
            uart_write_string("      -> Local APIC: UID=");
            uart_write_dec(acpi_uid);
            uart_write_string(" APIC_ID=");
            uart_write_dec(apic_id);
            uart_write_string(" Enabled=");
            uart_write_dec(lflags & 1);
            uart_write_string("\n");
        } else if (type == 1 && len >= 12) {
            /* I/O APIC */
            u8 ioapic_id = base[off + 2];
            u32 addr     = *(const u32*)(base + off + 4);
            u32 gsi_base = *(const u32*)(base + off + 8);
            uart_write_string("      -> I/O APIC: ID=");
            uart_write_dec(ioapic_id);
            uart_write_string(" Phys=0x");
            uart_write_hex(addr);
            uart_write_string(" GSI_Base=");
            uart_write_dec(gsi_base);
            uart_write_string("\n");
        } else if (type == 2 && len >= 10) {
            /* Interrupt Source Override */
            u8 bus     = base[off + 2];
            u8 irq_src = base[off + 3];
            u32 gsi    = *(const u32*)(base + off + 4);
            u16 iflags = *(const u16*)(base + off + 8);
            uart_write_string("      -> IRQ Override: Bus=");
            uart_write_dec(bus);
            uart_write_string(" IRQ=");
            uart_write_dec(irq_src);
            uart_write_string(" -> GSI=");
            uart_write_dec(gsi);
            uart_write_string(" Flags=0x");
            uart_write_hex(iflags);
            uart_write_string("\n");
        }
        off += len;
    }
}

/* Разбор FADT ("FACP") — управление питанием, PM1a, Reset, Century */
static void acpi_dump_fadt(const acpi_sdt_header_t* hdr) {
    if (hdr->length < 116) return;
    const u8* base = (const u8*)hdr;

    u32 pm1a_evt  = *(const u32*)(base + 56);
    u32 pm1a_cnt  = *(const u32*)(base + 64);
    u32 pm1b_cnt  = *(const u32*)(base + 68);
    u32 pm_tmr    = *(const u32*)(base + 76);
    u8  century   = *(const u8*)(base + 108);
    u16 boot_arch = *(const u16*)(base + 109);

    uart_write_string("    [FADT] PM1a_EVT=0x"); uart_write_hex(pm1a_evt);
    uart_write_string(" PM1a_CNT=0x");           uart_write_hex(pm1a_cnt);
    uart_write_string(" PM1b_CNT=0x");           uart_write_hex(pm1b_cnt);
    uart_write_string(" PM_TMR=0x");             uart_write_hex(pm_tmr);
    uart_write_string("\n");

    uart_write_string("    [FADT] RTC_Century=0x"); uart_write_hex(century);
    uart_write_string(" IAPC_BOOT_ARCH=0x");       uart_write_hex(boot_arch);
    uart_write_string(" (8042/PS2=");
    uart_write_dec((boot_arch >> 1) & 1);
    uart_write_string(")\n");
}

/* Разбор HPET ("HPET") — высокоточный таймер */
static void acpi_dump_hpet(const acpi_sdt_header_t* hdr) {
    if (hdr->length < 56) return;
    const u8* base = (const u8*)hdr;
    u32 block_id = *(const u32*)(base + 36);
    u64 addr     = *(const u64*)(base + 44);
    u8  hpet_num = *(const u8*)(base + 52);

    uart_write_string("    [HPET] BlockID=0x"); uart_write_hex(block_id);
    uart_write_string(" Phys=0x");              uart_write_hex(addr);
    uart_write_string(" Num=");                 uart_write_dec(hpet_num);
    uart_write_string("\n");
}

/* Разбор MCFG ("MCFG") — PCI Express ECAM */
static void acpi_dump_mcfg(const acpi_sdt_header_t* hdr) {
    if (hdr->length < 44) return;
    const u8* base  = (const u8*)hdr;
    u32 count       = (hdr->length - 44) / 16;

    for (u32 i = 0; i < count; i++) {
        u32 off       = 44 + i * 16;
        u64 ecam_base = *(const u64*)(base + off);
        u16 seg_group = *(const u16*)(base + off + 8);
        u8  start_bus = *(const u8*)(base + off + 10);
        u8  end_bus   = *(const u8*)(base + off + 11);

        uart_write_string("    [MCFG] ECAM_Base=0x"); uart_write_hex(ecam_base);
        uart_write_string(" Seg=");                   uart_write_dec(seg_group);
        uart_write_string(" Bus=");                   uart_write_dec(start_bus);
        uart_write_string("..");                      uart_write_dec(end_bus);
        uart_write_string("\n");
    }
}

/* Hex-дамп первых 32 байт полезной нагрузки таблицы (после 36-байтового заголовка) */
static void acpi_dump_raw_preview(const acpi_sdt_header_t* hdr) {
    if (hdr->length < sizeof(acpi_sdt_header_t)) return;
    u32 payload_len = hdr->length - (u32)sizeof(acpi_sdt_header_t);
    if (payload_len == 0) return;

    u32 dump_len   = (payload_len > 32) ? 32 : payload_len;
    const u8* data = (const u8*)hdr + sizeof(acpi_sdt_header_t);

    uart_write_string("    [RAW]  ");
    for (u32 i = 0; i < dump_len; i++) {
        u8 b = data[i];
        const char hex[] = "0123456789ABCDEF";
        uart_write_char(hex[(b >> 4) & 0xF]);
        uart_write_char(hex[b & 0xF]);
        uart_write_char(' ');
    }
    if (payload_len > 32) uart_write_string("...");
    uart_write_string("\n");
}

/* ==================== Полный дамп ACPI ==================== */

void acpi_dump_all(void) {
    if (!g_acpi_ready || !g_rsdp || !g_sdt) {
        uart_write_string("[acpi] Dump skipped: ACPI not initialized\n");
        return;
    }

    uart_write_string("\n================ ACPI TABLES DUMP ================\n");
    uart_write_string("[RSDP] Addr=0x");
    uart_write_hex((u64)(uptr)g_rsdp);
    uart_write_string(" Rev=");
    uart_write_dec(g_rsdp->revision);
    uart_write_string(" OEM='");
    uart_print_str_n(g_rsdp->oem_id, 6);
    uart_write_string("'\n");

    uart_write_string("[");
    uart_print_str_n(g_sdt->signature, 4);
    uart_write_string("] Addr=0x");
    uart_write_hex((u64)(uptr)g_sdt);
    uart_write_string(" Len=");
    uart_write_dec(g_sdt->length);
    uart_write_string(" OEM='");
    uart_print_str_n(g_sdt->oem_id, 6);
    uart_write_string("' TableID='");
    uart_print_str_n(g_sdt->oem_table_id, 8);
    uart_write_string("'\n");

    u32 entries_bytes = g_sdt->length - (u32)sizeof(acpi_sdt_header_t);
    u32 entry_size    = g_use_xsdt ? 8 : 4;
    u32 count         = entries_bytes / entry_size;
    const u8* ptr     = (const u8*)g_sdt + sizeof(acpi_sdt_header_t);

    uart_write_string("[acpi] Total sub-tables: ");
    uart_write_dec(count);
    uart_write_string("\n");

    for (u32 i = 0; i < count; i++) {
        u64 tbl_phys = g_use_xsdt
            ? *(const u64*)(ptr + i * 8)
            : (u64)(*(const u32*)(ptr + i * 4));
        if (!tbl_phys) continue;

        acpi_ensure_mapped(tbl_phys, sizeof(acpi_sdt_header_t));
        acpi_sdt_header_t* hdr = (acpi_sdt_header_t*)(uptr)tbl_phys;

        if (hdr->length < sizeof(acpi_sdt_header_t) || hdr->length > 1024 * 1024) {
            uart_write_string("  #");
            uart_write_dec(i);
            uart_write_string(" [INVALID LENGTH @ 0x");
            uart_write_hex(tbl_phys);
            uart_write_string("]\n");
            continue;
        }

        acpi_ensure_mapped(tbl_phys, hdr->length);
        int csum_ok = acpi_checksum(hdr, hdr->length);

        uart_write_string("  #");
        uart_write_dec(i);
        uart_write_string(" [");
        uart_print_str_n(hdr->signature, 4);
        uart_write_string("] @ 0x");
        uart_write_hex(tbl_phys);
        uart_write_string(" len=");
        uart_write_dec(hdr->length);
        uart_write_string(" rev=");
        uart_write_dec(hdr->revision);
        uart_write_string(" OEM='");
        uart_print_str_n(hdr->oem_id, 6);
        uart_write_string("' csum=");
        uart_write_string(csum_ok ? "OK" : "FAIL");
        uart_write_string("\n");

        if (!csum_ok) continue;

        /* Специализированный вывод для ключевых таблиц */
        if      (sig_eq(hdr->signature, "APIC")) acpi_dump_madt(hdr);
        else if (sig_eq(hdr->signature, "FACP")) acpi_dump_fadt(hdr);
        else if (sig_eq(hdr->signature, "HPET")) acpi_dump_hpet(hdr);
        else if (sig_eq(hdr->signature, "MCFG")) acpi_dump_mcfg(hdr);
        else                                     acpi_dump_raw_preview(hdr);
    }

    uart_write_string("============== END ACPI TABLES DUMP ==============\n\n");
}

/* ==================== Выключение через ACPI S5 ==================== */

int acpi_poweroff_s5(void) {
    acpi_sdt_header_t* fadt_hdr = acpi_find_table("FACP");
    if (!fadt_hdr || fadt_hdr->length < 90) {
        uart_write_string("[acpi] FADT not found for S5 shutdown\n");
        return -1;
    }

    const u8* fadt = (const u8*)fadt_hdr;
    u32 pm1a_cnt   = *(const u32*)(fadt + 64);
    u32 pm1b_cnt   = *(const u32*)(fadt + 68);
    u8  pm1_cnt_len = *(const u8*)(fadt + 89);

    if (pm1_cnt_len == 0) pm1_cnt_len = 2;
    if (!pm1a_cnt) {
        uart_write_string("[acpi] PM1a_CNT_BLK is 0\n");
        return -1;
    }

    const u16 slp_typ_s5 = 5;
    u16 val = (u16)((slp_typ_s5 << 10) | (1 << 13)); /* SLP_TYPa | SLP_EN */

    if (pm1_cnt_len == 2) {
        outw_acpi((u16)pm1a_cnt, val);
        if (pm1b_cnt) outw_acpi((u16)pm1b_cnt, val);
    } else {
        outb_acpi((u16)pm1a_cnt, (u8)(val & 0xFF));
        if (pm1b_cnt) outb_acpi((u16)pm1b_cnt, (u8)(val & 0xFF));
    }
    return 0;
}

int acpi_get_cpus(acpi_cpu_info_t* out) {
    if (!out) return -1;
    out->count = 0;
    out->lapic_phys = 0xFEE00000;

    acpi_sdt_header_t* hdr = acpi_find_table("APIC");
    if (!hdr || hdr->length < 44) return -1;

    const u8* base = (const u8*)hdr;
    out->lapic_phys = *(const u32*)(base + 36);

    u32 off = 44;
    while (off + 2 <= hdr->length) {
        u8 type = base[off];
        u8 len  = base[off + 1];
        if (len < 2 || off + len > hdr->length) break;

        if (type == 0 && len >= 8) {
            u8  apic_id = base[off + 3];
            u32 lflags  = *(const u32*)(base + off + 4);
            if ((lflags & 1) && out->count < ACPI_MAX_CPUS) {
                out->apic_ids[out->count++] = apic_id;
            }
        }
        off += len;
    }
    return (int)out->count;
}