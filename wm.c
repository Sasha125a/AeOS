// wm.c — Ring 3 Window Manager для AeOS
// Живой ресайз + панель задач + меню Пуск.
#include "types.h"
#include "syscall.h"
#include "font8x8.h"
#include "ae_gfx.h"
#include "ae_str.h"
#include "ae_win.h"

/* ---------- Модификаторы клавиш ---------- */
#ifndef KEY_CTRL
#define KEY_CTRL   0x100ULL
#endif
#ifndef KEY_SHIFT
#define KEY_SHIFT  0x200ULL
#endif

/* ---------- Бэкбуфер ---------- */
#define MAX_FB_W 2048
#define MAX_FB_H 2048
static u32 g_backbuf[MAX_FB_W * MAX_FB_H];
static u32 g_scr_w = 1024;
static u32 g_scr_h = 768;
static gfx_t g_gfx;

/* ---------- Состояние WM ---------- */
static wm_state_t g_wm;

/* ---------- Иконки рабочего стола ---------- */
static desktop_icon_t g_icons[WM_MAX_ICONS];
static int g_icon_count       = 0;
static int g_selected_icon    = -1;
static int g_has_programs_dir = 0;

static const u32 g_icon_palette[8][2] = {
    { 0x003B82F6, 0x0093C5FD },
    { 0x0010B981, 0x006EE7B7 },
    { 0x00F59E0B, 0x00FDE68A },
    { 0x00EC4899, 0x00F9A8D4 },
    { 0x008B5CF6, 0x00C4B5FD },
    { 0x00EF4444, 0x00FCA5A5 },
    { 0x0006B6D4, 0x0067E8F9 },
    { 0x0084CC16, 0x00BEF264 },
};

static char g_list_buf[4096];
static char g_programs_fs[8]   = "";
static int  g_save_dialog_open = 0;
static char g_status_msg[64]   = "";

static int utf8_strlen(const char* s) {
    int count = 0;
    if (!s) return 0;
    while (*s) {
        if (((u8)*s & 0xC0) != 0x80) count++;
        s++;
    }
    return count;
}

/* ---------- Панель задач и меню Пуск ---------- */
#define TASKBAR_H         28
#define START_BTN_W       72
#define START_BTN_H       (TASKBAR_H - 4)
#define START_MENU_W      220
#define START_MENU_ITEM_H 32
#define START_MENU_ITEMS  2

static int g_start_menu_open = 0;
static int g_wm_layout_ru = 0;

static int work_bottom(void) {
    return (int)g_scr_h - TASKBAR_H;
}

/* ---------- Сканирование /programs ---------- */

static void scan_programs_folder(void) {
    g_icon_count = 0;

    const char* candidates[3] = { "fs2", "fs1", "fs0" };
    int found = 0;
    for (int i = 0; i < 3; i++) {
        if (make_syscall(SYS_VFS_CHDIR, (u64)candidates[i], 0, 0) == 0 &&
            make_syscall(SYS_VFS_CHDIR, (u64)"programs", 0, 0) == 0) {
            str_copy(g_programs_fs, candidates[i], sizeof(g_programs_fs));
            found = 1;
            break;
        }
    }

    if (!found) {
        make_syscall(SYS_DEBUG_LOG, (u64)"WM: /programs dir not found\n", 0, 0);
        g_has_programs_dir = 0;
        return;
    }
    g_has_programs_dir = 1;

    u64 len = make_syscall(SYS_VFS_LIST, (u64)g_list_buf, sizeof(g_list_buf), 0);
    if (len == (u64)-1 || len == 0) return;

    u64 p = 0;
    while (p < len && g_list_buf[p] && g_icon_count < WM_MAX_ICONS) {
        u64 line_start = p;
        while (p < len && g_list_buf[p] && g_list_buf[p] != '\n') p++;
        u64 line_end = p;
        if (p < len && g_list_buf[p] == '\n') p++;

        if (line_end - line_start > 7 &&
            g_list_buf[line_start + 0] == '[' &&
            g_list_buf[line_start + 1] == 'F' &&
            g_list_buf[line_start + 2] == 'I' &&
            g_list_buf[line_start + 3] == 'L' &&
            g_list_buf[line_start + 4] == 'E' &&
            g_list_buf[line_start + 5] == ']' &&
            g_list_buf[line_start + 6] == ' ') {

            char fname[32];
            int k = 0;
            u64 cur = line_start + 7;
            while (cur < line_end && g_list_buf[cur] != ' ' && k < 31) {
                fname[k++] = g_list_buf[cur++];
            }
            fname[k] = 0;

            if (ends_with_elf(fname)) {
                desktop_icon_t* ic = &g_icons[g_icon_count];
                str_copy(ic->filename, fname, sizeof(ic->filename));
                str_copy(ic->label, fname, sizeof(ic->label));

                int pos = 0;
                const char* fs_p = g_programs_fs;
                while (*fs_p && pos < 60) ic->fullpath[pos++] = *fs_p++;
                const char* mid = ":/programs/";
                while (*mid && pos < 60) ic->fullpath[pos++] = *mid++;
                const char* fn_p = fname;
                while (*fn_p && pos < 63) ic->fullpath[pos++] = *fn_p++;
                ic->fullpath[pos] = 0;

                int rows_per_col = (work_bottom() - 60) / 36;
                if (rows_per_col < 1) rows_per_col = 1;
                int col = g_icon_count / rows_per_col;
                int row = g_icon_count % rows_per_col;
                ic->x = 20 + col * 170;
                ic->y = 38 + row * 36;

                int pal = g_icon_count % 8;
                ic->col_main   = g_icon_palette[pal][0];
                ic->col_accent = g_icon_palette[pal][1];
                g_icon_count++;
            }
        }
    }
}

/* ---------- Сохранение логов ---------- */

static void save_logs_to_fs(const char* fs_name) {
    g_save_dialog_open = 0;

    if (make_syscall(SYS_VFS_CHDIR, (u64)fs_name, 0, 0) != 0) {
        str_copy(g_status_msg, "Ошибка: ФС не смонтирована!", sizeof(g_status_msg));
        make_syscall(SYS_DEBUG_LOG, (u64)"WM: Target FS not mounted\n", 0, 0);
    } else {
        u64 rc = make_syscall(SYS_DMESG_SAVE, (u64)"DMESG.TXT", 0, 0);
        if ((long long)rc >= 0) {
            str_copy(g_status_msg, "Сохранено: fsX:/DMESG.TXT", sizeof(g_status_msg));
            g_status_msg[12] = fs_name[2];
            make_syscall(SYS_DEBUG_LOG, (u64)"WM: Logs saved to DMESG.TXT\n", 0, 0);
        } else {
            str_copy(g_status_msg, "Ошибка rc=-X", sizeof(g_status_msg));
            g_status_msg[13] = (char)('0' + (int)(-(long long)rc));
            make_syscall(SYS_DEBUG_LOG, (u64)"WM: Failed to save logs\n", 0, 0);
        }
    }
}

/* ---------- Диалог сохранения ---------- */

static void draw_save_dialog(void) {
    int dw = 320, dh = 120;
    int dx = ((int)g_scr_w - dw) / 2;
    int dy = ((int)g_scr_h - dh) / 2;

    fill_rect_gfx(&g_gfx, dx + 4, dy + 4, dw, dh, WM_COL_SHADOW);
    fill_rect_gfx(&g_gfx, dx, dy, dw, dh, 0x00EDF2F7);
    fill_rect_gfx(&g_gfx, dx, dy, dw, WM_TITLEBAR_H, WM_COL_TITLE_FOCUS);
    draw_text_gfx(&g_gfx, "Сохранение логов (DMESG.TXT)", dx + 8, dy + 8, WM_COL_TEXT_WHITE);
    draw_rect_outline_gfx(&g_gfx, dx, dy, dw, dh, WM_COL_BORDER_FOCUS);

    draw_text_gfx(&g_gfx, "Выберите целевую файловую систему:", dx + 16, dy + 36, WM_COL_TEXT_DARK);

    const char* labels[3] = { "[0] fs0", "[1] fs1", "[2] fs2" };
    for (int i = 0; i < 3; i++) {
        int bx = dx + 16 + i * 98;
        int by = dy + 56;
        fill_rect_gfx(&g_gfx, bx, by, 88, 28, WM_COL_TITLE_FOCUS);
        draw_rect_outline_gfx(&g_gfx, bx, by, 88, 28, WM_COL_TEXT_DARK);
        draw_text_gfx(&g_gfx, labels[i], bx + 16, by + 10, WM_COL_TEXT_WHITE);
    }

    draw_text_gfx(&g_gfx, "Клавиши 0-2, клик, ESC — отмена",
                  dx + 16, dy + 96, 0x004A5568);
}

/* ---------- Иконки рабочего стола ---------- */

static void draw_desktop_icons(void) {
    for (int i = 0; i < g_icon_count; i++) {
        desktop_icon_t* ic = &g_icons[i];

        if (i == g_selected_icon) {
            fill_rect_gfx(&g_gfx, ic->x - 4, ic->y - 4,
                          WM_ICON_HIT_W, WM_ICON_HIT_H, WM_COL_ICON_SEL);
            draw_rect_outline_gfx(&g_gfx, ic->x - 4, ic->y - 4,
                                  WM_ICON_HIT_W, WM_ICON_HIT_H, WM_COL_TEXT_WHITE);
        }

        fill_rect_gfx(&g_gfx, ic->x, ic->y, 16, 16, ic->col_main);
        fill_rect_gfx(&g_gfx, ic->x + 2, ic->y + 2, 12, 3, WM_COL_TEXT_WHITE);
        fill_rect_gfx(&g_gfx, ic->x + 5, ic->y + 7, 6, 6, ic->col_accent);
        draw_rect_outline_gfx(&g_gfx, ic->x, ic->y, 16, 16, ic->col_accent);
        draw_text_gfx(&g_gfx, ic->label, ic->x + 22, ic->y + 4, WM_COL_TEXT_WHITE);
    }

    if (g_icon_count == 0 && g_has_programs_dir) {
        draw_text_gfx(&g_gfx, "Программы не найдены", 20, 38, 0x00A0AEC0);
    }
}

/* ---------- Копирование клиентского буфера в окно ---------- */

static void blit_window_client(const window_t* w) {
    if (!w->client_buf || w->client_w <= 0 || w->client_h <= 0) return;

    int dst_x0 = w->x + 1;
    int dst_y0 = w->y + WM_TITLEBAR_H;

    int copy_w = w->client_w;
    if (dst_x0 + copy_w > (int)g_scr_w) copy_w = (int)g_scr_w - dst_x0;
    if (copy_w <= 0) return;

    int wb = work_bottom();
    for (int cy = 0; cy < w->client_h; cy++) {
        int sy = dst_y0 + cy;
        if (sy < 22 || sy >= wb) continue;

        const u32* src_row = w->client_buf + (u32)cy * (u32)w->client_w;
        u32* dst_row = g_backbuf + (u32)sy * g_scr_w;

        for (int cx = 0; cx < copy_w; cx++) {
            int sx = dst_x0 + cx;
            if (sx < 0) continue;
            dst_row[sx] = src_row[cx];
        }
    }
}

/* ---------- Панель задач и меню Пуск ---------- */

static void draw_start_menu(void) {
    int mx = 8;
    int my = (int)g_scr_h - TASKBAR_H - START_MENU_ITEMS * START_MENU_ITEM_H - 8;
    int mh = START_MENU_ITEMS * START_MENU_ITEM_H + 8;

    fill_rect_gfx(&g_gfx, mx + 4, my + 4, START_MENU_W, mh, WM_COL_SHADOW);
    fill_rect_gfx(&g_gfx, mx, my, START_MENU_W, mh, 0x00EDF2F7);
    draw_rect_outline_gfx(&g_gfx, mx, my, START_MENU_W, mh, WM_COL_BORDER_FOCUS);

    const char* labels[START_MENU_ITEMS] = { "Сохранить логи", "Выключение" };
    for (int i = 0; i < START_MENU_ITEMS; i++) {
        int iy = my + 4 + i * START_MENU_ITEM_H;
        fill_rect_gfx(&g_gfx, mx + 4, iy, START_MENU_W - 8,
                      START_MENU_ITEM_H - 2, WM_COL_TITLE_FOCUS);
        draw_text_gfx(&g_gfx, labels[i], mx + 12, iy + 12, WM_COL_TEXT_WHITE);
    }
}

static void draw_taskbar(void) {
    int y = (int)g_scr_h - TASKBAR_H;

    fill_rect_gfx(&g_gfx, 0, y, (int)g_scr_w, TASKBAR_H, WM_COL_PANEL_BG);
    fill_rect_gfx(&g_gfx, 0, y, (int)g_scr_w, 1, 0x00303848);

    /* Кнопка Пуск */
    int bx = 4;
    int by = y + 2;
    u32 btn_col = g_start_menu_open ? 0x003182CE : 0x002B6CB0;
    fill_rect_gfx(&g_gfx, bx, by, START_BTN_W, START_BTN_H, btn_col);
    draw_rect_outline_gfx(&g_gfx, bx, by, START_BTN_W, START_BTN_H,
                          g_start_menu_open ? WM_COL_BORDER_FOCUS
                                            : WM_COL_TEXT_WHITE);
    draw_text_gfx(&g_gfx, "Пуск", bx + 22, by + 8, WM_COL_TEXT_WHITE);

    /* Список открытых окон */
    int tx = bx + START_BTN_W + 8;
    for (int z = 0; z < g_wm.win_count; z++) {
        int idx = g_wm.z_order[z];
        window_t* w = &g_wm.wins[idx];
        if (!w->active) continue;

        int tw = 140;
        if (tx + tw > (int)g_scr_w - 8) break;

        int is_focused = (z == g_wm.win_count - 1);
        u32 tcol = is_focused ? WM_COL_TITLE_FOCUS : WM_COL_TITLE_UNFOCUS;
        fill_rect_gfx(&g_gfx, tx, by, tw, START_BTN_H, tcol);
        draw_rect_outline_gfx(&g_gfx, tx, by, tw, START_BTN_H, WM_COL_TEXT_WHITE);

        char short_title[18];
        int k = 0;
        while (k < 16 && w->title[k]) { short_title[k] = w->title[k]; k++; }
        short_title[k] = 0;
        draw_text_gfx(&g_gfx, short_title, tx + 6, by + 8, WM_COL_TEXT_WHITE);

        tx += tw + 6;
    }

    if (g_start_menu_open) {
        draw_start_menu();
    }
}

/* ---------- Рендер рабочего стола ---------- */

static void render_desktop(void) {
    fill_rect_gfx(&g_gfx, 0, 0, (int)g_scr_w, (int)g_scr_h, WM_COL_DESKTOP);

    fill_rect_gfx(&g_gfx, 0, 0, (int)g_scr_w, 22, WM_COL_PANEL_BG);
    draw_text_gfx(&g_gfx,
                  "AeOS WM v6 | Ctrl+N Заметка  Ctrl+S Сохранить логи  Ctrl+Shift+Q Выкл | тяните края для ресайза",
                  10, 7, WM_COL_PANEL_TEXT);
    if (g_status_msg[0]) {
        draw_text_gfx(&g_gfx, g_status_msg, (int)g_scr_w - 240, 7, 0x006EE7B7);
    }

    draw_text_gfx(&g_gfx, g_wm_layout_ru ? "РУ" : "EN",
                  (int)g_scr_w - 36, 7, 0x00FDE68A);

    draw_desktop_icons();

    for (int z = 0; z < g_wm.win_count; z++) {
        int idx = g_wm.z_order[z];
        window_t* w = &g_wm.wins[idx];
        if (!w->active) continue;

        int is_focused = (z == g_wm.win_count - 1);
        u32 title_bg   = is_focused ? WM_COL_TITLE_FOCUS  : WM_COL_TITLE_UNFOCUS;
        u32 border_col = is_focused ? WM_COL_BORDER_FOCUS : WM_COL_BORDER_UNFOC;

        fill_rect_gfx(&g_gfx, w->x + 4, w->y + 4, w->w, w->h, WM_COL_SHADOW);
        fill_rect_gfx(&g_gfx, w->x, w->y, w->w, WM_TITLEBAR_H, title_bg);
        draw_text_gfx(&g_gfx, w->title, w->x + 8, w->y + 8, WM_COL_TEXT_WHITE);

        int btn_x = w->x + w->w - WM_CLOSE_BTN_W - 2;
        int btn_y = w->y + 2;
        fill_rect_gfx(&g_gfx, btn_x, btn_y, WM_CLOSE_BTN_W,
                      WM_TITLEBAR_H - 4, WM_COL_CLOSE_BTN);
        draw_text_gfx(&g_gfx, "X", btn_x + 6, btn_y + 6, WM_COL_TEXT_WHITE);

        if (w->client_buf) {
            blit_window_client(w);
        } else {
            fill_rect_gfx(&g_gfx, w->x, w->y + WM_TITLEBAR_H, w->w,
                          w->h - WM_TITLEBAR_H, w->body_color);
            draw_text_gfx(&g_gfx, "Пустое окно (нет клиента)",
                          w->x + 16, w->y + WM_TITLEBAR_H + 20, WM_COL_TEXT_DARK);
        }

        draw_rect_outline_gfx(&g_gfx, w->x, w->y, w->w, w->h, border_col);

        if (g_wm.resize_win_idx == idx) {
            draw_rect_outline_gfx(&g_gfx, w->x - 1, w->y - 1, w->w + 2, w->h + 2,
                                  0x00FFD700);
        }
    }

    if (g_save_dialog_open) {
        draw_save_dialog();
    }

    draw_taskbar();

    make_syscall(SYS_FB_BLIT, (u64)g_backbuf, g_scr_w, g_scr_h);
}

/* ---------- Определение края для ресайза ---------- */

#define RESIZE_BORDER         6
#define RESIZE_LIVE_THRESHOLD 8

static int hit_resize_edge(window_t* w, int mx, int my) {
    if (mx < w->x || mx >= w->x + w->w || my < w->y || my >= w->y + w->h)
        return 0;

    int near_l = (mx - w->x) < RESIZE_BORDER;
    int near_r = (w->x + w->w - mx) <= RESIZE_BORDER;
    int near_t = (my - w->y) < RESIZE_BORDER;
    int near_b = (w->y + w->h - my) <= RESIZE_BORDER;

    if (near_t && near_l) return 5;
    if (near_t && near_r) return 6;
    if (near_b && near_l) return 7;
    if (near_b && near_r) return 8;
    if (near_l) return 1;
    if (near_r) return 2;
    if (near_t) return 3;
    if (near_b) return 4;
    return 0;
}

/* ---------- Живой ресайз ---------- */

static void wm_apply_resize(window_t* w, int force) {
    if (!w || !w->active || w->owner_tid <= 0) return;

    int new_cw = w->w - 2;
    int new_ch = w->h - WM_TITLEBAR_H - 1;
    if (new_cw < 120) new_cw = 120;
    if (new_ch < 60)  new_ch = 60;

    int dw = new_cw - w->applied_cw;
    int dh = new_ch - w->applied_ch;
    if (dw < 0) dw = -dw;
    if (dh < 0) dh = -dh;
    if (!force && dw < RESIZE_LIVE_THRESHOLD && dh < RESIZE_LIVE_THRESHOLD)
        return;
    if (new_cw == w->applied_cw && new_ch == w->applied_ch) return;

    u32* old_buf = w->client_buf;
    int  old_cw  = w->client_w;
    int  old_ch  = w->client_h;

    wm_win_create_t cr;
    if (syscall3(SYS_WIN_CREATE, (u64)new_cw, (u64)(new_ch + 1), (u64)&cr) != 0)
        return;

    if (old_buf && old_cw > 0 && old_ch > 0) {
        int copy_w = (new_cw < old_cw) ? new_cw : old_cw;
        int copy_h = (new_ch < old_ch) ? new_ch : old_ch;
        for (int cy = 0; cy < copy_h; cy++) {
            const u32* src = old_buf + (u32)cy * (u32)old_cw;
            u32* dst = cr.buf + (u32)cy * (u32)new_cw;
            for (int cx = 0; cx < copy_w; cx++) dst[cx] = src[cx];
        }
    }

    int old_id = w->kernel_win_id;
    syscall2(SYS_WIN_BIND, (u64)cr.win_id, (u64)w->owner_tid);
    syscall1(SYS_WIN_DESTROY, (u64)old_id);

    w->kernel_win_id = cr.win_id;
    w->client_buf    = cr.buf;
    w->client_w      = new_cw;
    w->client_h      = new_ch;
    w->applied_cw    = new_cw;
    w->applied_ch    = new_ch;
}

/* ---------- Обработка мыши ---------- */

static void handle_mouse(mouse_state_t* ms, u8* prev_buttons, int* need_redraw) {
    static int last_x = -1, last_y = -1;

    u8  old_buttons  = *prev_buttons;
    int lmb_down     = (ms->buttons & 1) != 0;
    int lmb_pressed  = lmb_down && !(old_buttons & 1);
    int rmb_down     = (ms->buttons & 2) != 0;
    int rmb_pressed  = rmb_down && !(old_buttons & 2);

    if (lmb_pressed) {
        if (g_save_dialog_open) {
            int dw = 320, dh = 120;
            int dx = ((int)g_scr_w - dw) / 2;
            int dy = ((int)g_scr_h - dh) / 2;
            const char* fs_list[3] = { "fs0", "fs1", "fs2" };

            for (int i = 0; i < 3; i++) {
                int bx = dx + 16 + i * 98;
                int by = dy + 56;
                if (ms->x >= bx && ms->x < bx + 88 &&
                    ms->y >= by && ms->y < by + 28) {
                    save_logs_to_fs(fs_list[i]);
                    break;
                }
            }
            *prev_buttons = ms->buttons;
            *need_redraw = 1;
            return;
        }

        /* Панель задач и меню Пуск */
        int tb_y = (int)g_scr_h - TASKBAR_H;
        if (ms->y >= tb_y) {
            int bx = 4;
            int by = tb_y + 2;
            if (ms->x >= bx && ms->x < bx + START_BTN_W &&
                ms->y >= by && ms->y < by + START_BTN_H) {
                g_start_menu_open = !g_start_menu_open;
                *prev_buttons = ms->buttons;
                *need_redraw = 1;
                return;
            }

            int tx = bx + START_BTN_W + 8;
            for (int z = 0; z < g_wm.win_count; z++) {
                int idx = g_wm.z_order[z];
                window_t* w = &g_wm.wins[idx];
                if (!w->active) continue;

                int tw = 140;
                if (tx + tw > (int)g_scr_w - 8) break;

                if (ms->x >= tx && ms->x < tx + tw &&
                    ms->y >= by && ms->y < by + START_BTN_H) {
                    wm_bring_to_front(&g_wm, z);
                    g_start_menu_open = 0;
                    *prev_buttons = ms->buttons;
                    *need_redraw = 1;
                    return;
                }
                tx += tw + 6;
            }

            g_start_menu_open = 0;
            *prev_buttons = ms->buttons;
            *need_redraw = 1;
            return;
        }

        if (g_start_menu_open) {
            int mx = 8;
            int my = (int)g_scr_h - TASKBAR_H - START_MENU_ITEMS * START_MENU_ITEM_H - 8;
            int mh = START_MENU_ITEMS * START_MENU_ITEM_H + 8;

            if (ms->x >= mx && ms->x < mx + START_MENU_W &&
                ms->y >= my && ms->y < my + mh) {
                int rel_y = ms->y - (my + 4);
                int item = rel_y / START_MENU_ITEM_H;
                if (item >= 0 && item < START_MENU_ITEMS) {
                    if (item == 0) {
                        g_save_dialog_open = 1;
                        g_status_msg[0] = 0;
                    } else if (item == 1) {
                        make_syscall(SYS_POWEROFF, 0, 0, 0);
                        while (1) { __asm__ volatile("hlt"); }
                    }
                }
                g_start_menu_open = 0;
                *prev_buttons = ms->buttons;
                *need_redraw = 1;
                return;
            } else {
                g_start_menu_open = 0;
                *prev_buttons = ms->buttons;
                *need_redraw = 1;
                return;
            }
        }

        int hit_window = 0;

        for (int z = g_wm.win_count - 1; z >= 0; z--) {
            int idx = g_wm.z_order[z];
            window_t* w = &g_wm.wins[idx];
            if (!w->active) continue;

            int edge = hit_resize_edge(w, ms->x, ms->y);
            if (edge != 0) {
                hit_window = 1;
                g_selected_icon = -1;
                wm_bring_to_front(&g_wm, z);

                g_wm.resize_win_idx = idx;
                g_wm.resize_mode    = edge;
                g_wm.resize_start_x = ms->x;
                g_wm.resize_start_y = ms->y;
                g_wm.resize_orig_x  = w->x;
                g_wm.resize_orig_y  = w->y;
                g_wm.resize_orig_w  = w->w;
                g_wm.resize_orig_h  = w->h;
                break;
            }

            if (ms->x >= w->x && ms->x < w->x + w->w &&
                ms->y >= w->y && ms->y < w->y + w->h) {
                hit_window = 1;
                g_selected_icon = -1;
                wm_bring_to_front(&g_wm, z);

                int btn_x = w->x + w->w - WM_CLOSE_BTN_W - 2;
                if (ms->y < w->y + WM_TITLEBAR_H && ms->x >= btn_x) {
                    g_wm.drag_win_idx = -1;
                    wm_close_window(&g_wm, g_wm.win_count - 1);
                    *need_redraw = 1;
                } else if (ms->y < w->y + WM_TITLEBAR_H) {
                    g_wm.drag_win_idx = idx;
                    g_wm.drag_off_x   = ms->x - w->x;
                    g_wm.drag_off_y   = ms->y - w->y;
                } else if (w->client_buf && w->kernel_win_id >= 0) {
                    int local_x = ms->x - (w->x + 1);
                    int local_y = ms->y - (w->y + WM_TITLEBAR_H);
                    wm_send_click(w, local_x, local_y, 1);
                    syscall0(SYS_YIELD);
                }
                break;
            }
        }

        if (!hit_window) {
            int clicked_icon = -1;
            for (int i = 0; i < g_icon_count; i++) {
                desktop_icon_t* ic = &g_icons[i];
                if (ms->x >= ic->x - 4 && ms->x < ic->x - 4 + WM_ICON_HIT_W &&
                    ms->y >= ic->y - 4 && ms->y < ic->y - 4 + WM_ICON_HIT_H) {
                    clicked_icon = i;
                    break;
                }
            }
            g_selected_icon = clicked_icon;
            if (clicked_icon >= 0) {
                make_syscall(SYS_DEBUG_LOG, (u64)"WM: запуск ", 0, 0);
                make_syscall(SYS_DEBUG_LOG, (u64)g_icons[clicked_icon].fullpath, 0, 0);
                make_syscall(SYS_DEBUG_LOG, (u64)"\n", 0, 0);
                wm_launch_program(&g_wm, &g_icons[clicked_icon], 680, 440, 210, 50);
                syscall0(SYS_YIELD);
            }
        }
    }

    /* Правый клик мыши (ПКМ) по окну */
    if (rmb_pressed && !g_save_dialog_open) {
        g_start_menu_open = 0;
        for (int z = g_wm.win_count - 1; z >= 0; z--) {
            int idx = g_wm.z_order[z];
            window_t* w = &g_wm.wins[idx];
            if (!w->active) continue;

            if (ms->x >= w->x && ms->x < w->x + w->w &&
                ms->y >= w->y && ms->y < w->y + w->h) {
                g_selected_icon = -1;
                wm_bring_to_front(&g_wm, z);

                if (ms->y >= w->y + WM_TITLEBAR_H &&
                    w->client_buf && w->kernel_win_id >= 0) {
                    int local_x = ms->x - (w->x + 1);
                    int local_y = ms->y - (w->y + WM_TITLEBAR_H);
                    wm_send_click(w, local_x, local_y, 2);
                    syscall0(SYS_YIELD);
                }
                *need_redraw = 1;
                break;
            }
        }
    }

    if (!lmb_down) {
        g_wm.drag_win_idx = -1;

        if (g_wm.resize_win_idx >= 0) {
            window_t* rw = &g_wm.wins[g_wm.resize_win_idx];
            if (rw->active) {
                wm_apply_resize(rw, 1);
            }
            g_wm.resize_win_idx = -1;
            g_wm.resize_mode    = 0;
            *need_redraw = 1;
        }
    }

    /* Drag окна */
    if (lmb_down && g_wm.drag_win_idx >= 0 &&
        g_wm.wins[g_wm.drag_win_idx].active) {
        window_t* dw = &g_wm.wins[g_wm.drag_win_idx];
        dw->x = ms->x - g_wm.drag_off_x;
        dw->y = ms->y - g_wm.drag_off_y;

        if (dw->y < 22) dw->y = 22;
        if (dw->y > work_bottom() - WM_TITLEBAR_H)
            dw->y = work_bottom() - WM_TITLEBAR_H;
        if (dw->x < -(dw->w - 40)) dw->x = -(dw->w - 40);
        if (dw->x > (int)g_scr_w - 40) dw->x = (int)g_scr_w - 40;
    }

    /* Resize окна */
    if (lmb_down && g_wm.resize_win_idx >= 0 &&
        g_wm.wins[g_wm.resize_win_idx].active) {
        window_t* rw = &g_wm.wins[g_wm.resize_win_idx];
        int dx = ms->x - g_wm.resize_start_x;
        int dy = ms->y - g_wm.resize_start_y;

        int new_x = g_wm.resize_orig_x;
        int new_y = g_wm.resize_orig_y;
        int new_w = g_wm.resize_orig_w;
        int new_h = g_wm.resize_orig_h;

        switch (g_wm.resize_mode) {
            case 1: new_x += dx; new_w -= dx; break;
            case 2: new_w += dx; break;
            case 3: new_y += dy; new_h -= dy; break;
            case 4: new_h += dy; break;
            case 5: new_x += dx; new_w -= dx; new_y += dy; new_h -= dy; break;
            case 6: new_w += dx; new_y += dy; new_h -= dy; break;
            case 7: new_x += dx; new_w -= dx; new_h += dy; break;
            case 8: new_w += dx; new_h += dy; break;
        }

        if (new_w < 120) {
            if (g_wm.resize_mode == 1 || g_wm.resize_mode == 5 || g_wm.resize_mode == 7)
                new_x = g_wm.resize_orig_x + (g_wm.resize_orig_w - 120);
            new_w = 120;
        }
        if (new_h < 60) {
            if (g_wm.resize_mode == 3 || g_wm.resize_mode == 5 || g_wm.resize_mode == 6)
                new_y = g_wm.resize_orig_y + (g_wm.resize_orig_h - 60);
            new_h = 60;
        }

        int max_w = (int)g_scr_w - 16;
        int max_h = work_bottom() - WM_TITLEBAR_H - 22;
        if (new_w > max_w) new_w = max_w;
        if (new_h > max_h) new_h = max_h;
        if (new_y < 22) new_y = 22;
        if (new_y + new_h > work_bottom()) new_y = work_bottom() - new_h;
        if (new_x < 0) new_x = 0;

        rw->x = new_x;
        rw->y = new_y;
        rw->w = new_w;
        rw->h = new_h;

        wm_apply_resize(rw, 0);

        *need_redraw = 1;
    }

    int moved = (ms->x != last_x || ms->y != last_y);
    int btns  = (ms->buttons != old_buttons);
    last_x = ms->x;
    last_y = ms->y;
    *prev_buttons = ms->buttons;

    /* Перерисовываем рабочий стол только при клике или перетаскивании/ресайзе окна */
    if (btns || (moved && (g_wm.drag_win_idx >= 0 || g_wm.resize_win_idx >= 0))) {
        *need_redraw = 1;
    }
}

/* ---------- Обработка клавиатуры ---------- */

static void handle_keyboard(u64 key, int* need_redraw) {
    int ctrl  = (key & KEY_CTRL)  != 0;
    int shift = (key & KEY_SHIFT) != 0;
    u64 base  = key & ~(KEY_CTRL | KEY_SHIFT);

    /* --- Переключение раскладки --- */
    if (base == 0x0E) {
        g_wm_layout_ru = 1;
        *need_redraw = 1;
        return;
    }
    if (base == 0x0F) {
        g_wm_layout_ru = 0;
        *need_redraw = 1;
        return;
    }
    if ((base >= 0x0400 && base <= 0x04FF) || base == 0x2116) {
        g_wm_layout_ru = 1;
    } else if ((base >= 'a' && base <= 'z') || (base >= 'A' && base <= 'Z')) {
        g_wm_layout_ru = 0;
    }

    if (g_save_dialog_open) {
        if (base == '0')      save_logs_to_fs("fs0");
        else if (base == '1') save_logs_to_fs("fs1");
        else if (base == '2') save_logs_to_fs("fs2");
        else if (base == 27 || base == 'c' || base == 'C') {
            g_save_dialog_open = 0;
            g_status_msg[0] = 0;
        }
        *need_redraw = 1;
        return;
    }

    if (g_start_menu_open && (base == 27 || base == 'c' || base == 'C')) {
        g_start_menu_open = 0;
        *need_redraw = 1;
        return;
    }

    if (ctrl && shift && (base == 'q' || base == 'Q')) {
        make_syscall(SYS_POWEROFF, 0, 0, 0);
        while (1) { __asm__ volatile("hlt"); }
    }
    else if (ctrl && !shift && (base == 's' || base == 'S')) {
        g_save_dialog_open = 1;
        g_status_msg[0] = 0;
        *need_redraw = 1;
    }
    else if (ctrl && !shift && (base == 'n' || base == 'N')) {
        char title[16] = "Окно ";
        title[5] = (char)('0' + (g_wm.next_win_id % 10));
        title[6] = 0;
        int offset = (g_wm.next_win_id * 25) % 200;
        wm_create_window(&g_wm, 220 + offset, 50 + offset, 310, 190,
                         0x00EDF2F7, title);
        g_wm.next_win_id++;
        *need_redraw = 1;
    }
    else if (g_wm.win_count > 0) {
        window_t* top = &g_wm.wins[g_wm.z_order[g_wm.win_count - 1]];
        if (top->active && top->client_buf && top->kernel_win_id >= 0) {
            wm_send_key(top, key);
        }
    }
}

/* ---------- Опрос клиентских окон ---------- */

static void poll_client_windows(int* need_redraw) {
    for (int i = 0; i < WM_MAX_WINDOWS; i++) {
        window_t* w = &g_wm.wins[i];
        if (!w->active || w->kernel_win_id < 0) continue;

        wm_win_poll_t st;
        if (syscall2(SYS_WIN_POLL, (u64)w->kernel_win_id, (u64)&st) == 0) {
            if (st.closed) {
                for (int z = 0; z < g_wm.win_count; z++) {
                    if (g_wm.z_order[z] == i) {
                        wm_close_window(&g_wm, z);
                        *need_redraw = 1;
                        break;
                    }
                }
            } else if (st.dirty) {
                *need_redraw = 1;
            }
        }
    }
}

/* ---------- Лог разрешения ---------- */

static void log_fb_info(u32 w, u32 h, u32 p) {
    char buf[80];
    int i = 0;
    const char* pre = "WM: FB_INFO w=";
    while (*pre) buf[i++] = *pre++;
    char tmp[12];
    int t = 0;
    if (w == 0) tmp[t++] = '0';
    else { u32 v = w; while (v) { tmp[t++] = (char)('0' + v % 10); v /= 10; } }
    while (t) buf[i++] = tmp[--t];
    buf[i++] = ' '; buf[i++] = 'h'; buf[i++] = '=';
    if (h == 0) tmp[t++] = '0';
    else { u32 v = h; while (v) { tmp[t++] = (char)('0' + v % 10); v /= 10; } }
    while (t) buf[i++] = tmp[--t];
    buf[i++] = ' '; buf[i++] = 'p'; buf[i++] = '=';
    if (p == 0) tmp[t++] = '0';
    else { u32 v = p; while (v) { tmp[t++] = (char)('0' + v % 10); v /= 10; } }
    while (t) buf[i++] = tmp[--t];
    buf[i++] = '\n';
    buf[i] = 0;
    make_syscall(SYS_DEBUG_LOG, (u64)buf, 0, 0);
}

/* ---------- Точка входа ---------- */

void _start(void) {
    fb_info_t fb;
    u64 rc = make_syscall(SYS_FB_INFO, (u64)&fb, 0, 0);
    if (rc == 0 && fb.width != 0 && fb.height != 0) {
        log_fb_info(fb.width, fb.height, fb.pitch);
        g_scr_w = (fb.width  <= MAX_FB_W) ? fb.width  : MAX_FB_W;
        g_scr_h = (fb.height <= MAX_FB_H) ? fb.height : MAX_FB_H;
    }

    gfx_init(&g_gfx, g_backbuf, (int)g_scr_w, (int)g_scr_h);

    wm_state_init(&g_wm);
    scan_programs_folder();

    mouse_state_t ms = {
        (int)g_scr_w / 2, (int)g_scr_h / 2,
        (int)g_scr_w, (int)g_scr_h,
        0, 0
    };
    make_syscall(SYS_MOUSE_POLL, (u64)&ms, 0, 0);

    u8 prev_buttons = 0;
    render_desktop();

    while (1) {
        int need_redraw = 0;

        while (make_syscall(SYS_MOUSE_POLL, (u64)&ms, 0, 0) == 1) {
            handle_mouse(&ms, &prev_buttons, &need_redraw);
        }

        u64 key = make_syscall(SYS_READ_CHAR, 0, 0, 0);
        if (key != (u64)-1) {
            handle_keyboard(key, &need_redraw);
        }

        poll_client_windows(&need_redraw);

        if (need_redraw) {
            render_desktop();
            need_redraw = 0;
        }
        syscall0(SYS_YIELD);
    }
}