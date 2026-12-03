// sapera.c — «Сапёр» (Minesweeper) для AeOS, клиент WM.
// Облегчённая версия: 16x12, 20 мин по умолчанию, выбор сложности 1/2/3,
// подсветка доступного аккорда, показ неверных флагов после проигрыша.
#include "types.h"
#include "syscall.h"
#include "ae_gfx.h"
#include "ae_str.h"
#include "ae_win.h"
#include "ae_mem.h"

// ---------- Параметры игры ----------
#define COLS        16
#define ROWS        12
#define CELL        24
#define TOP_OFFSET  40

// Сложности (число мин)
#define MINES_EASY    15
#define MINES_NORMAL  20
#define MINES_HARD    30

#define MINES_DEFAULT MINES_NORMAL

// ---------- Цвета (0x00RRGGBB) ----------
#define COL_BG          0x001E1E2E
#define COL_HIDDEN      0x004A5568
#define COL_HIDDEN_HI   0x00607088
#define COL_OPEN        0x00CDD6F4
#define COL_OPEN_CHORD  0x00B8E0C8   // подсветка «аккорд доступен»
#define COL_GRID        0x002D3748
#define COL_FLAG        0x00F38BA8
#define COL_FLAG_BAD    0x00E53E3E   // неверный флаг после проигрыша
#define COL_MINE        0x002D3748
#define COL_BOOM        0x00E53E3E
#define COL_TEXT_D      0x001A202C
#define COL_TEXT_W      0x00FFFFFF
#define COL_ACCENT      0x0089B4FA
#define COL_LOSE        0x00F38BA8
#define COL_WIN         0x00A6E3A1

// Контрастные классические цвета цифр 1..8 на светлом фоне COL_OPEN
static const u32 g_digit_col[9] = {
    0,
    0x001D4ED8, // 1 — насыщенный синий
    0x0015803D, // 2 — тёмно-зелёный
    0x00B91C1C, // 3 — тёмно-красный
    0x006D28D9, // 4 — фиолетовый
    0x009A3412, // 5 — бордово-коричневый
    0x000E7490, // 6 — бирюзовый
    0x00111827, // 7 — почти чёрный
    0x004B5563  // 8 — тёмно-серый
};

// ---------- Состояние клетки ----------
// Биты 0..3 — число мин вокруг (0..8),
// бит 4 — открыта, бит 5 — флаг, бит 6 — мина, бит 7 — взорвавшаяся мина.
#define C_OPEN   0x10
#define C_FLAG   0x20
#define C_MINE   0x40
#define C_BOOM   0x80

typedef struct {
    int  rows, cols;
    u8*  cells;          // rows * cols
    int  mines;          // текущая сложность (число мин)
    int  flags;
    int  opened;
    int  state;          // 0 = игра, 1 = проигрыш, 2 = победа
    int  first_click;    // 1 — мины ещё не расставлены
    u64  rng;
} game_t;

static client_win_attach_t g_win;
static gfx_t      g_gfx;
static game_t     g_game;
static int        g_view_h;
static u64        g_seed_counter = 1;

// ---------- ГПСЧ (xorshift64) ----------
static u64 rng_next(void) {
    u64 x = g_game.rng;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    g_game.rng = x;
    return x;
}

// ---------- Инициализация поля ----------
static int game_init(game_t* g, int rows, int cols, int mines) {
    g->rows = rows;
    g->cols = cols;
    g->mines = mines;
    g->flags = 0;
    g->opened = 0;
    g->state = 0;
    g->first_click = 1;
    g->rng = 0x9E3779B97F4A7C15ULL ^ (g_seed_counter * 0xBF58476D1CE4E5B9ULL);
    g->cells = (u8*)calloc((u64)(rows * cols), 1);
    return g->cells != NULL;
}

static void game_free(game_t* g) {
    if (g->cells) {
        free(g->cells);
        g->cells = NULL;
    }
}

// Расставить мины, исключая клетку первого клика (sr, sc) и её 8 соседей.
// Гарантирует, что клетка клика — ноль (нет мин в 3x3).
static int game_place_mines(game_t* g, int sr, int sc) {
    int total = g->rows * g->cols;
    int safe_count = 0;
    int placed = 0;

    for (int i = 0; i < total; i++) {
        g->cells[i] &= ~(C_MINE | C_BOOM | 0x0F);
    }

    // Считаем размер безопасной зоны 3x3 вокруг клика
    for (int r = sr - 1; r <= sr + 1; r++) {
        if (r < 0 || r >= g->rows) continue;
        for (int c = sc - 1; c <= sc + 1; c++) {
            if (c < 0 || c >= g->cols) continue;
            safe_count++;
        }
    }

    // Если мин не помещается вне безопасной зоны — ставим как есть.
    int allow_safe = (total - safe_count >= g->mines);

    while (placed < g->mines) {
        int r = (int)(rng_next() % (u64)g->rows);
        int c = (int)(rng_next() % (u64)g->cols);

        if (allow_safe &&
            r >= sr - 1 && r <= sr + 1 &&
            c >= sc - 1 && c <= sc + 1)
            continue;

        u8* p = &g->cells[r * g->cols + c];
        if (*p & C_MINE) continue;
        *p |= C_MINE;
        placed++;
    }

    // Страховка: если allow_safe — точно очищаем 3x3 от мин
    if (allow_safe) {
        for (int r = sr - 1; r <= sr + 1; r++) {
            if (r < 0 || r >= g->rows) continue;
            for (int c = sc - 1; c <= sc + 1; c++) {
                if (c < 0 || c >= g->cols) continue;
                g->cells[r * g->cols + c] &= ~C_MINE;
            }
        }
    }

    // Подсчёт мин в 8 соседних клетках (прямо и по диагонали)
    for (int r = 0; r < g->rows; r++) {
        for (int c = 0; c < g->cols; c++) {
            if (g->cells[r * g->cols + c] & C_MINE) continue;
            int n = 0;
            for (int dr = -1; dr <= 1; dr++) {
                for (int dc = -1; dc <= 1; dc++) {
                    if (dr == 0 && dc == 0) continue;
                    int rr = r + dr, cc = c + dc;
                    if (rr < 0 || rr >= g->rows || cc < 0 || cc >= g->cols) continue;
                    if (g->cells[rr * g->cols + cc] & C_MINE) n++;
                }
            }
            g->cells[r * g->cols + c] = (u8)n;
        }
    }
    g->first_click = 0;
    return 0;
}

// ---------- Открытие клетки (итеративно + аккорд по открытой цифре) ----------
static void game_open(game_t* g, int r0, int c0) {
    if (g->state != 0) return;
    if (r0 < 0 || r0 >= g->rows || c0 < 0 || c0 >= g->cols) return;

    u8* p0 = &g->cells[r0 * g->cols + c0];
    if (*p0 & C_FLAG) return;

    int stack[COLS * ROWS];
    int sp = 0;

    // Если клетка уже открыта и на ней есть цифра — проверяем аккорд
    if (*p0 & C_OPEN) {
        int need = *p0 & 0x0F;
        if (need == 0) return;

        int flags_around = 0;
        for (int dr = -1; dr <= 1; dr++) {
            for (int dc = -1; dc <= 1; dc++) {
                if (dr == 0 && dc == 0) continue;
                int rr = r0 + dr, cc = c0 + dc;
                if (rr < 0 || rr >= g->rows || cc < 0 || cc >= g->cols) continue;
                if (g->cells[rr * g->cols + cc] & C_FLAG) flags_around++;
            }
        }
        if (flags_around != need) return;

        for (int dr = -1; dr <= 1; dr++) {
            for (int dc = -1; dc <= 1; dc++) {
                if (dr == 0 && dc == 0) continue;
                int rr = r0 + dr, cc = c0 + dc;
                if (rr < 0 || rr >= g->rows || cc < 0 || cc >= g->cols) continue;
                int ni = rr * g->cols + cc;
                if (!(g->cells[ni] & (C_OPEN | C_FLAG)) && sp < COLS * ROWS)
                    stack[sp++] = ni;
            }
        }
    } else {
        if (g->first_click) game_place_mines(g, r0, c0);
        stack[sp++] = r0 * g->cols + c0;
    }

    while (sp > 0) {
        int idx = stack[--sp];
        u8* p = &g->cells[idx];
        if (*p & (C_OPEN | C_FLAG)) continue;

        if (*p & C_MINE) {
            *p |= C_BOOM;
            g->state = 1; // проигрыш
            return;
        }

        *p |= C_OPEN;
        g->opened++;

        if ((*p & 0x0F) == 0) {
            int r = idx / g->cols, c = idx % g->cols;
            for (int dr = -1; dr <= 1; dr++) {
                for (int dc = -1; dc <= 1; dc++) {
                    if (dr == 0 && dc == 0) continue;
                    int rr = r + dr, cc = c + dc;
                    if (rr < 0 || rr >= g->rows || cc < 0 || cc >= g->cols) continue;
                    int ni = rr * g->cols + cc;
                    if (!(g->cells[ni] & (C_OPEN | C_FLAG)) && sp < COLS * ROWS)
                        stack[sp++] = ni;
                }
            }
        }
    }

    // Победа: открыты все клетки без мин
    if (g->opened == g->rows * g->cols - g->mines) {
        g->state = 2;
    }
}

static void game_toggle_flag(game_t* g, int r, int c) {
    if (g->state != 0) return;
    if (r < 0 || r >= g->rows || c < 0 || c >= g->cols) return;

    u8* p = &g->cells[r * g->cols + c];
    if (*p & C_OPEN) return;

    if (*p & C_FLAG) {
        *p &= ~C_FLAG;
        g->flags--;
    } else {
        *p |= C_FLAG;
        g->flags++;
    }
}

// ---------- Отрисовка ----------
static int flags_around(int r, int c) {
    int n = 0;
    for (int dr = -1; dr <= 1; dr++) {
        for (int dc = -1; dc <= 1; dc++) {
            if (dr == 0 && dc == 0) continue;
            int rr = r + dr, cc = c + dc;
            if (rr < 0 || rr >= g_game.rows || cc < 0 || cc >= g_game.cols) continue;
            if (g_game.cells[rr * g_game.cols + cc] & C_FLAG) n++;
        }
    }
    return n;
}

static void draw_cell(int r, int c) {
    u8 v = g_game.cells[r * g_game.cols + c];
    int x = c * CELL;
    int y = TOP_OFFSET + r * CELL;
    int show_mine = (g_game.state == 1) && (v & C_MINE);
    int bad_flag   = (g_game.state == 1) && (v & C_FLAG) && !(v & C_MINE);

    if (v & C_OPEN) {
        int n = v & 0x0F;
        u32 bg = COL_OPEN;
        if (n > 0 && flags_around(r, c) == n) {
            bg = COL_OPEN_CHORD;   // все мины вокруг помечены — можно аккордить
        }
        fill_rect_gfx(&g_gfx, x, y, CELL, CELL, bg);
        if (n > 0) {
            char s[2] = { (char)('0' + n), 0 };
            draw_text_gfx(&g_gfx, s, x + CELL / 2 - 4, y + CELL / 2 - 4,
                          g_digit_col[n]);
        }
    } else if (show_mine) {
        fill_rect_gfx(&g_gfx, x, y, CELL, CELL,
                      (v & C_BOOM) ? COL_BOOM : COL_MINE);
        fill_rect_gfx(&g_gfx, x + CELL / 2 - 3, y + CELL / 2 - 3, 7, 7, COL_TEXT_W);
    } else {
        fill_rect_gfx(&g_gfx, x, y, CELL, CELL, COL_HIDDEN);
        fill_rect_gfx(&g_gfx, x, y, CELL, 2, COL_HIDDEN_HI);
        fill_rect_gfx(&g_gfx, x, y, 2, CELL, COL_HIDDEN_HI);
        if (v & C_FLAG) {
            u32 fcol = bad_flag ? COL_FLAG_BAD : COL_FLAG;
            fill_rect_gfx(&g_gfx, x + CELL / 2, y + 5, 2, CELL - 9, COL_TEXT_W);
            for (int i = 0; i < 7; i++) {
                fill_rect_gfx(&g_gfx, x + CELL / 2 - 1 - i, y + 5 + i, 1,
                              (7 - i) * 2, fcol);
            }
        }
    }

    draw_rect_outline_gfx(&g_gfx, x, y, CELL, CELL, COL_GRID);
}

static void append_str(char* dst, int* idx, const char* s) {
    while (*s) dst[(*idx)++] = *s++;
}

static void append_int(char* dst, int* idx, int v) {
    char t[12];
    int k = 0;
    if (v < 0) {
        dst[(*idx)++] = '-';
        v = -v;
    }
    if (v == 0) {
        t[k++] = '0';
    } else {
        while (v > 0 && k < 12) {
            t[k++] = (char)('0' + (v % 10));
            v /= 10;
        }
    }
    while (k > 0) dst[(*idx)++] = t[--k];
}

static void render(void) {
    fill_rect_gfx(&g_gfx, 0, 0, g_win.width, g_view_h, COL_BG);

    // Заголовок и счётчики
    draw_text_gfx(&g_gfx, "SAPERA", 10, 6, COL_ACCENT);
    char info[80];
    int i = 0;
    append_str(info, &i, "Mines: ");
    append_int(info, &i, g_game.mines - g_game.flags);
    append_str(info, &i, "   Opened: ");
    append_int(info, &i, g_game.opened);
    append_str(info, &i, "/");
    append_int(info, &i, g_game.rows * g_game.cols - g_game.mines);
    append_str(info, &i, "   [1]Easy [2]Normal [3]Hard");
    info[i] = 0;
    draw_text_gfx(&g_gfx, info, 10, 22, COL_TEXT_W);

    // Игровое поле
    for (int r = 0; r < g_game.rows; r++) {
        for (int c = 0; c < g_game.cols; c++) {
            draw_cell(r, c);
        }
    }

    // Нижняя строка состояния
    int bottom_y = TOP_OFFSET + g_game.rows * CELL + 6;
    if (g_game.state == 1) {
        int wrong = 0;
        int total = g_game.rows * g_game.cols;
        for (int k = 0; k < total; k++) {
            u8 v = g_game.cells[k];
            if ((v & C_FLAG) && !(v & C_MINE)) wrong++;
        }
        char buf[80];
        int j = 0;
        append_str(buf, &j, "BOOM! Wrong flags: ");
        append_int(buf, &j, wrong);
        append_str(buf, &j, "  R: restart");
        buf[j] = 0;
        draw_text_gfx(&g_gfx, buf, 10, bottom_y, COL_LOSE);
    } else if (g_game.state == 2) {
        draw_text_gfx(&g_gfx, "YOU WIN! Press R to restart", 10, bottom_y, COL_WIN);
    } else {
        draw_text_gfx(&g_gfx, "LMB: open  RMB: flag/chord  R: restart",
                      10, bottom_y, COL_TEXT_W);
    }

    if (wm_win_present(g_win.win_id) != 0)
        syscall1(SYS_EXIT, 0);
}

// ---------- Перезапуск ----------
static void restart_ex(int mines) {
    g_seed_counter++;
    game_free(&g_game);
    if (!game_init(&g_game, ROWS, COLS, mines)) {
        syscall1(SYS_EXIT, 2);
    }
}

static void restart(void) { restart_ex(g_game.mines ? g_game.mines : MINES_DEFAULT); }

// ---------- Точка входа ----------
void _start(void) {
    if (wm_win_attach(&g_win) != 0 || !g_win.buf)
        syscall1(SYS_EXIT, 1);

    g_view_h = g_win.height - 1;
    gfx_init(&g_gfx, g_win.buf, g_win.width, g_view_h);

    volatile u32* ipc = wm_client_ipc(g_win.buf, g_win.width, g_win.height);
    u32 last_click = ipc[0], last_key = ipc[1];

    restart_ex(MINES_DEFAULT);
    render();

    for (;;) {
        g_seed_counter++; // энтропия до первого клика

        // ---- Клик мышью ----
        if (ipc[0] != last_click) {
            last_click = ipc[0];
            int mx = (int)ipc[2];
            int my = (int)ipc[3];
            u32 btn = ipc[5]; // 1 = ЛКМ, 2 = ПКМ

            if (my >= TOP_OFFSET && my < TOP_OFFSET + g_game.rows * CELL &&
                mx >= 0 && mx < g_game.cols * CELL) {
                int r = (my - TOP_OFFSET) / CELL;
                int c = mx / CELL;

                if (btn == 2) {
                    // ПКМ: на открытой цифре — аккорд, на закрытой — флаг
                    u8 v = g_game.cells[r * g_game.cols + c];
                    if (v & C_OPEN) {
                        game_open(&g_game, r, c);        // аккорд
                    } else {
                        game_toggle_flag(&g_game, r, c); // флаг
                    }
                } else {
                    game_open(&g_game, r, c);            // ЛКМ — открыть/аккорд
                }
            }
            render();
        }

        // ---- Клавиатура ----
        if (ipc[1] != last_key) {
            last_key = ipc[1];
            int ch = (int)ipc[4];

            if (ch == 'r' || ch == 'R') {
                restart();
            } else if (ch == '1') {
                restart_ex(MINES_EASY);
            } else if (ch == '2') {
                restart_ex(MINES_NORMAL);
            } else if (ch == '3') {
                restart_ex(MINES_HARD);
            } else if (ch == 'f' || ch == 'F') {
                // F — флаг под курсором (альтернатива ПКМ)
                int mx = (int)ipc[2];
                int my = (int)ipc[3];
                if (my >= TOP_OFFSET && my < TOP_OFFSET + g_game.rows * CELL &&
                    mx >= 0 && mx < g_game.cols * CELL) {
                    game_toggle_flag(&g_game,
                                     (my - TOP_OFFSET) / CELL, mx / CELL);
                }
            }
            render();
        }

        syscall0(SYS_YIELD);
    }
}