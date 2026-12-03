#ifndef AEOS_WINDOW_H
#define AEOS_WINDOW_H

#include "types.h"
#include "syscall.h"
#include "ae_str.h"

// ---------- Ограничения ----------
#define WM_MAX_WINDOWS      12
#define WM_TITLEBAR_H       24
#define WM_CLOSE_BTN_W      20
#define WM_MAX_ICONS        24
#define WM_ICON_HIT_W       160
#define WM_ICON_HIT_H       24
#define WM_CLIENT_IPC_WORDS 8

// ---------- Палитра WM ----------
#define WM_COL_DESKTOP       0x001E3A5F
#define WM_COL_PANEL_BG      0x00112233
#define WM_COL_PANEL_TEXT    0x00E0E0E0
#define WM_COL_TITLE_FOCUS   0x002B6CB0
#define WM_COL_TITLE_UNFOCUS 0x004A5568
#define WM_COL_BORDER_FOCUS  0x0063B3ED
#define WM_COL_BORDER_UNFOC  0x002D3748
#define WM_COL_SHADOW        0x000D1B2A
#define WM_COL_CLOSE_BTN     0x00C53030
#define WM_COL_TEXT_WHITE    0x00FFFFFF
#define WM_COL_TEXT_DARK     0x001A202C
#define WM_COL_ICON_SEL      0x003182CE
#define WM_COL_CURSOR_FILL   0x00FFFFFF
#define WM_COL_CURSOR_PRESS  0x00FF5555
#define WM_COL_CURSOR_EDGE   0x00000000

// ---------- Структура окна внутри WM ----------
typedef struct {
    int  active;
    int  x, y;
    int  w, h;
    int  client_w;
    int  client_h;
    int  kernel_win_id;
    int  owner_tid;
    u32  last_resize_seq;
    u32* client_buf;
    u32  body_color;
    char title[32];

    /* Для живого ресайза: размер последнего применённого SHM */
    int  applied_cw;
    int  applied_ch;
} window_t;

// ---------- Структура иконки рабочего стола ----------
typedef struct {
    char filename[32];
    char fullpath[64];
    char label[24];
    int  x, y;
    u32  col_main;
    u32  col_accent;
} desktop_icon_t;

// ---------- Состояние WM ----------
typedef struct {
    window_t wins[WM_MAX_WINDOWS];
    int      z_order[WM_MAX_WINDOWS];
    int      win_count;
    int      next_win_id;

    int      drag_win_idx;
    int      drag_off_x;
    int      drag_off_y;

    /* Интерактивный ресайз */
    int      resize_win_idx;
    int      resize_mode;
    int      resize_start_x;
    int      resize_start_y;
    int      resize_orig_x;
    int      resize_orig_y;
    int      resize_orig_w;
    int      resize_orig_h;
} wm_state_t;

// =====================================================
//  Клиентская сторона
// =====================================================

static inline long wm_win_attach(client_win_attach_t* att) {
    return (long)syscall1(SYS_WIN_ATTACH, (u64)att);
}

static inline long wm_win_present(int win_id) {
    return (long)syscall1(SYS_WIN_PRESENT, (u64)win_id);
}

static inline volatile u32* wm_client_ipc(u32* buf, int width, int height) {
    return (volatile u32*)(buf + (u32)(height - 1) * (u32)width);
}

// =====================================================
//  Сторона менеджера
// =====================================================

static void wm_state_init(wm_state_t* wm) {
    wm->win_count    = 0;
    wm->next_win_id  = 1;
    wm->drag_win_idx = -1;
    wm->drag_off_x   = 0;
    wm->drag_off_y   = 0;

    wm->resize_win_idx = -1;
    wm->resize_mode    = 0;
    wm->resize_start_x = 0;
    wm->resize_start_y = 0;
    wm->resize_orig_x  = 0;
    wm->resize_orig_y  = 0;
    wm->resize_orig_w  = 0;
    wm->resize_orig_h  = 0;

    for (int i = 0; i < WM_MAX_WINDOWS; i++) {
        wm->wins[i].active = 0;
        wm->z_order[i]     = -1;
    }
}

static int wm_alloc_slot(wm_state_t* wm) {
    for (int i = 0; i < WM_MAX_WINDOWS; i++)
        if (!wm->wins[i].active) return i;
    return -1;
}

static int wm_create_window(wm_state_t* wm, int x, int y, int w, int h,
                            u32 color, const char* title) {
    if (wm->win_count >= WM_MAX_WINDOWS) return -1;
    int slot = wm_alloc_slot(wm);
    if (slot == -1) return -1;

    window_t* win = &wm->wins[slot];
    win->active        = 1;
    win->x             = x;
    win->y             = y;
    win->w             = w;
    win->h             = h;
    win->client_w      = w - 2;
    win->client_h      = h - WM_TITLEBAR_H - 1;
    win->kernel_win_id = -1;
    win->client_buf    = 0;
    win->body_color    = color;
    win->owner_tid     = -1;
    win->applied_cw    = 0;
    win->applied_ch    = 0;
    win->last_resize_seq = 0;
    str_copy(win->title, title, sizeof(win->title));

    wm->z_order[wm->win_count++] = slot;
    return slot;
}

static int wm_launch_program(wm_state_t* wm, const desktop_icon_t* ic,
                             int cw, int ch, int base_x, int base_y) {
    if (wm->win_count >= WM_MAX_WINDOWS) return -1;

    wm_win_create_t cr;
    cr.win_id = -1;
    cr.buf    = 0;

    if (syscall3(SYS_WIN_CREATE, (u64)cw, (u64)(ch + 1), (u64)&cr) != 0 ||
        cr.win_id < 0 || !cr.buf) {
        return -1;
    }

    u32* ipc = cr.buf + (u32)ch * (u32)cw;
    for (int i = 0; i < WM_CLIENT_IPC_WORDS; i++) ipc[i] = 0;

    int tid = (int)syscall3(SYS_EXEC, (u64)ic->fullpath, cr.win_id, EXEC_MAGIC_WINDOW);
    if (tid <= 0) {
        syscall1(SYS_WIN_DESTROY, cr.win_id);
        return -1;
    }

    int slot = wm_alloc_slot(wm);
    if (slot == -1) {
        syscall1(SYS_WIN_DESTROY, (u64)cr.win_id);
        return -1;
    }

    int offset = (wm->next_win_id * 28) % 180;
    window_t* win = &wm->wins[slot];
    win->active          = 1;
    win->x               = base_x + offset;
    win->y               = base_y + offset;
    win->w               = cw + 2;
    win->h               = ch + WM_TITLEBAR_H + 1;
    win->client_w        = cw;
    win->client_h        = ch;
    win->kernel_win_id   = cr.win_id;
    win->client_buf      = cr.buf;
    win->body_color      = 0x001A202C;
    win->owner_tid       = tid;
    win->last_resize_seq = 0;
    win->applied_cw      = cw;
    win->applied_ch      = ch;
    str_copy(win->title, ic->label, sizeof(win->title));

    wm->z_order[wm->win_count++] = slot;
    wm->next_win_id++;
    return slot;
}

static void wm_bring_to_front(wm_state_t* wm, int z_pos) {
    if (z_pos < 0 || z_pos >= wm->win_count - 1) return;
    int win_idx = wm->z_order[z_pos];
    for (int i = z_pos; i < wm->win_count - 1; i++)
        wm->z_order[i] = wm->z_order[i + 1];
    wm->z_order[wm->win_count - 1] = win_idx;
}

static void wm_close_window(wm_state_t* wm, int z_pos) {
    if (z_pos < 0 || z_pos >= wm->win_count) return;
    int win_idx = wm->z_order[z_pos];

    if (wm->wins[win_idx].kernel_win_id >= 0) {
        syscall1(SYS_WIN_DESTROY, (u64)wm->wins[win_idx].kernel_win_id);
        wm->wins[win_idx].kernel_win_id = -1;
        wm->wins[win_idx].client_buf    = 0;
    }
    wm->wins[win_idx].active = 0;

    for (int i = z_pos; i < wm->win_count - 1; i++)
        wm->z_order[i] = wm->z_order[i + 1];
    wm->win_count--;

    if (wm->drag_win_idx   == win_idx) wm->drag_win_idx   = -1;
    if (wm->resize_win_idx == win_idx) { wm->resize_win_idx = -1; wm->resize_mode = 0; }
}

// Стало (button: 1 = ЛКМ, 2 = ПКМ, 4 = СКМ):
static void wm_send_click(window_t* w, int local_x, int local_y, u32 button) {
    if (!w->client_buf || w->kernel_win_id < 0) return;
    if (local_x < 0 || local_x >= w->client_w) return;
    if (local_y < 0 || local_y >= w->client_h) return;

    volatile u32* ipc =
        (volatile u32*)(w->client_buf + (u32)w->client_h * (u32)w->client_w);
    ipc[2] = (u32)local_x;
    ipc[3] = (u32)local_y;
    ipc[5] = button;
    ipc[0] = ipc[0] + 1;
}

static void wm_send_key(window_t* w, u64 key) {
    if (!w->client_buf || w->kernel_win_id < 0) return;
    volatile u32* ipc =
        (volatile u32*)(w->client_buf + (u32)w->client_h * (u32)w->client_w);
    ipc[4] = (u32)key;
    ipc[1] = ipc[1] + 1;
}

#endif