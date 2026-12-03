#include "klog_win.h"
#include "graphics.h"

static volatile u32* g_fb = 0;
static u32 g_scr_w = 0;
static u32 g_scr_h = 0;
static u32 g_pitch_px = 0;

static u32 g_win_x = 0;
static u32 g_win_y = 0;
static u32 g_win_w = 0;
static u32 g_win_h = 0;

#define FONT_W 8
#define FONT_H 10
#define PAD_X  8
#define PAD_Y  20

#define MAX_WIN_COLS 120
#define MAX_WIN_ROWS 64

static char g_win_buf[MAX_WIN_ROWS][MAX_WIN_COLS + 1];
static u32 g_cols = 0;
static u32 g_rows = 0;
static u32 g_cur_col = 0;
static u32 g_cur_row = 0;

#define COL_BG      0x00101622
#define COL_BORDER  0x003B82F6
#define COL_TITLE   0x001E293B
#define COL_TEXT    0x0038BDF8
#define COL_TITLE_T 0x00FFFFFF

static void fill_rect_fb(u32 x, u32 y, u32 w, u32 h, u32 color) {
    if (!g_fb) return;
    for (u32 dy = 0; dy < h; dy++) {
        if (y + dy >= g_scr_h) break;
        volatile u32* row = &g_fb[(y + dy) * g_pitch_px + x];
        for (u32 dx = 0; dx < w; dx++) {
            if (x + dx >= g_scr_w) break;
            row[dx] = color;
        }
    }
}

void klog_win_redraw(void) {
    if (!g_fb || g_win_w == 0 || g_win_h == 0) return;

    // Фон и рамка окна напрямую в FB
    fill_rect_fb(g_win_x, g_win_y, g_win_w, g_win_h, COL_BG);
    fill_rect_fb(g_win_x, g_win_y, g_win_w, 1, COL_BORDER);
    fill_rect_fb(g_win_x, g_win_y + g_win_h - 1, g_win_w, 1, COL_BORDER);
    fill_rect_fb(g_win_x, g_win_y, 1, g_win_h, COL_BORDER);
    fill_rect_fb(g_win_x + g_win_w - 1, g_win_y, 1, g_win_h, COL_BORDER);

    // Заголовок окна
    fill_rect_fb(g_win_x + 1, g_win_y + 1, g_win_w - 2, 16, COL_TITLE);
    draw_string_sw("Kernel Log (UART)", g_win_x + 6, g_win_y + 5, COL_TITLE_T);

    // Текст лога напрямую через CPU (без GPU)
    for (u32 r = 0; r < g_rows; r++) {
        if (g_win_buf[r][0] != 0) {
            draw_string_sw(g_win_buf[r], g_win_x + PAD_X, g_win_y + PAD_Y + r * FONT_H, COL_TEXT);
        }
    }
}

void klog_win_init(u64 fb_addr, u32 width, u32 height, u32 pitch_pixels) {
    if (!fb_addr || width < 400 || height < 300) return;

    g_fb = (volatile u32*)(uptr)fb_addr;
    g_scr_w = width;
    g_scr_h = height;
    g_pitch_px = pitch_pixels;

    // Окно посередине экрана со сдвигом вправо
    g_win_w = width / 2;
    g_win_h = height / 2;
    g_win_x = (width - g_win_w) / 2 + (width / 6);
    if (g_win_x + g_win_w > width - 16) {
        g_win_x = width - g_win_w - 16;
    }
    g_win_y = (height - g_win_h) / 2;

    g_cols = (g_win_w - PAD_X * 2) / FONT_W;
    if (g_cols > MAX_WIN_COLS) g_cols = MAX_WIN_COLS;
    g_rows = (g_win_h - PAD_Y - 8) / FONT_H;
    if (g_rows > MAX_WIN_ROWS) g_rows = MAX_WIN_ROWS;

    g_cur_col = 0;
    g_cur_row = 0;
    for (u32 r = 0; r < MAX_WIN_ROWS; r++) {
        for (u32 c = 0; c <= MAX_WIN_COLS; c++) g_win_buf[r][c] = 0;
    }

    klog_win_redraw();
}

static void klog_scroll_up(void) {
    for (u32 r = 0; r < g_rows - 1; r++) {
        for (u32 c = 0; c <= g_cols; c++) {
            g_win_buf[r][c] = g_win_buf[r + 1][c];
        }
    }
    for (u32 c = 0; c <= g_cols; c++) {
        g_win_buf[g_rows - 1][c] = 0;
    }

    // Быстрый сдвиг пикселей внутри окна
    u32 text_x = g_win_x + PAD_X;
    u32 text_y = g_win_y + PAD_Y;
    u32 text_w = g_cols * FONT_W;
    u32 text_h = g_rows * FONT_H;

    for (u32 y = 0; y < text_h - FONT_H; y++) {
        volatile u32* dst = &g_fb[(text_y + y) * g_pitch_px + text_x];
        volatile u32* src = &g_fb[(text_y + y + FONT_H) * g_pitch_px + text_x];
        for (u32 x = 0; x < text_w; x++) dst[x] = src[x];
    }
    fill_rect_fb(text_x, text_y + (g_rows - 1) * FONT_H, text_w, FONT_H, COL_BG);
}

void klog_win_putc(char c) {
    if (!g_fb || g_cols == 0 || g_rows == 0) return;
    if (c == '\r') return;

    if (c == '\n') {
        g_cur_col = 0;
        g_cur_row++;
    } else {
        if (g_cur_col < g_cols && g_cur_row < g_rows) {
            g_win_buf[g_cur_row][g_cur_col] = c;
            g_win_buf[g_cur_row][g_cur_col + 1] = 0;

            u32 px = g_win_x + PAD_X + g_cur_col * FONT_W;
            u32 py = g_win_y + PAD_Y + g_cur_row * FONT_H;
            fill_rect_fb(px, py, FONT_W, FONT_H, COL_BG);
            draw_char_sw(c, px, py, COL_TEXT);
        }
        g_cur_col++;
        if (g_cur_col >= g_cols) {
            g_cur_col = 0;
            g_cur_row++;
        }
    }

    if (g_cur_row >= g_rows) {
        klog_scroll_up();
        g_cur_row = g_rows - 1;
    }
}