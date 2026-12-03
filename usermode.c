// usermode.c — Переход в Ring 3 (исправленная версия)

#include "usermode.h"
#include "paging.h"
#include "uart.h"
#include "interrupts.h"

// ============================================================
//  Дамп перед переходом (вызывается из C-кода)
// ============================================================
static void usermode_dump(const usermode_ctx_t* ctx) {
    uart_write_string("\n=== [usermode] dump ===\n");
    uart_write_string("ctx ptr    = 0x"); uart_write_hex((u64)(uptr)ctx); uart_write_string("\n");
    uart_write_string("ctx.entry  = 0x"); uart_write_hex(ctx->entry);       uart_write_string("\n");
    uart_write_string("ctx.stack  = 0x"); uart_write_hex(ctx->user_stack);  uart_write_string("\n");
    uart_write_string("ctx.arg    = 0x"); uart_write_hex(ctx->arg);         uart_write_string("\n");
    uart_write_string("entry_phys = 0x"); uart_write_hex(paging_virt_to_phys(ctx->entry));      uart_write_string("\n");
    uart_write_string("stack_phys = 0x"); uart_write_hex(paging_virt_to_phys(ctx->user_stack)); uart_write_string("\n");
    uart_write_string("TSS.RSP0   = 0x"); uart_write_hex(tss_get_rsp0());   uart_write_string("\n");
    uart_write_string("TR         = 0x"); uart_write_hex(tss_get_tr());      uart_write_string("\n");
    uart_write_string("=== end dump ===\n\n");
}

__attribute__((noreturn))
void usermode_enter(const usermode_ctx_t* ctx)
{
    uart_write_string("\n=== [usermode] enter ===\n");
    uart_write_string("ctx       = 0x"); uart_write_hex((u64)(uptr)ctx); uart_write_string("\n");
    uart_write_string("ctx.entry = 0x"); uart_write_hex(ctx->entry);       uart_write_string("\n");
    uart_write_string("ctx.stack = 0x"); uart_write_hex(ctx->user_stack);  uart_write_string("\n");
    uart_write_string("ctx.arg   = 0x"); uart_write_hex(ctx->arg);         uart_write_string("\n");
    uart_write_string("=== end [usermode] enter ===\n\n");

    __asm__ volatile (
        "movw $0x1B, %%ax\n"
        "movw %%ax, %%ds\n"
        "movw %%ax, %%es\n"
        "movw %%ax, %%fs\n"
        "movw %%ax, %%gs\n"
        : : : "rax", "memory"
    );

    u64 entry  = ctx->entry;
    u64 ustack = ctx->user_stack;
    u64 arg    = ctx->arg;

    uart_write_string("[usermode] iretq -> RIP=0x"); uart_write_hex(entry);
    uart_write_string(" RSP=0x"); uart_write_hex(ustack);
    uart_write_string(" RDI=0x"); uart_write_hex(arg);
    uart_write_string("\n");

    // КЛЮЧЕВОЙ МОМЕНТ: передаём ВСЁ через explicit registers
    // (не через "r", чтобы GCC не перепутал)
    __asm__ volatile (
        // Сначала — в callee-saved регистры, которые НЕ будут перезаписаны
        "movq %0, %%r12\n"     // r12 = arg
        "movq %1, %%r13\n"     // r13 = ustack
        "movq %2, %%r14\n"     // r14 = entry

        // RDI = arg (SysV ABI для userspace)
        "movq %%r12, %%rdi\n"

        // Кадр iretq
        "pushq $0x1B\n"      // SS = Data = 0x1B
        "pushq %%r13\n"      // RSP
        "pushq $0x202\n"
        "pushq $0x23\n"      // CS = Code = 0x23
        "pushq %%r14\n"      // RIP

        // Обнуляем
        "xorq %%rax, %%rax\n"
        "xorq %%rbx, %%rbx\n"
        "xorq %%rcx, %%rcx\n"
        "xorq %%rdx, %%rdx\n"
        "xorq %%rsi, %%rsi\n"
        "xorq %%rbp, %%rbp\n"
        "xorq %%r8,  %%r8\n"
        "xorq %%r9,  %%r9\n"
        "xorq %%r10, %%r10\n"
        "xorq %%r11, %%r11\n"
        // r12/r13/r14/r15 не обнуляем — они уже на стеке, но для чистоты можно:
        "xorq %%r12, %%r12\n"
        "xorq %%r13, %%r13\n"
        "xorq %%r14, %%r14\n"
        "xorq %%r15, %%r15\n"

        "iretq\n"
        :
        : "r"(arg), "r"(ustack), "r"(entry)
        : "memory"
    );
    __builtin_unreachable();
}