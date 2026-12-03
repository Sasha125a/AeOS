// uart.h - Отладочный вывод через COM-порт
#ifndef UART_H
#define UART_H

// Инициализация UART
void uart_init(void);

// Базовый вывод
void uart_write_char(char c);
void uart_write_string(const char* str);
void uart_write_hex(unsigned long long value);
void uart_write_dec(unsigned long long value);

// ======================= Log buffer =======================
// Кольцевой буфер всех UART-сообщений (для команды dmesg).
// Размер можно увеличить, если лога не хватает — 64 KB хватает
// с запасом для xHCI-дампа.

#define UART_LOG_SIZE (256 * 1024)   /* было, скорее всего, 16–64 КБ */

void uart_log_clear(void);
unsigned long long uart_log_size(void);          // сколько байт записано
unsigned long long uart_log_read(unsigned long long offset,
                                 char* dst, unsigned long long max);
// Возвращает 1, если буфер переполнялся (часть лога потеряна)
int  uart_log_overrun(void);
typedef void (*uart_log_sink_t)(char c);
void uart_set_log_sink(uart_log_sink_t sink);

#endif // UART_H