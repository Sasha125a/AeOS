// snake.c — «Змейка» для AeOS, клиент WM.
// Управление: W/A/S/D или стрелки. R — рестарт. Игра сама ускоряется.
#include "types.h"
#include "syscall.h"
#include "ae_gfx.h"
#include "ae_str.h"
#include "ae_win.h"
#include "ae_mem.h"

// ---------- Цвета (0x00RRGGBB) ----------
#define COL_BG        0x00101A26
#define COL_GRID      0x001A2634
#define COL_SNAKE     0x00A6E3A1
#define COL_SNAKE_HI  0x00CDD6F4
#define COL_HEAD      0x0089B4FA
#define COL_FOOD      0x00F38BA8
#define COL_TEXT      0x00FFFFFF
#define COL_ACCENT    0x00F9E2AF
#define COL_OVER      0x00F38BA8

// ---------- Параметры ----------
#define CELL          20
#define MAX_CELLS     (64 * 48)   // максимум клеток при разумном окне
#define START_LEN     4
#define BASE_TICK     50
#define MIN_TICK      1

// Направления
#define DIR_UP    0
#define DIR_RIGHT 1
#define DIR_DOWN  2
#define DIR_LEFT  3

typedef struct {
    int w, h;              // размер клиентской области (пиксели)
    int cols, rows;        // размер сетки в клетках
    int tick_ms;           // тиков на один шаг (меньше = быстрее)

    int snake[MAX_CELLS];  // индексы клеток (r*cols+c), голова — [0]
    int len;
    int dir;
    int next_dir;

    int food;              // индекс клетки с едой, -1 если нет
    int score;
    int best;
    int state;             // 0 = игра, 1 = проигрыш
    u64 rng;
    u32 tick_acc;
} game_t;

static client_win_attach_t g_win;
static gfx_t      g_gfx;
static volatile u32* g_ipc = 0;
static game_t     g_game;

// ---------- ГПСЧ ----------
static u64 rng_next(void) {
    u64 x = g_game.rng;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    g_game.rng = x;
    return x;
}

// ---------- Сетка ----------
static int cell_index(int r, int c) { return r * g_game.cols + c; }
static int idx_row(int idx)         { return idx / g_game.cols; }
static int idx_col(int idx)         { return idx % g_game.cols; }

static int snake_contains(int idx, int upto) {
    for (int i = 0; i < upto; i++) {
        if (g_game.snake[i] == idx) return 1;
    }
    return 0;
}

static void place_food(void) {
    int free_cells = g_game.cols * g_game.rows - g_game.len;
    if (free_cells <= 0) { g_game.food = -1; return; }

    // Пробуем случайно; при плотной змейке — линейный проход
    for (int attempt = 0; attempt < 200; attempt++) {
        int idx = (int)(rng_next() % (u64)(g_game.cols * g_game.rows));
        if (!snake_contains(idx, g_game.len)) {
            g_game.food = idx;
            return;
        }
    }
    for (int idx = 0; idx < g_game.cols * g_game.rows; idx++) {
        if (!snake_contains(idx, g_game.len)) {
            g_game.food = idx;
            return;
        }
    }
    g_game.food = -1; // поле заполнено — победа
}

// ---------- Инициализация ----------
static void game_init(int w, int h) {
    if (w < CELL * 8)  w = CELL * 8;
    if (h < CELL * 8)  h = CELL * 8;

    g_game.w = w;
    g_game.h = h;
    g_game.cols = w / CELL;
    g_game.rows = h / CELL;
    if (g_game.cols * g_game.rows > MAX_CELLS) {
        // Урежем сетку, чтобы влезть в массив
        g_game.rows = MAX_CELLS / g_game.cols;
        if (g_game.rows < 4) { g_game.cols = 32; g_game.rows = MAX_CELLS / 32; }
    }

    g_game.tick_ms = BASE_TICK;
    g_game.len = START_LEN;
    g_game.dir = DIR_RIGHT;
    g_game.next_dir = DIR_RIGHT;
    g_game.score = 0;
    g_game.state = 0;
    g_game.tick_acc = 0;
    if (g_game.rng == 0)
        g_game.rng = 0x9E3779B97F4A7C15ULL ^ (u64)w ^ ((u64)h << 32);

    // Змейка в центре, горизонтально, голова справа
    int cr = g_game.rows / 2;
    int cc = g_game.cols / 2;
    for (int i = 0; i < START_LEN; i++) {
        int c = cc - i;
        if (c < 0) c += g_game.cols;
        g_game.snake[i] = cell_index(cr, c);
    }

    place_food();
}

// ---------- Отрисовка ----------
static void draw_centered(const char* s, int y, u32 color) {
    int n = str_len(s);
    int x = (g_game.w - n * 8) / 2;
    draw_text_gfx(&g_gfx, s, x, y, color);
}

static void draw_int_at(int v, int x, int y, u32 color) {
    char buf[12];
    int i = 0;
    if (v == 0) buf[i++] = '0';
    else {
        char t[12]; int k = 0;
        while (v > 0 && k < 11) { t[k++] = (char)('0' + v % 10); v /= 10; }
        while (k > 0) buf[i++] = t[--k];
    }
    buf[i] = 0;
    draw_text_gfx(&g_gfx, buf, x, y, color);
}

static void render(void) {
    int w = g_game.w, h = g_game.h;

    fill_rect_gfx(&g_gfx, 0, 0, w, h, COL_BG);

    // Сетка (тонкая)
    for (int r = 0; r <= g_game.rows; r++) {
        fill_rect_gfx(&g_gfx, 0, r * CELL, g_game.cols * CELL, 1, COL_GRID);
    }
    for (int c = 0; c <= g_game.cols; c++) {
        fill_rect_gfx(&g_gfx, c * CELL, 0, 1, g_game.rows * CELL, COL_GRID);
    }

    // Еда
    if (g_game.food >= 0) {
        int fr = idx_row(g_game.food), fc = idx_col(g_game.food);
        int x = fc * CELL + 2, y = fr * CELL + 2;
        fill_rect_gfx(&g_gfx, x, y, CELL - 4, CELL - 4, COL_FOOD);
        // Блик
        fill_rect_gfx(&g_gfx, x + 2, y + 2, 3, 3, COL_TEXT);
    }

    // Змейка (голова — отдельным цветом)
    for (int i = g_game.len - 1; i >= 0; i--) {
        int idx = g_game.snake[i];
        int r = idx_row(idx), c = idx_col(idx);
        int x = c * CELL + 1, y = r * CELL + 1;
        u32 col = (i == 0) ? COL_HEAD : (i & 1 ? COL_SNAKE : COL_SNAKE_HI);
        fill_rect_gfx(&g_gfx, x, y, CELL - 2, CELL - 2, col);
    }

    // HUD
    draw_text_gfx(&g_gfx, "Score:", 6, 4, COL_TEXT);
    draw_int_at(g_game.score, 6 + 7 * 8, 4, COL_ACCENT);
    draw_text_gfx(&g_gfx, "Best:", w - 14 * 8, 4, COL_TEXT);
    draw_int_at(g_game.best, w - 14 * 8 + 6 * 8, 4, COL_ACCENT);

    // Оверлей
    if (g_game.state == 1) {
        // затемнение
        fill_rect_gfx(&g_gfx, 0, h / 2 - 28, w, 56, 0x00000000);
        draw_centered("GAME OVER", h / 2 - 20, COL_OVER);
        draw_centered("R: restart", h / 2 + 4, COL_TEXT);
    } else if (g_game.food < 0) {
        draw_centered("YOU FILLED THE FIELD!", h / 2 - 8, COL_ACCENT);
    }

    if (wm_win_present(g_win.win_id) != 0)
        syscall1(SYS_EXIT, 0);
}

// ---------- Шаг игры ----------
static void step_game(void) {
    if (g_game.state != 0) return;

    g_game.dir = g_game.next_dir;

    int head = g_game.snake[0];
    int r = idx_row(head), c = idx_col(head);
    int nr = r, nc = c;
    switch (g_game.dir) {
        case DIR_UP:    nr--; break;
        case DIR_DOWN:  nr++; break;
        case DIR_LEFT:  nc--; break;
        case DIR_RIGHT: nc++; break;
    }

    // Стены — смерть
    if (nr < 0 || nr >= g_game.rows || nc < 0 || nc >= g_game.cols) {
        g_game.state = 1;
        if (g_game.score > g_game.best) g_game.best = g_game.score;
        return;
    }

    int new_head = cell_index(nr, nc);

    // Столкновение с телом (хвост освободится, если не едим)
    int eat = (new_head == g_game.food);
    int check_len = eat ? g_game.len : g_game.len - 1;
    if (snake_contains(new_head, check_len)) {
        g_game.state = 1;
        if (g_game.score > g_game.best) g_game.best = g_game.score;
        return;
    }

    // Сдвиг
    if (!eat) {
        for (int i = g_game.len - 1; i > 0; i--)
            g_game.snake[i] = g_game.snake[i - 1];
        g_game.snake[0] = new_head;
    } else {
        if (g_game.len < MAX_CELLS) {
            for (int i = g_game.len; i > 0; i--)
                g_game.snake[i] = g_game.snake[i - 1];
            g_game.snake[0] = new_head;
            g_game.len++;
        }
        g_game.score++;
        if (g_game.tick_ms > MIN_TICK) g_game.tick_ms--;
        place_food();
    }
}

// ---------- Перепривязка (живой ресайз) ----------
static void try_reattach(void) {
    client_win_attach_t next;
    if (wm_win_attach(&next) == 0 && next.buf) {
        if (next.win_id != g_win.win_id ||
            next.width  != g_win.width  ||
            next.height != g_win.height) {
            g_win = next;
            int view_h = g_win.height - 1;
            gfx_init(&g_gfx, g_win.buf, g_win.width, view_h);
            g_ipc = wm_client_ipc(g_win.buf, g_win.width, g_win.height);

            // Пересчёт сетки под новый размер. Сохраняем счёт/рекорд.
            int best = g_game.best;
            int score = g_game.score;
            game_init(g_win.width, view_h);
            g_game.best = best;
            g_game.score = score;
            render();
        }
    }
}

// ---------- Главный цикл ----------
void _start(void) {
    if (wm_win_attach(&g_win) != 0 || !g_win.buf)
        syscall1(SYS_EXIT, 1);

    int view_h = g_win.height - 1;
    gfx_init(&g_gfx, g_win.buf, g_win.width, view_h);
    g_ipc = wm_client_ipc(g_win.buf, g_win.width, g_win.height);

    game_init(g_win.width, view_h);

    u32 last_click = g_ipc[0];
    u32 last_key   = g_ipc[1];
    int tick = 0;

    render();

    for (;;) {
        // ---- Мышь: клик по оверлею = рестарт ----
        if (g_ipc[0] != last_click) {
            last_click = g_ipc[0];
            if (g_game.state == 1 || g_game.food < 0) {
                int best = g_game.best;
                game_init(g_game.w, g_game.h);
                g_game.best = best;
            }
            render();
        }

        // ---- Клавиатура ----
        if (g_ipc[1] != last_key) {
            last_key = g_ipc[1];
            int ch = (int)g_ipc[4];
            int want = -1;
            if (ch == 'w' || ch == 'W' || ch == 0x01)      want = DIR_UP;
            else if (ch == 'd' || ch == 'D' || ch == 0x02) want = DIR_RIGHT; // см. ниже
            else if (ch == 's' || ch == 'S')               want = DIR_DOWN;
            else if (ch == 'a' || ch == 'A')               want = DIR_LEFT;

            // Стрелки: 0x01=Up, 0x02=Down, 0x03=PgUp, 0x04=PgDn, 0x05=Home, 0x06=End.
            // В AeOS нет отдельных кодов Left/Right, поэтому WASD — основной способ.
            // 0x02 (Down) не используем как Right, чтобы не путать. Убираем:
            if (ch == 0x02) want = DIR_DOWN;   // Down
            if (ch == 0x01) want = DIR_UP;     // Up
            if (ch == 0x05) want = DIR_LEFT;   // Home как Left
            if (ch == 0x06) want = DIR_RIGHT;  // End как Right

            if (ch == 'r' || ch == 'R') {
                int best = g_game.best;
                game_init(g_game.w, g_game.h);
                g_game.best = best;
                render();
            } else if (want >= 0) {
                // Запрет разворота на 180°
                if ((want + 2) % 4 != g_game.dir)
                    g_game.next_dir = want;
            }
        }

        // ---- Игровой тик ----
        if (g_game.state == 0 && g_game.food >= 0) {
            g_game.tick_acc++;
            if (g_game.tick_acc >= (u32)g_game.tick_ms) {
                g_game.tick_acc = 0;
                step_game();
                render();
            }
        }

        // ---- Перепривязка ----
        if ((++tick & 0x07) == 0) try_reattach();

        syscall0(SYS_YIELD);
    }
}