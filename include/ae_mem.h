/*
 * ae_mem.h — Динамический аллокатор памяти (malloc / calloc / realloc / free)
 *            для приложений Ring 3 в AeOS поверх SYS_MMAP / SYS_MUNMAP.
 */
#ifndef AE_MEM_H
#define AE_MEM_H

#include "types.h"
#include "syscall.h"

#ifndef NULL
#define NULL ((void*)0)
#endif

#define AE_MEM_ALIGN        16ULL
#define AE_MEM_PAGE_SIZE    4096ULL
#define AE_MEM_ARENA_SIZE   (64ULL * 1024ULL)  /* Размер одной арены: 64 КБ */
#define AE_MEM_LARGE_THRESH (32ULL * 1024ULL)  /* Порог прямого mmap: 32 КБ */

typedef struct ae_mem_block {
    u64 size;                   /* Размер полезной области (без заголовка) */
    int is_free;                /* 1 = свободен, 0 = занят */
    int is_direct_mmap;         /* 1 = выделен отдельным SYS_MMAP */
    u64 mmap_total_size;        /* Полный размер маппинга (для SYS_MUNMAP) */
    struct ae_mem_block* next;  /* Следующий блок в списке */
    struct ae_mem_block* prev;  /* Предыдущий блок в списке */
} __attribute__((aligned(16))) ae_mem_block_t;

static ae_mem_block_t* g_ae_heap_head = NULL;

static inline u64 ae_mem_align_up(u64 val, u64 align) {
    return (val + align - 1) & ~(align - 1);
}

static inline void ae_mem_zero(void* dst, u64 n) {
    u8* d = (u8*)dst;
    for (u64 i = 0; i < n; i++) d[i] = 0;
}

static inline void ae_mem_copy(void* dst, const void* src, u64 n) {
    u8* d = (u8*)dst;
    const u8* s = (const u8*)src;
    for (u64 i = 0; i < n; i++) d[i] = s[i];
}

/* Внутренний вызов SYS_MMAP */
static inline void* ae_os_mmap(u64 size) {
    u64 res = syscall1(SYS_MMAP, size);
    return (res == (u64)-1) ? NULL : (void*)(uptr)res;
}

/* Внутренний вызов SYS_MUNMAP */
static inline void ae_os_munmap(void* addr, u64 size) {
    syscall2(SYS_MUNMAP, (u64)(uptr)addr, size);
}

/* Добавляет блок в общий двусвязный список */
static inline void ae_mem_list_insert(ae_mem_block_t* blk) {
    blk->prev = NULL;
    blk->next = g_ae_heap_head;
    if (g_ae_heap_head) {
        g_ae_heap_head->prev = blk;
    }
    g_ae_heap_head = blk;
}

/* Удаляет блок из списка (при возврате крупного блока в ядро) */
static inline void ae_mem_list_remove(ae_mem_block_t* blk) {
    if (blk->prev) blk->prev->next = blk->next;
    else g_ae_heap_head = blk->next;

    if (blk->next) blk->next->prev = blk->prev;
    blk->prev = NULL;
    blk->next = NULL;
}

/* Запрашивает новую арену у ядра через SYS_MMAP */
static inline ae_mem_block_t* ae_mem_request_arena(u64 min_payload) {
    u64 needed = ae_mem_align_up(sizeof(ae_mem_block_t) + min_payload, AE_MEM_PAGE_SIZE);
    if (needed < AE_MEM_ARENA_SIZE) {
        needed = AE_MEM_ARENA_SIZE;
    }

    ae_mem_block_t* arena = (ae_mem_block_t*)ae_os_mmap(needed);
    if (!arena) return NULL;

    arena->size            = needed - sizeof(ae_mem_block_t);
    arena->is_free         = 1;
    arena->is_direct_mmap  = 0;
    arena->mmap_total_size = needed;

    ae_mem_list_insert(arena);
    return arena;
}

/* Разделяет слишком большой свободный блок на два */
static inline void ae_mem_split_block(ae_mem_block_t* blk, u64 size) {
    u64 min_split = sizeof(ae_mem_block_t) + AE_MEM_ALIGN;
    if (blk->size >= size + min_split) {
        ae_mem_block_t* rem = (ae_mem_block_t*)((u8*)(blk + 1) + size);
        rem->size            = blk->size - size - sizeof(ae_mem_block_t);
        rem->is_free         = 1;
        rem->is_direct_mmap  = 0;
        rem->mmap_total_size = 0;

        rem->next = blk->next;
        rem->prev = blk;
        if (blk->next) blk->next->prev = rem;
        blk->next = rem;

        blk->size = size;
    }
}

/* Сливает смежные свободные блоки в пределах одной арены */
static inline void ae_mem_coalesce(ae_mem_block_t* blk) {
    /* Слияние со следующим физически смежным блоком */
    while (blk->next && blk->next->is_free && !blk->next->is_direct_mmap) {
        u8* expected_next = (u8*)(blk + 1) + blk->size;
        if ((u8*)blk->next != expected_next) break;

        ae_mem_block_t* nxt = blk->next;
        blk->size += sizeof(ae_mem_block_t) + nxt->size;
        blk->next = nxt->next;
        if (nxt->next) nxt->next->prev = blk;
    }

    /* Слияние с предыдущим физически смежным блоком */
    while (blk->prev && blk->prev->is_free && !blk->prev->is_direct_mmap) {
        ae_mem_block_t* prv = blk->prev;
        u8* expected_curr = (u8*)(prv + 1) + prv->size;
        if ((u8*)blk != expected_curr) break;

        prv->size += sizeof(ae_mem_block_t) + blk->size;
        prv->next = blk->next;
        if (blk->next) blk->next->prev = prv;
        blk = prv;
    }
}

/* ---------- Публичный API ---------- */

static inline void* malloc(u64 size) {
    if (size == 0) return NULL;
    u64 aligned_size = ae_mem_align_up(size, AE_MEM_ALIGN);

    /* Крупные выделения отдаём напрямую ядру, чтобы free() сразу вернул ОЗУ */
    if (aligned_size >= AE_MEM_LARGE_THRESH) {
        u64 total = ae_mem_align_up(sizeof(ae_mem_block_t) + aligned_size, AE_MEM_PAGE_SIZE);
        ae_mem_block_t* blk = (ae_mem_block_t*)ae_os_mmap(total);
        if (!blk) return NULL;

        blk->size            = total - sizeof(ae_mem_block_t);
        blk->is_free         = 0;
        blk->is_direct_mmap  = 1;
        blk->mmap_total_size = total;
        ae_mem_list_insert(blk);
        return (void*)(blk + 1);
    }

    /* Поиск подходящего свободного блока (First-Fit) */
    ae_mem_block_t* cur = g_ae_heap_head;
    while (cur) {
        if (cur->is_free && !cur->is_direct_mmap && cur->size >= aligned_size) {
            ae_mem_split_block(cur, aligned_size);
            cur->is_free = 0;
            return (void*)(cur + 1);
        }
        cur = cur->next;
    }

    /* Свободного места нет — запрашиваем новую арену через SYS_MMAP */
    ae_mem_block_t* arena = ae_mem_request_arena(aligned_size);
    if (!arena) return NULL;

    ae_mem_split_block(arena, aligned_size);
    arena->is_free = 0;
    return (void*)(arena + 1);
}

static inline void* calloc(u64 num, u64 size) {
    if (num == 0 || size == 0) return NULL;
    /* Проверка переполнения */
    if (num > (u64)-1 / size) return NULL;

    u64 total = num * size;
    void* ptr = malloc(total);
    if (ptr) {
        ae_mem_zero(ptr, total);
    }
    return ptr;
}

static inline void free(void* ptr) {
    if (!ptr) return;

    ae_mem_block_t* blk = ((ae_mem_block_t*)ptr) - 1;
    if (blk->is_free) return; /* Защита от double-free */

    /* Крупные блоки возвращаем в PMM немедленно */
    if (blk->is_direct_mmap) {
        u64 total = blk->mmap_total_size;
        ae_mem_list_remove(blk);
        ae_os_munmap((void*)blk, total);
        return;
    }

    blk->is_free = 1;
    ae_mem_coalesce(blk);
}

static inline void* realloc(void* ptr, u64 new_size) {
    if (!ptr) return malloc(new_size);
    if (new_size == 0) {
        free(ptr);
        return NULL;
    }

    ae_mem_block_t* blk = ((ae_mem_block_t*)ptr) - 1;
    u64 aligned_new = ae_mem_align_up(new_size, AE_MEM_ALIGN);

    /* Если текущий блок уже вмещает новый размер */
    if (blk->size >= aligned_new) {
        if (!blk->is_direct_mmap) {
            ae_mem_split_block(blk, aligned_new);
        }
        return ptr;
    }

    /* Пробуем расшириться за счёт соседнего свободного блока справа */
    if (!blk->is_direct_mmap && blk->next && blk->next->is_free && !blk->next->is_direct_mmap) {
        u8* expected_next = (u8*)(blk + 1) + blk->size;
        if ((u8*)blk->next == expected_next) {
            u64 combined = blk->size + sizeof(ae_mem_block_t) + blk->next->size;
            if (combined >= aligned_new) {
                ae_mem_block_t* nxt = blk->next;
                blk->size = combined;
                blk->next = nxt->next;
                if (nxt->next) nxt->next->prev = blk;
                ae_mem_split_block(blk, aligned_new);
                return ptr;
            }
        }
    }

    /* Выделяем новый блок, копируем данные и освобождаем старый */
    void* new_ptr = malloc(new_size);
    if (!new_ptr) return NULL;

    u64 copy_bytes = (blk->size < new_size) ? blk->size : new_size;
    ae_mem_copy(new_ptr, ptr, copy_bytes);
    free(ptr);
    return new_ptr;
}

#endif /* AE_MEM_H */
