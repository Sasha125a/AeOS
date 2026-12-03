// sched.h — Вытесняющая многозадачность (Ring 0 + Ring 3 + приоритеты)
#ifndef SCHED_H
#define SCHED_H

#include "boot_info.h"

#define SCHED_MAX_TASKS      32
#define SCHED_QUANTUM_TICKS  1
#define SCHED_KSTACK_SIZE    (16*1024)
#define SCHED_FPU_SIZE       512     /* fxsave/fxrstor */

void sched_block_usb(void);
void sched_unblock_usb(void);

typedef enum {
    PRIO_IDLE     = 0,
    PRIO_NORMAL   = 1,
    PRIO_HIGH     = 2,
    PRIO_REALTIME = 3
} task_prio_t;

/* Полный контекст задачи.
   Порядок должен совпадать с push в asm_schedule_stub. */
typedef struct {
    u64 r15, r14, r13, r12, r11, r10, r9, r8;
    u64 rbp, rdi, rsi, rdx, rcx, rbx, rax;
    u64 rip, cs, rflags, rsp, ss;
} __attribute__((packed)) task_ctx_t;

typedef enum {
    TASK_UNUSED = 0,
    TASK_READY,
    TASK_RUNNING,
    TASK_BLOCKED,
    TASK_SLEEPING,
    TASK_BLOCKED_USB,
    TASK_ZOMBIE,
    TASK_CRASHED_RESTART
} task_state_t;

typedef struct {
    task_state_t state;
    u32          id;
    u32          quantum;
    u32          is_user;      /* 1 = Ring 3, 0 = Ring 0 (kernel thread) */
    int          priority;     /* task_prio_t */
    u64          cr3;          /* Физический адрес PML4 задачи */
    u64          kstack_top;   /* верх стека ядра (для TSS.RSP0) */
    task_ctx_t   ctx;          /* сохранённый контекст (живёт на стеке ядра) */
    u8           fpu[SCHED_FPU_SIZE] __attribute__((aligned(16)));
    char         name[32];
    char         exec_path[256]; /* Полный путь / имя файла для перезапуска */
    int          auto_restart;   /* 1 = перезапустить с диска при исключении */
    int          fs_index;       /* Индекс раздела VFS, откуда запущена */
    void         (*entry)(void*);
    void*        arg;

    /* Физические блоки, выделенные под задачу (для освобождения) */
    u64 user_phys_base;    /* базовый физический адрес сегментов ELF */
    u64 user_phys_pages;   /* число страниц сегментов ELF */
    u64 user_stack_phys;   /* базовый физический адрес стека пользователя */
    u64 user_stack_pages;  /* число страниц стека пользователя */
    u64 kstack_phys;       /* базовый физический адрес стека ядра */
    u64 kstack_pages;      /* число страниц стека ядра */
    u64 wake_tick;
    int cpu_affinity; /* -1 = любое ядро, 0 = только BSP, 1 = только AP */
} task_t;

/* Новые прототипы функций в sched.h: */
void sched_set_current_exec_info(const char* path, int fs_index);
void sched_set_auto_restart(int enable);
void sched_handle_user_crash(void) __attribute__((noreturn));
void sched_process_restarts(void);

/* Создать user-задачу (базовая версия — без явных физических блоков).
   Используется, если вызывающий код не хочет управлять освобождением. */
int sched_create_user_task(const char* name, u64 entry, u64 user_stack, u64 arg, u64 cr3);

/* Создать user-задачу с явным указанием физических блоков для последующего
   освобождения в sched_reap_zombies(). */
int sched_create_user_task_ex(const char* name, u64 entry, u64 user_stack, u64 arg,
                              u64 cr3,
                              u64 user_phys_base, u64 user_phys_pages,
                              u64 user_stack_phys, u64 user_stack_pages);

/* Инициализация планировщика. Вызывать после interrupts_init(),
   но до interrupts_enable(). */
void sched_init(void);

/* Создать kernel thread (Ring 0). Возвращает tid или -1. */
int  sched_create_kernel_thread(const char* name, void (*entry)(void*), void* arg);

/* Завершить текущую задачу. Не возвращается. */
void sched_exit(int code) __attribute__((noreturn));

/* Добровольно отдать CPU (yield). */
void sched_yield(void);
void sched_wakeup_input(void);

int sched_tick(void);

/* Текущая задача. */
task_t* sched_current(void);

/* Количество живых задач. */
int sched_task_count(void);

/* Точка входа для возврата в user — используется из asm (общий стаб). */
void sched_start_first(void) __attribute__((noreturn));

void sched_on_kbd_irq(void);

/* ---------- Приоритеты и блокировка ---------- */
void sched_set_priority(int tid, int priority);

/* Переводит текущую задачу в сон (TASK_BLOCKED) и сразу отдаёт CPU другим. */
void sched_block_current(void);

/* Будит все высокоприоритетные user-задачи, ждущие ввод. */
void sched_unblock_input(void);

int sched_unblock(u32 tid);
int sched_unblock_now(u32 tid);

/* Освобождает ресурсы всех зомби-задач (кроме текущей).
   Вызывать ТОЛЬКО после переключения контекста или из idle-цикла. */
void sched_reap_zombies(void);

/* Очистка динамической памяти (SYS_MMAP) задачи (реализована в interrupts.c) */
void user_vma_cleanup_task(u32 tid);

/* Новые прототипы функций в sched.h: */
void sched_set_last_user_exec_info(const char* path, int fs_index);
void sched_set_auto_restart(int enable);
void sched_handle_user_crash(void) __attribute__((noreturn));
void sched_process_restarts(void);

void sched_sleep_ms(u64 ms);
void sched_check_sleepers(u64 current_tick);

#endif /* SCHED_H */