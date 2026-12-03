// pmm.c — Physical Memory Manager: bitmap свободных/занятых 4K-кадров
#include "pmm.h"
#include "paging.h"
#include "uart.h"

/* Максимальный физический адрес, который PMM отслеживает.
   Должен совпадать с PAGING_IDENTITY_LIMIT (или быть меньше).
   3 GiB / 4K = 786432 кадра → bitmap 96 KB. */
#define PMM_MAX_PHYS   (3ULL * 1024 * 1024 * 1024)
#define PMM_MAX_FRAMES (PMM_MAX_PHYS / 4096ULL)      // 786432
#define PMM_BITMAP_BYTES (PMM_MAX_FRAMES / 8)        // 98304

/* bitmap: 1 = занят, 0 = свободен.
   Раскладка: g_pmm_bitmap[frame_idx / 8] & (1 << (frame_idx % 8)). */
static u8  g_pmm_bitmap[PMM_BITMAP_BYTES] __attribute__((aligned(4096)));
static u64 g_pmm_region_start = 0;   // физический адрес кадра 0
static u64 g_pmm_region_end   = 0;
static u64 g_pmm_total_frames = 0;   // сколько кадров в регионе
static u64 g_pmm_free_count   = 0;

/* ---- helpers ---- */
static inline int bit_get(u64 idx) {
    return (g_pmm_bitmap[idx >> 3] >> (idx & 7)) & 1;
}
static inline void bit_set(u64 idx) {
    g_pmm_bitmap[idx >> 3] |= (u8)(1u << (idx & 7));
}
static inline void bit_clr(u64 idx) {
    g_pmm_bitmap[idx >> 3] &= (u8)~(1u << (idx & 7));
}

static void bitmap_zero(void) {
    for (u64 i = 0; i < PMM_BITMAP_BYTES; i++) g_pmm_bitmap[i] = 0;
}

/* ============================================================
 *  pmm_init: размечаем весь PMM_MAX_PHYS как ЗАНЯТЫЙ,
 *  затем освобождаем [region_start, region_end).
 * ============================================================ */
void pmm_init(u64 region_start, u64 region_end) {
    if (region_start & 0xFFF) region_start = (region_start + 0xFFF) & ~0xFFFULL;
    if (region_end   & 0xFFF) region_end  &= ~0xFFFULL;
    if (region_end <= region_start) {
        uart_write_string("[pmm] init: bad region\n");
        return;
    }
    if (region_start < 0x100000ULL) {
        /* ниже 1 MiB не трогаем — там BIOS/IVT/EBDA */
        region_start = 0x100000ULL;
    }
    if (region_end > PMM_MAX_PHYS) region_end = PMM_MAX_PHYS;

    g_pmm_region_start = region_start;
    g_pmm_region_end   = region_end;
    g_pmm_total_frames = (region_end - region_start) / 4096ULL;

    /* Весь bitmap = занят. */
    for (u64 i = 0; i < PMM_BITMAP_BYTES; i++) g_pmm_bitmap[i] = 0xFF;

    /* Освобождаем кадры региона. */
    for (u64 i = 0; i < g_pmm_total_frames; i++) {
        bit_clr(i);
    }
    g_pmm_free_count = g_pmm_total_frames;

    uart_write_string("[pmm] init: region=0x");
    uart_write_hex(region_start);
    uart_write_string("..0x");
    uart_write_hex(region_end);
    uart_write_string(" frames=");
    uart_write_dec(g_pmm_total_frames);
    uart_write_string(" free=");
    uart_write_dec(g_pmm_free_count);
    uart_write_string("\n");
}

/* ============================================================
 *  pmm_reserve: пометить диапазон как занятый.
 * ============================================================ */
void pmm_reserve(u64 phys_start, u64 size) {
    if (size == 0) return;
    u64 s = phys_start & ~0xFFFULL;
    u64 e = (phys_start + size + 0xFFF) & ~0xFFFULL;
    if (s < g_pmm_region_start) s = g_pmm_region_start;
    if (e > g_pmm_region_end)   e = g_pmm_region_end;
    if (e <= s) return;

    u64 first = (s - g_pmm_region_start) / 4096ULL;
    u64 last  = (e - g_pmm_region_start) / 4096ULL;   // не включая
    for (u64 i = first; i < last; i++) {
        if (!bit_get(i)) {
            bit_set(i);
            if (g_pmm_free_count) g_pmm_free_count--;
        }
    }
}

/* ============================================================
 *  Аллокация: first-fit с поиском count подряд идущих свободных.
 *  count == 0 → 1. count должно быть степенью двойки (для простоты
 *  выравнивания; для count == 1 не важно).
 * ============================================================ */
static u64 find_free_run(u64 count) {
    if (count == 0) count = 1;
    if (count > g_pmm_total_frames) return (u64)-1;

    u64 run = 0;
    for (u64 i = 0; i < g_pmm_total_frames; i++) {
        if (bit_get(i)) { run = 0; continue; }
        if (++run == count) return i + 1 - count;
    }
    return (u64)-1;
}

u64 pmm_alloc_frames(u64 count) {
    if (count == 0) count = 1;
    if (g_pmm_free_count < count) return 0;

    u64 start = find_free_run(count);
    if (start == (u64)-1) return 0;

    for (u64 i = 0; i < count; i++) bit_set(start + i);
    g_pmm_free_count -= count;

    return g_pmm_region_start + start * 4096ULL;
}

u64 pmm_alloc_frame(void) {
    return pmm_alloc_frames(1);
}

/* ============================================================
 *  Освобождение.
 * ============================================================ */
void pmm_free_frames(u64 phys_addr, u64 count) {
    if (count == 0 || phys_addr == 0) return;
    if (phys_addr & 0xFFF) return;
    if (phys_addr < g_pmm_region_start) return;
    if (phys_addr >= g_pmm_region_end) return;

    u64 first = (phys_addr - g_pmm_region_start) / 4096ULL;
    for (u64 i = 0; i < count && (first + i) < g_pmm_total_frames; i++) {
        if (bit_get(first + i)) {
            bit_clr(first + i);
            g_pmm_free_count++;
        }
    }
}

void pmm_free_frame(u64 phys_addr) {
    pmm_free_frames(phys_addr, 1);
}

/* ============================================================
 *  Статистика.
 * ============================================================ */
u64 pmm_total_frames(void)      { return g_pmm_total_frames; }
u64 pmm_free_frames_count(void) { return g_pmm_free_count; }