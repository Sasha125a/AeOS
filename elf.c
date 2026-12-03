// elf.c — Загрузчик ELF64 → Ring 3 с поддержкой многозадачности
#include "elf.h"
#include "vfs.h"
#include "paging.h"
#include "uart.h"
#include "usermode.h"
#include "sched.h"

/* ============================================================
 *  Внутренний user-пул для физической памяти под код и стек
 * ============================================================ */

#define ELF_USER_POOL_SIZE (32 * 1024 * 1024)    /* 32 MB */

static u8* g_elf_user_pool      = 0;
static u64 g_elf_user_pool_used = 0;
static int g_elf_loaded_count   = 0;

static int elf_pool_init(void) {
    if (g_elf_user_pool) return 0;
    u64 pages = ELF_USER_POOL_SIZE / 4096;
    g_elf_user_pool = (u8*)paging_alloc_kernel_page(pages);
    if (!g_elf_user_pool) {
        uart_write_string("[elf] FATAL: cannot allocate user pool (");
        uart_write_dec(pages);
        uart_write_string(" pages)\n");
        return -1;
    }
    g_elf_user_pool_used = 0;
    uart_write_string("[elf] user pool allocated at 0x");
    uart_write_hex((u64)(uptr)g_elf_user_pool);
    uart_write_string(" (");
    uart_write_dec(ELF_USER_POOL_SIZE / (1024 * 1024));
    uart_write_string(" MB)\n");
    return 0;
}

void elf_user_pool_reset(void) {
    g_elf_user_pool_used = 0;
    g_elf_loaded_count   = 0;
    uart_write_string("[elf] user pool reset\n");
}

static u8* elf_user_alloc(u64 size) {
    if (elf_pool_init() != 0) return 0;
    u64 aligned = (g_elf_user_pool_used + 0xFFF) & ~0xFFFULL;
    if (aligned + size > ELF_USER_POOL_SIZE) {
        uart_write_string("[elf] user pool exhausted (need ");
        uart_write_dec(size);
        uart_write_string(" bytes, used ");
        uart_write_dec(g_elf_user_pool_used);
        uart_write_string(" of ");
        uart_write_dec(ELF_USER_POOL_SIZE);
        uart_write_string(")\n");
        return 0;
    }
    u8* p = g_elf_user_pool + aligned;
    g_elf_user_pool_used = aligned + size;
    return p;
}

/* ============================================================
 *  Проверка ELF-заголовка
 * ============================================================ */

static int elf_validate_header(const Elf64_Ehdr* eh) {
    if (eh->e_ident[EI_MAG0] != ELFMAG0 ||
        eh->e_ident[EI_MAG1] != ELFMAG1 ||
        eh->e_ident[EI_MAG2] != ELFMAG2 ||
        eh->e_ident[EI_MAG3] != ELFMAG3) {
        uart_write_string("[elf] bad magic\n");
        return ELF_ERR_MAGIC;
    }
    if (eh->e_ident[EI_CLASS] != ELFCLASS64) {
        uart_write_string("[elf] not ELF64\n");
        return ELF_ERR_CLASS;
    }
    if (eh->e_ident[EI_DATA] != ELFDATA2LSB) {
        uart_write_string("[elf] not little-endian\n");
        return ELF_ERR_CLASS;
    }
    if (eh->e_machine != EM_X86_64) {
        uart_write_string("[elf] not x86-64\n");
        return ELF_ERR_MACHINE;
    }
    if (eh->e_type != ET_EXEC) {
        uart_write_string("[elf] not ET_EXEC (type=");
        uart_write_dec(eh->e_type);
        uart_write_string(")\n");
        return ELF_ERR_TYPE;
    }
    if (eh->e_phnum == 0 || eh->e_phentsize != sizeof(Elf64_Phdr)) {
        uart_write_string("[elf] bad program headers\n");
        return ELF_ERR_NOPHDR;
    }
    return ELF_OK;
}

/* ============================================================
 *  Загрузка ELF в userspace (изолированное адресное пространство)
 * ============================================================ */

#define ELF_USER_MIN_VADDR   0x400000ULL
#define ELF_USER_STACK_SIZE  0x10000ULL
// Стек в верхней части user-space (выше 3 GiB ядра, ниже 0x800000000000)
#define ELF_USER_STACK_TOP   0x00007FFFFFFFE000ULL

int elf_load_user(const u8* data, u64 size, const char* name,
                  usermode_ctx_t* out_ctx, u64* out_cr3,
                  u64* out_code_phys, u64* out_code_pages,
                  u64* out_stack_phys, u64* out_stack_pages)
{
    if (!data || !out_ctx || !out_cr3) return ELF_ERR_READ;
    if (size < sizeof(Elf64_Ehdr)) return ELF_ERR_READ;

    /* Инициализируем выходные параметры */
    if (out_code_phys)  *out_code_phys  = 0;
    if (out_code_pages) *out_code_pages = 0;
    if (out_stack_phys) *out_stack_phys = 0;
    if (out_stack_pages)*out_stack_pages= 0;

    g_elf_loaded_count++;

    const Elf64_Ehdr* eh = (const Elf64_Ehdr*)data;
    int rc = elf_validate_header(eh);
    if (rc != ELF_OK) return rc;

    uart_write_string("[elf] '");
    uart_write_string(name ? name : "?");
    uart_write_string("': entry=0x");
    uart_write_hex(eh->e_entry);
    uart_write_string(" phnum=");
    uart_write_dec(eh->e_phnum);
    uart_write_string("\n");

    if (eh->e_phoff + (u64)eh->e_phnum * sizeof(Elf64_Phdr) > size)
        return ELF_ERR_READ;

    const Elf64_Phdr* ph = (const Elf64_Phdr*)(data + eh->e_phoff);

    /* ---- Первый проход: валидация и подсчёт ---- */
    u64 min_vaddr = 0xFFFFFFFFFFFFFFFFULL;
    u64 max_vaddr = 0;
    int load_count = 0;

    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD) continue;
        if (ph[i].p_memsz == 0) continue;

        u64 vstart = ph[i].p_vaddr;
        u64 vend   = ph[i].p_vaddr + ph[i].p_memsz;

        if (vstart < ELF_USER_MIN_VADDR) return ELF_ERR_NOMEM;
        if (vend > 0x00007FFFFFFFFFFFULL) return ELF_ERR_NOMEM;
        if (ph[i].p_filesz > ph[i].p_memsz) return ELF_ERR_READ;
        if (ph[i].p_filesz > 0 && ph[i].p_offset + ph[i].p_filesz > size)
            return ELF_ERR_READ;

        if (vstart < min_vaddr) min_vaddr = vstart;
        if (vend   > max_vaddr) max_vaddr = vend;
        load_count++;
    }

    if (load_count == 0) return ELF_ERR_NOPHDR;

    typedef struct {
        u64  vaddr;
        u64  vaddr_aligned;
        u64  vaddr_end;
        u64  filesz;
        u64  memsz;
        u64  file_off;
        u32  flags;
        u8*  phys;
    } seg_info_t;

    static seg_info_t segs[32];
    if (load_count > 32) return ELF_ERR_NOPHDR;

    /* ---- Создаём изолированное адресное пространство процесса ---- */
    u64 proc_cr3 = paging_create_user_space();
    if (!proc_cr3) {
        uart_write_string("[elf] cannot create user address space\n");
        return ELF_ERR_NOMEM;
    }

    /* ---- Второй проход: выделение физической памяти напрямую из PMM ---- */
    int si = 0;
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD) continue;
        if (ph[i].p_memsz == 0) continue;

        u64 vstart = ph[i].p_vaddr;
        u64 valign = vstart & ~0xFFFULL;
        u64 vend   = (vstart + ph[i].p_memsz + 0xFFF) & ~0xFFFULL;
        u64 vbytes = vend - valign;
        u64 vpages = vbytes >> 12;

        u8* phys = (u8*)paging_alloc_kernel_page(vpages);
        if (!phys) return ELF_ERR_NOMEM;

        if (ph[i].p_filesz > 0) {
            u64 off_in_page = vstart - valign;
            const u8* src = data + ph[i].p_offset;
            u8* dst = phys + off_in_page;
            for (u64 k = 0; k < ph[i].p_filesz; k++) dst[k] = src[k];
        }

        segs[si].vaddr = vstart;
        segs[si].vaddr_aligned = valign;
        segs[si].vaddr_end = vend;
        segs[si].filesz = ph[i].p_filesz;
        segs[si].memsz = ph[i].p_memsz;
        segs[si].file_off = ph[i].p_offset;
        segs[si].flags = ph[i].p_flags;
        segs[si].phys = phys;
        si++;
    }

    /* ---- Мапим страницы В АДРЕСНОЕ ПРОСТРАНСТВО ПРОЦЕССА ---- */
    u64 user_flags = PTE_PRESENT | PTE_WRITABLE | PTE_USER;

    for (int s = 0; s < load_count; s++) {
        u64 npages = (segs[s].vaddr_end - segs[s].vaddr_aligned) >> 12;
        for (u64 p = 0; p < npages; p++) {
            u64 virt = segs[s].vaddr_aligned + (p << 12);
            u64 phys = (u64)(uptr)(segs[s].phys + (p << 12));
            if (paging_map_4k_in(proc_cr3, virt, phys, user_flags) != 0) {
                uart_write_string("[elf] map segment page failed\n");
                return ELF_ERR_NOMEM;
            }
        }
    }

    /* ---- Изолированный стек userspace (одинаковый VA для всех процессов) ---- */
    u64 stack_top_vaddr  = ELF_USER_STACK_TOP;
    u64 stack_base_vaddr = stack_top_vaddr - ELF_USER_STACK_SIZE;

    if (stack_base_vaddr < ELF_USER_MIN_VADDR) return ELF_ERR_NOMEM;

    u64 stack_pages = ELF_USER_STACK_SIZE >> 12;
    u8* stack_phys = (u8*)paging_alloc_kernel_page(stack_pages);
    if (!stack_phys) return ELF_ERR_NOMEM;
    for (u64 k = 0; k < ELF_USER_STACK_SIZE; k++) stack_phys[k] = 0;

    for (u64 p = 0; p < stack_pages; p++) {
        u64 virt = stack_base_vaddr + (p << 12);
        u64 phys = (u64)(uptr)(stack_phys + (p << 12));
        if (paging_map_4k_in(proc_cr3, virt, phys, user_flags) != 0) {
            uart_write_string("[elf] map stack page failed\n");
            return ELF_ERR_NOMEM;
        }
    }

    out_ctx->entry      = eh->e_entry;
    out_ctx->user_stack = stack_top_vaddr - 16;
    out_ctx->arg        = 0;
    *out_cr3            = proc_cr3;

    /* Возвращаем физические адреса и размеры блоков */
    if (out_code_phys && load_count > 0) {
        /* Возвращаем первый сегмент; в текущей реализации все сегменты
           идут из одного непрерывного пула, поэтому для корректного
           освобождения нужно вернуть базовый адрес первого сегмента
           и суммарное число страниц. Однако paging_free_kernel_page
           освобождает непрерывный блок. В данном коде сегменты
           выделяются отдельными вызовами elf_user_alloc, но из одного
           пула. Для упрощения: возвращаем базовый адрес первого сегмента
           и общее число страниц, занятых всеми сегментами.
           ВНИМАНИЕ: если пул используется совместно несколькими
           процессами, освобождение приведёт к фрагментации.
           Рекомендуется использовать отдельные вызовы paging_alloc_kernel_page
           для каждого процесса (см. примечание ниже). */
        *out_code_phys  = (u64)(uptr)segs[0].phys;
        u64 total_pages = 0;
        for (int s = 0; s < load_count; s++) {
            total_pages += (segs[s].vaddr_end - segs[s].vaddr_aligned) >> 12;
        }
        *out_code_pages = total_pages;
    }
    if (out_stack_phys) {
        *out_stack_phys  = (u64)(uptr)stack_phys;
        *out_stack_pages = stack_pages;
    }

    uart_write_string("[elf] prepared entry=0x");
    uart_write_hex(out_ctx->entry);
    uart_write_string(" stack=0x");
    uart_write_hex(out_ctx->user_stack);
    uart_write_string(" cr3=0x");
    uart_write_hex(proc_cr3);
    uart_write_string("\n");

    return ELF_OK;
}

/* ============================================================
 *  Освобождение ресурсов пользовательского процесса
 * ============================================================ */

void elf_free_user_process(u64 cr3, u64 code_phys, u64 code_pages,
                           u64 stack_phys, u64 stack_pages)
{
    /* 1. Возвращаем физические страницы сегментов ELF (.text, .rodata, .data, .bss) */
    if (code_phys != 0 && code_pages > 0) {
        paging_free_kernel_page((void*)(uptr)code_phys, code_pages);
    }

    /* 2. Возвращаем физические страницы пользовательского стека (Ring 3) */
    if (stack_phys != 0 && stack_pages > 0) {
        paging_free_kernel_page((void*)(uptr)stack_phys, stack_pages);
    }

    /* 3. Освобождаем пользовательские таблицы страниц (нижняя половина PML4 0..255 и сама PML4) */
    if (cr3 != 0 && cr3 != paging_get_kernel_cr3()) {
        paging_destroy_user_cr3(cr3);
    }
}

/* ============================================================
 *  Публичный API
 * ============================================================ */

#define ELF_MAX_SIZE (4 * 1024 * 1024)
static u8* g_elf_read_buf = 0;

static u8* elf_get_read_buf(void) {
    if (!g_elf_read_buf) {
        u64 pages = ELF_MAX_SIZE / 4096;
        g_elf_read_buf = (u8*)paging_alloc_kernel_page(pages);
        if (!g_elf_read_buf) {
            uart_write_string("[elf] FATAL: cannot allocate read buffer\n");
            return 0;
        }
        uart_write_string("[elf] read buffer allocated at 0x");
        uart_write_hex((u64)(uptr)g_elf_read_buf);
        uart_write_string("\n");
    }
    return g_elf_read_buf;
}

int elf_exec(const char* name)
{
    if (!name || !name[0]) {
        uart_write_string("exec: usage: exec FILE\n");
        return ELF_ERR_GENERIC;
    }

    u8* elf_buf = elf_get_read_buf();
    if (!elf_buf) return ELF_ERR_NOMEM;

    long n = vfs_read_file_to_buf(name, elf_buf, ELF_MAX_SIZE);
    if (n < 0) {
        uart_write_string("exec: file not found or read error\n");
        return ELF_ERR_READ;
    }

    uart_write_string("[elf] loaded ");
    uart_write_dec((u64)n);
    uart_write_string(" bytes from '");
    uart_write_string(name);
    uart_write_string("', first 16: ");
    for (int i = 0; i < 16 && i < n; i++) {
        uart_write_hex(elf_buf[i]);
        uart_write_string(" ");
    }
    uart_write_string("\n");

    usermode_ctx_t ctx;
    u64 proc_cr3 = 0;
    u64 code_phys = 0, code_pages = 0;
    u64 stack_phys = 0, stack_pages = 0;

    int rc = elf_load_user(elf_buf, (u64)n, name, &ctx, &proc_cr3,
                           &code_phys, &code_pages,
                           &stack_phys, &stack_pages);
    if (rc != ELF_OK) {
        uart_write_string("exec: load failed rc=");
        uart_write_dec((u64)(unsigned)rc);
        uart_write_string("\n");
        return rc;
    }

    /* Проверяем маппинг именно в адресном пространстве процесса */
    u64 entry_p = paging_virt_to_phys_in(proc_cr3, ctx.entry);
    u64 stack_p = paging_virt_to_phys_in(proc_cr3, ctx.user_stack);
    if (entry_p == 0 || stack_p == 0) {
        uart_write_string("exec: entry/stack not mapped in process space!\n");
        return ELF_ERR_NOMEM;
    }

    int tid = sched_create_user_task_ex(name, ctx.entry, ctx.user_stack, 0,
                                        proc_cr3,
                                        code_phys, code_pages,
                                        stack_phys, stack_pages);
    if (tid < 0) {
        uart_write_string("exec: sched_create_user_task_ex failed\n");
        return ELF_ERR_NOMEM;
    }

    uart_write_string("[exec] user task created tid=");
    uart_write_dec(tid);
    uart_write_string(", yielding...\n");

    return tid;
}

long elf_load_buffer(const u8* data, u64 size, u64* out_entry)
{
    if (!out_entry) return ELF_ERR_GENERIC;
    usermode_ctx_t ctx;
    u64 cr3 = 0;
    u64 cphys = 0, cpages = 0, sphys = 0, spages = 0;
    int rc = elf_load_user(data, size, "(buffer)", &ctx, &cr3,
                           &cphys, &cpages, &sphys, &spages);
    if (rc != ELF_OK) return (long)rc;
    *out_entry = ctx.entry;
    return (long)ctx.entry;
}

int elf_exec_user(const char* name) { return elf_exec(name); }