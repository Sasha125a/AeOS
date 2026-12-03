// uart.c - Реализация UART функций + кольцевой лог для dmesg
#include "uart.h"
#include "klog_win.h"

static inline void outb(unsigned short port, unsigned char val) {
    __asm__ volatile ("outb %0, %1" : : "a"(val), "d"(port));
}

static inline unsigned char inb(unsigned short port) {
    unsigned char ret;
    __asm__ volatile ("inb %1, %0" : "=a"(ret) : "d"(port));
    return ret;
}

/* uart.c: заменяем g_log_putc на линейный буфер, который не теряет
   байты при переполнении, а останавливается (overrun=1) и ждёт
   flush от log_autosave. */
static char                g_log[UART_LOG_SIZE];
static unsigned long long  g_log_head  = 0;   /* куда писать */
static int                 g_log_overrun = 0;

void uart_log_clear(void) {
    g_log_head = 0;
    g_log_overrun = 0;
}

unsigned long long uart_log_size(void) { return g_log_head; }
int uart_log_overrun(void) { return g_log_overrun; }

static uart_log_sink_t g_log_sink = 0;

void uart_set_log_sink(uart_log_sink_t sink) { g_log_sink = sink; }

/* Читаем ровно g_log_head байт, начиная с offset.
   Когда log_autosave успешно записал — вызывает uart_log_discard(offset). */
unsigned long long uart_log_read(unsigned long long offset,
                                 char* dst, unsigned long long max) {
    if (!dst || max == 0 || offset >= g_log_head) return 0;
    unsigned long long avail = g_log_head - offset;
    if (avail > max) avail = max;
    for (unsigned long long i = 0; i < avail; i++) dst[i] = g_log[offset + i];
    return avail;
}

/* Вызывается из log_autosave после успешной записи на диск.
   Сдвигаем необработанный хвост в начало буфера. */
void uart_log_discard(unsigned long long upto) {
    if (upto == 0) return;
    if (upto >= g_log_head) { g_log_head = 0; return; }
    unsigned long long remain = g_log_head - upto;
    for (unsigned long long i = 0; i < remain; i++) g_log[i] = g_log[upto + i];
    g_log_head = remain;
}

static void uart_log_putc(char c) {
    if (g_log_head >= UART_LOG_SIZE) {
        g_log_overrun = 1;
        return;                 /* не перезаписываем старое — ждём flush */
    }
    g_log[g_log_head++] = c;
}

// ======================= Hardware UART =======================
void uart_init(void) {
    outb(0x3F8 + 1, 0x00);
    outb(0x3F8 + 3, 0x80);
    outb(0x3F8 + 0, 0x03);
    outb(0x3F8 + 1, 0x00);
    outb(0x3F8 + 3, 0x03);
    outb(0x3F8 + 2, 0xC7);
    outb(0x3F8 + 4, 0x0B);
}

void uart_write_char(char c) {
    // В лог — всегда
    uart_log_putc(c);

    // В окно логов на экране
    // klog_win_putc(c);

    // В железо — как раньше
    while ((inb(0x3F8 + 5) & 0x20) == 0);
    outb(0x3F8, c);
}

void uart_write_string(const char* str) {
    while (*str) {
        if (*str == '\n') {
            uart_write_char('\r');
            uart_write_char('\n');
        } else {
            uart_write_char(*str);
        }
        str++;
    }
}

void uart_write_hex(unsigned long long value) {
    const char hex[] = "0123456789ABCDEF";
    // Всегда выводим 16 hex-цифр (64-bit), чтобы избежать путаницы
    for (int i = 60; i >= 0; i -= 4) {
        char c = hex[(value >> i) & 0xF];
        uart_write_char(c);
    }
}

void uart_write_dec(unsigned long long value) {
    char buffer[32];
    int i = 0;
    if (value == 0) {
        uart_write_char('0');
        return;
    }
    while (value > 0) {
        buffer[i++] = '0' + (value % 10);
        value /= 10;
    }
    while (i > 0) {
        uart_write_char(buffer[--i]);
    }
}