// except.c — тестовый ELF для проверки обработчиков исключений AeOS

typedef unsigned short u16;
typedef unsigned char  u8;

static inline void outb(u16 port, u8 val) {
    __asm__ volatile ("outb %0, %1" : : "a"(val), "Nd"(port));
}
static inline u8 inb(u16 port) {
    u8 ret;
    __asm__ volatile ("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

static void uart_puts(const char* s) {
    while (*s) {
        if (*s == '\n') {
            while ((inb(0x3FD) & 0x20) == 0) {}
            outb(0x3F8, '\r');
        }
        while ((inb(0x3FD) & 0x20) == 0) {}
        outb(0x3F8, (u8)*s++);
    }
}

// ---------- Триггеры исключений ----------

// #DF — Двойная ошибка (Double Fault, вектор 8)
__attribute__((noinline))
static void trigger_df(void) {
    uart_puts("[except] triggering #DF (Double Fault) via corrupted stack in exception...\n");
    
    // Сдвигаем RSP на заведомо невалидный адрес (немаппированная память 0xDEADBEEF000)
    // и сразу после этого принудительно вызываем другое исключение (#UD).
    // Процессор попытается обработать #UD, начнет пушить фрейм прерывания в стек,
    // наткнется на разрушенный RSP, сгенерирует аппаратный #PF и превратит это в #DF.
    __asm__ volatile (
        "movq $0xDEADBEEF000, %%rsp\n\t"
        "ud2\n\t"
        : : : "memory"
    );
}

// #DE — деление на ноль
__attribute__((noinline))
static void trigger_de(void) {
    uart_puts("[except] triggering #DE (divide by zero)\n");
    volatile int a = 1;
    volatile int b = 0;
    volatile int c = a / b;   // #DE
    (void)c;
}

// #UD — неверная инструкция (ud2)
__attribute__((noinline))
static void trigger_ud(void) {
    uart_puts("[except] triggering #UD (invalid opcode)\n");
    __asm__ volatile ("ud2");
}

// #BP — точка останова (int3)
__attribute__((noinline))
static void trigger_bp(void) {
    uart_puts("[except] triggering #BP (breakpoint)\n");
    __asm__ volatile ("int3");
}

// #GP — общая защита: загрузка мусора в сегментный регистр
__attribute__((noinline))
static void trigger_gp(void) {
    uart_puts("[except] triggering #GP (general protection)\n");
    __asm__ volatile (
        "movw $0x1234, %%ax\n"
        "movw %%ax, %%ds\n"
        : : : "ax"
    );
    uart_puts("[except] #GP NOT triggered (unexpected)\n");
}

// #PF — страничная ошибка
__attribute__((noinline))
static void trigger_pf(void) {
    uart_puts("[except] triggering #PF (page fault)\n");
    volatile unsigned long long* p = (volatile unsigned long long*)0xDEADBEEF000ULL;
    volatile unsigned long long v = *p;   // #PF
    (void)v;
}

// ---------- Точка входа ----------
// Настраиваем запуск trigger_df по умолчанию
#ifndef TRIGGER
#define TRIGGER trigger_df
#endif

int _start(void) {
    uart_puts("[except-elf] Exception test program\n");
    uart_puts("[except-elf] About to trigger exception...\n");

    TRIGGER();

    uart_puts("[except-elf] If you see this — exception was NOT triggered.\n");
    return 1;
}
