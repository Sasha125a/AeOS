// terminal.c — терминал для AeOS с динамической памятью и авто-перепривязкой
// при живом ресайзе окна (WM пересоздаёт SHM на каждом шаге перетаскивания).
#include "types.h"
#include "syscall.h"
#include "ae_gfx.h"
#include "ae_str.h"
#include "ae_win.h"
#include "ae_mem.h"

#define COL_BG        0x00101218
#define COL_TITLE     0x001E90FF
#define COL_TEXT      0x00D0D8E0
#define COL_DIM       0x00708090
#define COL_CURSOR    0x00F0F4F8
#define COL_ERR       0x00FF6B6B
#define COL_SEP       0x00303848

#define MARGIN_X      8
#define MARGIN_Y      6
#define LINE_H        10
#define CHAR_W        8

#define MAX_LINES     128
#define INIT_IN_CAP   64

static void klog(const char* msg) {
    syscall2(SYS_DEBUG_LOG, (u64)(uptr)msg, 0);
}

static void klog_ptr(const char* prefix, void* ptr) {
    char buf[96];
    int p = 0;
    while (prefix[p] && p < 64) { buf[p] = prefix[p]; p++; }
    buf[p++] = '0';
    buf[p++] = 'x';
    u64 val = (u64)(uptr)ptr;
    const char* hex = "0123456789ABCDEF";
    for (int shift = 60; shift >= 0; shift -= 4)
        buf[p++] = hex[(val >> shift) & 0xF];
    buf[p++] = '\n';
    buf[p]   = 0;
    klog(buf);
}

static client_win_attach_t g_win;
static gfx_t                g_gfx;
static int                  g_view_h;
static int                  g_view_w;

static volatile u32*        g_ipc = 0;
static u32                  g_last_click = 0;
static u32                  g_last_key   = 0;

static char** g_lines      = NULL;
static int    g_line_count = 0;
static int    g_line_head  = 0;

static char*  g_input      = NULL;
static int    g_input_len  = 0;
static int    g_input_cap  = 0;

static u32    g_tick       = 0;
static int    g_cursor_on  = 1;
static int    g_focused    = 1;

static int    g_present_fail = 0;
static int    g_attach_tick  = 0;

static int term_mem_init(void) {
    klog("[Terminal] Initializing dynamic heap via SYS_MMAP...\n");

    g_lines = (char**)calloc(MAX_LINES, sizeof(char*));
    if (!g_lines) {
        klog("[Terminal] ERROR: calloc failed for g_lines!\n");
        return -1;
    }
    klog_ptr("[Terminal] g_lines allocated at ", g_lines);

    g_input_cap = INIT_IN_CAP;
    g_input = (char*)malloc((u64)g_input_cap);
    if (!g_input) {
        klog("[Terminal] ERROR: malloc failed for g_input!\n");
        free(g_lines);
        g_lines = NULL;
        return -1;
    }
    g_input[0] = 0;
    klog_ptr("[Terminal] g_input allocated at ", g_input);
    return 0;
}

static void hist_clear(void) {
    if (!g_lines) return;
    int freed = 0;
    for (int i = 0; i < MAX_LINES; i++) {
        if (g_lines[i]) { free(g_lines[i]); g_lines[i] = NULL; freed++; }
    }
    g_line_count = 0;
    g_line_head  = 0;
    if (freed > 0) klog("[Terminal] hist_clear: freed all dynamic line buffers\n");
}

static void term_mem_shutdown(void) {
    klog("[Terminal] Releasing all heap memory before exit...\n");
    hist_clear();
    if (g_lines) { klog_ptr("[Terminal] free g_lines at ", g_lines); free(g_lines); g_lines = NULL; }
    if (g_input) { klog_ptr("[Terminal] free g_input at ", g_input); free(g_input); g_input = NULL; }
}

static void hist_push_len(const char* s, int len) {
    if (!g_lines) return;

    int idx;
    if (g_line_count < MAX_LINES) {
        idx = (g_line_head + g_line_count) % MAX_LINES;
        g_line_count++;
    } else {
        idx = g_line_head;
        g_line_head = (g_line_head + 1) % MAX_LINES;
        if (g_lines[idx]) { free(g_lines[idx]); g_lines[idx] = NULL; }
    }

    char* copy = (char*)malloc((u64)(len + 1));
    if (!copy) {
        klog("[Terminal] WARNING: malloc failed in hist_push_len\n");
        return;
    }
    for (int i = 0; i < len; i++) copy[i] = s[i];
    copy[len] = 0;
    g_lines[idx] = copy;
}

static void term_print_wrapped(const char* s) {
    int max_cols = (g_view_w - 2 * MARGIN_X) / CHAR_W;
    if (max_cols < 1) max_cols = 1;
    const char* line_start = s;
    int col = 0;
    while (*s) {
        char c = *s;
        if (c == '\n') {
            hist_push_len(line_start, col);
            s++; line_start = s; col = 0; continue;
        }
        if (col >= max_cols) {
            hist_push_len(line_start, col);
            line_start = s; col = 0; continue;
        }
        s++; col++;
    }
    hist_push_len(line_start, col);
}

static void term_print(const char* s) { term_print_wrapped(s); }

static int visible_lines(void) {
    int top = MARGIN_Y + LINE_H + 4;
    int bottom = g_view_h - MARGIN_Y - LINE_H;
    int h = bottom - top;
    int n = h / LINE_H;
    return n < 1 ? 1 : n;
}

static void render(void) {
    fill_rect_gfx(&g_gfx, 0, 0, g_view_w, g_view_h, COL_BG);

    draw_text_gfx(&g_gfx, "AeOS Terminal (live resize)", MARGIN_X, MARGIN_Y, COL_TITLE);
    fill_rect_gfx(&g_gfx, MARGIN_X, MARGIN_Y + LINE_H,
                  g_view_w - 2 * MARGIN_X, 1, COL_SEP);

    int top    = MARGIN_Y + LINE_H + 4;
    int bottom = g_view_h - MARGIN_Y - LINE_H;
    int vis    = visible_lines();
    int start  = g_line_count > vis ? g_line_count - vis : 0;
    int y = top;
    for (int i = start; i < g_line_count; i++) {
        int idx = (g_line_head + i) % MAX_LINES;
        if (g_lines && g_lines[idx]) draw_text_gfx(&g_gfx, g_lines[idx], MARGIN_X, y, COL_TEXT);
        y += LINE_H;
        if (y + LINE_H > bottom) break;
    }

    int in_y = g_view_h - MARGIN_Y - LINE_H;
    draw_text_gfx(&g_gfx, ">", MARGIN_X, in_y, g_focused ? COL_CURSOR : COL_DIM);

    int max_in_chars = (g_view_w - 2 * MARGIN_X) / CHAR_W - 3;
    if (max_in_chars < 1) max_in_chars = 1;
    int in_offset = (g_input_len > max_in_chars) ? (g_input_len - max_in_chars) : 0;

    if (g_input) draw_text_gfx(&g_gfx, g_input + in_offset, MARGIN_X + 2 * CHAR_W, in_y, COL_TEXT);

    if (g_cursor_on && g_input) {
        int vis_chars = 0;
        const char* p = g_input + in_offset;
        while (*p) {
            if (((u8)*p & 0xC0) != 0x80) vis_chars++;
            p++;
        }
        int cx = MARGIN_X + 2 * CHAR_W + vis_chars * CHAR_W;
        fill_rect_gfx(&g_gfx, cx, in_y, CHAR_W - 1, 8, COL_CURSOR);
    }

    draw_text_gfx(&g_gfx, "help | clear | about | memtest | exit",
                  MARGIN_X, g_view_h - 8, COL_DIM);

    if (wm_win_present(g_win.win_id) != 0) {
        g_present_fail++;
    } else {
        g_present_fail = 0;
    }
}

/* ---------- Команды ---------- */

static int str_eq(const char* a, const char* b) {
    if (!a || !b) return 0;
    while (*a && *b) { if (*a != *b) return 0; a++; b++; }
    return *a == 0 && *b == 0;
}

static void cmd_memtest(void) {
    klog("[Terminal] Running dynamic memory test...\n");
    term_print("Testing dynamic memory...");

    u64 big_size = 64 * 1024;
    u8* big_buf = (u8*)malloc(big_size);
    if (!big_buf) {
        term_print("ERROR: malloc(64KB) failed!");
        return;
    }
    klog_ptr("[Terminal] malloc(64KB) via SYS_MMAP -> ", big_buf);
    for (u64 i = 0; i < big_size; i++) big_buf[i] = (u8)(i & 0xFF);

    int* small_arr = (int*)calloc(16, sizeof(int));
    if (small_arr) {
        klog_ptr("[Terminal] calloc(16*4) from arena -> ", small_arr);
        *small_arr = 1337;
        free(small_arr);
        klog("[Terminal] free(small_arr) done\n");
    }

    klog_ptr("[Terminal] Calling free(64KB) -> SYS_MUNMAP at ", big_buf);
    free(big_buf);

    term_print("OK: 64KB SYS_MMAP + arena alloc/free succeeded.");
}

static void run_command(void) {
    char* echo = (char*)malloc((u64)(g_input_len + 3));
    if (echo) {
        echo[0] = '>'; echo[1] = ' ';
        for (int k = 0; k < g_input_len; k++) echo[k + 2] = g_input[k];
        echo[g_input_len + 2] = 0;
        term_print(echo);
        free(echo);
    }

    if (g_input_len == 0) {
        /* пусто */
    } else if (str_eq(g_input, "help")) {
        term_print("Built-in commands:");
        term_print("  help     - show this help");
        term_print("  clear    - free history and clear screen");
        term_print("  about    - about this terminal");
        term_print("  memtest  - test SYS_MMAP / SYS_MUNMAP");
        term_print("  exit     - free heap and close");
        term_print("Drag window edges to resize.");
    } else if (str_eq(g_input, "clear")) {
        hist_clear();
    } else if (str_eq(g_input, "about")) {
        term_print("AeOS Terminal v1.4 (Live Resize)");
        term_print("Window resize handled by WM via edge drag.");
    } else if (str_eq(g_input, "memtest")) {
        cmd_memtest();
    } else if (str_eq(g_input, "exit")) {
        render();
        term_mem_shutdown();
        syscall1(SYS_EXIT, 0);
    } else {
        term_print(g_input);
    }

    g_input_len = 0;
    if (g_input) g_input[0] = 0;
}

/* ---------- Перепривязка после ресайза ---------- */

static void try_reattach(void) {
    client_win_attach_t next;
    if (wm_win_attach(&next) == 0 && next.buf) {
        if (next.win_id != g_win.win_id ||
            next.width != g_win.width ||
            next.height != g_win.height) {
            klog("[Terminal] Window reattached after WM resize\n");
            g_win    = next;
            g_view_w = g_win.width;
            g_view_h = g_win.height - 1;
            gfx_init(&g_gfx, g_win.buf, g_win.width, g_view_h);

            g_ipc        = wm_client_ipc(g_win.buf, g_win.width, g_win.height);
            g_last_click = g_ipc[0];
            g_last_key   = g_ipc[1];
            g_present_fail = 0;

            render();
        }
    }
}

/* ---------- Главный цикл ---------- */

void _start(void) {
    if (wm_win_attach(&g_win) != 0 || !g_win.buf)
        syscall1(SYS_EXIT, 1);

    g_view_w = g_win.width;
    g_view_h = g_win.height - 1;
    gfx_init(&g_gfx, g_win.buf, g_win.width, g_view_h);

    if (term_mem_init() != 0) syscall1(SYS_EXIT, 1);

    g_ipc        = wm_client_ipc(g_win.buf, g_win.width, g_win.height);
    g_last_click = g_ipc[0];
    g_last_key   = g_ipc[1];

    term_print("AeOS Terminal v1.4 (Live Resize)");
    term_print("Type 'help'. Drag edges to resize.");
    term_print("");
    render();

    for (;;) {
        if (g_ipc[0] != g_last_click) {
            g_last_click = g_ipc[0];
            g_focused = 1;
            render();
        }

        if (g_ipc[1] != g_last_key) {
            g_last_key = g_ipc[1];
            u32 ch = g_ipc[4];

            if (ch == '\n') {
                run_command();
                render();
            } else if (ch == '\b') {
                if (g_input_len > 0) {
                    /* Удаляем целый UTF-8 символ (все байты продолжения 10xxxxxx + начальный байт) */
                    while (g_input_len > 0 && ((u8)g_input[g_input_len - 1] & 0xC0) == 0x80) {
                        g_input_len--;
                    }
                    if (g_input_len > 0) g_input_len--;
                    g_input[g_input_len] = 0;
                    render();
                }
            } else if (ch >= 32 && ch <= 0xFFFF) {
                /* Кодируем Unicode codepoint в 1..3 байта UTF-8 */
                char u8buf[4];
                int u8len = 0;
                if (ch < 0x80) {
                    u8buf[u8len++] = (char)ch;
                } else if (ch < 0x800) {
                    u8buf[u8len++] = (char)(0xC0 | (ch >> 6));
                    u8buf[u8len++] = (char)(0x80 | (ch & 0x3F));
                } else {
                    u8buf[u8len++] = (char)(0xE0 | (ch >> 12));
                    u8buf[u8len++] = (char)(0x80 | ((ch >> 6) & 0x3F));
                    u8buf[u8len++] = (char)(0x80 | (ch & 0x3F));
                }

                if (g_input_len + u8len + 1 >= g_input_cap) {
                    int new_cap = g_input_cap * 2;
                    char* grown = (char*)realloc(g_input, (u64)new_cap);
                    if (grown) {
                        g_input = grown;
                        g_input_cap = new_cap;
                    }
                }
                if (g_input_len + u8len + 1 < g_input_cap) {
                    for (int b = 0; b < u8len; b++) {
                        g_input[g_input_len++] = u8buf[b];
                    }
                    g_input[g_input_len] = 0;
                    render();
                }
            }
        }

        /* Частая перепривязка после живого ресайза WM */
        g_attach_tick++;
        if ((g_attach_tick & 0x03) == 0) {
            try_reattach();
        }

        g_tick++;
        if ((g_tick & 0x3F) == 0) {
            g_cursor_on = !g_cursor_on;
            render();
            if (g_present_fail > 10) {
                term_mem_shutdown();
                syscall1(SYS_EXIT, 0);
            }
        }

        syscall0(SYS_YIELD);
    }
}