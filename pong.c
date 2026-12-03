// pong.c — «Pong» для AeOS, клиент WM.
// Управление: W/S или стрелки вверх/вниз. Счёт до 7.
#include "types.h"
#include "syscall.h"
#include "ae_gfx.h"
#include "ae_str.h"
#include "ae_win.h"
#include "ae_mem.h"

// ---------- Цвета (0x00RRGGBB) ----------
#define COL_BG        0x00101A26
#define COL_NET       0x00223344
#define COL_P1        0x0089B4FA
#define COL_P2        0x00F38BA8
#define COL_BALL      0x00CDD6F4
#define COL_TEXT      0x00FFFFFF
#define COL_ACCENT    0x00A6E3A1

// ---------- Параметры игры ----------
#define PADDLE_W      10
#define PADDLE_H      60
#define BALL_SIZE     10
#define PADDLE_MARGIN 20
#define WIN_SCORE     7

// Начальные размеры клиентской области (WM может ресайзить)
#define INIT_W        480
#define INIT_H        320

typedef struct {
    // Геометрия клиентской области (без IPC-строки)
    int w, h;

    // Позиции (центр ракетки/мяча — для удобства)
    int p1_y, p2_y;        // центр ракетки по Y
    int ball_x, ball_y;    // центр мяча
    int ball_vx, ball_vy;  // скорость в «пикселях за кадр» (fixed-point 16.16)

    int score1, score2;
    int state;             // 0 = игра, 1 = пауза после гола, 2 = победа
    int pause_ticks;
    int winner;            // 1 или 2

    u64 rng;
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

// ---------- Инициализация матча ----------
static void reset_ball(int direction) {
    g_game.ball_x = g_game.w / 2;
    g_game.ball_y = g_game.h / 2;

    // Небольшой случайный угол, но всегда в нужную сторону
    int vy = (int)(rng_next() % 120) - 60;   // -60..+59
    int vx = (direction < 0) ? -3 : 3;

    // fixed-point: умножаем на 256
    g_game.ball_vx = vx * 256;
    g_game.ball_vy = vy * 256 / 100;

    g_game.state = 0;
    g_game.pause_ticks = 0;
}

static void game_init(int w, int h) {
    g_game.w = w;
    g_game.h = h;
    g_game.p1_y = h / 2;
    g_game.p2_y = h / 2;
    g_game.score1 = 0;
    g_game.score2 = 0;
    g_game.winner = 0;
    g_game.rng = 0x9E3779B97F4A7C15ULL ^ (u64)w ^ ((u64)h << 32);
    reset_ball((rng_next() & 1) ? -1 : 1);
}

// ---------- Отрисовка ----------
static void draw_centered_text(const char* s, int y, u32 color) {
    int n = str_len(s);
    int x = (g_game.w - n * 8) / 2;
    draw_text_gfx(&g_gfx, s, x, y, color);
}

static void draw_int_centered(int v, int y, u32 color) {
    char buf[12];
    int i = 0;
    if (v == 0) {
        buf[i++] = '0';
    } else {
        char t[12];
        int k = 0;
        while (v > 0 && k < 11) { t[k++] = (char)('0' + v % 10); v /= 10; }
        while (k > 0) buf[i++] = t[--k];
    }
    buf[i] = 0;
    draw_centered_text(buf, y, color);
}

static void render(void) {
    int w = g_game.w, h = g_game.h;

    fill_rect_gfx(&g_gfx, 0, 0, w, h, COL_BG);

    // Центральная сетка
    for (int y = 0; y < h; y += 24) {
        fill_rect_gfx(&g_gfx, w / 2 - 1, y, 2, 12, COL_NET);
    }

    // Счёт
    char s1[4], s2[4];
    // Простое форматирование одиночной цифры (счёт 0..WIN_SCORE <= 9)
    s1[0] = (char)('0' + (g_game.score1 % 10));
    s1[1] = 0;
    s2[0] = (char)('0' + (g_game.score2 % 10));
    s2[1] = 0;
    draw_text_gfx(&g_gfx, s1, w / 2 - 40, 20, COL_P1);
    draw_text_gfx(&g_gfx, s2, w / 2 + 24, 20, COL_P2);

    // Ракетки
    int p1_top = g_game.p1_y - PADDLE_H / 2;
    int p2_top = g_game.p2_y - PADDLE_H / 2;
    fill_rect_gfx(&g_gfx, PADDLE_MARGIN, p1_top, PADDLE_W, PADDLE_H, COL_P1);
    fill_rect_gfx(&g_gfx, w - PADDLE_MARGIN - PADDLE_W, p2_top,
                  PADDLE_W, PADDLE_H, COL_P2);

    // Мяч
    fill_rect_gfx(&g_gfx, g_game.ball_x - BALL_SIZE / 2,
                  g_game.ball_y - BALL_SIZE / 2,
                  BALL_SIZE, BALL_SIZE, COL_BALL);

    // Оверлеи
    if (g_game.state == 2) {
        draw_centered_text(g_game.winner == 1 ? "YOU WIN!" : "CPU WINS",
                           h / 2 - 16, COL_ACCENT);
        draw_centered_text("Press R to restart", h / 2 + 8, COL_TEXT);
    } else if (g_game.pause_ticks > 0) {
        draw_centered_text("GOAL!", h / 2 - 8, COL_ACCENT);
    }

    if (wm_win_present(g_win.win_id) != 0)
        syscall1(SYS_EXIT, 0);
}

// ---------- Логика ----------
static void clamp_paddles(void) {
    int half = PADDLE_H / 2;
    if (g_game.p1_y < half) g_game.p1_y = half;
    if (g_game.p1_y > g_game.h - half) g_game.p1_y = g_game.h - half;
    if (g_game.p2_y < half) g_game.p2_y = half;
    if (g_game.p2_y > g_game.h - half) g_game.p2_y = g_game.h - half;
}

static void step_ball(void) {
    if (g_game.state != 0 || g_game.pause_ticks > 0) return;

    int half_b = BALL_SIZE / 2;
    int half_p = PADDLE_H / 2;

    // Двигаем мяч (fixed-point 16.16)
    g_game.ball_x += g_game.ball_vx / 256;
    g_game.ball_y += g_game.ball_vy / 256;

    // Верх/низ
    if (g_game.ball_y - half_b <= 0) {
        g_game.ball_y = half_b;
        g_game.ball_vy = -g_game.ball_vy;
    }
    if (g_game.ball_y + half_b >= g_game.h) {
        g_game.ball_y = g_game.h - half_b;
        g_game.ball_vy = -g_game.ball_vy;
    }

    int p1_face = PADDLE_MARGIN + PADDLE_W;
    int p2_face = g_game.w - PADDLE_MARGIN - PADDLE_W;

    // Левая ракетка
    if (g_game.ball_vx < 0 &&
        g_game.ball_x - half_b <= p1_face &&
        g_game.ball_x - half_b >= PADDLE_MARGIN &&
        g_game.ball_y + half_b >= g_game.p1_y - half_p &&
        g_game.ball_y - half_b <= g_game.p1_y + half_p) {
        g_game.ball_x = p1_face + half_b;
        g_game.ball_vx = -g_game.ball_vx;
        // Небольшое влияние позиции удара
        g_game.ball_vy += (g_game.ball_y - g_game.p1_y) * 256 / 8;
    }

    // Правая ракетка
    if (g_game.ball_vx > 0 &&
        g_game.ball_x + half_b >= p2_face &&
        g_game.ball_x + half_b <= p2_face + PADDLE_W &&
        g_game.ball_y + half_b >= g_game.p2_y - half_p &&
        g_game.ball_y - half_b <= g_game.p2_y + half_p) {
        g_game.ball_x = p2_face - half_b;
        g_game.ball_vx = -g_game.ball_vx;
        g_game.ball_vy += (g_game.ball_y - g_game.p2_y) * 256 / 8;
    }

    // Голы
    if (g_game.ball_x + half_b < 0) {
        g_game.score2++;
        if (g_game.score2 >= WIN_SCORE) {
            g_game.state = 2;
            g_game.winner = 2;
        } else {
            g_game.state = 1;
            g_game.pause_ticks = 45;
            reset_ball(1);
        }
    } else if (g_game.ball_x - half_b > g_game.w) {
        g_game.score1++;
        if (g_game.score1 >= WIN_SCORE) {
            g_game.state = 2;
            g_game.winner = 1;
        } else {
            g_game.state = 1;
            g_game.pause_ticks = 45;
            reset_ball(-1);
        }
    }

    // Ограничение скорости по вертикали, чтобы мяч не летал слишком круто
    if (g_game.ball_vy > 4 * 256) g_game.ball_vy = 4 * 256;
    if (g_game.ball_vy < -4 * 256) g_game.ball_vy = -4 * 256;
}

static void step_ai(void) {
    if (g_game.state != 0 || g_game.pause_ticks > 0) return;

    // ИИ слегка «тупит»: догоняет мяч с ограниченной скоростью
    int target = g_game.ball_y;
    int dy = target - g_game.p2_y;
    int speed = 3;
    if (dy > speed) g_game.p2_y += speed;
    else if (dy < -speed) g_game.p2_y -= speed;
    else g_game.p2_y = target;
}

// ---------- Перепривязка к окну (живой ресайз) ----------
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

            // Пересчёт игрового поля под новый размер клиента
            int new_w = g_win.width;
            int new_h = view_h;
            if (new_w < 80)  new_w = 80;
            if (new_h < 80)  new_h = 80;
            g_game.w = new_w;
            g_game.h = new_h;
            clamp_paddles();
            if (g_game.ball_x < 0) g_game.ball_x = new_w / 2;
            if (g_game.ball_y < 0) g_game.ball_y = new_h / 2;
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
        // ---- Мышь: клик = «продолжить/рестарт» ----
        if (g_ipc[0] != last_click) {
            last_click = g_ipc[0];
            if (g_game.state == 2) {
                game_init(g_game.w, g_game.h);
            } else if (g_game.pause_ticks > 0) {
                g_game.pause_ticks = 0;
                g_game.state = 0;
            }
            render();
        }

        // ---- Клавиатура ----
        if (g_ipc[1] != last_key) {
            last_key = g_ipc[1];
            int ch = (int)g_ipc[4];
            if (ch == 'w' || ch == 'W' || ch == 0x01) {       // W / Up
                g_game.p1_y -= 14;
            } else if (ch == 's' || ch == 'S' || ch == 0x02) { // S / Down
                g_game.p1_y += 14;
            } else if (ch == 'r' || ch == 'R') {
                game_init(g_game.w, g_game.h);
            }
            clamp_paddles();
            render();
        }

        // ---- Тик игры ----
        if (g_game.state == 0) {
            if (g_game.pause_ticks > 0) {
                g_game.pause_ticks--;
            } else {
                step_ai();
                step_ball();
            }
            clamp_paddles();
            render();
        }

        // ---- Периодическая перепривязка (живой ресайз) ----
        if ((++tick & 0x03) == 0) try_reattach();

        syscall0(SYS_YIELD);
    }
}