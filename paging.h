// paging.h — Драйвер страничной адресации для AeOS (x86-64, 4-level)
#ifndef PAGING_H
#define PAGING_H

#include "boot_info.h"

typedef unsigned char      u8;
typedef unsigned short     u16;
typedef unsigned int       u32;
typedef unsigned long long u64;
typedef unsigned long long uptr;

// ======================= Флаги записей таблиц страниц =======================
#define PTE_PRESENT      (1ULL << 0)
#define PTE_WRITABLE     (1ULL << 1)
#define PTE_USER         (1ULL << 2)
#define PTE_WRITETHROUGH (1ULL << 3)
#define PTE_NOCACHE      (1ULL << 4)
#define PTE_ACCESSED     (1ULL << 5)
#define PTE_DIRTY        (1ULL << 6)
#define PTE_HUGE         (1ULL << 7)   // PS: 2MB в PD, 1GB в PDPT
#define PTE_GLOBAL       (1ULL << 8)
#define PTE_NX           (1ULL << 63)  // No-Execute (требует EFER.NXE)

// Маска физического адреса (биты 12..51)
#define PTE_ADDR_MASK    0x000FFFFFFFFFF000ULL

// ======================= Уровни таблиц =======================
#define PML4_INDEX(v)   (((v) >> 39) & 0x1FF)
#define PDPT_INDEX(v)   (((v) >> 30) & 0x1FF)
#define PD_INDEX(v)     (((v) >> 21) & 0x1FF)
#define PT_INDEX(v)     (((v) >> 12) & 0x1FF)
#define PAGE_OFFSET(v)  ((v) & 0xFFF)

// ======================= Размеры =======================
#define PAGE_SIZE_4K    0x1000ULL
#define PAGE_SIZE_2M    0x200000ULL
#define PAGE_SIZE_1G    0x40000000ULL

#define ENTRIES_PER_TABLE 512

// ======================= Основные функции =======================
// Инициализация: строит новые PML4/PDPT/PD, identity-map'ит ядро и framebuffer,
// загружает CR3, включает NX (EFER.NXE).
//   fb_phys   — физический адрес framebuffer
//   fb_size   — размер framebuffer в байтах
//   kernel_phys_start / end — диапазон физической памяти, занятый ядром
void paging_init(u64 fb_phys, u64 fb_size,
                 u64 kernel_phys_start, u64 kernel_phys_end);

// Загрузить CR3 из сохранённого значения (для переключения адресных пространств)
void paging_load_cr3(void);
u64  paging_get_cr3(void);

// Маппинг одиночной 4KB страницы
// virt — виртуальный адрес (выравнен на 4KB)
// phys — физический адрес (выравнен на 4KB)
// flags — PTE_PRESENT | PTE_WRITABLE | PTE_USER | PTE_NX | ...
int paging_map_4k(u64 virt, u64 phys, u64 flags);

// Маппинг 2MB huge page (быстрее, меньше таблиц)
int paging_map_2m(u64 virt, u64 phys, u64 flags);

// Снять маппинг
int paging_unmap(u64 virt);

// Трансляция virt → phys (для отладки)
u64 paging_virt_to_phys(u64 virt);
// Маппинг произвольного MMIO-диапазона (для драйверов)
int paging_map_mmio(u64 phys_start, u64 size, u64 flags);

u64 paging_clone_kernel_space(void);

// Дамп CR3 и первых записей (для отладки через UART)
void paging_dump(void);
void* paging_alloc_kernel_page(u64 pages);

// Создать изолированное адресное пространство для процесса Ring 3.
// Наследует только kernel-маппинги (без флага PTE_USER).
u64 paging_create_user_space(void);

// Маппинг 4KB страницы в указанный PML4 (по физическому адресу cr3)
int paging_map_4k_in(u64 pml4_phys, u64 virt, u64 phys, u64 flags);

// Трансляция virt -> phys в указанном PML4
u64 paging_virt_to_phys_in(u64 pml4_phys, u64 virt);

// Удалить адресное пространство процесса (освобождает user-таблицы)
void paging_destroy_user_space(u64 pml4_phys);

// Загрузить произвольный CR3
void paging_set_cr3(u64 cr3);

void paging_free_kernel_page(void* phys_addr, u64 page_count);
void paging_unmap_4k_in(u64 cr3, u64 virt_addr);
void paging_destroy_user_cr3(u64 cr3);
u64 paging_get_kernel_cr3(void);
void paging_set_kernel_alloc_region(u64 start, u64 end);

#endif // PAGING_H