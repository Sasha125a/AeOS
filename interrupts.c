// interrupts.c — APIC-версия (PIC отключён, APIC с автоопределением адреса)

#include "interrupts.h"
#include "graphics.h"
#include "keyboard.h"
#include "uart.h"
#include "paging.h"
#include "sched.h"
#include "xhci.h"
#include "vfs.h"
#include "elf.h"

// Наши собственные виртуальные регистры для syscall
volatile u64 vreg_nr   = 0;
volatile u64 vreg_arg1 = 0;
volatile u64 vreg_arg2 = 0;
volatile u64 vreg_arg3 = 0;
volatile u64 vreg_arg4 = 0;

extern void do_shutdown(void);
extern unsigned int keyboard_get_char_nonblocking(void);

// ==================== MSR FUNCTIONS ====================
static inline void wrmsr(unsigned int msr, unsigned long long value) {
    unsigned int low = value & 0xFFFFFFFF;
    unsigned int high = value >> 32;
    __asm__ volatile ("wrmsr" : : "c"(msr), "a"(low), "d"(high));
}

static inline unsigned long long rdmsr(unsigned int msr) {
    unsigned int low, high;
    __asm__ volatile ("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return ((unsigned long long)high << 32) | low;
}

// ==================== I/O PORTS ====================
static inline void outb(unsigned short port, unsigned char val) {
    __asm__ volatile ("outb %0, %1" : : "a"(val), "d"(port));
}

static inline unsigned char inb(unsigned short port) {
    unsigned char ret;
    __asm__ volatile ("inb %1, %0" : "=a"(ret) : "d"(port));
    return ret;
}

// ==================== APIC MSR ====================
#define MSR_APIC_BASE   0x1B
#define APIC_BASE_ENABLE (1ULL << 11)
#define APIC_BASE_BSP    (1ULL << 8)

// ==================== LAPIC регистры (MMIO offsets) ====================
#define LAPIC_ID        0x020
#define LAPIC_VERSION   0x030
#define LAPIC_TPR       0x080
#define LAPIC_EOI       0x0B0
#define LAPIC_SVR       0x0F0
#define LAPIC_LVT_TIMER 0x320
#define LAPIC_TIMER_INIT 0x380
#define LAPIC_TIMER_CUR  0x390
#define LAPIC_TIMER_DIV  0x3E0

// ==================== Глобальные переменные ====================
volatile unsigned long long g_pit_ticks = 0;

extern volatile unsigned long long xhci_irq_counter;
unsigned long long interrupts_get_xhci_count(void);

// Динамический адрес LAPIC (автоопределение)
static volatile unsigned int* g_lapic_base = 0;
static unsigned int g_lapic_phys = 0;

// ==================== GDT ====================
unsigned long long gdt[10] __attribute__((aligned(16)));

static void gdt_init(void) {
    uart_write_string("Setting up GDT...\n");
    
    gdt[0] = 0;
    gdt[1] = 0x00AF9A000000FFFFULL;  // 0x08: Kernel Code
    gdt[2] = 0x00CF92000000FFFFULL;  // 0x10: Kernel Data
    gdt[3] = 0x00CFF2000000FFFFULL;  // 0x18: User Data (Base для SYSRET)
    gdt[4] = 0x00AFFA000000FFFFULL;  // 0x20: User Code (SYSRET CS)

    gdt[5] = 0;
    gdt[6] = 0;
    
    struct {
        unsigned short limit;
        unsigned long long base;
    } __attribute__((packed)) gdt_ptr = {
        .limit = sizeof(gdt) - 1,
        .base = (unsigned long long)gdt
    };
    
    __asm__ volatile ("lgdt %0" : : "m"(gdt_ptr));
    
    __asm__ volatile (
        "pushq $0x08\n"
        "lea 1f(%%rip), %%rax\n"
        "pushq %%rax\n"
        "lretq\n"
        "1:\n"
        "mov $0x10, %%ax\n"
        "mov %%ax, %%ds\n"
        "mov %%ax, %%es\n"
        "mov %%ax, %%fs\n"
        "mov %%ax, %%gs\n"
        "mov %%ax, %%ss\n"
        :
        :
        : "rax", "memory"
    );
    
    uart_write_string("GDT loaded\n");
}

// ==================== TSS ====================
// 64-битный TSS. В long mode используется только RSP0 (и IST, если нужно).
// I/O bitmap отключён (iomap_base = sizeof(tss)), чтобы Ring 3 не имел
// прямого доступа к портам ввода-вывода.
typedef struct {
    unsigned int       reserved0;
    unsigned long long rsp0;        // стек ядра для перехода Ring3 -> Ring0
    unsigned long long rsp1;
    unsigned long long rsp2;
    unsigned long long reserved1;
    unsigned long long ist[7];      // IST1..IST7 (можно не использовать)
    unsigned long long reserved2;
    unsigned short     reserved3;
    unsigned short     iomap_base;  // смещение I/O bitmap (0xFFFF = нет bitmap)
} __attribute__((packed)) tss_t;

static tss_t g_tss;
// Внешний указатель на вершину ядерного стека для syscall-стаба.
// tss_init() заполняет g_tss.rsp0 — здесь сохраняем то же значение
// по фиксированному адресу, чтобы стаб мог его прочитать через RIP-relative.
unsigned long long g_kernel_stack_top = 0;

// Стек ядра для входа из Ring 3. 16 KB — с запасом под вложенные
// прерывания и обработчики syscall.
#define KERNEL_STACK_SIZE (16 * 1024)
static unsigned char g_kernel_stack[KERNEL_STACK_SIZE]
    __attribute__((aligned(16)));

// ==================== TSS init ====================
// Заполняет TSS и ставит дескриптор в GDT[5] (занимает слоты 5 и 6).
// Вызывать строго ПОСЛЕ gdt_init() и ДО interrupts_enable().
static void tss_init(void) {
    uart_write_string("[tss] init...\n");

    // ---- 1. Обнуляем TSS ----
    for (unsigned i = 0; i < sizeof(g_tss); i++)
        ((unsigned char*)&g_tss)[i] = 0;

    // ---- 2. RSP0 — вершина стека ядра ----
    // Стек растёт вниз, поэтому rsp0 = верхняя граница массива.
    g_tss.rsp0 = (unsigned long long)(uptr)(g_kernel_stack + KERNEL_STACK_SIZE);
    g_kernel_stack_top = g_tss.rsp0;

    // ---- 3. I/O bitmap отключён ----
    // iomap_base >= sizeof(TSS) означает "нет I/O bitmap".
    // Ring 3 получит #GP при попытке in/out.
    g_tss.iomap_base = (unsigned short)sizeof(g_tss);

    // IST не используем (0 = не сконфигурирован)
    for (int i = 0; i < 7; i++) g_tss.ist[i] = 0;

    // ---- 4. Дескриптор TSS в GDT[5] (16 байт, слоты 5 и 6) ----
    unsigned long long base  = (unsigned long long)(uptr)&g_tss;
    unsigned long long limit = (unsigned long long)sizeof(g_tss) - 1;

    // Формат 64-bit TSS descriptor (system segment, type=0x9):
    //   bits 0..15   : limit[15:0]
    //   bits 16..39  : base[23:0]
    //   bits 40..43  : type = 0x9 (64-bit TSS Available)
    //   bit  44      : S = 0 (system)
    //   bits 45..46  : DPL = 0
    //   bit  47      : P = 1
    //   bits 48..51  : limit[19:16]
    //   bit  52      : AVL
    //   bit  53      : L = 0 (не code segment)
    //   bit  54      : D/B = 0
    //   bit  55      : G = 0 (granularity = byte)
    //   bits 56..63  : base[31:24]
    unsigned long long lo = 0;
    lo |= (limit & 0xFFFFULL);                       // limit[15:0]
    lo |= ((base & 0xFFFFFFULL) << 16);              // base[23:0]
    lo |= (0x9ULL << 40);                            // type = 0x9
    lo |= (0ULL << 44);                              // S = 0
    lo |= (0ULL << 45);                              // DPL = 0
    lo |= (1ULL << 47);                              // P = 1
    lo |= (((limit >> 16) & 0xFULL) << 48);          // limit[19:16]
    lo |= (((base >> 24) & 0xFFULL) << 56);          // base[31:24]

    // Верхние 32 бита дескриптора = base[63:32]
    unsigned long long hi = (base >> 32) & 0xFFFFFFFFULL;

    gdt[5] = lo;
    gdt[6] = hi;

    // ---- 5. Загружаем TR ----
    // Селектор 0x28 = индекс 5 * 8, RPL = 0.
    unsigned short tr_sel = 0x28;
    __asm__ volatile ("ltr %0" : : "r"(tr_sel));

    uart_write_string("[tss] RSP0=0x");
    uart_write_hex(g_tss.rsp0);
    uart_write_string(" TR loaded\n");
}

/* Предварительное объявление массива IDT (определён ниже в файле) */
typedef struct __attribute__((packed)) {
    unsigned short offset_low;
    unsigned short selector;
    unsigned char  ist;
    unsigned char  type_attr;
    unsigned short offset_mid;
    unsigned int   offset_high;
    unsigned int   reserved;
} idt_entry_t;

static idt_entry_t idt[256] __attribute__((aligned(16)));

void tss_set_rsp0(unsigned long long rsp0) {
    g_tss.rsp0 = rsp0;
    g_kernel_stack_top = rsp0;
}

// Публичный геттер RSP0 из TSS (для отладки).
unsigned long long tss_get_rsp0(void) {
    return g_tss.rsp0;
}

// Публичный геттер адреса &g_tss (для отладки).
unsigned long long tss_get_base(void) {
    return (unsigned long long)(uptr)&g_tss;
}

// Публичный геттер TR-селектора (0x28 в нашем случае) — не обязателен,
// но полезно видеть, что ltr сработал.
unsigned long long tss_get_tr(void) {
    unsigned short tr;
    __asm__ volatile ("str %0" : "=r"(tr));
    return (unsigned long long)tr;
}

// ==================== IDT ====================
#pragma pack(push, 1)

typedef struct {
    unsigned short limit;
    unsigned long long base;
} idt_ptr_t;
#pragma pack(pop)

// ==================== SYSCALL (int 0x80) ====================
// Соглашение:
//   RAX = номер syscall
//   RDI = arg1
//   RSI = arg2
//   RDX = arg3

// ==================== SYSCALL MSRs ====================
#define MSR_EFER        0xC0000080
#define MSR_STAR        0xC0000081
#define MSR_LSTAR       0xC0000082
#define MSR_SFMASK      0xC0000084
#define EFER_SCE        (1ULL << 0)

// Внешняя точка входа (asm_syscall_entry, ниже)
extern void asm_syscall_entry(void);
// Внешняя точка возврата userspace (заглушка для #UD, если sysretq вернётся)

// Внешние функции, которые можно использовать из диспетчера
extern void uart_write_char(char c);
extern void uart_write_string(const char* s);
extern void uart_write_dec(unsigned long long v);
extern void uart_write_hex(unsigned long long v);
extern volatile unsigned long long pit_counter;
extern int  keyboard_has_char(void);
extern void term_erase_char_public(void);

// Вспомогательная функция для проверки user-указателя.
// В простом варианте доверяем userspace (нет раздельной памяти
// user/kernel — identity-mapping). Для реального kernelspace
// здесь нужно проверять, что указатель < 0xC0000000 и >= 0x400000.
static int user_ptr_ok(const void* p) {
    unsigned long long v = (unsigned long long)(uptr)p;
    if (v < 0x400000ULL) return 0;              // NULL и нижняя область
    if (v >= 0x0000800000000000ULL) return 0;   // неканонические / kernel-адреса

    // Проверяем, что страница реально замаплена в адресном пространстве текущего процесса
    task_t* cur = sched_current();
    if (cur && cur->is_user) {
        if (paging_virt_to_phys_in(cur->cr3, v) == 0) return 0;
    }
    return 1;
}

// ==================== SYSCALL DEBUG DUMP ====================
// Заполняется в asm_syscall_entry СРАЗУ при входе, до любых изменений.
// Показывает, что реально пришло из userspace через syscall.
volatile unsigned long long g_sys_rax = 0;
volatile unsigned long long g_sys_rbx = 0;
volatile unsigned long long g_sys_rcx = 0;
volatile unsigned long long g_sys_rdx = 0;
volatile unsigned long long g_sys_rsi = 0;
volatile unsigned long long g_sys_rdi = 0;
volatile unsigned long long g_sys_rbp = 0;
volatile unsigned long long g_sys_r8  = 0;
volatile unsigned long long g_sys_r9  = 0;
volatile unsigned long long g_sys_r10 = 0;
volatile unsigned long long g_sys_r11 = 0;
volatile unsigned long long g_sys_r12 = 0;
volatile unsigned long long g_sys_r13 = 0;
volatile unsigned long long g_sys_r14 = 0;
volatile unsigned long long g_sys_r15 = 0;
volatile unsigned long long g_sys_rsp_user = 0;   // userspace RSP до переключения
volatile unsigned long long g_sys_count = 0;      // счётчик входов

// Внешние переменные graphics (определены в graphics.c)
extern u32* g_framebuffer;
extern u32 g_width;
extern u32 g_height;

extern void term_puts(const char* s);

extern void term_putc_public(char c);
extern void term_clear_public(void);

/* Точка входа переключения задач — определена в sched.c (asm-стаб). */
extern void asm_schedule_stub(void);

// Флаг: печатать дамп только первые N раз, чтобы не залить лог
#define SYSCALL_DUMP_LIMIT 32

extern void clear_screen(u32 color);

#define SYS_MMAP   19
#define SYS_MUNMAP 20

#define MAX_USER_VMAS      256
#define USER_MMAP_BASE     0x40000000ULL         // 1 ГБ (выше ELF и SHM-окон)
#define USER_MMAP_LIMIT    0x0000700000000000ULL // ниже user-стека
#define USER_MMAP_MAX_SIZE (128ULL * 1024 * 1024) // макс. 128 МБ за один запрос

typedef struct {
    int active;
    u32 owner_tid;
    u64 vaddr;
    u64 phys_addr;
    u64 pages;
} user_vma_t;

static user_vma_t g_user_vmas[MAX_USER_VMAS];

// Поиск свободного диапазона виртуальных адресов в CR3 процесса
static u64 find_free_vma_range(u64 cr3, u64 pages) {
    u64 bytes = pages << 12;
    u64 cand  = USER_MMAP_BASE;

    while (cand + bytes <= USER_MMAP_LIMIT) {
        int collision = 0;
        for (u64 i = 0; i < pages; i++) {
            if (paging_virt_to_phys_in(cr3, cand + (i << 12)) != 0) {
                // Перепрыгиваем занятую страницу
                cand += (i + 1) << 12;
                collision = 1;
                break;
            }
        }
        if (!collision) return cand;
    }
    return 0;
}

// Освобождение всех mmap-блоков задачи (вызывать при SYS_EXIT и краше!)
void user_vma_cleanup_task(u32 tid) {
    for (int i = 0; i < MAX_USER_VMAS; i++) {
        if (g_user_vmas[i].active && g_user_vmas[i].owner_tid == tid) {
            if (g_user_vmas[i].phys_addr && g_user_vmas[i].pages > 0) {
                paging_free_kernel_page(
                    (void*)(uptr)g_user_vmas[i].phys_addr,
                    g_user_vmas[i].pages
                );
            }
            g_user_vmas[i].active    = 0;
            g_user_vmas[i].owner_tid = 0;
            g_user_vmas[i].vaddr     = 0;
            g_user_vmas[i].phys_addr = 0;
            g_user_vmas[i].pages     = 0;
        }
    }
}

// ==================== SYSCALL NUMS ====================
#define SYS_WRITE             1
#define SYS_EXIT              2
#define SYS_CLEAR_SCREEN      3
#define SYS_READ_CHAR         4
#define SYS_READ_CHAR_BLOCK   5
#define SYS_TERM_PUTC         6
#define SYS_TERM_PUTS         7
#define SYS_TERM_CLEAR        8
#define SYS_EXIT_ALT          60
#define SYS_TERM_ERASE_CHAR  9
#define SYS_DMESG_READ       10
#define SYS_DMESG_CLEAR      11
#define SYS_DEBUG_LOG        12
#define SYS_VFS_LIST         13
#define SYS_VFS_CHDIR        14
#define SYS_VFS_PWD          15
#define SYS_VFS_READ_FILE    16
#define SYS_DMESG_SAVE       17
#define SYS_YIELD               18
#define SYS_MMAP                19
#define SYS_MUNMAP              20
#define SYS_HLT                 24
#define SYS_EXEC             25
#define SYS_USB_WAIT_EVENT   26
#define SYS_USB_POLL_HOTPLUG 27
#define SYS_MOUSE_POLL          28
#define SYS_MOUSE_CURSOR_UPDATE 29
#define SYS_MOUSE_CURSOR_HIDE   30
#define SYS_WAIT_INPUT          31
#define SYS_FB_INFO 32
#define SYS_FB_BLIT 33
#define SYS_SET_RECOVERY 34
#define SYS_WIN_CREATE   35
#define SYS_WIN_POLL     36
#define SYS_WIN_ATTACH   37
#define SYS_WIN_PRESENT  38
#define SYS_WIN_DESTROY  39
#define SYS_WIN_BIND     40
#define SYS_POWEROFF     41
#define SYS_WIN_WAIT     42

typedef struct {
    u64 width;
    u64 height;
    u64 pitch;
    u64 bpp;
} fb_info_t;

typedef struct {
    int x;
    int y;
    int max_x;
    int max_y;
    u8  buttons;
    i8  wheel;
} user_mouse_state_t;

typedef struct {
    char* dst;
    u64   cap;
    u64   pos;
} sys_list_ctx_t;

static void sys_vfs_list_cb(const char* name, int is_dir, u64 size, void* user) {
    sys_list_ctx_t* ctx = (sys_list_ctx_t*)user;
    if (!ctx || ctx->pos + 8 >= ctx->cap) return;

    const char* prefix = is_dir ? "[DIR]  " : "[FILE] ";
    for (int i = 0; prefix[i] && ctx->pos < ctx->cap - 1; i++) {
        ctx->dst[ctx->pos++] = prefix[i];
    }
    for (int i = 0; name[i] && ctx->pos < ctx->cap - 1; i++) {
        ctx->dst[ctx->pos++] = name[i];
    }
    if (!is_dir && ctx->pos + 16 < ctx->cap) {
        ctx->dst[ctx->pos++] = ' ';
        ctx->dst[ctx->pos++] = '(';
        char tmp[24];
        int ti = 0;
        if (size == 0) tmp[ti++] = '0';
        else while (size > 0) { tmp[ti++] = (char)('0' + (size % 10)); size /= 10; }
        while (ti > 0 && ctx->pos < ctx->cap - 1) ctx->dst[ctx->pos++] = tmp[--ti];
        const char* bstr = " B)";
        for (int i = 0; bstr[i] && ctx->pos < ctx->cap - 1; i++) ctx->dst[ctx->pos++] = bstr[i];
    }
    if (ctx->pos < ctx->cap - 1) ctx->dst[ctx->pos++] = '\n';
    ctx->dst[ctx->pos] = 0;
}

static int str_eq_k(const char* a, const char* b) {
    while (*a && *b) { if (*a != *b) return 0; a++; b++; }
    return *a == 0 && *b == 0;
}

static u64 sys_write(u64 fd, const char* buffer, u64 length) {
    if (!buffer || length == 0) return 0;
    if (!user_ptr_ok(buffer)) return (u64)-1;

    for (u64 i = 0; i < length; i++) {
        char c = buffer[i];
        term_putc_public(c); // <--- Пишем на экран
    }
    return length;
}

// Вспомогательная функция проверки диапазона [ptr, ptr + len) в user-space
static int user_buf_ok(const void* p, u64 len) {
    if (!p || len == 0) return 0;
    u64 start = (u64)(uptr)p;
    if (start < 0x400000ULL) return 0;
    if (start >= 0x0000800000000000ULL) return 0;
    if (len > 0x0000800000000000ULL - start) return 0; // защита от переполнения

    task_t* cur = sched_current();
    if (cur && cur->is_user) {
        // Проверяем первую и последнюю страницу буфера
        if (paging_virt_to_phys_in(cur->cr3, start) == 0) return 0;
        if (paging_virt_to_phys_in(cur->cr3, start + len - 1) == 0) return 0;
    }
    return 1;
}

#define MAX_SHM_WINDOWS   16
#define USER_WIN_BUF_BASE 0x20000000ULL

static void* map_shm_to_task(task_t* t, u64 phys_addr, u64 size_bytes, int slot) {
    u64 vbase = USER_WIN_BUF_BASE + (u64)slot * 0x01000000ULL; // шаг 16 МБ на окно
    u64 pages = (size_bytes + 0xFFF) >> 12;
    u64 flags = PTE_PRESENT | PTE_WRITABLE | PTE_USER;
    for (u64 i = 0; i < pages; i++) {
        paging_map_4k_in(t->cr3, vbase + (i << 12), phys_addr + (i << 12), flags);
    }
    return (void*)(uptr)vbase;
}

typedef struct {
    int  active;
    int  owner_tid;    // tid клиентской программы в Ring 3
    int  width;
    int  height;
    int  dirty;        // 1, если клиент обновил буфер
    int  closed;       // 1, если клиент завершился
    u64  phys_addr;    // физический адрес выделенных страниц буфера
    u64  size_bytes;
} shm_win_slot_t;

typedef struct {
    int  win_id;
    int  _pad;
    u32* buf;
} wm_win_create_t;

typedef struct {
    int dirty;
    int closed;
} wm_win_poll_t;

typedef struct {
    int  win_id;
    int  width;
    int  height;
    int  _pad;
    u32* buf;
} client_win_attach_t;

static shm_win_slot_t g_win_slots[MAX_SHM_WINDOWS];

// Маппит физические страницы окна в адресное пространство с данным CR3.
// Возвращает виртуальный адрес или 0 при ошибке.
static void* map_win_shm_to_cr3(u64 cr3, u64 phys_addr, u64 size_bytes,
                                int slot) {
    u64 vbase = USER_WIN_BUF_BASE + (u64)slot * 0x01000000ULL; // 16 МБ на слот
    u64 pages = (size_bytes + 0xFFFULL) >> 12;
    u64 flags = PTE_PRESENT | PTE_WRITABLE | PTE_USER;

    for (u64 i = 0; i < pages; i++) {
        if (paging_map_4k_in(cr3, vbase + (i << 12),
                             phys_addr + (i << 12), flags) != 0) {
            return 0;
        }
    }
    return (void*)(uptr)vbase;
}

typedef volatile int spinlock_t;
static inline void spin_lock(spinlock_t* l) {
    while (__sync_lock_test_and_set(l, 1)) {
        __asm__ volatile ("pause");
    }
}
static inline void spin_unlock(spinlock_t* l) {
    __sync_lock_release(l);
}

static spinlock_t g_win_lock = 0;

// ==================== ГЛАВНЫЙ ДИСПЕТЧЕР ====================
u64 syscall_dispatch(u64 nr, u64 arg1, u64 arg2, u64 arg3, u64 arg4)
{

    switch (nr) {

    // ---------- 1: SYS_WRITE (UART / консоль) ----------
    case SYS_WRITE:
        return sys_write(arg1, (const char*)arg2, arg3);

    case SYS_EXIT:
    {
        uart_write_string("[AeOS Syscall] SYS_EXIT -> task exit\n");
        task_t* cur = sched_current();
        if (cur) {
            for (int i = 0; i < MAX_SHM_WINDOWS; i++) {
                if (g_win_slots[i].active && g_win_slots[i].owner_tid == (int)cur->id) {
                    g_win_slots[i].closed = 1;
                }
            }
        }
        sched_unblock_input();
        __asm__ volatile ("sti");
        sched_exit((int)arg1);
        for (;;) {
            __asm__ volatile ("sti");
            __asm__ volatile ("hlt");
        }
    }

    // ---------- 41: SYS_POWEROFF ----------
    case SYS_POWEROFF:
    {
        uart_write_string(
            "[AeOS Syscall] SYS_POWEROFF -> shutting down PC...\n");
        do_shutdown();
        while (1) { __asm__ volatile("hlt"); }
    }

    // ---------- 3: SYS_CLEAR_SCREEN ----------
    case SYS_CLEAR_SCREEN:
    {
        clear_screen((u32)arg1);
        return 0;
    }

    // ---------- 4: SYS_READ_CHAR ----------
    case SYS_READ_CHAR:
    {
        if (keyboard_has_char()) {
            unsigned int cp = keyboard_get_char_nonblocking();
            return (u64)cp;
        }
        return (u64)-1;
    }

    // ---------- 5: SYS_READ_CHAR_BLOCK ----------
    case SYS_READ_CHAR_BLOCK:
    {
        __asm__ volatile ("sti");
        while (!keyboard_has_char()) {
            sched_block_current();
        }
        return (u64)keyboard_get_char_nonblocking();
    }

    // ---------- 6: SYS_TERM_PUTC ----------
    case SYS_TERM_PUTC:
    {
        char c = (char)(arg1 & 0xFF);
        term_putc_public(c);
        return 0;
    }

    // ---------- 7: SYS_TERM_PUTS ----------
    case SYS_TERM_PUTS:
    {
        const char* s = (const char*)arg1;
        if (!user_ptr_ok(s)) return (u64)-1;

        if (arg2 == 0) {
            while (*s) term_putc_public(*s++);
        } else {
            u64 max = arg2;
            if (max > 4096) max = 4096;
            if (!user_buf_ok(s, max)) return (u64)-1;
            for (u64 i = 0; i < max; i++) term_putc_public(s[i]);
        }
        return 0;
    }

    // ---------- 8: SYS_TERM_CLEAR ----------
    case SYS_TERM_CLEAR:
    {
        term_clear_public();
        return 0;
    }

    // ---------- 9: SYS_TERM_ERASE_CHAR ----------
    case SYS_TERM_ERASE_CHAR:
    {
        term_erase_char_public();
        return 0;
    }

    // ---------- 10: SYS_DMESG_READ ----------
    case SYS_DMESG_READ:
    {
        u64 offset = arg1;
        char* dst  = (char*)arg2;
        u64 max    = arg3;
        if (max == 0) return 0;
        if (max > 4096) max = 4096;
        if (!user_buf_ok(dst, max)) return (u64)-1;
        return uart_log_read(offset, dst, max);
    }

    // ---------- 11: SYS_DMESG_CLEAR ----------
    case SYS_DMESG_CLEAR:
    {
        uart_log_clear();
        return 0;
    }

    // ---------- 12: SYS_DEBUG_LOG ----------
    case SYS_DEBUG_LOG:
    {
        const char* s = (const char*)arg1;
        if (!user_ptr_ok(s)) return (u64)-1;

        u64 max = arg2;
        if (max == 0 || max > 256) max = 256;

        for (u64 i = 0; i < max && s[i] != 0; i++) {
            uart_write_char(s[i]);
        }
        return 0;
    }

    // ---------- 13: SYS_VFS_LIST ----------
    case SYS_VFS_LIST:
    {
        char* dst = (char*)arg1;
        u64 max   = arg2;
        if (max < 16) return (u64)-1;
        if (max > 8192) max = 8192;
        if (!user_buf_ok(dst, max)) return (u64)-1;

        vfs_refresh();
        dst[0] = 0;
        sys_list_ctx_t lctx = { dst, max, 0 };
        if (vfs_list(sys_vfs_list_cb, &lctx) != 0) return (u64)-1;
        return lctx.pos;
    }

    // ---------- 14: SYS_VFS_CHDIR ----------
    case SYS_VFS_CHDIR:
    {
        const char* path = (const char*)arg1;
        if (!user_ptr_ok(path)) return (u64)-1;

        if (str_eq_k(path, "/") || str_eq_k(path, "~")) {
            vfs_leave_fs();
            return 0;
        }

        if (path[0] == 'f' && path[1] == 's' &&
            path[2] >= '0' && path[2] <= '9') {
            int idx = 0;
            const char* p = path + 2;
            while (*p >= '0' && *p <= '9') {
                idx = idx * 10 + (*p - '0');
                p++;
            }
            if (*p == 0 || (*p == '/' && *(p + 1) == 0)) {
                return (u64)vfs_chdir_fs(idx);
            }
        }

        if (!vfs_in_fs()) {
            return (u64)-1;
        }

        vfs_context_t* ctx = vfs_get_context();
        const vfs_mount_t* m = vfs_get_mount(ctx->mount_index);
        if (str_eq_k(path, "..") && m &&
            ctx->dir_cluster == m->fat.root_cluster) {
            vfs_leave_fs();
            return 0;
        }

        return (u64)vfs_chdir(path);
    }

    // ---------- 15: SYS_VFS_PWD ----------
    case SYS_VFS_PWD:
    {
        char* dst = (char*)arg1;
        u64 max   = arg2;
        if (max < 8) return (u64)-1;
        if (max > 512) max = 512;
        if (!user_buf_ok(dst, max)) return (u64)-1;

        u64 pos = 0;
        if (!vfs_in_fs()) {
            dst[pos++] = '/';
            dst[pos] = 0;
            return pos;
        }

        vfs_context_t* ctx = vfs_get_context();
        const vfs_mount_t* m = vfs_get_mount(ctx->mount_index);
        if (m) {
            for (int i = 0; m->name[i] && pos < max - 2; i++)
                dst[pos++] = m->name[i];
            dst[pos++] = ':';
        }
        for (int i = 0; ctx->cwd[i] && pos < max - 1; i++)
            dst[pos++] = ctx->cwd[i];
        dst[pos] = 0;
        return pos;
    }

    // ---------- 16: SYS_VFS_READ_FILE ----------
    case SYS_VFS_READ_FILE:
    {
        const char* name = (const char*)arg1;
        char* dst        = (char*)arg2;
        u64 max          = arg3;
        if (!user_ptr_ok(name) || max == 0) return (u64)-1;
        if (max > 4096) max = 4096;
        if (!user_buf_ok(dst, max)) return (u64)-1;

        long n = vfs_read_file_to_buf(name, dst, (u32)(max - 1));
        if (n < 0) return (u64)-1;
        dst[n] = 0;
        return (u64)n;
    }

    // ---------- 17: SYS_DMESG_SAVE ----------
    case SYS_DMESG_SAVE:
    {
        if (!vfs_in_fs()) return (u64)-2;

        char fname[32];
        for (int i = 0; i < 32; i++) fname[i] = 0;

        if (arg1 != 0) {
            const char* user_fn = (const char*)arg1;
            if (!user_ptr_ok(user_fn)) return (u64)-1;
            int k = 0;
            while (user_fn[k] && user_fn[k] != ' ' &&
                   user_fn[k] != '\t' && k < 31) {
                fname[k] = user_fn[k];
                k++;
            }
            fname[k] = 0;
        }

        if (fname[0] == 0) {
            const char* def = "DMESG.TXT";
            for (int i = 0; def[i]; i++) fname[i] = def[i];
        }

        unsigned long long total = uart_log_size();
        if (total == 0) return (u64)-3;
        unsigned long long len =
            (total < UART_LOG_SIZE) ? total : UART_LOG_SIZE;

        static char log_dump_buf[UART_LOG_SIZE];
        unsigned long long copied = 0;
        while (copied < len) {
            unsigned long long got = uart_log_read(
                copied, log_dump_buf + copied, len - copied);
            if (got == 0) break;
            copied += got;
        }

        int cr_rc = vfs_create(fname);
        if (cr_rc < 0 && cr_rc != -2) return (u64)-4;

        long wr = vfs_write(fname, log_dump_buf, (u32)copied, 0);
        if (wr < 0) return (u64)-5;
        return (u64)wr;
    }

    case SYS_YIELD:
        __asm__ volatile ("sti");
        sched_yield();
        return 0;

    // ---------- 19: SYS_MMAP (size_bytes) ----------
    case SYS_MMAP:
    {
        u64 size = arg1;
        if (size == 0 || size > USER_MMAP_MAX_SIZE) return (u64)-1;

        task_t* cur = sched_current();
        if (!cur || !cur->is_user || !cur->cr3) return (u64)-1;

        int slot = -1;
        for (int i = 0; i < MAX_USER_VMAS; i++) {
            if (!g_user_vmas[i].active) { slot = i; break; }
        }
        if (slot < 0) return (u64)-1;

        u64 pages = (size + 0xFFFULL) >> 12;
        u64 vaddr = find_free_vma_range(cur->cr3, pages);
        if (!vaddr) return (u64)-1;

        // paging_alloc_kernel_page выделяет физические кадры и обнуляет их
        void* phys = paging_alloc_kernel_page(pages);
        if (!phys) return (u64)-1;

        u64 flags = PTE_PRESENT | PTE_WRITABLE | PTE_USER;
        for (u64 i = 0; i < pages; i++) {
            if (paging_map_4k_in(cur->cr3,
                                 vaddr + (i << 12),
                                 (u64)(uptr)phys + (i << 12),
                                 flags) != 0) {
                // Откат при частичной ошибке маппинга
                for (u64 j = 0; j < i; j++) {
                    paging_unmap_4k_in(cur->cr3, vaddr + (j << 12));
                }
                paging_free_kernel_page(phys, pages);
                return (u64)-1;
            }
        }

        g_user_vmas[slot].active    = 1;
        g_user_vmas[slot].owner_tid = cur->id;
        g_user_vmas[slot].vaddr     = vaddr;
        g_user_vmas[slot].phys_addr = (u64)(uptr)phys;
        g_user_vmas[slot].pages     = pages;

        return vaddr;
    }

    // ---------- 20: SYS_MUNMAP (addr, size_bytes) ----------
    case SYS_MUNMAP:
    {
        u64 addr = arg1;
        u64 size = arg2;
        if ((addr & 0xFFFULL) || size == 0) return (u64)-1;

        task_t* cur = sched_current();
        if (!cur || !cur->is_user || !cur->cr3) return (u64)-1;

        u64 pages = (size + 0xFFFULL) >> 12;

        int slot = -1;
        for (int i = 0; i < MAX_USER_VMAS; i++) {
            if (g_user_vmas[i].active &&
                g_user_vmas[i].owner_tid == cur->id &&
                g_user_vmas[i].vaddr == addr &&
                g_user_vmas[i].pages == pages) {
                slot = i;
                break;
            }
        }
        if (slot < 0) return (u64)-1;

        // 1. Отмапливаем страницы из CR3 процесса и сбрасываем TLB
        for (u64 i = 0; i < pages; i++) {
            u64 va = addr + (i << 12);
            paging_unmap_4k_in(cur->cr3, va);
            __asm__ volatile ("invlpg (%0)" : : "r"(va) : "memory");
        }

        // 2. Освобождаем физические страницы в PMM
        paging_free_kernel_page(
            (void*)(uptr)g_user_vmas[slot].phys_addr,
            pages
        );

        g_user_vmas[slot].active    = 0;
        g_user_vmas[slot].owner_tid = 0;
        g_user_vmas[slot].vaddr     = 0;
        g_user_vmas[slot].phys_addr = 0;
        g_user_vmas[slot].pages     = 0;

        return 0;
    }

    // ---------- 24: SYS_HLT ----------
    case SYS_HLT:
    {
        interrupts_enable();
        __asm__ volatile ("hlt");
        return 0;
    }

    // ---------- 25: SYS_EXEC ----------
    case SYS_EXEC:
    {
        const char* path = (const char*)arg1;
        if (!user_ptr_ok(path)) return (u64)-1;
        int cur_fs = vfs_get_context()->mount_index;
        int tid = elf_exec(path);
        if (tid > 0) {
            if (arg3 == 0x57494EULL) {
                int wid = (int)arg2;
                if (wid >= 0 && wid < MAX_SHM_WINDOWS && g_win_slots[wid].active) {
                    g_win_slots[wid].owner_tid = tid;
                }
            }
            sched_set_last_user_exec_info(path, cur_fs);
            return (u64)tid;
        }
        return (u64)-1;
    }

    // ---------- 26: SYS_USB_WAIT_EVENT ----------
    case SYS_USB_WAIT_EVENT:
    {
        if (xhci_has_pending_hotplug()) return 1;
        sched_block_usb();
        return 1;
    }

    // ---------- 27: SYS_USB_POLL_HOTPLUG ----------
    case SYS_USB_POLL_HOTPLUG:
    {
        // Временно отключаем hotplug, чтобы не трогать уже смонтированную флешку fs2
        return 0;
    }

    // ---------- 28: SYS_MOUSE_POLL ----------
    case SYS_MOUSE_POLL:
    {
        user_mouse_state_t* out = (user_mouse_state_t*)arg1;
        if (!user_buf_ok(out, sizeof(user_mouse_state_t)))
            return (u64)-1;

        usb_mouse_state_t st;
        if (!xhci_mouse_poll(&st)) return 0;

        out->x       = st.x;
        out->y       = st.y;
        out->max_x   = st.max_x;
        out->max_y   = st.max_y;
        out->buttons = st.buttons;
        out->wheel   = st.wheel;
        return 1;
    }

    // ---------- 29: SYS_MOUSE_CURSOR_UPDATE ----------
    case SYS_MOUSE_CURSOR_UPDATE:
    {
        mouse_cursor_update((int)arg1, (int)arg2, (u8)(arg3 & 0xFF));
        return 0;
    }

    // ---------- 30: SYS_MOUSE_CURSOR_HIDE ----------
    case SYS_MOUSE_CURSOR_HIDE:
    {
        mouse_cursor_hide();
        return 0;
    }

    // ---------- 31: SYS_WAIT_INPUT ----------
    case SYS_WAIT_INPUT:
    {
        __asm__ volatile ("sti");
        while (!keyboard_has_char() && !xhci_mouse_has_event()) {
            int win_changed = 0;
            for (int i = 0; i < MAX_SHM_WINDOWS; i++) {
                if (g_win_slots[i].active && (g_win_slots[i].dirty || g_win_slots[i].closed)) {
                    win_changed = 1;
                    break;
                }
            }
            if (win_changed) break;
            sched_block_current();
        }
        return 0;
    }

    // ---------- 32: SYS_FB_INFO ----------
    case SYS_FB_INFO:
    {
        fb_info_t* info = (fb_info_t*)arg1;
        if (!user_buf_ok(info, sizeof(fb_info_t))) return (u64)-1;
        info->width  = graphics_get_width();
        info->height = graphics_get_height();
        info->pitch  = graphics_get_pitch();
        info->bpp    = 32;
        return 0;
    }
    case SYS_FB_BLIT:
    {
        u64 user_buf = arg1;
        u32 w        = (u32)arg2;
        u32 h        = (u32)arg3;
        u32 pitch_px = (u32)arg4;

        u64 fb_addr  = (u64)(uptr)graphics_get_framebuffer();
        u32 fb_w     = graphics_get_width();
        u32 fb_h     = graphics_get_height();
        u32 fb_pitch = graphics_get_pitch();

        if (pitch_px == 0 || pitch_px > 8192U) pitch_px = w;
        if (!fb_addr || !user_buf || w == 0 || h == 0) return (u64)-1;
        if (w > fb_w) w = fb_w;
        if (h > fb_h) h = fb_h;

        u64 total_bytes = (u64)h * (u64)pitch_px * 4ULL;
        if (!user_buf_ok((const void*)(uptr)user_buf, total_bytes)) {
            return (u64)-1;
        }

        /* 1. Убираем ядерный курсор перед перезаписью экрана, чтобы в g_cursor_bg
              сохранился свежий фон нового кадра, а не старый */
        u64 irq_f;
        __asm__ volatile (
            "pushfq\n\t"
            "popq %0\n\t"
            "cli"
            : "=r"(irq_f)
            :
            : "memory"
        );

        mouse_cursor_hide();

        u32* dst_fb = (u32*)(uptr)fb_addr;
        for (u32 y = 0; y < h; y++) {
            const u32* src_row =
                (const u32*)(uptr)(user_buf + (u64)y * (u64)pitch_px * 4ULL);
            u32* dst_row = dst_fb + (u64)y * (u64)fb_pitch;
            for (u32 x = 0; x < w; x++) {
                dst_row[x] = src_row[x];
            }
        }

        /* 2. Сразу рисуем курсор поверх обновлённого кадра */
        if (xhci_has_mouse()) {
            usb_mouse_state_t st;
            xhci_mouse_get_state(&st);
            mouse_cursor_update(st.x, st.y, st.buttons);
        }
        __asm__ volatile (
            "pushq %0\n\t"
            "popfq"
            :
            : "r"(irq_f)
            : "memory", "cc"
        );


        return 0;
    }

    // ---------- 34: SYS_SET_RECOVERY ----------
    case SYS_SET_RECOVERY:
    {
        sched_set_auto_restart((int)arg1);
        return 0;
    }

    // ---------- 35: SYS_WIN_CREATE (w, h, wm_win_create_t* out) ----------
    case SYS_WIN_CREATE:
    {
        int w = (int)arg1;
        int h = (int)arg2;
        wm_win_create_t* out = (wm_win_create_t*)arg3;

        if (w <= 0 || h <= 0 || w > 2048 || h > 2048) return (u64)-1;
        if (!user_buf_ok(out, sizeof(wm_win_create_t))) return (u64)-1;

        task_t* cur = sched_current();
        if (!cur || !cur->is_user) return (u64)-1;

        spin_lock(&g_win_lock);
        int slot = -1;
        for (int i = 0; i < MAX_SHM_WINDOWS; i++) {
            if (!g_win_slots[i].active) {
                slot = i;
                g_win_slots[i].active = 1; /* резервируем слот сразу */
                g_win_slots[i].closed = 1; /* пока не инициализирован — не отдаём клиенту */
                g_win_slots[i].owner_tid = -1;
                break;
            }
        }
        spin_unlock(&g_win_lock);

        if (slot < 0) return (u64)-1;

        u64 bytes = (u64)w * (u64)h * sizeof(u32);
        u64 pages = (bytes + 0xFFFULL) >> 12;

        void* phys = paging_alloc_kernel_page(pages);
        if (!phys) {
            g_win_slots[slot].active = 0;
            return (u64)-1;
        }

        void* uptr_buf = map_win_shm_to_cr3(
            cur->cr3, (u64)(uptr)phys, bytes, slot);
        if (!uptr_buf) {
            paging_free_kernel_page(phys, pages);
            g_win_slots[slot].active = 0;
            return (u64)-1;
        }

        spin_lock(&g_win_lock);
        g_win_slots[slot].width      = w;
        g_win_slots[slot].height     = h;
        g_win_slots[slot].dirty      = 1;
        g_win_slots[slot].phys_addr  = (u64)(uptr)phys;
        g_win_slots[slot].size_bytes = bytes;
        g_win_slots[slot].closed     = 0; /* теперь слот полностью готов для attach */
        spin_unlock(&g_win_lock);

        out->win_id = slot;
        out->buf    = (u32*)uptr_buf;
        return 0;
    }

    // ---------- 36: SYS_WIN_POLL (win_id, wm_win_poll_t* out) ----------
    case SYS_WIN_POLL:
    {
        int id = (int)arg1;
        wm_win_poll_t* out = (wm_win_poll_t*)arg2;

        if (id < 0 || id >= MAX_SHM_WINDOWS ||
            !g_win_slots[id].active) return (u64)-1;
        if (!user_buf_ok(out, sizeof(wm_win_poll_t))) return (u64)-1;

        out->dirty  = g_win_slots[id].dirty;
        out->closed = g_win_slots[id].closed;
        g_win_slots[id].dirty = 0;
        return 0;
    }

    // ---------- 37: SYS_WIN_ATTACH ----------
    case SYS_WIN_ATTACH:
    {
        client_win_attach_t* out = (client_win_attach_t*)arg1;
        if (!user_buf_ok(out, sizeof(client_win_attach_t))) return (u64)-1;

        task_t* cur = sched_current();
        if (!cur || !cur->is_user || !cur->cr3) return (u64)-1;

        spin_lock(&g_win_lock);
        int slot = -1;
        /* 1. Сначала ищем слот, уже привязанный к этому tid */
        for (int i = 0; i < MAX_SHM_WINDOWS; i++) {
            if (g_win_slots[i].active &&
                !g_win_slots[i].closed &&
                g_win_slots[i].owner_tid == (int)cur->id) {
                slot = i;
                break;
            }
        }
        /* 2. Если CPU 0 опередил SYS_WIN_BIND с CPU 1 — берём непривязанный готовый слот */
        if (slot < 0) {
            for (int i = 0; i < MAX_SHM_WINDOWS; i++) {
                if (g_win_slots[i].active &&
                    !g_win_slots[i].closed &&
                    g_win_slots[i].owner_tid == -1) {
                    g_win_slots[i].owner_tid = (int)cur->id;
                    slot = i;
                    break;
                }
            }
        }
        u64 phys  = (slot >= 0) ? g_win_slots[slot].phys_addr  : 0;
        u64 bytes = (slot >= 0) ? g_win_slots[slot].size_bytes : 0;
        int w     = (slot >= 0) ? g_win_slots[slot].width      : 0;
        int h     = (slot >= 0) ? g_win_slots[slot].height     : 0;
        spin_unlock(&g_win_lock);

        if (slot < 0 || !phys) return (u64)-1;

        u64 vaddr = USER_WIN_BUF_BASE + (u64)slot * 0x01000000ULL;
        u64 pages = (bytes + 0xFFFULL) >> 12;
        u64 flags = PTE_PRESENT | PTE_WRITABLE | PTE_USER;

        for (u64 p = 0; p < pages; p++) {
            if (paging_map_4k_in(cur->cr3,
                                 vaddr + (p << 12),
                                 phys + (p << 12),
                                 flags) != 0) {
                return (u64)-1;
            }
        }

        out->win_id = slot;
        out->width  = w;
        out->height = h;
        out->buf    = (u32*)(uptr)vaddr;
        return 0;
    }

    // ---------- 38: SYS_WIN_PRESENT (win_id) ----------
    case SYS_WIN_PRESENT:
    {
        int win_id = (int)arg1;
        task_t* cur = sched_current();
        if (!cur || win_id < 0 || win_id >= MAX_SHM_WINDOWS) return (u64)-1;

        spin_lock(&g_win_lock);
        if (!g_win_slots[win_id].active || g_win_slots[win_id].closed ||
            g_win_slots[win_id].owner_tid != (int)cur->id) {
            spin_unlock(&g_win_lock);
            return (u64)-1;
        }
        g_win_slots[win_id].dirty = 1;
        spin_unlock(&g_win_lock);

        sched_unblock_input();
        return 0;
    }

    // ---------- 39: SYS_WIN_DESTROY (win_id) ----------
    case SYS_WIN_DESTROY:
    {
        int win_id = (int)arg1;
        if (win_id < 0 || win_id >= MAX_SHM_WINDOWS) return (u64)-1;

        spin_lock(&g_win_lock);
        if (!g_win_slots[win_id].active) {
            spin_unlock(&g_win_lock);
            return (u64)-1;
        }
        g_win_slots[win_id].active = 0;
        g_win_slots[win_id].closed = 1;

        int owner  = g_win_slots[win_id].owner_tid;
        u64 phys   = g_win_slots[win_id].phys_addr;
        u64 bytes  = g_win_slots[win_id].size_bytes;
        g_win_slots[win_id].phys_addr  = 0;
        g_win_slots[win_id].size_bytes = 0;
        g_win_slots[win_id].owner_tid  = -1;
        spin_unlock(&g_win_lock);

        u64 pages = (bytes + 0xFFFULL) >> 12;
        u64 vaddr = USER_WIN_BUF_BASE + (u64)win_id * 0x01000000ULL;

        task_t* cur = sched_current();
        if (cur && cur->cr3 && pages > 0) {
            for (u64 i = 0; i < pages; i++) {
                u64 va = vaddr + (i << 12);
                paging_unmap_4k_in(cur->cr3, va);
                __asm__ volatile ("invlpg (%0)" : : "r"(va) : "memory");
            }
        }

        if (phys != 0 && pages > 0) {
            paging_free_kernel_page((void*)(uptr)phys, pages);
        }

        if (owner > 0) {
            sched_unblock((u32)owner);
        }
        return 0;
    }

    // ---------- 40: SYS_WIN_BIND (win_id, tid) ----------
    case SYS_WIN_BIND:
    {
        int id  = (int)arg1;
        int tid = (int)arg2;
        if (id < 0 || id >= MAX_SHM_WINDOWS) return (u64)-1;
        spin_lock(&g_win_lock);
        if (!g_win_slots[id].active) {
            spin_unlock(&g_win_lock);
            return (u64)-1;
        }
        g_win_slots[id].owner_tid = tid;
        spin_unlock(&g_win_lock);
        return 0;
    }

    case SYS_WIN_WAIT:
    {
        int id = (int)arg1;
        if (id < 0 || id >= MAX_SHM_WINDOWS || !g_win_slots[id].active || g_win_slots[id].closed) {
            return 1; // Окно закрыто — пора завершаться
        }
        asm volatile ("sti");
        while (g_win_slots[id].active && !g_win_slots[id].closed) {
            sched_block_current();
        }
        return 1;
    }

    // ---------- неизвестный ----------
    default:
        uart_write_string("[syscall error] Unknown call number!\n");
        return (u64)-1;
    }
}

// Вызывается из asm_syscall_stub СРАЗУ после push всех регистров.
// Показывает, что попало на стек при переходе из Ring 3.
__attribute__((used))
void syscall_entry_dump(u64 nr, u64 a1, u64 a2, u64 a3,
                        u64 user_cs, u64 user_rflags, u64 user_rsp, u64 user_ss) {
    uart_write_string("\n=== [syscall] entry dump ===\n");
    uart_write_string("[syscall] nr = ");
    uart_write_dec(nr);
    uart_write_string(" a1=0x"); uart_write_hex(a1);
    uart_write_string(" a2=0x"); uart_write_hex(a2);
    uart_write_string(" a3=0x"); uart_write_hex(a3);
    uart_write_string("\n");
    uart_write_string("[syscall] user CS=0x"); uart_write_hex(user_cs);
    uart_write_string(" RFLAGS=0x"); uart_write_hex(user_rflags);
    uart_write_string(" RSP=0x"); uart_write_hex(user_rsp);
    uart_write_string(" SS=0x"); uart_write_hex(user_ss);
    uart_write_string("\n=== end [syscall] entry ===\n\n");
}

static void syscall_init(void) {
    uart_write_string("[syscall] init...\n");

    // 1. EFER.SCE = 1 (разрешить syscall/sysret)
    u64 efer = rdmsr(MSR_EFER);
    efer |= EFER_SCE;
    wrmsr(MSR_EFER, efer);

    // 2. STAR:
    // Было: u64 star = ((u64)0x08 << 32) | ((u64)0x18 << 48);
    // Стало:
    u64 star = ((u64)0x08 << 32) | ((u64)0x10 << 48); 
    wrmsr(MSR_STAR, star);



    // 3. LSTAR = адрес обработчика syscall
    wrmsr(MSR_LSTAR, (u64)(uptr)asm_syscall_entry);

    // 4. SFMASK = флаги, которые CPU обнулит на входе.
    //    Обнуляем IF (9) и TF (8) и DF (10) — стандартный набор.
    //    Бит 1 (reserved) должен быть 1.
    u64 sfmask = (1ULL << 9) | (1ULL << 8) | (1ULL << 10);
    wrmsr(MSR_SFMASK, sfmask);

    uart_write_string("[syscall] STAR=0x");  uart_write_hex(star);
    uart_write_string(" LSTAR=0x");         uart_write_hex(rdmsr(MSR_LSTAR));
    uart_write_string(" SFMASK=0x");        uart_write_hex(sfmask);
    uart_write_string("\n");
}

// В interrupts.c — глобал для отладки
unsigned long long g_syscall_rax_seen = 0;
unsigned long long g_syscall_nr_seen  = 0;

__attribute__((used)) u64 smp_get_kstack_top(void) {
    return g_kernel_stack_top;
}

__attribute__((naked, used))
void asm_syscall_entry(void)
{
    __asm__ volatile (
        "movq %%rsp, %%r8\n\t"
        "movq %%r10, %%r9\n\t"

        "movq g_kernel_stack_top(%%rip), %%rsp\n\t"

        "pushq $0x1B\n\t"
        "pushq %%r8\n\t"
        "pushq %%r11\n\t"
        "pushq $0x23\n\t"
        "pushq %%rcx\n\t"

        "pushq %%rbx\n\t"
        "pushq %%rbp\n\t"
        "pushq %%rdi\n\t"
        "pushq %%rsi\n\t"
        "pushq %%r12\n\t"
        "pushq %%r13\n\t"
        "pushq %%r14\n\t"
        "pushq %%r15\n\t"

        /* Перекладываем аргументы из Linux-стиля syscall (rax, rdi, rsi, rdx, r10)
         * в Microsoft x64 ABI (rcx, rdx, r8, r9, [rsp+32]) */
        "movq %%r9, %%r10\n\t"
        "movq %%rdx, %%r9\n\t"
        "movq %%rsi, %%r8\n\t"
        "movq %%rdi, %%rdx\n\t"
        "movq %%rax, %%rcx\n\t"

        /* 13 пушей * 8 = 104 байта; + 48 байт = 152 байта (не кратно 16 после call!),
         * поэтому выделяем 56 байт (104 + 56 = 160 байт -> строго выровнено по 16 байт перед call!) */
        "subq $56, %%rsp\n\t"
        "movq %%r10, 32(%%rsp)\n\t"

        "cld\n\t"
        "call syscall_dispatch\n\t"

        "addq $56, %%rsp\n\t"

        "popq %%r15\n\t"
        "popq %%r14\n\t"
        "popq %%r13\n\t"
        "popq %%r12\n\t"
        "popq %%rsi\n\t"
        "popq %%rdi\n\t"
        "popq %%rbp\n\t"
        "popq %%rbx\n\t"

        "popq %%rcx\n\t"
        "addq $8, %%rsp\n\t"
        "popq %%r11\n\t"
        "orq $0x200, %%r11\n\t"
        "andq $~0x100, %%r11\n\t"
        "popq %%r10\n\t"
        "addq $8, %%rsp\n\t"

        /* КРИТИЧНО: запрещаем прерывания перед загрузкой user RSP,
         * чтобы IRQ не пришёл в Ring 0 с пользовательским стеком */
        "cli\n\t"
        "movq %%r10, %%rsp\n\t"
        "sysretq\n\t"
        :
        :
        : "memory"
    );
}

// ==================== INTERRUPT COUNTERS ====================
volatile unsigned long long pit_counter = 0;
volatile unsigned long long kbd_counter = 0;
volatile unsigned long long ide_irq_counter = 0;

unsigned long long interrupts_get_pit_count(void) { return pit_counter; }
unsigned long long interrupts_get_kbd_count(void) { return kbd_counter; }
unsigned long long interrupts_get_ide_count(void) { return ide_irq_counter; }

__attribute__((used)) int keyboard_handler(void) {
    kbd_counter++;
    keyboard_irq_handler();

    if (g_lapic_base) {
        g_lapic_base[LAPIC_EOI / 4] = 0;
    }

    if (keyboard_has_char()) {
        sched_unblock_input();
        return 1;
    }
    return 0;
}

__attribute__((naked)) static void asm_keyboard_stub(void) {
    __asm__ volatile (
        "pushq %rax\n pushq %rbx\n pushq %rcx\n pushq %rdx\n"
        "pushq %rsi\n pushq %rdi\n pushq %r8\n pushq %r9\n"
        "pushq %r10\n pushq %r11\n cld\n"
        "call keyboard_handler\n"
        "testl %eax, %eax\n"
        "popq %r11\n popq %r10\n popq %r9\n popq %r8\n"
        "popq %rdi\n popq %rsi\n popq %rdx\n popq %rcx\n"
        "popq %rbx\n popq %rax\n"
        "jnz 1f\n"
        "iretq\n"
        "1:\n"
        "jmp asm_schedule_stub\n"
    );
}

__attribute__((used)) void ide_handler(void) {
    ide_irq_counter++;
    (void)inb(0x1F7);
    if (g_lapic_base) {
        g_lapic_base[LAPIC_EOI / 4] = 0;
    }
}

__attribute__((used)) int xhci_irq_entry(void) {
    xhci_irq_handler();
    if (g_lapic_base) {
        g_lapic_base[LAPIC_EOI / 4] = 0;
    }
    if (xhci_mouse_has_event()) {
        usb_mouse_state_t st;
        xhci_mouse_get_state(&st);
        mouse_cursor_update(st.x, st.y, st.buttons);
        sched_unblock_input();
        return 1;
    }
    return 0;
}

__attribute__((naked)) void asm_xhci_stub(void) {
    __asm__ volatile (
        "pushq %rax\n pushq %rbx\n pushq %rcx\n pushq %rdx\n"
        "pushq %rsi\n pushq %rdi\n pushq %r8\n pushq %r9\n"
        "pushq %r10\n pushq %r11\n cld\n"
        "call xhci_irq_entry\n"
        "testl %eax, %eax\n"
        "popq %r11\n popq %r10\n popq %r9\n popq %r8\n"
        "popq %rdi\n popq %rsi\n popq %rdx\n popq %rcx\n"
        "popq %rbx\n popq %rax\n"
        "jnz 1f\n"
        "iretq\n"
        "1:\n"
        "jmp asm_schedule_stub\n"
    );
}

// ==================== ASSEMBLY STUBS ====================
#define ISR_STUB(name) \
__attribute__((naked)) static void name(void) { \
    __asm__ volatile ( \
        "pushq %rax\n pushq %rbx\n pushq %rcx\n pushq %rdx\n" \
        "pushq %rsi\n pushq %rdi\n pushq %r8\n pushq %r9\n" \
        "pushq %r10\n pushq %r11\n cld\n" \
        "call " #name "_c\n" \
        "popq %r11\n popq %r10\n popq %r9\n popq %r8\n" \
        "popq %rdi\n popq %rsi\n popq %rdx\n popq %rcx\n" \
        "popq %rbx\n popq %rax\n iretq\n" \
    ); \
}

__attribute__((used)) int apic_timer_handler(void) {
    pit_counter++;
    if (g_lapic_base) g_lapic_base[LAPIC_EOI / 4] = 0;

    /* Подстраховка: если событие мыши застряло в xHCI Event Ring,
       вычитываем его по таймеру 100 Гц и сразу двигаем курсор */
    if (xhci_has_mouse()) {
        xhci_irq_handler();
        if (xhci_mouse_has_event()) {
            usb_mouse_state_t st;
            xhci_mouse_get_state(&st);
            mouse_cursor_update(st.x, st.y, st.buttons);
            sched_unblock_input();
        }
    }

    extern void log_autosave_tick(void);
    if ((pit_counter % 100) == 0) {
        log_autosave_tick();
    }

    return sched_tick();
}

__attribute__((naked)) static void asm_timer_stub(void) {
    __asm__ volatile (
        "pushq %rax\n pushq %rbx\n pushq %rcx\n pushq %rdx\n"
        "pushq %rsi\n pushq %rdi\n pushq %r8\n pushq %r9\n"
        "pushq %r10\n pushq %r11\n cld\n"
        "call apic_timer_handler\n"
        "testl %eax, %eax\n"
        "popq %r11\n popq %r10\n popq %r9\n popq %r8\n"
        "popq %rdi\n popq %rsi\n popq %rdx\n popq %rcx\n"
        "popq %rbx\n popq %rax\n"
        "jnz 1f\n"
        "iretq\n"
        "1:\n"
        "jmp asm_schedule_stub\n"
    );
}

__attribute__((naked)) static void asm_ide_stub(void) {
    __asm__ volatile (
        "pushq %rax\n pushq %rbx\n pushq %rcx\n pushq %rdx\n"
        "pushq %rsi\n pushq %rdi\n pushq %r8\n pushq %r9\n"
        "pushq %r10\n pushq %r11\n cld\n"
        "call ide_handler\n"
        "popq %r11\n popq %r10\n popq %r9\n popq %r8\n"
        "popq %rdi\n popq %rsi\n popq %rdx\n popq %rcx\n"
        "popq %rbx\n popq %rax\n iretq\n"
    );
}

static void idt_set_gate(int vector, unsigned long long handler, unsigned char type_attr) {
    idt[vector].offset_low = handler & 0xFFFF;
    idt[vector].selector = 0x08;
    idt[vector].ist = 0;
    idt[vector].type_attr = type_attr;
    idt[vector].offset_mid = (handler >> 16) & 0xFFFF;
    idt[vector].offset_high = (handler >> 32) & 0xFFFFFFFF;
    idt[vector].reserved = 0;
}

// ==================== APIC AUTO-DETECTION ====================
// Получить физический адрес LAPIC через MSR IA32_APIC_BASE
static unsigned int apic_get_base_phys(void) {
    unsigned long long apic_base = rdmsr(MSR_APIC_BASE);
    // Биты 12..35 содержат базовый физический адрес
    unsigned int phys = (unsigned int)(apic_base & 0xFFFFFFFFFFFFF000ULL);
    
    // Если APIC не включён — включаем
    if (!(apic_base & APIC_BASE_ENABLE)) {
        apic_base |= APIC_BASE_ENABLE;
        wrmsr(MSR_APIC_BASE, apic_base);
        uart_write_string("APIC enabled via MSR\n");
    }
    
    return phys;
}

// Инициализация LAPIC
static void lapic_init(void) {
    g_lapic_phys = apic_get_base_phys();
    
    uart_write_string("LAPIC phys=0x");
    uart_write_hex(g_lapic_phys);
    uart_write_string("\n");
    
    // Мапим LAPIC MMIO страницу (обычно 4KB) как NOCACHE
    paging_map_4k((u64)g_lapic_phys, (u64)g_lapic_phys,
                  PTE_PRESENT | PTE_WRITABLE | PTE_NOCACHE);
    
    g_lapic_base = (volatile unsigned int*)(unsigned long long)g_lapic_phys;
    
    // Читаем APIC ID
    unsigned int apic_id = g_lapic_base[LAPIC_ID / 4] >> 24;
    uart_write_string("APIC ID=");
    uart_write_dec(apic_id);
    uart_write_string("\n");
    
    // SVR: разрешаем APIC, вектор 0xFF
    unsigned int svr = g_lapic_base[LAPIC_SVR / 4];
    svr |= 0x100;  // Enable APIC
    svr |= 0xFF;   // Spurious vector
    g_lapic_base[LAPIC_SVR / 4] = svr;
    
    // TPR = 0 (принимаем все прерывания)
    g_lapic_base[LAPIC_TPR / 4] = 0;
    
    uart_write_string("LAPIC initialized\n");
}

// ==================== APIC TIMER ====================
// Калибровка и настройка APIC таймера
static void apic_timer_init(unsigned int hz) {
    // Делитель 16
    g_lapic_base[LAPIC_TIMER_DIV / 4] = 0x03;
    
    // Настраиваем LVT Timer: периодический режим, вектор 0x20
    g_lapic_base[LAPIC_LVT_TIMER / 4] = 0x20000 | 0x20;  // Periodic, vector 0x20
    
    // Калибровка через PIT (грубая, но работает)
    // Используем PIT для измерения за 10ms
    outb(0x43, 0x30);  // Channel 0, one-shot, mode 0
    outb(0x40, 0xFF);
    outb(0x40, 0xFF);
    
    // Устанавливаем APIC timer в максимальное значение
    g_lapic_base[LAPIC_TIMER_INIT / 4] = 0xFFFFFFFF;
    
    // Ждём ~10ms через PIT
    // Простой цикл ожидания (грубая калибровка)
    for (volatile int i = 0; i < 1000000; i++) __asm__ volatile ("pause");
    
    // Читаем сколько отсчитал APIC timer
    unsigned int elapsed = 0xFFFFFFFF - g_lapic_base[LAPIC_TIMER_CUR / 4];
    
    // Вычисляем значение для нужной частоты
    // elapsed за ~10ms, нужно для 1/hz секунды
    // ticks_per_sec = elapsed * 100
    // reload = ticks_per_sec / hz
    unsigned int reload = (elapsed * 100) / hz;
    if (reload < 1000) reload = 1000;
    
    g_lapic_base[LAPIC_TIMER_INIT / 4] = reload;
    
    uart_write_string("APIC Timer: reload=");
    uart_write_dec(reload);
    uart_write_string(" (approx ");
    uart_write_dec(hz);
    uart_write_string(" Hz)\n");
}

// ==================== PIC DISABLE ====================
// Полное отключение PIC: маскируем все линии
static void pic_disable(void) {
    // Маскируем все прерывания на master
    outb(0x21, 0xFF);
    // Маскируем все на slave
    outb(0xA1, 0xFF);
    uart_write_string("PIC disabled (all masked)\n");
}

// ==================== PUBLIC FUNCTIONS ====================
void interrupts_enable(void) { __asm__ volatile ("sti"); }
void interrupts_disable(void) { __asm__ volatile ("cli"); }
void interrupts_wait(void) { __asm__ volatile ("hlt"); }

void pic_send_eoi(unsigned char vector) {
    // Заглушка: APIC использует прямой EOI через LAPIC
    (void)vector;
}

// Обновлённый C-обработчик исключений
__attribute__((used)) void exception_handler_c(u64 vector, u64 err_code, u64 rip, u64 cs) {
    u64 cr2 = 0;
    __asm__ volatile ("mov %%cr2, %0" : "=r"(cr2));

    uart_write_string("\n[EXCEPTION] vec=");
    uart_write_dec(vector);
    uart_write_string(" err=0x");
    uart_write_hex(err_code);
    uart_write_string(" RIP=0x");
    uart_write_hex(rip);
    uart_write_string(" CS=0x");
    uart_write_hex(cs);
    if (vector == 14) {
        uart_write_string(" CR2=0x");
        uart_write_hex(cr2);
    }
    uart_write_string("\n");

    if ((cs & 3) == 3) {
        task_t* cur = sched_current();
        if (cur) {
            user_vma_cleanup_task(cur->id);
        }
        __asm__ volatile ("sti");
        sched_handle_user_crash();
    }

    // Если упало само ядро — останов
    uart_write_string("[PANIC] Kernel exception!\n");
    for (;;) __asm__ volatile ("hlt");
}

// В начало interrupts.c (рядом с extern) добавьте:
extern void mouse_cursor_show(void); // или сброс скрытия курсора при закрытии WM

#define EXC_NOERR_STUB(vec) \
__attribute__((naked)) static void asm_exc_##vec(void) { \
    __asm__ volatile ( \
        "movq (%rsp), %rdx\n\t"    /* arg3: RIP */ \
        "movq 8(%rsp), %rcx\n\t"   /* arg4: CS */ \
        "xorq %rsi, %rsi\n\t"      /* arg2: err_code = 0 */ \
        "movq $" #vec ", %rdi\n\t" /* arg1: vector */ \
        "subq $8, %rsp\n\t"        /* защита кадра на стеке */ \
        "andq $-16, %rsp\n\t"      /* выравнивание по 16 байт */ \
        "cld\n\t" \
        "call exception_handler_c\n\t" \
    ); \
}

#define EXC_ERR_STUB(vec) \
__attribute__((naked)) static void asm_exc_##vec(void) { \
    __asm__ volatile ( \
        "movq (%rsp), %rsi\n\t"    /* arg2: err_code */ \
        "movq 8(%rsp), %rdx\n\t"   /* arg3: RIP */ \
        "movq 16(%rsp), %rcx\n\t"  /* arg4: CS */ \
        "movq $" #vec ", %rdi\n\t" /* arg1: vector */ \
        "subq $8, %rsp\n\t"        /* защита кадра на стеке */ \
        "andq $-16, %rsp\n\t"      /* выравнивание по 16 байт */ \
        "cld\n\t" \
        "call exception_handler_c\n\t" \
    ); \
}

EXC_NOERR_STUB(0)   // #DE Divide Error
EXC_NOERR_STUB(1)   // #DB Debug
EXC_NOERR_STUB(3)   // #BP Breakpoint
EXC_NOERR_STUB(4)   // #OF Overflow
EXC_NOERR_STUB(5)   // #BR BOUND Range Exceeded
EXC_NOERR_STUB(6)   // #UD Invalid Opcode (например, ud2)
EXC_NOERR_STUB(7)   // #NM Device Not Available
EXC_ERR_STUB(8)     // #DF Double Fault
EXC_ERR_STUB(10)    // #TS Invalid TSS
EXC_ERR_STUB(11)    // #NP Segment Not Present
EXC_ERR_STUB(12)    // #SS Stack-Segment Fault
EXC_ERR_STUB(13)    // #GP General Protection
EXC_ERR_STUB(14)    // #PF Page Fault
EXC_NOERR_STUB(16)  // #MF x87 FPU Error
EXC_ERR_STUB(17)    // #AC Alignment Check
EXC_NOERR_STUB(18)  // #MC Machine Check
EXC_NOERR_STUB(19)  // #XM SIMD Floating-Point

__attribute__((naked)) static void asm_pf_stub(void) {
    __asm__ volatile (
        // На стеке уже лежит error_code, выше него: RIP, CS, RFLAGS, RSP, SS
        "movq 0(%rsp), %rsi\n"   // arg2: err_code
        "movq 8(%rsp), %rdx\n"   // arg3: rip
        "movq 16(%rsp), %rcx\n"  // arg4: cs
        "movq $14, %rdi\n"       // arg1: vector = 14 (#PF)
        "addq $8, %rsp\n"        // убираем error_code со стека
        "cld\n"
        "call exception_handler_c\n"
    );
}

__attribute__((naked)) static void asm_gp_stub(void) {
    __asm__ volatile (
        "movq 0(%rsp), %rsi\n"   // err_code
        "movq 8(%rsp), %rdx\n"   // rip
        "movq 16(%rsp), %rcx\n"  // cs
        "movq $13, %rdi\n"       // vector = 13 (#GP)
        "addq $8, %rsp\n"
        "cld\n"
        "call exception_handler_c\n"
    );
}

// ==================== IDT INIT ====================
static void idt_init(void) {
    uart_write_string("Initializing IDT...\n");
    
    for (int i = 0; i < 256; i++) {
        idt_set_gate(i, 0, 0);
    }
    
    unsigned char ring0_gate = 0x8E;
    unsigned char ring3_gate = 0xEE;
    
    // APIC Timer на векторе 0x20
    idt_set_gate(0x20, (unsigned long long)asm_timer_stub, ring0_gate);
    // Keyboard на векторе 0x21
    idt_set_gate(0x21, (unsigned long long)asm_keyboard_stub, ring3_gate);
    // IDE на векторе 0x2E
    idt_set_gate(0x2E, (unsigned long long)asm_ide_stub, ring0_gate);

    idt_set_gate(0x30, (unsigned long long)asm_schedule_stub, ring0_gate);
    
    idt_set_gate(0x40, (u64)(uptr)asm_xhci_stub, 0x8E);
    idt_set_gate(0,  (unsigned long long)asm_exc_0,  ring0_gate);
    idt_set_gate(1,  (unsigned long long)asm_exc_1,  ring0_gate);
    idt_set_gate(3,  (unsigned long long)asm_exc_3,  ring3_gate);
    idt_set_gate(4,  (unsigned long long)asm_exc_4,  ring0_gate);
    idt_set_gate(5,  (unsigned long long)asm_exc_5,  ring0_gate);
    idt_set_gate(6,  (unsigned long long)asm_exc_6,  ring0_gate);
    idt_set_gate(7,  (unsigned long long)asm_exc_7,  ring0_gate);
    idt_set_gate(8,  (unsigned long long)asm_exc_8,  ring0_gate);
    idt_set_gate(10, (unsigned long long)asm_exc_10, ring0_gate);
    idt_set_gate(11, (unsigned long long)asm_exc_11, ring0_gate);
    idt_set_gate(12, (unsigned long long)asm_exc_12, ring0_gate);
    idt_set_gate(13, (unsigned long long)asm_exc_13, ring0_gate);
    idt_set_gate(14, (unsigned long long)asm_exc_14, ring0_gate);
    idt_set_gate(16, (unsigned long long)asm_exc_16, ring0_gate);
    idt_set_gate(17, (unsigned long long)asm_exc_17, ring0_gate);
    idt_set_gate(18, (unsigned long long)asm_exc_18, ring0_gate);
    idt_set_gate(19, (unsigned long long)asm_exc_19, ring0_gate);
    
    idt_ptr_t idt_ptr = { sizeof(idt) - 1, (unsigned long long)idt };
    __asm__ volatile ("lidt %0" : : "m"(idt_ptr));
    uart_write_string("IDT loaded\n");
}

// ==================== IOAPIC ====================
// Регистры IOAPIC (indirect access через IOREGSEL/IOWIN)
#define IOAPIC_IOREGSEL  0x00
#define IOAPIC_IOWIN     0x10

// Внутренние регистры IOAPIC
#define IOAPIC_ID        0x00
#define IOAPIC_VER       0x01
#define IOAPIC_ARB       0x02
#define IOAPIC_REDTBL    0x10  // + 2*n для n-й записи (low)
                               // + 2*n+1 = high

// Максимальное число redirection entries
#define IOAPIC_MAX_REDIR 24

// Состояние IOAPIC
static volatile unsigned int* g_ioapic_base = 0;
static unsigned int g_ioapic_phys = 0;
static unsigned int g_ioapic_gsi_base = 0;
static unsigned int g_ioapic_redir_count = 0;

// Опциональный физический адрес MADT, заданный извне
static u64 g_madt_phys = 0;

void interrupts_set_madt(unsigned long long madt_phys) {
    g_madt_phys = madt_phys;
}

static inline unsigned int ioapic_read(unsigned int reg) {
    g_ioapic_base[IOAPIC_IOREGSEL / 4] = reg;
    // memory barrier, чтобы запись точно дошла до MMIO
    __asm__ volatile ("mfence" ::: "memory");
    return g_ioapic_base[IOAPIC_IOWIN / 4];
}

static inline void ioapic_write(unsigned int reg, unsigned int val) {
    g_ioapic_base[IOAPIC_IOREGSEL / 4] = reg;
    __asm__ volatile ("mfence" ::: "memory");
    g_ioapic_base[IOAPIC_IOWIN / 4] = val;
    __asm__ volatile ("mfence" ::: "memory");
}

// Простая функция memcmp для GUIDов / сигнатур
static int mem_eq(const unsigned char* a, const unsigned char* b, int n) {
    for (int i = 0; i < n; i++) if (a[i] != b[i]) return 0;
    return 1;
}

// Найти IOAPIC через ACPI MADT.
// Структура MADT:
//   offset 0:  "APIC"  (4 байта)
//   offset 4:  length  (u32)
//   offset 36: Local APIC address (u32)
//   offset 40: flags (u32)
//   offset 44: список записей (variable-length)
//
// Запись типа 1 (IOAPIC):
//   byte 0: type = 1
//   byte 1: length = 12
//   byte 2: IOAPIC ID
//   byte 3: reserved
//   bytes 4..7:  IOAPIC physical address (u32)
//   bytes 8..11: Global System Interrupt base (u32)
static int ioapic_find_in_madt(u64 madt_phys,
                               unsigned int* out_phys,
                               unsigned int* out_gsi_base)
{
    if (!madt_phys) return -1;
    const unsigned char* madt = (const unsigned char*)(uptr)madt_phys;

    // Проверка сигнатуры "APIC"
    if (!(madt[0]=='A' && madt[1]=='P' && madt[2]=='I' && madt[3]=='C'))
        return -1;

    unsigned int length = *(const unsigned int*)(madt + 4);
    if (length < 44 || length > 1024 * 1024) return -1;

    unsigned int off = 44;
    while (off + 2 <= length) {
        unsigned char type = madt[off];
        unsigned char len  = madt[off + 1];
        if (len < 2 || off + len > length) break;

        if (type == 1 && len >= 12) {
            *out_phys     = *(const unsigned int*)(madt + off + 4);
            *out_gsi_base = *(const unsigned int*)(madt + off + 8);
            uart_write_string("[ioapic] found in MADT: phys=0x");
            uart_write_hex(*out_phys);
            uart_write_string(" gsi_base=");
            uart_write_dec(*out_gsi_base);
            uart_write_string("\n");
            return 0;
        }
        off += len;
    }
    return -1;
}

// Прочитать версию IOAPIC и число redirection entries
static void ioapic_probe(void) {
    unsigned int ver = ioapic_read(IOAPIC_VER);
    // биты 16..23 — Max Redirection Entry (число записей = bits + 1)
    unsigned int max_redir = (ver >> 16) & 0xFF;
    g_ioapic_redir_count = max_redir + 1;
    if (g_ioapic_redir_count > IOAPIC_MAX_REDIR)
        g_ioapic_redir_count = IOAPIC_MAX_REDIR;

    uart_write_string("[ioapic] version=0x");
    uart_write_hex(ver & 0xFF);
    uart_write_string(" max_redir=");
    uart_write_dec(g_ioapic_redir_count);
    uart_write_string("\n");

    unsigned int id = ioapic_read(IOAPIC_ID) >> 24;
    uart_write_string("[ioapic] id=");
    uart_write_dec(id);
    uart_write_string(" gsi_base=");
    uart_write_dec(g_ioapic_gsi_base);
    uart_write_string("\n");
}

// Установить одну redirection entry.
//   irq      — IRQ-номер (0..15 legacy или GSI)
//   vector   — вектор IDT
//   dest_apic— APIC ID получателя (0 = BSP)
//   masked   — 1 = замаскировать, 0 = размаскировать
//   trigger  — 0 = edge, 1 = level
//   polarity — 0 = active high, 1 = active low
//
// Формат redirection entry (64 бита):
//   bits 0..7:    vector
//   bits 8..10:   delivery mode (000 = fixed)
//   bit 11:       destination mode (0 = physical)
//   bit 12:       delivery status (ro)
//   bit 13:       pin polarity (0 = high, 1 = low)
//   bit 14:       remote IRR (ro)
//   bit 15:       trigger mode (0 = edge, 1 = level)
//   bit 16:       mask (1 = masked)
//   bits 17..55:  reserved
//   bits 56..63:  destination APIC ID
static void ioapic_set_redir(unsigned int irq, unsigned char vector,
                             unsigned char dest_apic, int masked,
                             int trigger, int polarity)
{
    if (irq >= g_ioapic_redir_count) {
        uart_write_string("[ioapic] irq out of range: ");
        uart_write_dec(irq);
        uart_write_string("\n");
        return;
    }

    unsigned int low = 0;
    low |= vector & 0xFF;                  // vector
    low |= (0 << 8);                       // fixed delivery
    low |= (0 << 11);                      // physical dest
    low |= ((polarity & 1) << 13);         // polarity
    low |= ((trigger  & 1) << 15);         // trigger mode
    low |= ((masked   & 1) << 16);         // mask

    unsigned int high = ((unsigned int)dest_apic) << 24;  // bits 56..63

    unsigned int reg = IOAPIC_REDTBL + irq * 2;
    ioapic_write(reg,     low);
    ioapic_write(reg + 1, high);
}

// Маскировать все записи
static void ioapic_mask_all(void) {
    for (unsigned int i = 0; i < g_ioapic_redir_count; i++) {
        unsigned int reg = IOAPIC_REDTBL + i * 2;
        unsigned int low = ioapic_read(reg);
        low |= (1u << 16);  // mask
        ioapic_write(reg, low);
    }
    uart_write_string("[ioapic] all redirections masked\n");
}

// Инициализация IOAPIC.
static void ioapic_init(void) {
    unsigned int phys = 0;
    unsigned int gsi_base = 0;

    // Пытаемся найти через MADT, если задан
    if (ioapic_find_in_madt(g_madt_phys, &phys, &gsi_base) != 0) {
        // Fallback — стандартный адрес
        phys = 0xFEC00000;
        gsi_base = 0;
        uart_write_string("[ioapic] MADT not available, using fallback 0xFEC00000\n");
    }

    g_ioapic_phys = phys;
    g_ioapic_gsi_base = gsi_base;

    // Мапим MMIO страницу IOAPIC
    paging_map_4k((u64)phys, (u64)phys, PTE_PRESENT | PTE_WRITABLE | PTE_NOCACHE);
    g_ioapic_base = (volatile unsigned int*)(uptr)phys;

    ioapic_probe();
    ioapic_mask_all();
}

// Размаскировать один IRQ и направить его на LAPIC BSP.
// Legacy IRQ: trigger=edge, polarity=high (для ISA обычно так).
static void ioapic_unmask_irq(unsigned char irq, unsigned char vector) {
    // Проверяем, что irq >= gsi_base (иначе его нет на этом IOAPIC)
    if (irq < g_ioapic_gsi_base) {
        uart_write_string("[ioapic] irq below gsi_base, skipped\n");
        return;
    }
    unsigned int idx = irq - g_ioapic_gsi_base;
    ioapic_set_redir(idx, vector, 0 /* BSP */, 0 /* unmasked */,
                     0 /* edge */, 0 /* active high */);

    uart_write_string("[ioapic] unmasked irq=");
    uart_write_dec(irq);
    uart_write_string(" -> vector=0x");
    uart_write_hex(vector);
    uart_write_string("\n");
}

void ioapic_dump(void) {
    if (!g_ioapic_base) {
        uart_write_string("[ioapic] not initialized\n");
        return;
    }
    uart_write_string("=== ioapic dump ===\n");
    uart_write_string("phys=0x");
    uart_write_hex(g_ioapic_phys);
    uart_write_string(" gsi_base=");
    uart_write_dec(g_ioapic_gsi_base);
    uart_write_string(" redir_count=");
    uart_write_dec(g_ioapic_redir_count);
    uart_write_string("\n");

    for (unsigned int i = 0; i < g_ioapic_redir_count; i++) {
        unsigned int reg = IOAPIC_REDTBL + i * 2;
        unsigned int low  = ioapic_read(reg);
        unsigned int high = ioapic_read(reg + 1);

        // Печатаем только размаскированные
        if (low & (1u << 16)) continue;

        uart_write_string("  irq=");
        uart_write_dec(g_ioapic_gsi_base + i);
        uart_write_string(" vec=0x");
        uart_write_hex(low & 0xFF);
        uart_write_string(" dest=");
        uart_write_dec(high >> 24);
        uart_write_string("\n");
    }
    uart_write_string("=== end ioapic ===\n");
}

void interrupts_init(void) {
    interrupts_disable();
    
    // 1. Отключаем PIC (чтобы legacy IRQ не приходили через него)
    pic_disable();
    
    // 2. GDT — до IDT и до LAPIC, чтобы корректно грузить сегменты
    gdt_init();

    tss_init();
    
    // 3. IDT — до LAPIC, чтобы вектор 0x21 уже был готов
    idt_init();

    syscall_init();
    
    // 4. LAPIC (автоопределение адреса через MSR)
    lapic_init();
    
    // 5. IOAPIC (автоопределение через MADT или fallback 0xFEC00000)
    ioapic_init();
    
    // 6. Разрешаем legacy IRQ через IOAPIC.
    //    IRQ1 (PS/2 keyboard) → vector 0x21.
    //    Для ISA-устройств: edge, active high.
    ioapic_unmask_irq(1, 0x21);   // Keyboard
    
    // Опционально: IDE (IRQ14) — если нужно
    // ioapic_unmask_irq(14, 0x2E);
    
    // 7. Настраиваем APIC таймер на 100 Hz
    apic_timer_init(100);
    
    uart_write_string("Interrupt subsystem initialized (APIC+IOAPIC mode)\n");
}

// Добавить в interrupts.c:
void interrupts_register_irq(u8 vector, void (*handler_stub)(void)) {
    idt_set_gate(vector, (unsigned long long)(uptr)handler_stub, 0x8E);
}