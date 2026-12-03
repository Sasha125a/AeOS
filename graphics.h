// graphics.h
#ifndef GRAPHICS_H
#define GRAPHICS_H

#include "boot_info.h"

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

#define NULL ((void*)0)

// Инициализация графики
void graphics_init(u32* framebuffer, u32 width, u32 height);
void graphics_init_double_buffer(void);
void graphics_set_pitch(u32 pitch);
u32 graphics_get_pitch(void);

// Получение размеров экрана
u32 graphics_get_width(void);
u32 graphics_get_height(void);

// Базовые функции рисования
void draw_pixel(u32 x, u32 y, u32 color);
void draw_rect(u32 x, u32 y, u32 w, u32 h, u32 color);
void draw_border(u32 x, u32 y, u32 w, u32 h, u32 color, u32 thickness);
void clear_screen(u32 color);

// Двойная буферизация
void swap_buffers(void);
void save_background(u32 x, u32 y, u32 w, u32 h);
void restore_background(u32 x, u32 y, u32 w, u32 h);

// Дополнительные фигуры
void draw_circle(u32 cx, u32 cy, u32 radius, u32 color);
void draw_line(u32 x1, u32 y1, u32 x2, u32 y2, u32 color);
void draw_triangle(u32 x1, u32 y1, u32 x2, u32 y2, u32 x3, u32 y3, u32 color);

// Текстовый вывод (поддержка UTF-8)
void draw_char(char c, u32 x, u32 y, u32 color);
void draw_string(const char* str, u32 x, u32 y, u32 color);
void draw_utf8_string(const char* str, u32 x, u32 y, u32 color);
void draw_char_with_backup(char c, u32 x, u32 y, u32 color);
void erase_char(u32 x, u32 y);

void* graphics_get_framebuffer(void);
u32* graphics_get_backbuffer(void);

// Строковые функции
int strlen(const char* str);

// Цвета (RGB)
#define COLOR_BLACK      0x00000000
#define COLOR_WHITE      0x00FFFFFF
#define COLOR_RED        0x00FF0000
#define COLOR_GREEN      0x0000FF00
#define COLOR_BLUE       0x000000FF
#define COLOR_YELLOW     0x00FFFF00
#define COLOR_CYAN       0x0000FFFF
#define COLOR_MAGENTA    0x00FF00FF
#define COLOR_ORANGE     0x00FFA500
#define COLOR_GRAY       0x00808080
#define COLOR_LIGHTGRAY  0x00C0C0C0
#define COLOR_DARKGRAY   0x00808080
#define TERM_COLOR_GRAY     COLOR_DARKGRAY
#define TERM_COLOR_YELLOW COLOR_YELLOW
#define COLOR_INFO       0x00FFA500

// Размер буфера для сохранения фона (максимум символов на экране)
#define MAX_SAVED_BG  (1024 * 8)  // 1024x768 / 8x8 = ~12,000

void mouse_cursor_update(int new_x, int new_y, u8 buttons);
void mouse_cursor_hide(void);

/* Прямая программная отрисовка в фреймбуфер (без GPU и синхронизации — для klog_win) */
void draw_pixel_sw(u32 x, u32 y, u32 color);
void draw_rect_sw(u32 x, u32 y, u32 w, u32 h, u32 color);
void draw_char_sw(char c, u32 x, u32 y, u32 color);
void draw_string_sw(const char* str, u32 x, u32 y, u32 color);

void graphics_blit_argb(const u32* src, u32 src_w, u32 src_h, u32 src_pitch_px);

#endif // GRAPHICS_H