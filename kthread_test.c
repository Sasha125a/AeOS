#include "boot_info.h"
#include "uart.h"

void kthread_digit_logger(void* arg) {
    u64 id = (u64)arg;
    u64 digit = 0;

    uart_write_string("[kthread #");
    uart_write_dec(id);
    uart_write_string("] Ring 0 logger started!\n");

    for (;;) {
        uart_write_string("[R0-");
        uart_write_dec(id);
        uart_write_string("] ");
        uart_write_dec(digit);
        uart_write_string("\n");

        digit = (digit + 1) % 10;

        for (volatile u64 i = 0; i < 15000000ULL; i++) {
            __asm__ volatile ("pause");
        }
    }
}