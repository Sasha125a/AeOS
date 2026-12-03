// bg_daemon.c — Фоновый сервис (демон) в Ring 3 для AeOS
// Работает параллельно с hello.elf в собственном виртуальном пространстве (CR3).
#include "types.h"
#include "syscall.h"

static void bg_log(const char* s) {
    u64 len = 0;
    while (s[len]) len++;
    make_syscall(SYS_DEBUG_LOG, (u64)s, len, 0);
}

static void u64_to_dec(u64 v, char* buf) {
    char tmp[24];
    int i = 0;
    if (v == 0) {
        tmp[i++] = '0';
    } else {
        while (v > 0) {
            tmp[i++] = (char)('0' + (v % 10));
            v /= 10;
        }
    }
    int p = 0;
    while (i > 0) buf[p++] = tmp[--i];
    buf[p] = 0;
}

// Статический буфер по виртуальному адресу ~0x401000.
// Благодаря изоляции CR3 он НЕ пересекается с данными hello.elf!
static volatile u64 g_secret_state = 0xDEADBEEFCAFEBABEULL;

void _start(void) {
    bg_log("[bg_daemon] started in Ring 3 (isolated address space)\n");

    u64 heartbeat = 0;
    u64 idle_cycles = 0;

    while (1) {
        // Ждём прерываний (таймер 100 Hz), не нагружая CPU впустую
        make_syscall(SYS_HLT, 0, 0, 0);
        idle_cycles++;

        // Раз в ~500 пробуждений (~5 секунд при 100 Hz) пишем статус в dmesg
        if (idle_cycles >= 500) {
            idle_cycles = 0;
            heartbeat++;
            g_secret_state ^= heartbeat;

            char num[24];
            u64_to_dec(heartbeat, num);

            bg_log("[bg_daemon] heartbeat #");
            bg_log(num);
            bg_log(" (alive in Ring 3)\n");
        }
    }
}