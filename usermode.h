// usermode.h — Переход в Ring 3 (userspace)
#ifndef USERMODE_H
#define USERMODE_H

#include "boot_info.h"

// Селекторы GDT (см. gdt_init в interrupts.c)
// gdt[3] = 0x00AFFA000000FFFF — User Code (RPL=3 -> 0x1B)
// gdt[4] = 0x00CFF2000000FFFF — User Data (RPL=3 -> 0x23)
// В файле usermode.h:
#define USER_DATA_SEL 0x1B   // 0x18 | 3 (gdt[3])
#define USER_CODE_SEL 0x23   // 0x20 | 3 (gdt[4])

// Флаги RFLAGS
#define RFLAG_IF  (1ULL << 9)   // Interrupt Enable
#define RFLAG_IOPL_SHIFT 12

// Контекст для входа в Ring 3
typedef struct {
    u64 entry;          // точка входа в userspace
    u64 user_stack;     // вершина стека в userspace (растёт вниз)
    u64 arg;            // аргумент, передаваемый в RDI
} usermode_ctx_t;

// Подготовить страницы для userspace:
//   - выделить стек
//   - скопировать код
//   - замапить всё с PTE_USER
//   - вернуть контекст
int usermode_prepare(const u8* code, u64 code_size,
                     u64 user_code_vaddr,
                     u64 user_stack_vaddr,
                     u64 stack_size,
                     usermode_ctx_t* out);

// Войти в Ring 3 (не возвращается, пока userspace не сделает syscall/exit)
__attribute__((noreturn))
void usermode_enter(const usermode_ctx_t* ctx);

#endif // USERMODE_H