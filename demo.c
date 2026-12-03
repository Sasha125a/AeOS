// programs/demo.c — тестовое приложение Ring 3 для окна в WM
#include "types.h"
#include "syscall.h"

void _start(void) {
    client_win_attach_t win;
    if (make_syscall(SYS_WIN_ATTACH, (u64)&win, 0, 0) != 0 || !win.buf) {
        make_syscall(SYS_EXIT, 1, 0, 0);
    }

    // Рисуем градиент внутри своего окна
    for (int y = 0; y < win.height; y++) {
        for (int x = 0; x < win.width; x++) {
            u32 r = (u32)((x * 255) / win.width);
            u32 g = (u32)((y * 255) / win.height);
            u32 b = 0x90;
            win.buf[y * win.width + x] = (r << 16) | (g << 8) | b;
        }
    }

    // Сообщаем WM, что кадр готов
    make_syscall(SYS_WIN_PRESENT, (u64)win.win_id, 0, 0);

    // Засыпаем через SYS_WIN_WAIT: CPU не тратится на demo.elf, пока окно не закроют по [X]
    make_syscall(SYS_WIN_WAIT, (u64)win.win_id, 0, 0);
    make_syscall(SYS_EXIT, 0, 0, 0);
}