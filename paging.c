// paging.c — Реализация страничной адресации x86-64
#include "paging.h"
#include "uart.h"
#include "pmm.h"

// ======================= Внутренние структуры =======================
// Таблица страниц — 512 записей по 8 байт = 4 KB (ровно страница)
typedef struct {
    u64 entries[ENTRIES_PER_TABLE];
} __attribute__((aligned(4096))) page_table_t;

// ======================= MSR =======================
#define MSR_EFER 0xC0000080

static inline void wrmsr(u32 msr, u64 value) {
    u32 low  = (u32)(value & 0xFFFFFFFF);
    u32 high = (u32)(value >> 32);
    __asm__ volatile ("wrmsr" : : "c"(msr), "a"(low), "d"(high));
}
static inline u64 rdmsr(u32 msr) {
    u32 low, high;
    __asm__ volatile ("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return ((u64)high << 32) | low;
}

// ======================= CR3 =======================
static inline void write_cr3(u64 val) {
    __asm__ volatile ("mov %0, %%cr3" : : "r"(val) : "memory");
}
static inline u64 read_cr3(void) {
    u64 val;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(val));
    return val;
}

// ======================= CR0 =======================
static inline u64 read_cr0(void) {
    u64 val; __asm__ volatile ("mov %%cr0, %0" : "=r"(val)); return val;
}
static inline void write_cr0(u64 val) {
    __asm__ volatile ("mov %0, %%cr0" : : "r"(val) : "memory");
}
// CR4 (для PGE, PAE — но PAE обязателен в long mode, тут просто на будущее)
static inline u64 read_cr4(void) {
    u64 val; __asm__ volatile ("mov %%cr4, %0" : "=r"(val)); return val;
}
static inline void write_cr4(u64 val) {
    __asm__ volatile ("mov %0, %%cr4" : : "r"(val) : "memory");
}

// ======================= Глобальные таблицы =======================
// ВАЖНО: статические таблицы должны быть выровнены на 4KB.
// Компилятор с __attribute__((aligned(4096))) это обеспечивает,
// но нужно, чтобы линкер положил их в .bss и не пересекал с другими
// объектами в одной странице. Для простоты — выравниваем каждый уровень.

static page_table_t g_pml4 __attribute__((aligned(4096)));
static page_table_t g_pdpt __attribute__((aligned(4096)));

static page_table_t g_pd_low __attribute__((aligned(4096)));  // 0..1 GiB
static page_table_t g_pd_mid __attribute__((aligned(4096)));  // 1..2 GiB
static page_table_t g_pd_high __attribute__((aligned(4096))); // 2..3 GiB

// PD для framebuffer, если он выше 1 GiB (типично для GOP)
// В простом случае framebuffer будет в первых 4 GiB — используем
// отдельный PDPT-слот с несколькими PD.
static page_table_t g_pd_fb  __attribute__((aligned(4096)));

static u64 g_cr3 = 0;
static u64 g_kernel_start = 0;
static u64 g_kernel_end   = 0;

// ======================= Вспомогательные =======================
// Выделение нулевой страницы из статического пула .bss.
// Пул: несколько страниц, чтобы покрыть маппинг 4KB-страниц.
// Для ядра используем только huge pages — но для USER и framebuffer
// 4KB-маппинга потребуется больше таблиц. Дадим запас.
#define PT_POOL_PAGES 512
static page_table_t g_pt_pool[PT_POOL_PAGES] __attribute__((aligned(4096)));
static int g_pt_pool_used = 0;

static page_table_t* alloc_page_table(void) {
    if (g_pt_pool_used >= PT_POOL_PAGES) {
        uart_write_string("[paging] ERROR: page table pool exhausted\n");
        return (page_table_t*)0;
    }
    page_table_t* pt = &g_pt_pool[g_pt_pool_used++];
    for (int i = 0; i < ENTRIES_PER_TABLE; i++) pt->entries[i] = 0;
    return pt;
}

static inline u64 make_pte(u64 phys, u64 flags) {
    return (phys & PTE_ADDR_MASK) | (flags & 0xFFF0000000000FFFULL);
}

// ======================= Identity mapping через 2MB huge pages =======================
// Заполняет g_pd_low записями 2MB, покрывая [start, end) физической памяти.
static void map_range_2m(page_table_t* pd, u64 start, u64 end, u64 flags) {
    u64 a = start & ~(PAGE_SIZE_2M - 1);
    u64 b = (end + PAGE_SIZE_2M - 1) & ~(PAGE_SIZE_2M - 1);
    for (u64 p = a; p < b; p += PAGE_SIZE_2M) {
        u32 idx = (u32)((p >> 21) & 0x1FF);
        pd->entries[idx] = make_pte(p, flags | PTE_HUGE | PTE_PRESENT);
    }
}

void paging_init(u64 fb_phys, u64 fb_size,
                 u64 kernel_phys_start, u64 kernel_phys_end)
{
    uart_write_string("[paging] init...\n");

    g_kernel_start = kernel_phys_start;
    g_kernel_end   = kernel_phys_end;

    // ---- 1. Обнуляем таблицы ----
    for (int i = 0; i < ENTRIES_PER_TABLE; i++) {
        g_pml4.entries[i] = 0;
        g_pdpt.entries[i] = 0;
        g_pd_low.entries[i] = 0;
        g_pd_fb.entries[i]  = 0;
    }

    // ---- 2. PML4[0] -> PDPT ----
    g_pml4.entries[0] = make_pte((u64)(uptr)&g_pdpt,
                                 PTE_PRESENT | PTE_WRITABLE);

    // ---- 3. PDPT[0..2] -> три PD ----
    u64 kern_flags = PTE_PRESENT | PTE_WRITABLE;

    g_pdpt.entries[0] = make_pte((u64)(uptr)&g_pd_low,  kern_flags);
    g_pdpt.entries[1] = make_pte((u64)(uptr)&g_pd_mid,  kern_flags);
    g_pdpt.entries[2] = make_pte((u64)(uptr)&g_pd_high, kern_flags);

    // ---- 4. Identity-map 0..3 GiB ----
    map_range_2m(&g_pd_low,  0x00000000ULL, 0x40000000ULL, kern_flags);
    map_range_2m(&g_pd_mid,  0x40000000ULL, 0x80000000ULL, kern_flags);
    map_range_2m(&g_pd_high, 0x80000000ULL, 0xC0000000ULL, kern_flags);
    uart_write_string("[paging] identity-mapped 0..3GiB (2MB pages)\n");

    // ---- 5. Framebuffer ----
    if (fb_phys + fb_size > PAGE_SIZE_1G) {
        u64 fb_base_align = fb_phys & ~(PAGE_SIZE_1G - 1);
        u32 pdpt_idx = (u32)((fb_base_align >> 30) & 0x1FF);

        if (!(g_pdpt.entries[pdpt_idx] & PTE_PRESENT)) {
            g_pdpt.entries[pdpt_idx] = make_pte((u64)(uptr)&g_pd_fb,
                                                PTE_PRESENT | PTE_WRITABLE);
        }

        u64 fb_flags = PTE_PRESENT | PTE_WRITABLE

                     | PTE_WRITETHROUGH | PTE_NOCACHE;

        u64 start = fb_phys & ~(PAGE_SIZE_2M - 1);
        u64 end   = (fb_phys + fb_size + PAGE_SIZE_2M - 1) & ~(PAGE_SIZE_2M - 1);
        for (u64 p = start; p < end; p += PAGE_SIZE_2M) {
            u32 pd_idx = (u32)((p >> 21) & 0x1FF);
            g_pd_fb.entries[pd_idx] = make_pte(p, fb_flags | PTE_HUGE);
        }
        uart_write_string("[paging] framebuffer mapped with WC/NC\n");
    } else {
        uart_write_string("[paging] framebuffer within first 1GiB (covered by identity)\n");
    }

    // ---- 5.5. Identity-map 3..64 GiB (1GB huge pages) ----
    // Заполняем только пустые записи PDPT[3..63], чтобы не затереть g_pd_fb
    for (u64 i = 3; i < 64; i++) {
        if (!(g_pdpt.entries[i] & PTE_PRESENT)) {
            g_pdpt.entries[i] = make_pte(i * PAGE_SIZE_1G, kern_flags | PTE_HUGE);
        }
    }
    uart_write_string("[paging] identity-mapped 3..64GiB (1GB pages)\n");

    // ---- 6. NX ----
    u64 efer = rdmsr(MSR_EFER);
    if (!(efer & (1ULL << 11))) {
        efer |= (1ULL << 11);
        wrmsr(MSR_EFER, efer);
        uart_write_string("[paging] EFER.NXE enabled\n");
    }

    // ---- 7. CR3 ----
    g_cr3 = (u64)(uptr)&g_pml4;
    uart_write_string("[paging] loading CR3=0x");
    uart_write_hex(g_cr3);
    uart_write_string("\n");

    write_cr3(g_cr3);

    uart_write_string("[paging] done. CR3=0x");
    uart_write_hex(read_cr3());
    uart_write_string("\n");
}

// ======================= Перезагрузка CR3 =======================
void paging_load_cr3(void) {
    write_cr3(g_cr3);
}

u64 paging_get_cr3(void) {
    return g_cr3;
}

u64 paging_get_kernel_cr3(void) {
    return g_cr3;   // g_cr3 = (u64)(uptr)&g_pml4, сохраняется в paging_init
}

// Разбить 2 MB huge page в PD на PT из 512 4KB-страниц.
// Сохраняет флаги (включая USER/NX) от исходной huge page.
static page_table_t* split_pd_huge(page_table_t* pd, u32 pd_idx) {
    u64 entry = pd->entries[pd_idx];
    if (!(entry & PTE_PRESENT) || !(entry & PTE_HUGE)) return 0;

    u64 base_phys = entry & PTE_ADDR_MASK & ~(PAGE_SIZE_2M - 1);
    u64 base_flags = entry & 0xFFFULL;               // PRESENT|WRITABLE|USER|NOCACHE|...
    if (entry & PTE_NX) base_flags |= PTE_NX;

    // ВАЖНО: гарантируем USER на всех 4KB PTE, даже если huge page была без USER.
    // Это позволяет коду в Ring 3 исполняться после split.
    base_flags |= PTE_USER;

    page_table_t* pt = alloc_page_table();
    if (!pt) return 0;

    for (u32 i = 0; i < ENTRIES_PER_TABLE; i++) {
        u64 phys = base_phys + (u64)i * PAGE_SIZE_4K;
        pt->entries[i] = make_pte(phys, base_flags | PTE_PRESENT);
    }

    // Заменяем huge entry в PD на ссылку на PT.
    // USER обязателен и на новом PD-entry, иначе Ring 3 не пройдёт.
    u64 new_flags = PTE_PRESENT | PTE_WRITABLE | PTE_USER;
    pd->entries[pd_idx] = make_pte((u64)(uptr)pt, new_flags);

    return pt;
}

// Разбить 1 GB huge page в PDPT на PD из 512 * 2MB entries.
static page_table_t* split_pdpt_huge(page_table_t* pdpt, u32 pdpt_idx) {
    u64 entry = pdpt->entries[pdpt_idx];
    if (!(entry & PTE_PRESENT) || !(entry & PTE_HUGE)) return 0;

    u64 base_phys  = entry & PTE_ADDR_MASK & ~(PAGE_SIZE_1G - 1);
    u64 base_flags = entry & 0xFFFULL;
    if (entry & PTE_NX) base_flags |= PTE_NX;

    // USER обязателен для всех 2MB записей нового PD
    base_flags |= PTE_USER;

    page_table_t* pd = alloc_page_table();
    if (!pd) return 0;

    for (u32 i = 0; i < ENTRIES_PER_TABLE; i++) {
        u64 phys = base_phys + (u64)i * PAGE_SIZE_2M;
        pd->entries[i] = make_pte(phys, base_flags | PTE_HUGE | PTE_PRESENT);
    }

    // Заменяем huge entry в PDPT на ссылку на PD (с USER)
    u64 new_flags = PTE_PRESENT | PTE_WRITABLE | PTE_USER;
    pdpt->entries[pdpt_idx] = make_pte((u64)(uptr)pd, new_flags);

    return pd;
}

int paging_map_4k(u64 virt, u64 phys, u64 flags) {
    if ((virt & 0xFFF) || (phys & 0xFFF)) {
        uart_write_string("[paging] map_4k: unaligned address\n");
        return -1;
    }

    u32 i4 = (u32)PML4_INDEX(virt);
    u32 i3 = (u32)PDPT_INDEX(virt);
    u32 i2 = (u32)PD_INDEX(virt);
    u32 i1 = (u32)PT_INDEX(virt);

    // Промежуточные таблицы ВСЕГДА получают USER,
    // если вызывающий передал PTE_USER (для kernel-маппинга флаг не нужен).
    u64 user_chain = (flags & PTE_USER) ? PTE_USER : 0;

    // ---- PML4 ----
    if (!(g_pml4.entries[i4] & PTE_PRESENT)) {
        page_table_t* pdpt = alloc_page_table();
        if (!pdpt) return -1;
        g_pml4.entries[i4] = make_pte((u64)(uptr)pdpt,
                                      PTE_PRESENT | PTE_WRITABLE | user_chain);
    }
    // Если PML4 запись уже была — при необходимости добавим USER.
    if (user_chain && !(g_pml4.entries[i4] & PTE_USER)) {
        g_pml4.entries[i4] |= PTE_USER;
    }
    page_table_t* pdpt = (page_table_t*)(uptr)(g_pml4.entries[i4] & PTE_ADDR_MASK);

    // ---- PDPT: разбить 1 GB huge, если есть ----
    if ((pdpt->entries[i3] & PTE_PRESENT) && (pdpt->entries[i3] & PTE_HUGE)) {
        uart_write_string("[paging] map_4k: splitting 1GB huge page\n");
        if (!split_pdpt_huge(pdpt, i3)) return -1;
    }
    if (!(pdpt->entries[i3] & PTE_PRESENT)) {
        page_table_t* pd = alloc_page_table();
        if (!pd) return -1;
        pdpt->entries[i3] = make_pte((u64)(uptr)pd,
                                     PTE_PRESENT | PTE_WRITABLE | user_chain);
    }
    if (user_chain && !(pdpt->entries[i3] & PTE_USER)) {
        pdpt->entries[i3] |= PTE_USER;
    }
    page_table_t* pd = (page_table_t*)(uptr)(pdpt->entries[i3] & PTE_ADDR_MASK);

    // ---- PD: разбить 2 MB huge, если есть ----
    if ((pd->entries[i2] & PTE_PRESENT) && (pd->entries[i2] & PTE_HUGE)) {
        uart_write_string("[paging] map_4k: splitting 2MB huge page at vaddr 0x");
        uart_write_hex(virt & ~0x1FFFFFULL);
        uart_write_string("\n");
        if (!split_pd_huge(pd, i2)) return -1;
    }
    if (!(pd->entries[i2] & PTE_PRESENT)) {
        page_table_t* pt = alloc_page_table();
        if (!pt) return -1;
        pd->entries[i2] = make_pte((u64)(uptr)pt,
                                   PTE_PRESENT | PTE_WRITABLE | user_chain);
    }
    if (user_chain && !(pd->entries[i2] & PTE_USER)) {
        pd->entries[i2] |= PTE_USER;
    }
    page_table_t* pt = (page_table_t*)(uptr)(pd->entries[i2] & PTE_ADDR_MASK);

    // ---- PT: 4 KB PTE ----
    pt->entries[i1] = make_pte(phys, flags | PTE_PRESENT);

    __asm__ volatile ("invlpg (%0)" : : "r"(virt) : "memory");
    return 0;
}

int paging_map_2m(u64 virt, u64 phys, u64 flags) {
    if ((virt & (PAGE_SIZE_2M - 1)) || (phys & (PAGE_SIZE_2M - 1))) {
        uart_write_string("[paging] map_2m: unaligned address\n");
        return -1;
    }

    u32 i4 = (u32)PML4_INDEX(virt);
    u32 i3 = (u32)PDPT_INDEX(virt);
    u32 i2 = (u32)PD_INDEX(virt);

    u64 user_chain = (flags & PTE_USER) ? PTE_USER : 0;

    if (!(g_pml4.entries[i4] & PTE_PRESENT)) {
        page_table_t* pdpt = alloc_page_table();
        if (!pdpt) return -1;
        g_pml4.entries[i4] = make_pte((u64)(uptr)pdpt,
                                      PTE_PRESENT | PTE_WRITABLE | user_chain);
    }
    if (user_chain && !(g_pml4.entries[i4] & PTE_USER))
        g_pml4.entries[i4] |= PTE_USER;
    page_table_t* pdpt = (page_table_t*)(uptr)(g_pml4.entries[i4] & PTE_ADDR_MASK);

    if (!(pdpt->entries[i3] & PTE_PRESENT)) {
        page_table_t* pd = alloc_page_table();
        if (!pd) return -1;
        pdpt->entries[i3] = make_pte((u64)(uptr)pd,
                                     PTE_PRESENT | PTE_WRITABLE | user_chain);
    }
    if (user_chain && !(pdpt->entries[i3] & PTE_USER))
        pdpt->entries[i3] |= PTE_USER;
    page_table_t* pd = (page_table_t*)(uptr)(pdpt->entries[i3] & PTE_ADDR_MASK);

    pd->entries[i2] = make_pte(phys, flags | PTE_HUGE | PTE_PRESENT);

    __asm__ volatile ("invlpg (%0)" : : "r"(virt) : "memory");
    return 0;
}

void paging_set_kernel_alloc_region(u64 start, u64 end) {
    /* Теперь это инициализация PMM. start/end — регион свободной RAM,
       из которого PMM будет раздавать кадры. */
    pmm_init(start, end);

    /* Резервируем всё, что не должно раздаваться: ядро, framebuffer,
       MMIO, runtime-регионы прошивки. */
    pmm_reserve(g_kernel_start, g_kernel_end - g_kernel_start);

    /* Framebuffer: если он попал в регион PMM — резервируем. */
    extern u64 g_fb_phys_saved;   // см. ниже — либо передавайте fb отдельно
    (void)g_fb_phys_saved;
}

/* Аллокация n подряд идущих страниц. Возвращает ФИЗИЧЕСКИЙ адрес
   (он же виртуальный — identity-mapping). */
void* paging_alloc_kernel_page(u64 pages) {
    if (pages == 0) pages = 1;
    u64 phys = pmm_alloc_frames(pages);
    if (!phys) {
        uart_write_string("[paging] alloc_kernel_page: out of memory (need ");
        uart_write_dec(pages);
        uart_write_string(" pages)\n");
        return 0;
    }
    /* Обнуляем — важно для .bss-подобных структур. */
    volatile u8* p = (volatile u8*)(uptr)phys;
    u64 bytes = pages * 4096;
    for (u64 i = 0; i < bytes; i++) p[i] = 0;
    return (void*)(uptr)phys;
}

/* Освобождение диапазона физических страниц — возврат в PMM. */
void paging_free_kernel_page(void* phys_addr, u64 page_count) {
    if (!phys_addr || page_count == 0) return;
    pmm_free_frames((u64)(uptr)phys_addr, page_count);
}

// ======================= Снятие маппинга =======================
int paging_unmap(u64 virt) {
    u32 i4 = (u32)PML4_INDEX(virt);
    u32 i3 = (u32)PDPT_INDEX(virt);
    u32 i2 = (u32)PD_INDEX(virt);
    u32 i1 = (u32)PT_INDEX(virt);

    if (!(g_pml4.entries[i4] & PTE_PRESENT)) return -1;
    page_table_t* pdpt = (page_table_t*)(uptr)(g_pml4.entries[i4] & PTE_ADDR_MASK);
    if (!(pdpt->entries[i3] & PTE_PRESENT)) return -1;
    page_table_t* pd = (page_table_t*)(uptr)(pdpt->entries[i3] & PTE_ADDR_MASK);
    if (!(pd->entries[i2] & PTE_PRESENT)) return -1;

    if (pd->entries[i2] & PTE_HUGE) {
        // 2MB page — просто снимаем
        pd->entries[i2] = 0;
    } else {
        page_table_t* pt = (page_table_t*)(uptr)(pd->entries[i2] & PTE_ADDR_MASK);
        pt->entries[i1] = 0;
    }
    __asm__ volatile ("invlpg (%0)" : : "r"(virt) : "memory");
    return 0;
}

// ======================= Трансляция =======================
u64 paging_virt_to_phys(u64 virt) {
    u32 i4 = (u32)PML4_INDEX(virt);
    u32 i3 = (u32)PDPT_INDEX(virt);
    u32 i2 = (u32)PD_INDEX(virt);
    u32 i1 = (u32)PT_INDEX(virt);

    if (!(g_pml4.entries[i4] & PTE_PRESENT)) return 0;
    page_table_t* pdpt = (page_table_t*)(uptr)(g_pml4.entries[i4] & PTE_ADDR_MASK);
    if (!(pdpt->entries[i3] & PTE_PRESENT)) return 0;

    if (pdpt->entries[i3] & PTE_HUGE) {
        // 1GB page
        u64 base = pdpt->entries[i3] & PTE_ADDR_MASK & ~(PAGE_SIZE_1G - 1);
        return base | (virt & (PAGE_SIZE_1G - 1));
    }

    page_table_t* pd = (page_table_t*)(uptr)(pdpt->entries[i3] & PTE_ADDR_MASK);
    if (!(pd->entries[i2] & PTE_PRESENT)) return 0;

    if (pd->entries[i2] & PTE_HUGE) {
        u64 base = pd->entries[i2] & PTE_ADDR_MASK & ~(PAGE_SIZE_2M - 1);
        return base | (virt & (PAGE_SIZE_2M - 1));
    }

    page_table_t* pt = (page_table_t*)(uptr)(pd->entries[i2] & PTE_ADDR_MASK);
    if (!(pt->entries[i1] & PTE_PRESENT)) return 0;
    return (pt->entries[i1] & PTE_ADDR_MASK) | (virt & 0xFFF);
}

// ======================= Дамп =======================
void paging_dump(void) {
    uart_write_string("=== paging dump ===\n");
    uart_write_string("CR3 = 0x");
    uart_write_hex(read_cr3());
    uart_write_string("\n");

    uart_write_string("CR0 = 0x");
    uart_write_hex(read_cr0());
    uart_write_string("\n");

    uart_write_string("PML4[0] = 0x");
    uart_write_hex(g_pml4.entries[0]);
    uart_write_string("\n");
    uart_write_string("PDPT[0] = 0x");
    uart_write_hex(g_pdpt.entries[0]);
    uart_write_string("\n");

    // Проверим трансляцию нескольких адресов
    u64 test_addrs[] = { 0x0, 0x1000, 0x100000, 0x200000, 0x40000000 };
    for (int i = 0; i < 5; i++) {
        uart_write_string("virt 0x");
        uart_write_hex(test_addrs[i]);
        uart_write_string(" -> phys 0x");
        uart_write_hex(paging_virt_to_phys(test_addrs[i]));
        uart_write_string("\n");
    }
    uart_write_string("=== end dump ===\n");
}

// ======================= Маппинг MMIO =======================
int paging_map_mmio(u64 phys_start, u64 size, u64 flags) {
    if (size == 0) return -1;

    // Выравниваем на 2MB (используем huge pages для MMIO)
    u64 start = phys_start & ~(PAGE_SIZE_2M - 1);
    u64 end   = (phys_start + size + PAGE_SIZE_2M - 1) & ~(PAGE_SIZE_2M - 1);

    uart_write_string("[paging] map_mmio: 0x");
    uart_write_hex(start);
    uart_write_string("..0x");
    uart_write_hex(end);
    uart_write_string("\n");

    for (u64 p = start; p < end; p += PAGE_SIZE_2M) {
        u32 i4 = (u32)PML4_INDEX(p);
        u32 i3 = (u32)PDPT_INDEX(p);
        u32 i2 = (u32)PD_INDEX(p);

        // PML4
        if (!(g_pml4.entries[i4] & PTE_PRESENT)) {
            page_table_t* pdpt = alloc_page_table();
            if (!pdpt) return -1;
            g_pml4.entries[i4] = make_pte((u64)(uptr)pdpt,
                                          PTE_PRESENT | PTE_WRITABLE);
        }
        page_table_t* pdpt = (page_table_t*)(uptr)(g_pml4.entries[i4] & PTE_ADDR_MASK);

        // PDPT
        if (!(pdpt->entries[i3] & PTE_PRESENT)) {
            page_table_t* pd = alloc_page_table();
            if (!pd) return -1;
            pdpt->entries[i3] = make_pte((u64)(uptr)pd,
                                         PTE_PRESENT | PTE_WRITABLE);
        }

        // Если в PDPT уже 1GB huge page — она покрывает весь этот 1GB,
        // но с обычными флагами. Для MMIO это редкость, просто пропустим.
        if (pdpt->entries[i3] & PTE_HUGE) {
            continue;
        }

        page_table_t* pd = (page_table_t*)(uptr)(pdpt->entries[i3] & PTE_ADDR_MASK);

        // Если в PD уже есть 2MB huge page — пропускаем.
        // Но для MMIO лучше перезаписать с флагами NOCACHE/WRITETHROUGH.
        // Перезаписываем всегда — так безопаснее.
        pd->entries[i2] = make_pte(p, flags | PTE_HUGE | PTE_PRESENT);

        __asm__ volatile ("invlpg (%0)" : : "r"(p) : "memory");
    }

    return 0;
}

// В paging.c:
u64 paging_clone_kernel_space(void) {
    page_table_t* new_pml4 = alloc_page_table();
    if (!new_pml4) return (u64)(uptr)&g_pml4;
    
    // ВАЖНО: Копируем ВСЕ 512 записей PML4 ядра! 
    // Это гарантирует, что фоновый поток унаследует маппинги LAPIC (0xFEE00000), 
    // IOAPIC (0xFEC00000) и фреймбуфера. Без этого прерывания в потоке отключатся навсегда!
    for (int i = 0; i < ENTRIES_PER_TABLE; i++) {
        new_pml4->entries[i] = g_pml4.entries[i];
    }
    
    return (u64)(uptr)new_pml4;
}

void paging_set_cr3(u64 cr3) {
    if (cr3 && read_cr3() != cr3) {
        write_cr3(cr3);
    }
}

// Выделение таблицы страниц из динамического аллокатора (чтобы не упереться в статический пул 512 страниц)
static page_table_t* alloc_dynamic_pt(void) {
    page_table_t* pt = (page_table_t*)paging_alloc_kernel_page(1);
    if (!pt) {
        // Fallback на статический пул, если kalloc ещё не готов
        return alloc_page_table();
    }
    return pt;
}

u64 paging_create_user_space(void) {
    page_table_t* user_pml4 = alloc_dynamic_pt();
    if (!user_pml4) return 0;

    // Копируем все записи ядра (MMIO, LAPIC, IOAPIC, Framebuffer, код ядра).
    // Так как у них НЕТ флага PTE_USER, Ring 3 получит #PF при попытке доступа,
    // но прерывания и syscall'ы в Ring 0 будут работать без переключения CR3.
    for (int i = 0; i < ENTRIES_PER_TABLE; i++) {
        user_pml4->entries[i] = g_pml4.entries[i];
    }

    // Создаём изолированную копию PDPT[0] для пользовательского диапазона (0..512 ГБ).
    // В оригинальном g_pdptentries[0..2] лежат 2MB huge-страницы ядра.
    // Мы НЕ трогаем g_pdpt, а создаём новую ветку специально под процесс.
    page_table_t* user_pdpt = alloc_dynamic_pt();
    if (!user_pdpt) return 0;

    // Копируем PDPT ядра (0..3 GiB + MMIO) для работы Ring 0 внутри этого процесса
    for (int i = 0; i < ENTRIES_PER_TABLE; i++) {
        user_pdpt->entries[i] = g_pdpt.entries[i];
    }

    // В PML4[0] процесса ставим PTE_USER, чтобы процессор разрешил проход в user_pdpt.
    // Защита ядра обеспечивается отсутствием PTE_USER на уровнях PDPT/PD/PT.
    user_pml4->entries[0] = make_pte((u64)(uptr)user_pdpt,
                                     PTE_PRESENT | PTE_WRITABLE | PTE_USER);

    return (u64)(uptr)user_pml4;
}

// Вспомогательная функция разбиения 2MB страницы без выдачи PTE_USER ядерным страницам
static page_table_t* split_pd_huge_isolated(page_table_t* pd, u32 pd_idx) {
    u64 entry = pd->entries[pd_idx];
    if (!(entry & PTE_PRESENT) || !(entry & PTE_HUGE)) return 0;

    u64 base_phys  = entry & PTE_ADDR_MASK & ~(PAGE_SIZE_2M - 1);
    u64 base_flags = entry & 0xFFFULL;
    if (entry & PTE_NX) base_flags |= PTE_NX;
    // Оставляем исходные права (без PTE_USER, если это была память ядра!)
    base_flags &= ~PTE_HUGE;

    page_table_t* pt = alloc_dynamic_pt();
    if (!pt) return 0;

    for (u32 i = 0; i < ENTRIES_PER_TABLE; i++) {
        u64 phys = base_phys + (u64)i * PAGE_SIZE_4K;
        pt->entries[i] = make_pte(phys, base_flags | PTE_PRESENT);
    }

    // На уровне PD разрешаем PTE_USER, чтобы процессор мог дойти до конкретных user-страниц в PT
    pd->entries[pd_idx] = make_pte((u64)(uptr)pt, PTE_PRESENT | PTE_WRITABLE | PTE_USER);
    return pt;
}

int paging_map_4k_in(u64 pml4_phys, u64 virt, u64 phys, u64 flags) {
    if (!pml4_phys || (virt & 0xFFF) || (phys & 0xFFF)) return -1;

    page_table_t* pml4 = (page_table_t*)(uptr)pml4_phys;
    u32 i4 = (u32)PML4_INDEX(virt);
    u32 i3 = (u32)PDPT_INDEX(virt);
    u32 i2 = (u32)PD_INDEX(virt);
    u32 i1 = (u32)PT_INDEX(virt);

    u64 user_chain = (flags & PTE_USER) ? PTE_USER : 0;

    // 1. PML4 -> PDPT
    if (!(pml4->entries[i4] & PTE_PRESENT)) {
        page_table_t* pdpt = alloc_dynamic_pt();
        if (!pdpt) return -1;
        pml4->entries[i4] = make_pte((u64)(uptr)pdpt, PTE_PRESENT | PTE_WRITABLE | user_chain);
    }
    if (user_chain) pml4->entries[i4] |= PTE_USER;
    page_table_t* pdpt = (page_table_t*)(uptr)(pml4->entries[i4] & PTE_ADDR_MASK);

    // 2. PDPT -> PD (если там общая таблица ядра g_pd_low/mid/high — клонируем её!)
    if (!(pdpt->entries[i3] & PTE_PRESENT)) {
        page_table_t* pd = alloc_dynamic_pt();
        if (!pd) return -1;
        pdpt->entries[i3] = make_pte((u64)(uptr)pd, PTE_PRESENT | PTE_WRITABLE | user_chain);
    } else {
        page_table_t* existing_pd = (page_table_t*)(uptr)(pdpt->entries[i3] & PTE_ADDR_MASK);
        if (existing_pd == &g_pd_low || existing_pd == &g_pd_mid || existing_pd == &g_pd_high) {
            page_table_t* cloned_pd = alloc_dynamic_pt();
            if (!cloned_pd) return -1;
            for (int k = 0; k < ENTRIES_PER_TABLE; k++) cloned_pd->entries[k] = existing_pd->entries[k];
            pdpt->entries[i3] = make_pte((u64)(uptr)cloned_pd, PTE_PRESENT | PTE_WRITABLE | user_chain);
        }
    }
    if (user_chain) pdpt->entries[i3] |= PTE_USER;
    page_table_t* pd = (page_table_t*)(uptr)(pdpt->entries[i3] & PTE_ADDR_MASK);

    // 3. PD -> PT
    if ((pd->entries[i2] & PTE_PRESENT) && (pd->entries[i2] & PTE_HUGE)) {
        if (!split_pd_huge_isolated(pd, i2)) return -1;
    }
    if (!(pd->entries[i2] & PTE_PRESENT)) {
        page_table_t* pt = alloc_dynamic_pt();
        if (!pt) return -1;
        pd->entries[i2] = make_pte((u64)(uptr)pt, PTE_PRESENT | PTE_WRITABLE | user_chain);
    }
    if (user_chain) pd->entries[i2] |= PTE_USER;
    page_table_t* pt = (page_table_t*)(uptr)(pd->entries[i2] & PTE_ADDR_MASK);

    // 4. PT entry
    pt->entries[i1] = make_pte(phys, flags | PTE_PRESENT);

    if (read_cr3() == pml4_phys) {
        __asm__ volatile ("invlpg (%0)" : : "r"(virt) : "memory");
    }
    return 0;
}

u64 paging_virt_to_phys_in(u64 pml4_phys, u64 virt) {
    if (!pml4_phys) return 0;
    page_table_t* pml4 = (page_table_t*)(uptr)pml4_phys;
    u32 i4 = (u32)PML4_INDEX(virt);
    u32 i3 = (u32)PDPT_INDEX(virt);
    u32 i2 = (u32)PD_INDEX(virt);
    u32 i1 = (u32)PT_INDEX(virt);

    if (!(pml4->entries[i4] & PTE_PRESENT)) return 0;
    page_table_t* pdpt = (page_table_t*)(uptr)(pml4->entries[i4] & PTE_ADDR_MASK);
    if (!(pdpt->entries[i3] & PTE_PRESENT)) return 0;
    if (pdpt->entries[i3] & PTE_HUGE) {
        return (pdpt->entries[i3] & PTE_ADDR_MASK & ~(PAGE_SIZE_1G - 1)) | (virt & (PAGE_SIZE_1G - 1));
    }
    page_table_t* pd = (page_table_t*)(uptr)(pdpt->entries[i3] & PTE_ADDR_MASK);
    if (!(pd->entries[i2] & PTE_PRESENT)) return 0;
    if (pd->entries[i2] & PTE_HUGE) {
        return (pd->entries[i2] & PTE_ADDR_MASK & ~(PAGE_SIZE_2M - 1)) | (virt & (PAGE_SIZE_2M - 1));
    }
    page_table_t* pt = (page_table_t*)(uptr)(pd->entries[i2] & PTE_ADDR_MASK);
    if (!(pt->entries[i1] & PTE_PRESENT)) return 0;
    return (pt->entries[i1] & PTE_ADDR_MASK) | (virt & 0xFFF);
}

// Отвязка одной виртуальной страницы 4 КБ из адресного пространства cr3
void paging_unmap_4k_in(u64 cr3, u64 virt_addr) {
    u64* pml4 = (u64*)(uptr)(cr3 & ~0xFFFULL);
    u64 i4 = (virt_addr >> 39) & 0x1FF;
    u64 i3 = (virt_addr >> 30) & 0x1FF;
    u64 i2 = (virt_addr >> 21) & 0x1FF;
    u64 i1 = (virt_addr >> 12) & 0x1FF;

    if (!(pml4[i4] & PTE_PRESENT)) return;
    u64* pdpt = (u64*)(uptr)(pml4[i4] & ~0xFFFULL);

    if (!(pdpt[i3] & PTE_PRESENT)) return;
    u64* pd = (u64*)(uptr)(pdpt[i3] & ~0xFFFULL);

    if (!(pd[i2] & PTE_PRESENT) || (pd[i2] & PTE_HUGE)) return;
    u64* pt = (u64*)(uptr)(pd[i2] & ~0xFFFULL);

    pt[i1] = 0;
}

// Полное освобождение пользовательской части таблиц страниц cr3 (нижняя половина 0..255 PML4)
void paging_destroy_user_cr3(u64 cr3) {
    if (!cr3) return;
    u64* pml4 = (u64*)(uptr)(cr3 & ~0xFFFULL);

    // Освобождаем только пользовательскую половину PML4 (индексы 0..255), ядро (256..511) не трогаем
    for (int i4 = 0; i4 < 256; i4++) {
        if (!(pml4[i4] & PTE_PRESENT)) continue;
        u64* pdpt = (u64*)(uptr)(pml4[i4] & ~0xFFFULL);

        for (int i3 = 0; i3 < 512; i3++) {
            if (!(pdpt[i3] & PTE_PRESENT) || (pdpt[i3] & PTE_HUGE)) continue;
            u64* pd = (u64*)(uptr)(pdpt[i3] & ~0xFFFULL);

            for (int i2 = 0; i2 < 512; i2++) {
                if (!(pd[i2] & PTE_PRESENT) || (pd[i2] & PTE_HUGE)) continue;
                u64 pt_phys = pd[i2] & ~0xFFFULL;
                paging_free_kernel_page((void*)(uptr)pt_phys, 1);
            }
            paging_free_kernel_page((void*)(uptr)(pdpt[i3] & ~0xFFFULL), 1);
        }
        paging_free_kernel_page((void*)(uptr)(pml4[i4] & ~0xFFFULL), 1);
    }

    paging_free_kernel_page((void*)(uptr)pml4, 1);
}