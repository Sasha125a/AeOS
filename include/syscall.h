#ifndef AEOS_SYSCALL_H
#define AEOS_SYSCALL_H

#include "types.h"

/* Номера системных вызовов AeOS */
#define SYS_WRITE               1
#define SYS_EXIT                2
#define SYS_CLEAR_SCREEN        3
#define SYS_READ_CHAR           4
#define SYS_READ_CHAR_BLOCK     5
#define SYS_TERM_PUTC           6
#define SYS_TERM_PUTS           7
#define SYS_TERM_CLEAR          8
#define SYS_TERM_ERASE_CHAR     9
#define SYS_DMESG_READ          10
#define SYS_DMESG_CLEAR         11
#define SYS_DEBUG_LOG           12
#define SYS_VFS_LIST            13
#define SYS_VFS_CHDIR           14
#define SYS_VFS_PWD             15
#define SYS_VFS_READ_FILE       16
#define SYS_SLEEP               17
#define SYS_DMESG_SAVE          17
#define SYS_YIELD               18
#define SYS_MMAP                19
#define SYS_MUNMAP              20
#define SYS_HLT                 24
#define SYS_EXEC                25
#define SYS_USB_WAIT_EVENT      26
#define SYS_USB_POLL_HOTPLUG    27
#define SYS_MOUSE_POLL          28
#define SYS_MOUSE_CURSOR_UPDATE 29
#define SYS_MOUSE_CURSOR_HIDE   30
#define SYS_WAIT_INPUT          31
#define SYS_FB_INFO             32
#define SYS_FB_BLIT             33
#define SYS_SET_RECOVERY        34
#define SYS_WIN_CREATE          35
#define SYS_WIN_POLL            36
#define SYS_WIN_ATTACH          37
#define SYS_WIN_PRESENT         38
#define SYS_WIN_DESTROY         39
#define SYS_WIN_BIND            40
#define SYS_POWEROFF            41
#define SYS_WIN_WAIT     42

#define EXEC_MAGIC_WINDOW       0x57494EULL

/* Общие структуры для Ring 3 приложений */
typedef struct {
    int x;
    int y;
    int max_x;
    int max_y;
    u8  buttons;
    i8  wheel;
} mouse_state_t;

typedef struct {
    u64 width;
    u64 height;
    u64 pitch;
    u64 bpp;
} fb_info_t;

typedef struct {
    int  win_id;
    int  _pad;
    u32* buf;
} wm_win_create_t;

typedef struct {
    int dirty;
    int closed;
} wm_win_poll_t;

typedef struct {
    int  win_id;
    int  width;
    int  height;
    int  _pad;
    u32* buf;
} client_win_attach_t;

/* Ассемблерные обёртки x86-64 syscall */
static inline u64 syscall0(u64 nr) {
    u64 ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(nr) : "rcx", "r11", "memory");
    return ret;
}

static inline u64 syscall1(u64 nr, u64 a1) {
    u64 ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(nr), "D"(a1) : "rcx", "r11", "memory");
    return ret;
}

static inline u64 syscall2(u64 nr, u64 a1, u64 a2) {
    u64 ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(nr), "D"(a1), "S"(a2) : "rcx", "r11", "memory");
    return ret;
}

static inline u64 syscall3(u64 nr, u64 a1, u64 a2, u64 a3) {
    u64 ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(nr), "D"(a1), "S"(a2), "d"(a3) : "rcx", "r11", "memory");
    return ret;
}

/* Псевдоним для обратной совместимости с существующим кодом */
static inline u64 make_syscall(u64 nr, u64 a1, u64 a2, u64 a3) {
    return syscall3(nr, a1, a2, a3);
}

static inline void sys_sleep(u64 ms) {
    syscall1(SYS_SLEEP, ms);
}

static inline u64 syscall4(u64 nr, u64 a1, u64 a2, u64 a3, u64 a4) {
    u64 ret;
    register u64 r10 __asm__("r10") = a4;
    __asm__ volatile("syscall"
                     : "=a"(ret)
                     : "a"(nr), "D"(a1), "S"(a2), "d"(a3), "r"(r10)
                     : "rcx", "r11", "memory");
    return ret;
}

#endif
