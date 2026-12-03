#ifndef ACPI_H
#define ACPI_H

#include "boot_info.h"

#define ACPI_OK             0
#define ACPI_ERR_NO_RSDP   -1
#define ACPI_ERR_BAD_RSDP  -2
#define ACPI_ERR_NO_SDT    -3
#define ACPI_ERR_BAD_SDT   -4

#pragma pack(push, 1)

/* RSDP (Root System Description Pointer) — ACPI 1.0 + 2.0 */
typedef struct {
    char signature[8];      /* "RSD PTR " */
    u8   checksum;
    char oem_id[6];
    u8   revision;          /* 0 = ACPI 1.0, >= 2 = ACPI 2.0+ */
    u32  rsdt_address;

    /* Поля ACPI 2.0+ (если revision >= 2) */
    u32  length;
    u64  xsdt_address;
    u8   extended_checksum;
    u8   reserved[3];
} acpi_rsdp_t;

/* Стандартный заголовок любой таблицы ACPI SDT (36 байт) */
typedef struct {
    char signature[4];      /* Например: "APIC", "FACP", "MCFG", "HPET" */
    u32  length;
    u8   revision;
    u8   checksum;
    char oem_id[6];
    char oem_table_id[8];
    u32  oem_revision;
    u32  creator_id;
    u32  creator_revision;
} acpi_sdt_header_t;

#pragma pack(pop)

/* Инициализация ACPI по физическому адресу RSDP (из UEFI ConfigurationTable) */
int acpi_init(u64 rsdp_phys);

/* Проверка, инициализирован ли ACPI */
int acpi_is_initialized(void);

/* Поиск любой таблицы ACPI по 4-байтовой сигнатуре (например, "APIC", "FACP", "MCFG") */
acpi_sdt_header_t* acpi_find_table(const char sig[4]);

/* Полный дамп RSDP, XSDT/RSDT и всех найденных таблиц в UART-лог */
void acpi_dump_all(void);

/* Выполнение выключения питания через ACPI S5 (замена старой функции в kernel.c) */
int acpi_poweroff_s5(void);

/* Гарантирует identity-маппинг физического диапазона (для ACPI-таблиц) */
void acpi_ensure_mapped(u64 phys, u64 size);

/* Отключение аппаратного IOMMU (Intel VT-d) через таблицу ACPI DMAR.
   Возвращает количество отключённых контроллеров DRHD (>= 0) или код ошибки (< 0). */
int acpi_disable_iommu(void);

#define ACPI_MAX_CPUS 16

typedef struct {
    u32 count;
    u32 lapic_phys;
    u8  apic_ids[ACPI_MAX_CPUS];
} acpi_cpu_info_t;

int acpi_get_cpus(acpi_cpu_info_t* out);

#endif /* ACPI_H */
