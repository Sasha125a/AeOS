// pmm.h — Physical Memory Manager: bitmap свободных/занятых 4K-кадров
#ifndef PMM_H
#define PMM_H

#include "boot_info.h"

/* Инициализация PMM.
   region_start/region_end — физический диапазон, который PMM имеет право
   раздавать (должен лежать внутри identity-mapping ядра, обычно < 3 GiB).
   Все кадры в этом диапазоне помечаются как СВОБОДНЫЕ.
   Кадры ВНЕ диапазона считаются занятыми (ядро, fb, MMIO, firmware и т.п.). */
void pmm_init(u64 region_start, u64 region_end);

/* Зарезервировать диапазон [phys_start, phys_end) как ЗАНЯТЫЙ.
   Нужно вызывать после pmm_init для ядра, framebuffer, runtime-регионов и т.п. */
void pmm_reserve(u64 phys_start, u64 size);

/* Выделить один кадр. Возвращает физический адрес или 0. */
u64  pmm_alloc_frame(void);

/* Выделить count подряд идущих кадров (с выравниванием на count, если count — степень двойки).
   Возвращает физический адрес первого кадра или 0. */
u64  pmm_alloc_frames(u64 count);

/* Освободить один кадр. */
void pmm_free_frame(u64 phys_addr);

/* Освободить count подряд идущих кадров. */
void pmm_free_frames(u64 phys_addr, u64 count);

/* Статистика (для отладки). */
u64  pmm_total_frames(void);
u64  pmm_free_frames_count(void);

static inline void* pmm_alloc_page(void) {
   return (void*)(uptr)pmm_alloc_frame();
}

static inline void pmm_free_page(void* addr) {
   pmm_free_frame((u64)(uptr)addr);
}

#endif // PMM_H