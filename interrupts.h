// interrupts.h — настройка прерываний для AeOS после ExitBootServices.
#ifndef INTERRUPTS_H
#define INTERRUPTS_H

#include "boot_info.h"

typedef void (*isr_handler_t)(void);
void interrupt_register_handler(unsigned char vector, isr_handler_t fn);

// Инициализация IDT + PIC + PIT. НЕ включает прерывания (sti).
void interrupts_init(void);

void interrupts_enable(void);
void interrupts_disable(void);
void interrupts_wait(void);

void pic_send_eoi(unsigned char vector);
void pic_unmask_irq(unsigned char irq);
void pic_mask_irq(unsigned char irq);

extern volatile unsigned long long pit_counter;
extern volatile unsigned long long kbd_counter;

unsigned long long interrupts_get_pit_count(void);
unsigned long long interrupts_get_kbd_count(void);

extern unsigned long long gdt[10];

// ==================== IOAPIC ====================
// Установить адрес MADT (из kernel.c, если доступен).
// Если не задан — используется fallback 0xFEC00000.
void interrupts_set_madt(unsigned long long madt_phys);

// Информация о IOAPIC (для отладки)
void ioapic_dump(void);

// ==================== EXCEPTIONS ====================
// Получить имя/описание последнего исключения (для отладки/логов).
const char* interrupts_get_last_exception_name(void);
const char* interrupts_get_last_exception_desc(void);

// Контекст восстановления для возврата из упавших приложений Ring 0
typedef struct {
    unsigned long long rbx, rsp, rbp, r12, r13, r14, r15, rip;
} __attribute__((packed)) kernel_recovery_ctx_t;

extern kernel_recovery_ctx_t g_kernel_recovery;
void interrupts_recover_kernel(int retval);

/* Отладка TSS */
unsigned long long tss_get_rsp0(void);
unsigned long long tss_get_base(void);
unsigned long long tss_get_tr(void);

#endif // INTERRUPTS_H