// usbd.c — Фоновый сервис USB Hotplug в Ring 3 для AeOS

#include "types.h"
#include "syscall.h"

static void usbd_log(const char* s) {
    u64 len = 0;
    while (s[len]) len++;
    make_syscall(SYS_DEBUG_LOG, (u64)s, len, 0);
}

void _start(void) {
    // Включаем автовосстановление: при любом исключении ядро перезапустит usbd.elf с диска
    make_syscall(SYS_SET_RECOVERY, 1, 0, 0);

    usbd_log("[usbd] USB hotplug user service started in Ring 3 (recovery enabled)\n");

    while (1) {
        // Временно отключаем опрос hotplug, просто уступаем процессор
        make_syscall(SYS_HLT, 0, 0, 0);
    }
}