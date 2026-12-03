// sched.c — Вытесняющая многозадачность (RR + APIC timer + приоритеты)
#include "sched.h"
#include "interrupts.h"
#include "paging.h"
#include "uart.h"
#include "vfs.h"
#include "elf.h"

static volatile int g_sched_next_override = -1;

extern unsigned long long tss_get_rsp0(void);
extern void tss_set_rsp0(unsigned long long rsp0);

/* Точки входа, определённые в asm ниже */
extern void asm_schedule_stub(void);

static task_t g_tasks[SCHED_MAX_TASKS];
static int    g_current = -1;
static u32    g_next_id = 1;

/* ---------- Вспомогательное ---------- */
static void mem_zero(void* p, u64 n) {
    u8* b = (u8*)p;
    for (u64 i = 0; i < n; i++) b[i] = 0;
}

static int find_free_slot(void) {
    for (int i = 0; i < SCHED_MAX_TASKS; i++)
        if (g_tasks[i].state == TASK_UNUSED) return i;
    return -1;
}

/* ---------- Создание kernel thread ---------- */
int sched_create_kernel_thread(const char* name, void (*entry)(void*), void* arg)
{
    int slot = find_free_slot();
    if (slot < 0) return -1;

    task_t* t = &g_tasks[slot];
    mem_zero(t, sizeof(*t));
    t->state = TASK_READY;
    t->id    = g_next_id++;
    t->is_user = 0;
    t->cr3 = paging_get_cr3();
    t->priority = PRIO_NORMAL;
    t->entry = entry;
    t->arg   = arg;
    t->quantum = SCHED_QUANTUM_TICKS;
    for (int i = 0; name[i] && i < 31; i++) t->name[i] = name[i];

    /* Стек ядра */
    u64 kstack_pages = SCHED_KSTACK_SIZE / 4096;
    u8* kstack = (u8*)paging_alloc_kernel_page(kstack_pages);
    if (!kstack) return -1;
    t->kstack_top = (u64)(uptr)(kstack + SCHED_KSTACK_SIZE);
    t->kstack_phys = (u64)(uptr)kstack;
    t->kstack_pages = kstack_pages;
    mem_zero(kstack, SCHED_KSTACK_SIZE);

    /* Начальный контекст: как будто задача была вытеснена в entry.
       Для Ring 0 CS=0x08, SS=0x10, RFLAGS=0x202 (IF=1).
       Кладём контекст на стек ядра сверху, чтобы pop в стабе его достал. */
    u64 sp = t->kstack_top;
    sp -= sizeof(task_ctx_t);
    task_ctx_t* c = (task_ctx_t*)sp;
    mem_zero(c, sizeof(*c));
    c->rip    = (u64)(uptr)entry;
    c->cs     = 0x08;
    c->rflags = 0x202;
    c->rsp    = t->kstack_top;   /* kernel thread использует свой же стек */
    c->ss     = 0x10;
    c->rdi    = (u64)(uptr)arg;

    t->ctx = *c;

    uart_write_string("[sched] created kernel thread '");
    uart_write_string(t->name);
    uart_write_string("' tid=");
    uart_write_dec(t->id);
    uart_write_string(" prio=");
    uart_write_dec(t->priority);
    uart_write_string("\n");
    return t->id;
}

/* ---------- Создание user task (базовая версия) ---------- */
int sched_create_user_task(const char* name, u64 entry, u64 user_stack, u64 arg, u64 cr3)
{
    return sched_create_user_task_ex(name, entry, user_stack, arg, cr3,
                                     0, 0, 0, 0);
}

/* ---------- Создание user task с физическими блоками ---------- */
int sched_create_user_task_ex(const char* name, u64 entry, u64 user_stack, u64 arg,
                              u64 cr3,
                              u64 user_phys_base, u64 user_phys_pages,
                              u64 user_stack_phys, u64 user_stack_pages)
{
    int slot = find_free_slot();
    if (slot < 0) return -1;

    task_t* t = &g_tasks[slot];
    mem_zero(t, sizeof(*t));
    t->state = TASK_READY;
    t->id    = g_next_id++;
    t->is_user = 1;
    t->cr3 = cr3 ? cr3 : paging_get_cr3();
    t->priority = PRIO_HIGH;
    t->quantum = SCHED_QUANTUM_TICKS;
    t->cpu_affinity = 0; /* Все пользовательские программы по умолчанию на CPU 0 */
    for (int i = 0; name[i] && i < 31; i++) t->name[i] = name[i];

    /* Запоминаем физические блоки для последующего освобождения */
    t->user_phys_base   = user_phys_base;
    t->user_phys_pages  = user_phys_pages;
    t->user_stack_phys  = user_stack_phys;
    t->user_stack_pages = user_stack_pages;

    /* Стек ядра для перехода Ring3 → Ring0 (syscall/int) */
    u64 kstack_pages = SCHED_KSTACK_SIZE / 4096;
    u8* kstack = (u8*)paging_alloc_kernel_page(kstack_pages);
    if (!kstack) return -1;
    t->kstack_top  = (u64)(uptr)(kstack + SCHED_KSTACK_SIZE);
    t->kstack_phys = (u64)(uptr)kstack;
    t->kstack_pages= kstack_pages;
    mem_zero(kstack, SCHED_KSTACK_SIZE);

    /* Контекст: iretq в Ring 3. */
    u64 sp = t->kstack_top;
    sp -= sizeof(task_ctx_t);
    task_ctx_t* c = (task_ctx_t*)sp;
    mem_zero(c, sizeof(*c));
    c->rip    = entry;
    c->cs     = 0x23;          /* User Code (RPL=3) */
    c->rflags = 0x202;         /* IF=1 */
    c->rsp    = user_stack;    /* user RSP */
    c->ss     = 0x1B;          /* User Data (RPL=3) */
    c->rdi    = arg;

    t->ctx = *c;

    uart_write_string("[sched] created user task '");
    uart_write_string(t->name);
    uart_write_string("' tid=");
    uart_write_dec(t->id);
    uart_write_string(" entry=0x");
    uart_write_hex(entry);
    uart_write_string(" prio=");
    uart_write_dec(t->priority);
    uart_write_string("\n");
    return t->id;
}

/* ---------- Выбор следующей задачи (приоритет + RR) ---------- */
static int pick_next(void)
{
    /* Если запрошено приоритетное переключение (например, по нажатию клавиши) */
    if (g_sched_next_override >= 0 && g_sched_next_override < SCHED_MAX_TASKS) {
        int target = g_sched_next_override;
        g_sched_next_override = -1;
        if (g_tasks[target].state == TASK_READY || g_tasks[target].state == TASK_RUNNING) {
            return target;
        }
    }

    int best_prio = -1;

    /* 1. Находим наивысший приоритет среди всех готовых задач */
    for (int i = 0; i < SCHED_MAX_TASKS; i++) {
        if (g_tasks[i].state == TASK_READY) {
            if (g_tasks[i].priority > best_prio) {
                best_prio = g_tasks[i].priority;
            }
        }
    }

    /* Учитываем текущую задачу, если она ещё в RUNNING и не была заблокирована */
    if (g_current >= 0 && g_tasks[g_current].state == TASK_RUNNING) {
        if (g_tasks[g_current].priority > best_prio) {
            best_prio = g_tasks[g_current].priority;
        }
    }

    if (best_prio < 0) return -1;

    /* 2. Выбираем следующую задачу с приоритетом == best_prio (Round-Robin) */
    int start = (g_current < 0) ? 0 : (g_current + 1) % SCHED_MAX_TASKS;
    for (int i = 0; i < SCHED_MAX_TASKS; i++) {
        int idx = (start + i) % SCHED_MAX_TASKS;
        if (g_tasks[idx].state == TASK_READY && g_tasks[idx].priority == best_prio) {
            return idx;
        }
    }

    if (g_current >= 0 && g_tasks[g_current].state == TASK_RUNNING &&
        g_tasks[g_current].priority == best_prio) {
        return g_current;
    }

    return -1;
}

/* ---------- Освобождение ресурсов зомби-задач ---------- */
/* ---------- Освобождение ресурсов зомби-задач ---------- */
void sched_reap_zombies(void) {
    task_t* cur = sched_current();

    for (int i = 0; i < SCHED_MAX_TASKS; i++) {
        task_t* t = &g_tasks[i];

        /* Важно: не трогаем задачу, если процессор прямо сейчас работает
           на её стеке и cr3 (текущая задача) */
        if (t->state == TASK_ZOMBIE && t != cur) {
            if (t->is_user) {
                /* Возвращаем в PMM все страницы, выделенные через SYS_MMAP */
                user_vma_cleanup_task(t->id);

                elf_free_user_process(
                    t->cr3,
                    t->user_phys_base,
                    t->user_phys_pages,
                    t->user_stack_phys,
                    t->user_stack_pages
                );
            }

            /* Освобождаем ядерный стек задачи, если он выделялся динамически */
            if (t->kstack_phys != 0 && t->kstack_pages > 0) {
                paging_free_kernel_page((void*)(uptr)t->kstack_phys, t->kstack_pages);
            }

            /* Полностью очищаем слот задачи для повторного использования */
            t->state            = TASK_UNUSED;
            t->id               = 0;
            t->is_user          = 0;
            t->cr3              = 0;
            t->kstack_top       = 0;
            t->ctx.rip          = 0;
            t->ctx.rsp          = 0;
            t->ctx.cs           = 0;
            t->ctx.ss           = 0;
            t->ctx.rflags       = 0;
            t->user_phys_base   = 0;
            t->user_phys_pages  = 0;
            t->user_stack_phys  = 0;
            t->user_stack_pages = 0;
            t->kstack_phys      = 0;
            t->kstack_pages     = 0;
        }
    }
}

/* ---------- Переключение контекста ---------- */
/*
  asm_schedule_stub:
    push r15..rax (все GP-регистры)
    push rip,cs,rflags,rsp,ss  (последние 5 — то, что нужно для iretq)
    mov [current_task_ctx_ptr], rsp   (сохраняем указатель на стек)
    call sched_switch  (в C, возвращает указатель на новый стек)
    mov rsp, rax
    pop r15..rax
    iretq
*/
volatile u64 g_sched_current_sp = 0;

void sched_switch(void)
{
    int prev = g_current;

    /* 1. Сохраняем текущий контекст прерванной задачи из стека в g_tasks[prev].ctx */
    if (prev >= 0 && g_sched_current_sp != 0) {
        task_ctx_t* saved = (task_ctx_t*)(uptr)g_sched_current_sp;
        g_tasks[prev].ctx = *saved;
        /* ВАЖНО: НЕ воскрешаем задачу, если она уже переведена в TASK_BLOCKED
           (например, sched_block_current) или завершена. */
        if (g_tasks[prev].state == TASK_RUNNING) {
            g_tasks[prev].state = TASK_READY;
        }
    }

    int next = pick_next();
    if (next < 0) {
        g_current = -1;
        paging_set_cr3(paging_get_cr3()); // Возвращаем CR3 ядра
        return;
    }

    g_tasks[next].state = TASK_RUNNING;
    g_current = next;

    /* Переключаем адресное пространство (CR3) */
    paging_set_cr3(g_tasks[next].cr3);

    /* Переключаем TSS.RSP0 для user-задачи */
    tss_set_rsp0(g_tasks[next].kstack_top);

    /* 3. Указываем ассемблерному стабу на сохранённый контекст новой задачи */
    g_sched_current_sp = (u64)(uptr)&g_tasks[next].ctx;

    if (next != prev) {
        uart_write_dec(g_tasks[next].id);
        uart_write_string(" '");
        uart_write_string(g_tasks[next].name);
        uart_write_string("'\n");
    }

    /* 4. Освобождаем зомби-задачи. Мы уже переключились на стек и cr3
       новой задачи (или на ядро), поэтому безопасно освобождать
       ресурсы завершённых задач. */
    sched_reap_zombies();
}

void sched_block_usb(void) {
    if (g_current < 0 || g_current >= SCHED_MAX_TASKS) return;
    g_tasks[g_current].state = TASK_BLOCKED_USB;
    sched_yield();
}

void sched_unblock_usb(void) {
    for (int i = 0; i < SCHED_MAX_TASKS; i++) {
        if (g_tasks[i].state == TASK_BLOCKED_USB) {
            g_tasks[i].state = TASK_READY;
        }
    }
}

extern volatile unsigned long long pit_counter;

// В sched.c:
int sched_tick(void)
{
    sched_check_sleepers(pit_counter);
    if (g_current < 0) return 0;
    if (g_tasks[g_current].state != TASK_RUNNING) return 1;

    if (g_tasks[g_current].quantum > 0) {
        g_tasks[g_current].quantum--;
    }
    if (g_tasks[g_current].quantum == 0) {
        g_tasks[g_current].quantum = SCHED_QUANTUM_TICKS;
        return 1; // Пора переключать задачу!
    }
    return 0;
}

void sched_yield(void)
{
    if (g_current >= 0) {
        g_tasks[g_current].quantum = SCHED_QUANTUM_TICKS;
    }
    __asm__ volatile ("int $0x30");
}

void sched_wakeup_input(void)
{
    if (g_current < 0) return;
    if (g_tasks[g_current].is_user) return;

    for (int i = 0; i < SCHED_MAX_TASKS; i++) {
        if (g_tasks[i].state == TASK_READY && g_tasks[i].is_user) {
            g_sched_next_override = i;
            g_tasks[i].quantum = SCHED_QUANTUM_TICKS * 2;
            break;
        }
    }
}

void sched_exit(int code)
{
    (void)code;
    if (g_current >= 0) {
        g_tasks[g_current].state = TASK_ZOMBIE;
    }
    /* Переключаемся на другую задачу; если нет — idle */
    for (;;) {
        sched_yield();
        if (g_current < 0) {
            __asm__ volatile ("hlt");
        }
    }
}

task_t* sched_current(void) {
    if (g_current < 0) return 0;
    return &g_tasks[g_current];
}

int sched_task_count(void) {
    int n = 0;
    for (int i = 0; i < SCHED_MAX_TASKS; i++)
        if (g_tasks[i].state != TASK_UNUSED &&
            g_tasks[i].state != TASK_ZOMBIE) n++;
    return n;
}

/* ---------- Приоритеты и блокировка ---------- */
void sched_set_priority(int tid, int priority)
{
    for (int i = 0; i < SCHED_MAX_TASKS; i++) {
        if (g_tasks[i].state != TASK_UNUSED && g_tasks[i].id == (u64)tid) {
            g_tasks[i].priority = priority;
            break;
        }
    }
}

/* Переводит текущую задачу в сон (TASK_BLOCKED) и сразу отдаёт CPU другим */
void sched_block_current(void)
{
    if (g_current >= 0 && g_tasks[g_current].state == TASK_RUNNING) {
        g_tasks[g_current].state = TASK_BLOCKED;
    }
    __asm__ volatile ("int $0x30");
}

/* Будит все высокоприоритетные user-задачи, ждущие ввод */
void sched_unblock_input(void)
{
    for (int i = 0; i < SCHED_MAX_TASKS; i++) {
        if (g_tasks[i].state == TASK_BLOCKED && g_tasks[i].is_user) {
            g_tasks[i].state = TASK_READY;
            g_tasks[i].quantum = SCHED_QUANTUM_TICKS * 2;
        }
    }
}

/* Будит конкретную задачу по её tid (если она BLOCKED/BLOCKED_USB). */
int sched_unblock(u32 tid)
{
    for (int i = 0; i < SCHED_MAX_TASKS; i++) {
        if (g_tasks[i].state == TASK_UNUSED) continue;
        if (g_tasks[i].id != tid) continue;

        if (g_tasks[i].state == TASK_BLOCKED ||
            g_tasks[i].state == TASK_BLOCKED_USB) {
            g_tasks[i].state   = TASK_READY;
            g_tasks[i].quantum = SCHED_QUANTUM_TICKS * 2;
            return 1;
        }
        return 0;   // задача найдена, но не спит
    }
    return 0;       // задача не найдена
}

/* Будит конкретную задачу и ставит её следующей на выполнение */
int sched_unblock_now(u32 tid)
{
    for (int i = 0; i < SCHED_MAX_TASKS; i++) {
        if (g_tasks[i].state == TASK_UNUSED) continue;
        if (g_tasks[i].id != tid) continue;

        if (g_tasks[i].state == TASK_BLOCKED ||
            g_tasks[i].state == TASK_BLOCKED_USB) {
            g_tasks[i].state = TASK_READY;
        }
        if (g_tasks[i].state == TASK_READY) {
            g_tasks[i].quantum = SCHED_QUANTUM_TICKS * 2;
            g_sched_next_override = i;
            return 1;
        }
        return 0;
    }
    return 0;
}

/* ---------- Инициализация ---------- */
void sched_init(void)
{
    uart_write_string("[sched] init...\n");
    for (int i = 0; i < SCHED_MAX_TASKS; i++)
        g_tasks[i].state = TASK_UNUSED;
    g_current = -1;
    g_next_id = 1;
    g_sched_current_sp = 0;
}

/* ---------- Старт первой задачи ---------- */
void sched_start_first(void)
{
    int next = pick_next();
    if (next < 0) {
        uart_write_string("[sched] no tasks to run\n");
        return;
    }

    /* g_current оставляем -1, чтобы sched_switch не пытался сохранить стек ядра в задачу */
    g_current = -1;
    g_sched_current_sp = 0;

    /* Загружаем контекст первой задачи через стаб */
    __asm__ volatile ("int $0x30");
}

void sched_on_kbd_irq(void)
{
    if (g_current < 0) return;

    /* Если уже выполняется user-задача (shell), переключаться не нужно */
    if (g_tasks[g_current].is_user) return;

    /* Ищем готовую user-задачу и ставим её следующей перед sched_switch */
    for (int i = 0; i < SCHED_MAX_TASKS; i++) {
        if (g_tasks[i].state == TASK_READY && g_tasks[i].is_user) {
            /* Сдвигаем g_current так, чтобы pick_next() выбрал именно задачу i */
            g_current = (i == 0) ? (SCHED_MAX_TASKS - 1) : (i - 1);
            break;
        }
    }
}

/* ---------- asm_schedule_stub ---------- */
/*
  Внешний стаб. Вызывается из:
    - APIC timer ISR (вектор 0x20) — когда срез истёк;
    - int $0x30 (sched_yield);
    - sched_start_first.
  Сохраняет контекст и вызывает sched_switch().
*/
__asm__(
".text\n"
".global asm_schedule_stub\n"
"asm_schedule_stub:\n"
"    pushq %rax\n"
"    pushq %rbx\n"
"    pushq %rcx\n"
"    pushq %rdx\n"
"    pushq %rsi\n"
"    pushq %rdi\n"
"    pushq %rbp\n"
"    pushq %r8\n"
"    pushq %r9\n"
"    pushq %r10\n"
"    pushq %r11\n"
"    pushq %r12\n"
"    pushq %r13\n"
"    pushq %r14\n"
"    pushq %r15\n"
"    /* Теперь стек: [r15..rax][rip][cs][rflags][rsp][ss] — 20 слотов */\n"
"    movq %rsp, g_sched_current_sp(%rip)\n"
"    call sched_switch\n"
"    movq g_sched_current_sp(%rip), %rsp\n"
"    popq %r15\n"
"    popq %r14\n"
"    popq %r13\n"
"    popq %r12\n"
"    popq %r11\n"
"    popq %r10\n"
"    popq %r9\n"
"    popq %r8\n"
"    popq %rbp\n"
"    popq %rdi\n"
"    popq %rsi\n"
"    popq %rdx\n"
"    popq %rcx\n"
"    popq %rbx\n"
"    popq %rax\n"
"    iretq\n"
);

/* Сохраняет путь запуска и индекс ФС для последней созданной user-задачи */
void sched_set_last_user_exec_info(const char* path, int fs_index) {
    for (int i = SCHED_MAX_TASKS - 1; i >= 0; i--) {
        if (g_tasks[i].state != TASK_UNUSED && g_tasks[i].is_user) {
            int k = 0;
            while (path && path[k] && k < 255) {
                g_tasks[i].exec_path[k] = path[k];
                k++;
            }
            g_tasks[i].exec_path[k] = 0;
            g_tasks[i].fs_index = fs_index;
            break;
        }
    }
}

/* Включает/выключает автоперезапуск при исключении для текущей задачи */
void sched_set_auto_restart(int enable) {
    if (g_current >= 0 && g_current < SCHED_MAX_TASKS && g_tasks[g_current].is_user) {
        g_tasks[g_current].auto_restart = enable ? 1 : 0;
    }
}

/* Вызывается из обработчика исключений при сбое в Ring 3 */
void sched_handle_user_crash(void) {
    if (g_current >= 0 && g_current < SCHED_MAX_TASKS) {
        task_t* t = &g_tasks[g_current];
        if (t->auto_restart && t->exec_path[0] != 0) {
            uart_write_string("[sched] Task '");
            uart_write_string(t->name);
            uart_write_string("' crashed, queued for restart from disk...\n");
            t->state = TASK_CRASHED_RESTART;
        } else {
            uart_write_string("[sched] Task '");
            uart_write_string(t->name);
            uart_write_string("' terminated due to exception.\n");
            t->state = TASK_ZOMBIE;
        }
    }

    for (;;) {
        sched_yield();
        if (g_current < 0) {
            __asm__ volatile ("hlt");
        }
    }
}

/* Вызывается из главного цикла ядра (в Ring 0 с включёнными прерываниями) */
void sched_process_restarts(void) {
    for (int i = 0; i < SCHED_MAX_TASKS; i++) {
        if (g_tasks[i].state == TASK_CRASHED_RESTART) {
            char path_copy[256];
            int k = 0;
            while (g_tasks[i].exec_path[k] && k < 255) {
                path_copy[k] = g_tasks[i].exec_path[k];
                k++;
            }
            path_copy[k] = 0;
            int saved_fs = g_tasks[i].fs_index;

            /* Освобождаем старый слот задачи. Ресурсы (cr3, стек, kstack)
               будут освобождены в sched_reap_zombies() после того, как
               задача будет помечена как TASK_ZOMBIE. */
            g_tasks[i].state = TASK_ZOMBIE;

            uart_write_string("[sched] Restarting '");
            uart_write_string(path_copy);
            uart_write_string("'...\n");

            int prev_fs = vfs_get_context()->mount_index;
            if (saved_fs >= 0) {
                vfs_chdir_fs(saved_fs);
            }

            if (elf_exec(path_copy) >= 0) {
                sched_set_last_user_exec_info(path_copy, saved_fs);
            } else {
                uart_write_string("[sched] Failed to restart '");
                uart_write_string(path_copy);
                uart_write_string("'\n");
            }

            if (prev_fs >= 0) vfs_chdir_fs(prev_fs);
            else vfs_leave_fs();
        } else if (g_tasks[i].state == TASK_ZOMBIE) {
            /* Слот будет очищен в sched_reap_zombies().
               Здесь можно дополнительно вызвать sched_reap_zombies(),
               но это делается в idle-цикле и после переключения контекста. */
        }
    }
}

void sched_sleep_ms(u64 ms) {
    if (ms == 0) {
        sched_yield();
        return;
    }
    task_t* cur = sched_current();
    if (!cur) return;

    u64 ticks = (ms + 9) / 10; // 100 Гц -> 1 тик = 10 мс
    if (ticks == 0) ticks = 1;

    cur->wake_tick = pit_counter + ticks;
    cur->state = TASK_SLEEPING;
    sched_yield();
}

void sched_check_sleepers(u64 current_tick) {
    int max_tasks = (int)(sizeof(g_tasks) / sizeof(g_tasks[0]));
    for (int i = 0; i < max_tasks; i++) {
        if (g_tasks[i].state == TASK_SLEEPING && current_tick >= g_tasks[i].wake_tick) {
            g_tasks[i].wake_tick = 0;
            g_tasks[i].state = TASK_READY;
        }
    }
}