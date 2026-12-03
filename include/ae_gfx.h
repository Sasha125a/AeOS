#ifndef AEOS_GRAPHICS_H
#define AEOS_GRAPHICS_H

#include "types.h"
#include "font8x8.h"

// Контекст рисования: произвольный буфер + его размеры.
// Позволяет одной и той же графике работать и в WM (backbuffer),
// и в клиентских окнах (SHM-буфер приложения).
typedef struct {
    u32* buf;
    int  width;
    int  height;
} gfx_t;

static inline void gfx_init(gfx_t* g, u32* buf, int w, int h) {
    g->buf    = buf;
    g->width  = w;
    g->height = h;
}

static void fill_rect_gfx(gfx_t* g, int x, int y, int w, int h, u32 color) {
    if (!g->buf) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > g->width)  w = g->width  - x;
    if (y + h > g->height) h = g->height - y;
    if (w <= 0 || h <= 0) return;

    for (int py = y; py < y + h; py++) {
        u32* row = g->buf + py * g->width;
        for (int px = x; px < x + w; px++) row[px] = color;
    }
}

static void put_pixel_gfx(gfx_t* g, int x, int y, u32 color) {
    if (x >= 0 && y >= 0 && x < g->width && y < g->height) {
        g->buf[y * g->width + x] = color;
    }
}

static void draw_rect_outline_gfx(gfx_t* g, int x, int y, int w, int h, u32 color) {
    fill_rect_gfx(g, x, y, w, 1, color);
    fill_rect_gfx(g, x, y + h - 1, w, 1, color);
    fill_rect_gfx(g, x, y, 1, h, color);
    fill_rect_gfx(g, x + w - 1, y, 1, h, color);
}

static void draw_char_unicode_gfx(gfx_t* g, u32 cp, int x, int y, u32 color) {
    const u8* glyph = font8x8_get_glyph(cp);
    for (int py = 0; py < 8; py++) {
        u8 bits = glyph[py];
        for (int px = 0; px < 8; px++) {
            if (bits & (1 << (7 - px))) {
                put_pixel_gfx(g, x + px, y + py, color);
            }
        }
    }
}

static void draw_char_gfx(gfx_t* g, char c, int x, int y, u32 color) {
    draw_char_unicode_gfx(g, (u8)c, x, y, color);
}

// Декодирует следующий UTF-8 символ из строки *ps и сдвигает указатель
static inline u32 utf8_next_cp(const char** ps) {
    const u8* p = (const u8*)(*ps);
    u8 b0 = p[0];
    if (b0 == 0) return 0;

    if (b0 < 0x80) {
        *ps += 1;
        return b0;
    }
    if ((b0 & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) {
        *ps += 2;
        return ((u32)(b0 & 0x1F) << 6) | (u32)(p[1] & 0x3F);
    }
    if ((b0 & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
        *ps += 3;
        return ((u32)(b0 & 0x0F) << 12) | ((u32)(p[1] & 0x3F) << 6) | (u32)(p[2] & 0x3F);
    }
    *ps += 1;
    return '?';
}

static void draw_text_gfx(gfx_t* g, const char* s, int x, int y, u32 color) {
    while (*s) {
        u32 cp = utf8_next_cp(&s);
        if (!cp) break;
        draw_char_unicode_gfx(g, cp, x, y, color);
        x += 8;
    }
}

// ---------- Иконки (общие для проводника и WM) ----------
// Палитра иконок папок
#define ICON_COL_FOLDER_BACK 0xFFD99B26
#define ICON_COL_FOLDER_MAIN 0xFFF9E2AF
#define ICON_COL_FILE_BODY   0xFFECEFF4
#define ICON_COL_FILE_FOLD   0xFFBAC2DE
#define ICON_COL_FILE_LINE   0xFF9399B2

static void draw_folder_icon_gfx(gfx_t* g, int x, int y) {
    fill_rect_gfx(g, x + 2, y,     16, 5,  ICON_COL_FOLDER_BACK);
    fill_rect_gfx(g, x,     y + 4, 44, 28, ICON_COL_FOLDER_BACK);
    fill_rect_gfx(g, x,     y + 9, 44, 23, ICON_COL_FOLDER_MAIN);
    fill_rect_gfx(g, x + 1, y + 9, 42, 2,  0xFFFFF3D1);
}

static void draw_file_icon_gfx(gfx_t* g, int x, int y) {
    fill_rect_gfx(g, x,      y,      24, 38, ICON_COL_FILE_BODY);
    fill_rect_gfx(g, x + 24, y + 8,  8,  30, ICON_COL_FILE_BODY);
    fill_rect_gfx(g, x + 24, y,      8,  8,  ICON_COL_FILE_FOLD);
    fill_rect_gfx(g, x + 5,  y + 12, 18, 2,  ICON_COL_FILE_LINE);
    fill_rect_gfx(g, x + 5,  y + 18, 22, 2,  ICON_COL_FILE_LINE);
    fill_rect_gfx(g, x + 5,  y + 24, 15, 2,  ICON_COL_FILE_LINE);
}

// ---------- Курсор мыши ----------
static const u16 cursor_mask[16] = {
    0x800, 0xC00, 0xE00, 0xF00,
    0xF80, 0xFC0, 0xFE0, 0xFF0,
    0xFF8, 0xFFC, 0xFE0, 0xEE0,
    0xC70, 0x070, 0x038, 0x038
};
static const u16 cursor_fill[16] = {
    0x000, 0x400, 0x600, 0x700,
    0x780, 0x7C0, 0x7E0, 0x7F0,
    0x7F8, 0x7C0, 0x6C0, 0x460,
    0x060, 0x030, 0x030, 0x000
};

static void draw_cursor_gfx(gfx_t* g, int mx, int my, u8 buttons,
                            u32 col_fill, u32 col_press, u32 col_edge) {
    u32 fill = (buttons & 1) ? col_press : col_fill;
    for (int py = 0; py < 16; py++) {
        u16 m = cursor_mask[py];
        u16 f = cursor_fill[py];
        for (int px = 0; px < 12; px++) {
            u16 bit = 1u << (11 - px);
            if (f & bit)      put_pixel_gfx(g, mx + px, my + py, fill);
            else if (m & bit) put_pixel_gfx(g, mx + px, my + py, col_edge);
        }
    }
}

#endif