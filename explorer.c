// explorer.c — Графический «Проводник» для AeOS с приёмом событий от WM
#include "types.h"
#include "syscall.h"
#include "font8x8.h"
#include "ae_gfx.h"
#include "ae_str.h"
#include "ae_win.h"

#define MAX_ITEMS 64

typedef struct {
    char name[64];
    char target[64];
    int  is_dir;
} fs_item_t;

static client_win_attach_t g_win;
static gfx_t  g_gfx;
static int    g_view_h = 0;
static fs_item_t g_items[MAX_ITEMS];
static int    g_item_count = 0;
static int    g_selected   = 0;
static char   g_cwd[256];

/* Цвета проводника */
#define COL_BG          0xFF1E1E2E
#define COL_TOOLBAR     0xFF2A2A3C
#define COL_BORDER      0xFF45475A
#define COL_SEL_BG      0xFF3B4261
#define COL_SEL_BORDER  0xFF89B4FA
#define COL_TEXT        0xFFCDD6F4
#define COL_TEXT_DIM    0xFFA6ADC8
#define COL_BTN_BG      0xFF313244

/* ---------- Обновление каталога ---------- */

static void refresh_dir(void) {
    static char raw_list[4096];

    for (int i = 0; i < (int)sizeof(g_cwd); i++) g_cwd[i] = 0;
    syscall2(SYS_VFS_PWD, (u64)g_cwd, sizeof(g_cwd));

    g_item_count = 0;
    g_selected   = 0;

    int in_root = (g_cwd[0] == '/' && g_cwd[1] == 0);
    if (!in_root) {
        str_copy(g_items[0].name,   "..", 64);
        str_copy(g_items[0].target, "..", 64);
        g_items[0].is_dir = 1;
        g_item_count = 1;
    }

    for (int i = 0; i < (int)sizeof(raw_list); i++) raw_list[i] = 0;
    long n = (long)syscall2(SYS_VFS_LIST, (u64)raw_list, sizeof(raw_list));
    if (n <= 0) return;

    char* p = raw_list;
    while (*p && g_item_count < MAX_ITEMS) {
        char* line_end = p;
        while (*line_end && *line_end != '\n') line_end++;
        char saved = *line_end;
        *line_end = 0;

        int is_dir = -1;
        const char* body = 0;
        if (p[0] == '[' && p[1] == 'D' && p[2] == 'I' && p[3] == 'R' && p[4] == ']') {
            is_dir = 1; body = p + 5;
        } else if (p[0] == '[' && p[1] == 'F' && p[2] == 'I' && p[3] == 'L' && p[4] == 'E' && p[5] == ']') {
            is_dir = 0; body = p + 6;
        }

        if (is_dir >= 0 && body) {
            while (*body == ' ') body++;
            fs_item_t* it = &g_items[g_item_count];
            it->is_dir = is_dir;
            str_copy(it->name, body, 64);

            if (is_dir && in_root) {
                int k = 0;
                while (body[k] && body[k] != ' ' && k < 63) { it->target[k] = body[k]; k++; }
                it->target[k] = 0;
            } else if (!is_dir) {
                str_copy(it->target, body, 64);
                int len = str_len(it->name);
                for (int k = len - 1; k > 1; k--) {
                    if (it->name[k] == '(' && it->name[k - 1] == ' ') {
                        it->name[k - 1] = 0;
                        it->target[k - 1] = 0;
                        break;
                    }
                }
            } else {
                str_copy(it->target, body, 64);
            }
            g_item_count++;
        }

        if (saved == 0) break;
        p = line_end + 1;
    }
}

/* ---------- Навигация ---------- */

static void open_selected(void) {
    if (g_item_count == 0 || g_selected < 0 || g_selected >= g_item_count) return;
    fs_item_t* it = &g_items[g_selected];
    if (it->is_dir && (long)syscall1(SYS_VFS_CHDIR, (u64)it->target) == 0) {
        refresh_dir();
    }
}

static void go_up(void) {
    if (g_cwd[0] == '/' && g_cwd[1] == 0) return;
    if ((long)syscall1(SYS_VFS_CHDIR, (u64)"..") == 0) {
        refresh_dir();
    }
}

/* ---------- Геометрия сетки ---------- */

#define TOOLBAR_H   34
#define CELL_W      96
#define CELL_H      84
#define GRID_PAD_X  14
#define GRID_PAD_Y  (TOOLBAR_H + 12)

static int get_cols(void) {
    int cols = (g_win.width - GRID_PAD_X * 2) / CELL_W;
    return (cols < 1) ? 1 : cols;
}

/* ---------- Отрисовка ---------- */

static void render(void) {
    if (!g_win.buf) return;

    fill_rect_gfx(&g_gfx, 0, 0, g_win.width, g_view_h, COL_BG);

    /* Тулбар */
    fill_rect_gfx(&g_gfx, 0, 0, g_win.width, TOOLBAR_H, COL_TOOLBAR);
    fill_rect_gfx(&g_gfx, 0, TOOLBAR_H - 1, g_win.width, 1, COL_BORDER);

    fill_rect_gfx(&g_gfx, 8, 5, 58, 24, COL_BTN_BG);
    draw_rect_outline_gfx(&g_gfx, 8, 5, 58, 24, COL_BORDER);
    draw_text_gfx(&g_gfx, "< Back", 13, 13, COL_TEXT);

    fill_rect_gfx(&g_gfx, 74, 5, g_win.width - 82, 24, COL_BG);
    draw_rect_outline_gfx(&g_gfx, 74, 5, g_win.width - 82, 24, COL_BORDER);
    draw_text_gfx(&g_gfx, g_cwd, 82, 13, COL_TEXT);

    /* Сетка иконок */
    int cols = get_cols();
    if (g_item_count == 0) {
        draw_text_gfx(&g_gfx, "(Empty folder)", 20, GRID_PAD_Y + 10, COL_TEXT_DIM);
    }

    for (int i = 0; i < g_item_count; i++) {
        int col = i % cols;
        int row = i / cols;
        int cx  = GRID_PAD_X + col * CELL_W;
        int cy  = GRID_PAD_Y + row * CELL_H;
        if (cy + CELL_H > g_view_h) break;

        if (i == g_selected) {
            fill_rect_gfx(&g_gfx, cx + 2, cy + 2, CELL_W - 4, CELL_H - 4, COL_SEL_BG);
            draw_rect_outline_gfx(&g_gfx, cx + 2, cy + 2, CELL_W - 4, CELL_H - 4,
                                  COL_SEL_BORDER);
        }

        if (g_items[i].is_dir) {
            draw_folder_icon_gfx(&g_gfx, cx + (CELL_W - 44) / 2, cy + 10);
        } else {
            draw_file_icon_gfx(&g_gfx, cx + (CELL_W - 32) / 2, cy + 8);
        }

        char label[16];
        int len = str_len(g_items[i].name);
        if (len <= 10) {
            str_copy(label, g_items[i].name, 12);
        } else {
            for (int k = 0; k < 8; k++) label[k] = g_items[i].name[k];
            label[8] = '.'; label[9] = '.'; label[10] = 0;
        }
        int tx = cx + (CELL_W - str_len(label) * 8) / 2;
        draw_text_gfx(&g_gfx, label, tx, cy + 54, COL_TEXT);
    }

    wm_win_present(g_win.win_id);
}

/* ---------- Точка входа ---------- */

void _start(void) {
    if (wm_win_attach(&g_win) != 0 || !g_win.buf) {
        syscall1(SYS_EXIT, 1);
    }

    /* Последняя строка буфера (y = height - 1) — канал событий от WM */
    g_view_h = g_win.height - 1;
    gfx_init(&g_gfx, g_win.buf, g_win.width, g_view_h);

    volatile u32* ipc = wm_client_ipc(g_win.buf, g_win.width, g_win.height);
    u32 last_click_seq = ipc[0];
    u32 last_key_seq   = ipc[1];
    int last_clicked   = -1;

    /* Начинаем обзор с самого корня "/" */
    syscall1(SYS_VFS_CHDIR, (u64)"/");
    refresh_dir();
    render();

    for (;;) {
        int need_redraw = 0;

        /* 1. Клики от WM (уже в локальных координатах окна!) */
        u32 cur_click = ipc[0];
        if (cur_click != last_click_seq) {
            last_click_seq = cur_click;
            int mx = (int)ipc[2];
            int my = (int)ipc[3];

            if (mx >= 8 && mx < 66 && my >= 5 && my < 29) {
                go_up();
                last_clicked = -1;
                need_redraw = 1;
            } else if (mx >= GRID_PAD_X && my >= GRID_PAD_Y) {
                int cols = get_cols();
                int col  = (mx - GRID_PAD_X) / CELL_W;
                int row  = (my - GRID_PAD_Y) / CELL_H;
                int idx  = row * cols + col;
                if (col < cols && idx >= 0 && idx < g_item_count) {
                    if (last_clicked == idx) {
                        g_selected = idx;
                        open_selected();
                        last_clicked = -1;
                    } else {
                        g_selected = idx;
                        last_clicked = idx;
                    }
                    need_redraw = 1;
                }
            }
        }

        /* 2. Клавиши от WM */
        u32 cur_key = ipc[1];
        if (cur_key != last_key_seq) {
            last_key_seq = cur_key;
            int ch   = (int)ipc[4];
            int cols = get_cols();
            if (ch == '\n' || ch == '\r') {
                open_selected();
                need_redraw = 1;
            } else if (ch == '\b' || ch == 127) {
                go_up();
                need_redraw = 1;
            } else if (ch == 'd' || ch == 'D') {
                if (g_selected + 1 < g_item_count) { g_selected++; need_redraw = 1; }
            } else if (ch == 'a' || ch == 'A') {
                if (g_selected > 0) { g_selected--; need_redraw = 1; }
            } else if (ch == 's' || ch == 'S') {
                if (g_selected + cols < g_item_count) { g_selected += cols; need_redraw = 1; }
            } else if (ch == 'w' || ch == 'W') {
                if (g_selected - cols >= 0) { g_selected -= cols; need_redraw = 1; }
            }
        }

        static u32 idle_ticks = 0;
        if (need_redraw) {
            render();
            idle_ticks = 0;
        } else {
            idle_ticks++;
            if ((idle_ticks & 0x1F) == 0) {
                /* Периодически проверяем, не закрыл ли WM окно */
                if (wm_win_present(g_win.win_id) != 0) {
                    syscall1(SYS_EXIT, 0);
                }
            }
            syscall0(SYS_YIELD);
        }
    }
}