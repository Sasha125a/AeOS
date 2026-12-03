// aesdk.c — Полный автономный JIT SDK для AeOS (fs2:/include/ + x86-64 JIT)
#include "types.h"
#include "syscall.h"
#include "ae_gfx.h"
#include "ae_str.h"
#include "ae_win.h"
#include "ae_mem.h"

// ===========================================================================
// Предварительные объявления (чтобы _start гарантированно была первой
// функцией по адресу 0x400000 — это требование загрузчика AeOS)
// ===========================================================================
static void load_template(void);
static void render(int do_run);
static void insert_char(char c);
static void backspace_char(void);

// ===========================================================================
// Глобальное состояние SDK
// ===========================================================================
static client_win_attach_t g_win;
static gfx_t               g_gfx;
static volatile u32*       g_ipc = 0;

#define MAX_CODE_LEN   8192
#define MAX_HDR_BUF    4096
#define JIT_CODE_SIZE  16384
#define JIT_MAX_VARS   32
#define JIT_MAX_ARGS   5

static char* g_code       = 0;
static int   g_code_len   = 0;
static int   g_cursor     = 0;
static char  g_status[128];
static int   g_status_err = 0;

// ===========================================================================
// ТОЧКА ВХОДА _start (обязана быть первой функцией в файле — entry=0x400000)
// ===========================================================================
void _start(void) {
    if (wm_win_attach(&g_win) != 0 || !g_win.buf)
        syscall1(SYS_EXIT, 1);

    g_code = (char*)malloc(MAX_CODE_LEN);
    if (!g_code)
        syscall1(SYS_EXIT, 2);

    load_template();

    gfx_init(&g_gfx, g_win.buf, g_win.width, g_win.height - 1);
    g_ipc = wm_client_ipc(g_win.buf, g_win.width, g_win.height);

    u32 last_click = g_ipc[0];
    u32 last_key   = g_ipc[1];
    int tick       = 0;

    render(1);

    for (;;) {
        // 1. Клики мыши от WM
        if (g_ipc[0] != last_click) {
            last_click = g_ipc[0];
            int mx = (int)g_ipc[2];
            int my = (int)g_ipc[3];
            if (my >= 4 && my <= 24) {
                if (mx >= 122 && mx <= 182) {
                    render(1);                  // [RUN]
                } else if (mx >= 190 && mx <= 258) {
                    load_template();
                    render(1);                  // [RESET]
                }
            }
        }

        // 2. Ввод с клавиатуры от WM (с поддержкой UTF-8)
        if (g_ipc[1] != last_key) {
            last_key = g_ipc[1];
            u32 ch = g_ipc[4];
            if (ch == '\b') {
                backspace_char();
                render(0);
            } else if (ch == '\t') {
                for (int s = 0; s < 4; s++) insert_char(' ');
                render(0);
            } else if (ch == '\n') {
                insert_char('\n');
                render(0);
            } else if (ch >= 32 && ch <= 0xFFFF) {
                if (ch < 0x80) {
                    insert_char((char)ch);
                } else if (ch < 0x800) {
                    insert_char((char)(0xC0 | (ch >> 6)));
                    insert_char((char)(0x80 | (ch & 0x3F)));
                } else {
                    insert_char((char)(0xE0 | (ch >> 12)));
                    insert_char((char)(0x80 | ((ch >> 6) & 0x3F)));
                    insert_char((char)(0x80 | (ch & 0x3F)));
                }
                render(0);
            } else if (ch == 0x07 && g_cursor > 0) { // KBD_CHAR_LEFT
                g_cursor--;
                while (g_cursor > 0 && ((u8)g_code[g_cursor] & 0xC0) == 0x80) g_cursor--;
                render(0);
            } else if (ch == 0x08 && g_cursor < g_code_len) { // KBD_CHAR_RIGHT
                g_cursor++;
                while (g_cursor < g_code_len && ((u8)g_code[g_cursor] & 0xC0) == 0x80) g_cursor++;
                render(0);
            }
        }

        // 3. Живой ресайз окна WM (AeOS Docs v2.0 §6.3)
        if ((++tick & 0x03) == 0) {
            client_win_attach_t next;
            if (wm_win_attach(&next) == 0 && next.buf &&
                (next.win_id != g_win.win_id ||
                 next.width  != g_win.width  ||
                 next.height != g_win.height)) {
                g_win = next;
                gfx_init(&g_gfx, g_win.buf, g_win.width, g_win.height - 1);
                g_ipc = wm_client_ipc(g_win.buf, g_win.width, g_win.height);
                render(1);
            }
        }

        syscall0(SYS_YIELD);
    }
}

// ===========================================================================
// Палитра
// ===========================================================================
#define COL_BG        0x00181825
#define COL_TOOLBAR   0x0011111B
#define COL_EDITOR_BG 0x001E1E2E
#define COL_PREVIEW   0x00111827
#define COL_BORDER    0x00313244
#define COL_TEXT      0x00CDD6F4
#define COL_PREPROC   0x00A6E3A1
#define COL_COMMENT   0x006C7086
#define COL_BTN_RUN   0x002E7D32
#define COL_BTN_RST   0x00374151
#define COL_STATUS_OK 0x0089B4FA
#define COL_STATUS_ER 0x00F38BA8
#define COL_CURSOR    0x00F5E0DC

// ===========================================================================
// Runtime-шим: функции, которые JIT-код вызывает через абсолютные адреса
// ===========================================================================
static gfx_t* g_jit_gfx = 0;

static void rt_fill_rect(i64 x, i64 y, i64 w, i64 h, i64 color) {
    if (g_jit_gfx) fill_rect_gfx(g_jit_gfx, (int)x, (int)y, (int)w, (int)h, (u32)color);
}
static void rt_draw_rect(i64 x, i64 y, i64 w, i64 h, i64 color) {
    if (g_jit_gfx) draw_rect_outline_gfx(g_jit_gfx, (int)x, (int)y, (int)w, (int)h, (u32)color);
}
static void rt_put_pixel(i64 x, i64 y, i64 color) {
    if (g_jit_gfx) put_pixel_gfx(g_jit_gfx, (int)x, (int)y, (u32)color);
}
static void rt_draw_text(i64 str_ptr, i64 x, i64 y, i64 color) {
    if (g_jit_gfx && str_ptr)
        draw_text_gfx(g_jit_gfx, (const char*)(uptr)str_ptr, (int)x, (int)y, (u32)color);
}
static i64 rt_syscall(i64 nr, i64 a1, i64 a2, i64 a3) {
    return (i64)syscall3((u64)nr, (u64)a1, (u64)a2, (u64)a3);
}

// ===========================================================================
// Шаблон по умолчанию
// ===========================================================================
static const char* DEFAULT_TEMPLATE =
    "#include \"types.h\"\n"
    "#include \"syscall.h\"\n"
    "#include \"ae_gfx.h\"\n"
    "#include \"ae_win.h\"\n"
    "\n"
    "void _start(void) {\n"
    "    // Headers loaded from fs2:/include/\n"
    "    fill_rect(16, 16, 180, 70, 0x002B6CB0);\n"
    "    draw_rect(16, 16, 180, 70, 0x0063B3ED);\n"
    "    draw_text(\"Hello from JIT!\", 28, 32, 0x00FFFFFF);\n"
    "    draw_text(\"No GCC / No LD\", 28, 52, 0x00A6E3A1);\n"
    "\n"
    "    for (int i = 0; i < 6; i++) {\n"
    "        int x = 16 + i * 32;\n"
    "        fill_rect(x, 100, 24, 24, 0x00F38BA8);\n"
    "    }\n"
    "}\n";

static void set_status(const char* msg, int is_err) {
    str_copy(g_status, msg, sizeof(g_status));
    g_status_err = is_err;
}

static void load_template(void) {
    str_copy(g_code, DEFAULT_TEMPLATE, MAX_CODE_LEN);
    g_code_len = str_len(g_code);
    g_cursor   = g_code_len;
    set_status("Ready. Headers path: fs2:/include/", 0);
}

// ===========================================================================
// Строковые и лексические утилиты
// ===========================================================================
static int is_space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
static int is_alpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
static int is_digit(char c) { return c >= '0' && c <= '9'; }
static int is_alnum(char c) { return is_alpha(c) || is_digit(c); }

static int str_eq(const char* a, const char* b) {
    int i = 0;
    while (a[i] && b[i]) {
        if (a[i] != b[i]) return 0;
        i++;
    }
    return a[i] == b[i];
}

static void append_str(char* dst, int max, const char* src) {
    int d = str_len(dst);
    int s = 0;
    while (src[s] && d < max - 1) dst[d++] = src[s++];
    dst[d] = 0;
}

static void append_int(char* dst, int max, int val) {
    char tmp[16];
    int k = 0;
    if (val == 0) {
        tmp[k++] = '0';
    } else {
        if (val < 0) { append_str(dst, max, "-"); val = -val; }
        while (val > 0 && k < 15) { tmp[k++] = (char)('0' + (val % 10)); val /= 10; }
    }
    int d = str_len(dst);
    while (k > 0 && d < max - 1) dst[d++] = tmp[--k];
    dst[d] = 0;
}

// ===========================================================================
// Чтение заголовков с диска (приоритет: fs2:/include/, fallback: fs1/fs0)
// ===========================================================================
typedef struct {
    char name[48];
    char found_fs[8];
    int  bytes;
    int  has_gfx;
    int  has_syscall;
    int  has_win;
    int  has_types;
} hdr_info_t;

// Проверка: является ли подстрока scratch[i..i+len-1] отдельным токеном
// (перед ней не должно быть буквы/цифры — чтобы не поймать "xxfill_rect").
static int hdr_token_match(const char* s, int i, const char* tok, int len) {
    if (i > 0 && is_alnum(s[i - 1])) return 0;
    for (int k = 0; k < len; k++)
        if (s[i + k] != tok[k]) return 0;
    return 1;
}

static int load_header_from_disk(const char* hdr_name, char* scratch, hdr_info_t* info) {
    static const char* prefixes[3] = { "fs2:/include/", "fs1:/include/", "fs0:/include/" };
    static const char* fs_names[3] = { "fs2", "fs1", "fs0" };

    long n = -1;
    int found_idx = -1;

    for (int p = 0; p < 3; p++) {
        char fullpath[96];
        fullpath[0] = 0;
        append_str(fullpath, sizeof(fullpath), prefixes[p]);
        append_str(fullpath, sizeof(fullpath), hdr_name);

        n = (long)syscall3(SYS_VFS_READ_FILE, (u64)fullpath,
                           (u64)scratch, MAX_HDR_BUF - 1);
        if (n > 0) {
            found_idx = p;
            break;
        }
    }

    if (found_idx < 0 || n <= 0) return -1;

    scratch[n] = 0;
    str_copy(info->name, hdr_name, sizeof(info->name));
    str_copy(info->found_fs, fs_names[found_idx], sizeof(info->found_fs));
    info->bytes       = (int)n;
    info->has_gfx     = 0;
    info->has_syscall = 0;
    info->has_win     = 0;
    info->has_types   = 0;

    for (int i = 0; i < (int)n - 3; i++) {
        if (hdr_token_match(scratch, i, "gfx_", 4))     info->has_gfx = 1;
        else if (hdr_token_match(scratch, i, "sysc", 4)) info->has_syscall = 1;
        else if (hdr_token_match(scratch, i, "wm_", 3))  info->has_win = 1;
        else if (hdr_token_match(scratch, i, "u32", 3))  info->has_types = 1;
    }
    return 0;
}

// ===========================================================================
// Эмиттер машинного кода x86-64
// ===========================================================================
typedef struct {
    u8*  code;      int pos;      int cap;
    u8*  data;      int data_pos; int data_cap;
    int  error;
    char err_msg[96];
} jit_buf_t;

static void jit_emit8(jit_buf_t* j, u8 b) {
    if (j->pos < j->cap) j->code[j->pos++] = b;
    else j->error = 1;
}
static void jit_emit32(jit_buf_t* j, u32 v) {
    jit_emit8(j, (u8)(v & 0xFF));
    jit_emit8(j, (u8)((v >> 8) & 0xFF));
    jit_emit8(j, (u8)((v >> 16) & 0xFF));
    jit_emit8(j, (u8)((v >> 24) & 0xFF));
}
static void jit_emit64(jit_buf_t* j, u64 v) {
    jit_emit32(j, (u32)(v & 0xFFFFFFFFULL));
    jit_emit32(j, (u32)((v >> 32) & 0xFFFFFFFFULL));
}

static void emit_mov_rax_imm64(jit_buf_t* j, u64 imm) {
    jit_emit8(j, 0x48); jit_emit8(j, 0xB8);
    jit_emit64(j, imm);
}
static void emit_push_rax(jit_buf_t* j) { jit_emit8(j, 0x50); }
static void emit_pop_rbx(jit_buf_t* j)  { jit_emit8(j, 0x5B); }

static void emit_pop_arg(jit_buf_t* j, int arg_idx) {
    switch (arg_idx) {
    case 0: jit_emit8(j, 0x5F); break;                     // rdi
    case 1: jit_emit8(j, 0x5E); break;                     // rsi
    case 2: jit_emit8(j, 0x5A); break;                     // rdx
    case 3: jit_emit8(j, 0x59); break;                     // rcx
    case 4: jit_emit8(j, 0x41); jit_emit8(j, 0x58); break; // r8
    default: j->error = 1; break;
    }
}
static void emit_call_abs(jit_buf_t* j, void* fn) {
    emit_mov_rax_imm64(j, (u64)(uptr)fn);
    jit_emit8(j, 0xFF); jit_emit8(j, 0xD0);
}
static void emit_load_var(jit_buf_t* j, int off) {
    jit_emit8(j, 0x48); jit_emit8(j, 0x8B); jit_emit8(j, 0x85);
    jit_emit32(j, (u32)off);
}
static void emit_store_var(jit_buf_t* j, int off) {
    jit_emit8(j, 0x48); jit_emit8(j, 0x89); jit_emit8(j, 0x85);
    jit_emit32(j, (u32)off);
}
static void emit_add_var_imm8(jit_buf_t* j, int off, u8 imm) {
    jit_emit8(j, 0x48); jit_emit8(j, 0x83); jit_emit8(j, 0x85);
    jit_emit32(j, (u32)off);
    jit_emit8(j, imm);
}

// Патчинг 32-битного rel32-смещения в потоке кода
static void jit_patch_rel32(jit_buf_t* j, int at, i32 rel) {
    j->code[at + 0] = (u8)((rel >>  0) & 0xFF);
    j->code[at + 1] = (u8)((rel >>  8) & 0xFF);
    j->code[at + 2] = (u8)((rel >> 16) & 0xFF);
    j->code[at + 3] = (u8)((rel >> 24) & 0xFF);
}

// ===========================================================================
// Мини-компилятор C -> x86-64
// ===========================================================================
typedef struct {
    char name[32];
    int  rbp_offset;
} local_var_t;

typedef struct {
    const char* src;
    int         len;
    int         pos;
    jit_buf_t*  jit;
    local_var_t vars[JIT_MAX_VARS];
    int         var_count;
    int         next_offset;
    int         allow_gfx;
    int         allow_syscall;
} compiler_t;

static void skip_ws(compiler_t* c) {
    for (;;) {
        while (c->pos < c->len && is_space(c->src[c->pos])) c->pos++;

        if (c->pos + 1 < c->len && c->src[c->pos] == '/' && c->src[c->pos + 1] == '/') {
            while (c->pos < c->len && c->src[c->pos] != '\n') c->pos++;
            continue;
        }
        if (c->pos + 1 < c->len && c->src[c->pos] == '/' && c->src[c->pos + 1] == '*') {
            c->pos += 2;
            while (c->pos + 1 < c->len &&
                   !(c->src[c->pos] == '*' && c->src[c->pos + 1] == '/'))
                c->pos++;
            if (c->pos + 1 < c->len) c->pos += 2;
            continue;
        }
        break;
    }
}

static int find_var(compiler_t* c, const char* name) {
    for (int i = 0; i < c->var_count; i++)
        if (str_eq(c->vars[i].name, name)) return c->vars[i].rbp_offset;
    return 0;
}

static int add_var(compiler_t* c, const char* name) {
    int existing = find_var(c, name);
    if (existing != 0) return existing;

    if (c->var_count >= JIT_MAX_VARS) {
        c->jit->error = 1;
        str_copy(c->jit->err_msg, "Compile error: too many variables", sizeof(c->jit->err_msg));
        return -8;
    }
    c->next_offset -= 8;
    str_copy(c->vars[c->var_count].name, name, sizeof(c->vars[0].name));
    c->vars[c->var_count].rbp_offset = c->next_offset;
    c->var_count++;
    return c->next_offset;
}

static void parse_ident(compiler_t* c, char* out, int max) {
    skip_ws(c);
    int k = 0;
    while (c->pos < c->len && is_alnum(c->src[c->pos])) {
        if (k < max - 1) out[k++] = c->src[c->pos];
        c->pos++;
    }
    out[k] = 0;
}

static int peek_char(compiler_t* c) {
    skip_ws(c);
    return c->pos < c->len ? c->src[c->pos] : 0;
}

static void compile_expr(compiler_t* c);

static void compile_primary(compiler_t* c) {
    skip_ws(c);
    if (c->pos >= c->len) { emit_mov_rax_imm64(c->jit, 0); return; }
    char ch = c->src[c->pos];

    // Строковый литерал
    if (ch == '"') {
        c->pos++;
        u8* str_addr = c->jit->data + c->jit->data_pos;
        while (c->pos < c->len && c->src[c->pos] != '"') {
            char sc = c->src[c->pos++];
            if (sc == '\\' && c->pos < c->len) {
                char esc = c->src[c->pos++];
                if      (esc == 'n') sc = '\n';
                else if (esc == 't') sc = '\t';
                else if (esc == 'r') sc = '\r';
                else                 sc = esc;
            }
            if (c->jit->data_pos < c->jit->data_cap - 1)
                c->jit->data[c->jit->data_pos++] = (u8)sc;
            else { c->jit->error = 1; return; }
        }
        if (c->pos < c->len && c->src[c->pos] == '"') c->pos++;
        if (c->jit->data_pos < c->jit->data_cap) c->jit->data[c->jit->data_pos++] = 0;
        else { c->jit->error = 1; return; }
        emit_mov_rax_imm64(c->jit, (u64)(uptr)str_addr);
        return;
    }

    // Числовой литерал (десятичный или hex)
    if (is_digit(ch) ||
        (ch == '-' && c->pos + 1 < c->len && is_digit(c->src[c->pos + 1]))) {
        i64 sign = 1;
        if (ch == '-') { sign = -1; c->pos++; }
        u64 val = 0;
        if (c->pos + 1 < c->len && c->src[c->pos] == '0' &&
            (c->src[c->pos + 1] == 'x' || c->src[c->pos + 1] == 'X')) {
            c->pos += 2;
            while (c->pos < c->len) {
                char d = c->src[c->pos];
                if      (d >= '0' && d <= '9') val = (val << 4) | (u64)(d - '0');
                else if (d >= 'a' && d <= 'f') val = (val << 4) | (u64)(d - 'a' + 10);
                else if (d >= 'A' && d <= 'F') val = (val << 4) | (u64)(d - 'A' + 10);
                else break;
                c->pos++;
            }
        } else {
            while (c->pos < c->len && is_digit(c->src[c->pos]))
                val = val * 10 + (u64)(c->src[c->pos++] - '0');
        }
        emit_mov_rax_imm64(c->jit, (u64)((i64)val * sign));
        return;
    }

    // Скобки
    if (ch == '(') {
        c->pos++;
        compile_expr(c);
        skip_ws(c);
        if (c->pos < c->len && c->src[c->pos] == ')') c->pos++;
        return;
    }

    // Идентификатор: константа или переменная
    if (is_alpha(ch)) {
        char ident[32];
        parse_ident(c, ident, sizeof(ident));

        if (str_eq(ident, "SYS_YIELD"))          { emit_mov_rax_imm64(c->jit, SYS_YIELD); return; }
        if (str_eq(ident, "SYS_DEBUG_LOG"))      { emit_mov_rax_imm64(c->jit, SYS_DEBUG_LOG); return; }
        if (str_eq(ident, "WM_COL_DESKTOP"))     { emit_mov_rax_imm64(c->jit, WM_COL_DESKTOP); return; }
        if (str_eq(ident, "WM_COL_TITLE_FOCUS")) { emit_mov_rax_imm64(c->jit, WM_COL_TITLE_FOCUS); return; }

        int off = find_var(c, ident);
        if (off == 0) {
            c->jit->error = 1;
            str_copy(c->jit->err_msg, "Compile error: unknown identifier: ", sizeof(c->jit->err_msg));
            append_str(c->jit->err_msg, sizeof(c->jit->err_msg), ident);
            return;
        }
        emit_load_var(c->jit, off);
        return;
    }

    c->jit->error = 1;
    str_copy(c->jit->err_msg, "Compile error: unexpected token", sizeof(c->jit->err_msg));
}

static void compile_mul(compiler_t* c) {
    compile_primary(c);
    for (;;) {
        if (peek_char(c) != '*') break;
        c->pos++;
        emit_push_rax(c->jit);
        compile_primary(c);
        emit_pop_rbx(c->jit);
        // imul rax, rbx
        jit_emit8(c->jit, 0x48); jit_emit8(c->jit, 0x0F);
        jit_emit8(c->jit, 0xAF); jit_emit8(c->jit, 0xC3);
    }
}

static void compile_expr(compiler_t* c) {
    compile_mul(c);
    for (;;) {
        if (c->jit->error) return;
        int ch = peek_char(c);
        if (ch != '+' && ch != '-') break;
        c->pos++;
        emit_push_rax(c->jit);
        compile_mul(c);
        emit_pop_rbx(c->jit);
        if (ch == '+') {
            // add rax, rbx
            jit_emit8(c->jit, 0x48); jit_emit8(c->jit, 0x01); jit_emit8(c->jit, 0xD8);
        } else {
            // sub rbx, rax; mov rax, rbx
            jit_emit8(c->jit, 0x48); jit_emit8(c->jit, 0x29); jit_emit8(c->jit, 0xC3);
            jit_emit8(c->jit, 0x48); jit_emit8(c->jit, 0x89); jit_emit8(c->jit, 0xD8);
        }
    }
}

static void compile_cmp(compiler_t* c) {
    compile_expr(c);
    if (c->jit->error) return;

    int ch = peek_char(c);
    int op = -1;
    if      (ch == '=' && c->pos + 1 < c->len && c->src[c->pos + 1] == '=') { op = 0; c->pos += 2; }
    else if (ch == '!' && c->pos + 1 < c->len && c->src[c->pos + 1] == '=') { op = 1; c->pos += 2; }
    else if (ch == '<' && c->pos + 1 < c->len && c->src[c->pos + 1] == '=') { op = 4; c->pos += 2; }
    else if (ch == '>' && c->pos + 1 < c->len && c->src[c->pos + 1] == '=') { op = 5; c->pos += 2; }
    else if (ch == '<') { op = 2; c->pos++; }
    else if (ch == '>') { op = 3; c->pos++; }
    else return;

    emit_push_rax(c->jit);
    compile_expr(c);
    emit_pop_rbx(c->jit);

    // cmp rbx, rax  (AT&T: cmp rax, rbx → машинный 39 C3)
    jit_emit8(c->jit, 0x48); jit_emit8(c->jit, 0x39); jit_emit8(c->jit, 0xC3);

    static const u8 setcc_ops[6] = { 0x94, 0x95, 0x9C, 0x9F, 0x9E, 0x9D };
    jit_emit8(c->jit, 0x0F);
    jit_emit8(c->jit, setcc_ops[op]);
    jit_emit8(c->jit, 0xC0);
    // movzx rax, al
    jit_emit8(c->jit, 0x48); jit_emit8(c->jit, 0x0F);
    jit_emit8(c->jit, 0xB6); jit_emit8(c->jit, 0xC0);
}

static void compile_block(compiler_t* c);
static void compile_stmt(compiler_t* c);

static void compile_for(compiler_t* c) {
    skip_ws(c);
    if (c->pos < c->len && c->src[c->pos] == '(') c->pos++;
    skip_ws(c);

    // Инициализация: [int|u32|u64|i64] var = expr
    char init_kw[32];
    parse_ident(c, init_kw, sizeof(init_kw));
    char iter_name[32];
    if (str_eq(init_kw, "int") || str_eq(init_kw, "i64") ||
        str_eq(init_kw, "u32") || str_eq(init_kw, "u64")) {
        parse_ident(c, iter_name, sizeof(iter_name));
    } else {
        str_copy(iter_name, init_kw, sizeof(iter_name));
    }
    int iter_off = add_var(c, iter_name);

    if (peek_char(c) == '=') {
        c->pos++;
        compile_expr(c);
        emit_store_var(c->jit, iter_off);
    }
    while (c->pos < c->len && c->src[c->pos] != ';') c->pos++;
    if (c->pos < c->len && c->src[c->pos] == ';') c->pos++;

    // Условие: var < N  или  var <= N
    int loop_start = c->jit->pos;
    char cond_var[32];
    parse_ident(c, cond_var, sizeof(cond_var));
    int is_le = 0;
    skip_ws(c);
    if (c->pos < c->len && c->src[c->pos] == '<') {
        c->pos++;
        if (c->pos < c->len && c->src[c->pos] == '=') { is_le = 1; c->pos++; }
    }
    compile_expr(c);
    emit_push_rax(c->jit);
    emit_load_var(c->jit, iter_off);
    emit_pop_rbx(c->jit);

    // cmp rbx, rax; jge/jg → выход
    jit_emit8(c->jit, 0x48); jit_emit8(c->jit, 0x39); jit_emit8(c->jit, 0xD8);
    jit_emit8(c->jit, 0x0F);
    jit_emit8(c->jit, is_le ? 0x8F : 0x8D);
    int jcc_patch_pos = c->jit->pos;
    jit_emit32(c->jit, 0);

    while (c->pos < c->len && c->src[c->pos] != ';') c->pos++;
    if (c->pos < c->len && c->src[c->pos] == ';') c->pos++;
    while (c->pos < c->len && c->src[c->pos] != ')') c->pos++;
    if (c->pos < c->len && c->src[c->pos] == ')') c->pos++;

    compile_stmt(c);

    // Инкремент итератора
    emit_add_var_imm8(c->jit, iter_off, 1);

    // jmp loop_start
    jit_emit8(c->jit, 0xE9);
    i32 back_rel = (i32)(loop_start - (c->jit->pos + 4));
    jit_emit32(c->jit, (u32)back_rel);

    i32 exit_rel = (i32)(c->jit->pos - (jcc_patch_pos + 4));
    jit_patch_rel32(c->jit, jcc_patch_pos, exit_rel);
}

static void compile_if(compiler_t* c) {
    skip_ws(c);
    if (c->pos < c->len && c->src[c->pos] == '(') c->pos++;
    compile_cmp(c);
    skip_ws(c);
    if (c->pos < c->len && c->src[c->pos] == ')') c->pos++;

    // test rax, rax; je → else/after
    jit_emit8(c->jit, 0x48); jit_emit8(c->jit, 0x85); jit_emit8(c->jit, 0xC0);
    jit_emit8(c->jit, 0x0F); jit_emit8(c->jit, 0x84);
    int je_patch = c->jit->pos;
    jit_emit32(c->jit, 0);

    compile_stmt(c);

    // jmp after_else
    jit_emit8(c->jit, 0xE9);
    int jmp_patch = c->jit->pos;
    jit_emit32(c->jit, 0);

    i32 skip_then = (i32)(c->jit->pos - (je_patch + 4));
    jit_patch_rel32(c->jit, je_patch, skip_then);

    skip_ws(c);
    char kw[16];
    int save = c->pos;
    parse_ident(c, kw, sizeof(kw));
    if (str_eq(kw, "else")) compile_stmt(c);
    else c->pos = save;

    i32 after_else = (i32)(c->jit->pos - (jmp_patch + 4));
    jit_patch_rel32(c->jit, jmp_patch, after_else);
}

static void compile_call(compiler_t* c, const char* ident) {
    if (c->pos < c->len && c->src[c->pos] == '(') c->pos++;

    int argc = 0;
    skip_ws(c);
    while (c->pos < c->len && c->src[c->pos] != ')') {
        if (argc >= JIT_MAX_ARGS) {
            c->jit->error = 1;
            str_copy(c->jit->err_msg, "Compile error: too many arguments (>5)", sizeof(c->jit->err_msg));
            return;
        }
        compile_expr(c);
        if (c->jit->error) return;
        emit_push_rax(c->jit);
        argc++;
        if (peek_char(c) == ',') c->pos++;
    }
    if (c->pos < c->len && c->src[c->pos] == ')') c->pos++;

    for (int a = argc - 1; a >= 0; a--) emit_pop_arg(c->jit, a);

    if (str_eq(ident, "fill_rect") || str_eq(ident, "fill_rect_gfx")) {
        if (!c->allow_gfx) goto err_gfx;
        emit_call_abs(c->jit, (void*)rt_fill_rect);
    } else if (str_eq(ident, "draw_rect") || str_eq(ident, "draw_rect_outline_gfx")) {
        if (!c->allow_gfx) goto err_gfx;
        emit_call_abs(c->jit, (void*)rt_draw_rect);
    } else if (str_eq(ident, "put_pixel") || str_eq(ident, "put_pixel_gfx")) {
        if (!c->allow_gfx) goto err_gfx;
        emit_call_abs(c->jit, (void*)rt_put_pixel);
    } else if (str_eq(ident, "draw_text") || str_eq(ident, "draw_text_gfx")) {
        if (!c->allow_gfx) goto err_gfx;
        emit_call_abs(c->jit, (void*)rt_draw_text);
    } else if (str_eq(ident, "syscall0") || str_eq(ident, "syscall1") ||
               str_eq(ident, "syscall2") || str_eq(ident, "syscall3")) {
        if (!c->allow_syscall) {
            c->jit->error = 1;
            str_copy(c->jit->err_msg, "Error: include \"syscall.h\" for syscall", sizeof(c->jit->err_msg));
            return;
        }
        emit_call_abs(c->jit, (void*)rt_syscall);
    } else {
        c->jit->error = 1;
        str_copy(c->jit->err_msg, "Compile error: unknown function: ", sizeof(c->jit->err_msg));
        append_str(c->jit->err_msg, sizeof(c->jit->err_msg), ident);
    }
    return;

err_gfx:
    c->jit->error = 1;
    str_copy(c->jit->err_msg, "Error: include \"ae_gfx.h\" for graphics", sizeof(c->jit->err_msg));
}

static void compile_stmt(compiler_t* c) {
    if (c->jit->error) return;
    skip_ws(c);
    if (c->pos >= c->len) return;

    char ch = c->src[c->pos];
    if (ch == ';') { c->pos++; return; }
    if (ch == '{') { compile_block(c); return; }

    char ident[32];
    parse_ident(c, ident, sizeof(ident));
    if (ident[0] == 0) { c->pos++; return; }

    // Объявление переменной
    if (str_eq(ident, "int") || str_eq(ident, "u32") ||
        str_eq(ident, "u64") || str_eq(ident, "i64")) {
        char vname[32];
        parse_ident(c, vname, sizeof(vname));
        int off = add_var(c, vname);
        if (peek_char(c) == '=') {
            c->pos++;
            compile_expr(c);
            emit_store_var(c->jit, off);
        }
        if (peek_char(c) == ';') c->pos++;
        return;
    }

    if (str_eq(ident, "for")) { compile_for(c); return; }
    if (str_eq(ident, "if"))  { compile_if(c);  return; }

    // Присваивание
    skip_ws(c);
    if (c->pos < c->len && c->src[c->pos] == '=' &&
        !(c->pos + 1 < c->len && c->src[c->pos + 1] == '=')) {
        c->pos++;
        int off = find_var(c, ident);
        if (off == 0) {
            c->jit->error = 1;
            str_copy(c->jit->err_msg, "Compile error: undeclared variable: ", sizeof(c->jit->err_msg));
            append_str(c->jit->err_msg, sizeof(c->jit->err_msg), ident);
            return;
        }
        compile_expr(c);
        emit_store_var(c->jit, off);
        if (peek_char(c) == ';') c->pos++;
        return;
    }

    // Вызов функции
    compile_call(c, ident);
    if (peek_char(c) == ';') c->pos++;
}

static void compile_block(compiler_t* c) {
    skip_ws(c);
    if (c->pos < c->len && c->src[c->pos] == '{') c->pos++;
    while (c->pos < c->len && !c->jit->error) {
        skip_ws(c);
        if (c->pos < c->len && c->src[c->pos] == '}') { c->pos++; break; }
        compile_stmt(c);
    }
}

// ===========================================================================
// Парсинг директив #include и проверка наличия заголовков на диске
// ===========================================================================
static int parse_includes(compiler_t* comp_ctx, char* hdr_scratch,
                          int* out_inc_count, char* out_last_fs,
                          int* out_has_gfx, int* out_has_syscall,
                          int* out_has_win, int* out_has_types,
                          char* err_msg, int err_size) {
    (void)comp_ctx; // зарезервировано
    *out_inc_count = 0;
    *out_has_gfx = *out_has_syscall = *out_has_win = *out_has_types = 0;
    str_copy(out_last_fs, "fs2", 8);

    for (int i = 0; i < g_code_len; i++) {
        if (g_code[i] != '#') continue;

        int q1 = i + 1;
        while (q1 < g_code_len && g_code[q1] != '"' && g_code[q1] != '\n') q1++;
        if (q1 >= g_code_len || g_code[q1] != '"') continue;

        int q2 = q1 + 1;
        while (q2 < g_code_len && g_code[q2] != '"' && g_code[q2] != '\n') q2++;
        if (q2 >= g_code_len || g_code[q2] != '"') continue;

        int hlen = q2 - q1 - 1;
        if (hlen <= 0 || hlen >= 47) { i = q2; continue; }

        char hdr_name[48];
        for (int k = 0; k < hlen; k++) hdr_name[k] = g_code[q1 + 1 + k];
        hdr_name[hlen] = 0;

        hdr_info_t info;
        if (load_header_from_disk(hdr_name, hdr_scratch, &info) != 0) {
            if (err_msg && err_size > 0) {
                err_msg[0] = 0;
                append_str(err_msg, err_size, "Error: missing include/");
                append_str(err_msg, err_size, hdr_name);
                append_str(err_msg, err_size, " on fs2/fs1/fs0");
            }
            return -1;
        }

        (*out_inc_count)++;
        str_copy(out_last_fs, info.found_fs, 8);

        if (info.has_gfx     || str_eq(hdr_name, "ae_gfx.h"))  *out_has_gfx     = 1;
        if (info.has_syscall || str_eq(hdr_name, "syscall.h")) *out_has_syscall = 1;
        if (info.has_win     || str_eq(hdr_name, "ae_win.h"))  *out_has_win     = 1;
        if (info.has_types   || str_eq(hdr_name, "types.h"))   *out_has_types   = 1;

        i = q2;
    }
    return 0;
}

// ===========================================================================
// Полный цикл сборки и запуска JIT
// ===========================================================================
static void build_and_run_jit(gfx_t* preview_gfx) {
    char* hdr_scratch = (char*)malloc(MAX_HDR_BUF);
    if (!hdr_scratch) {
        set_status("Error: out of memory for header buffer", 1);
        return;
    }

    int inc_count = 0;
    int has_gfx = 0, has_syscall = 0, has_win = 0, has_types = 0;
    char last_fs[8];
    char err_msg[128];

    int inc_res = parse_includes(0, hdr_scratch, &inc_count, last_fs,
                                 &has_gfx, &has_syscall, &has_win, &has_types,
                                 err_msg, sizeof(err_msg));
    free(hdr_scratch);

    if (inc_res != 0) {
        set_status(err_msg, 1);
        return;
    }

    // Выделение исполняемой памяти под JIT-код
    u8* jit_mem = (u8*)(uptr)syscall1(SYS_MMAP, JIT_CODE_SIZE);
    if ((u64)(uptr)jit_mem == (u64)-1 || !jit_mem) {
        set_status("Error: SYS_MMAP failed for JIT buffer", 1);
        return;
    }

    jit_buf_t jb;
    jb.code       = jit_mem;
    jb.pos        = 0;
    jb.cap        = JIT_CODE_SIZE / 2;
    jb.data       = jit_mem + (JIT_CODE_SIZE / 2);
    jb.data_pos   = 0;
    jb.data_cap   = JIT_CODE_SIZE / 2;
    jb.error      = 0;
    jb.err_msg[0] = 0;

    // Пролог x86-64: push rbp; mov rbp, rsp; push rbx; sub rsp, 264
    jit_emit8(&jb, 0x55);
    jit_emit8(&jb, 0x48); jit_emit8(&jb, 0x89); jit_emit8(&jb, 0xE5);
    jit_emit8(&jb, 0x53);
    jit_emit8(&jb, 0x48); jit_emit8(&jb, 0x81); jit_emit8(&jb, 0xEC);
    jit_emit32(&jb, 264);

    // Поиск тела _start
    int body_start = -1;
    for (int i = 0; i < g_code_len - 6; i++) {
        if (g_code[i] == '_' && g_code[i+1] == 's' && g_code[i+2] == 't' &&
            g_code[i+3] == 'a' && g_code[i+4] == 'r' && g_code[i+5] == 't') {
            int p = i + 6;
            while (p < g_code_len && g_code[p] != '{') p++;
            if (p < g_code_len && g_code[p] == '{') {
                body_start = p;
                break;
            }
        }
    }

    if (body_start < 0) {
        syscall2(SYS_MUNMAP, (u64)(uptr)jit_mem, JIT_CODE_SIZE);
        set_status("Error: void _start(void) not found!", 1);
        return;
    }

    compiler_t comp;
    comp.src           = g_code;
    comp.len           = g_code_len;
    comp.pos           = body_start;
    comp.jit           = &jb;
    comp.var_count     = 0;
    comp.next_offset   = -8;
    comp.allow_gfx     = has_gfx;
    comp.allow_syscall = has_syscall;
    (void)has_win;
    (void)has_types;

    compile_block(&comp);

    // Эпилог x86-64: add rsp, 264; pop rbx; pop rbp; ret
    jit_emit8(&jb, 0x48); jit_emit8(&jb, 0x81); jit_emit8(&jb, 0xC4);
    jit_emit32(&jb, 264);
    jit_emit8(&jb, 0x5B);
    jit_emit8(&jb, 0x5D);
    jit_emit8(&jb, 0xC3);

    if (jb.error) {
        syscall2(SYS_MUNMAP, (u64)(uptr)jit_mem, JIT_CODE_SIZE);
        set_status(jb.err_msg[0] ? jb.err_msg : "JIT compilation failed", 1);
        return;
    }

    // Очистка области предпросмотра и запуск JIT
    fill_rect_gfx(preview_gfx, 0, 0, preview_gfx->width, preview_gfx->height, COL_PREVIEW);
    g_jit_gfx = preview_gfx;

    typedef void (*jit_entry_fn)(void);
    jit_entry_fn fn = (jit_entry_fn)(uptr)jit_mem;
    fn();

    g_jit_gfx = 0;

    char ok_msg[128];
    ok_msg[0] = 0;
    append_str(ok_msg, sizeof(ok_msg), "JIT OK! Loaded ");
    append_int(ok_msg, sizeof(ok_msg), inc_count);
    append_str(ok_msg, sizeof(ok_msg), " hdrs from ");
    append_str(ok_msg, sizeof(ok_msg), last_fs);
    append_str(ok_msg, sizeof(ok_msg), " (");
    append_int(ok_msg, sizeof(ok_msg), jb.pos);
    append_str(ok_msg, sizeof(ok_msg), " B)");
    set_status(ok_msg, 0);

    syscall2(SYS_MUNMAP, (u64)(uptr)jit_mem, JIT_CODE_SIZE);
}

// ===========================================================================
// Отрисовка интерфейса и буфер редактора
// ===========================================================================
static void draw_editor(int split_x, int body_y, int body_h) {
    fill_rect_gfx(&g_gfx, 4, body_y, split_x - 8, body_h, COL_EDITOR_BG);
    draw_rect_outline_gfx(&g_gfx, 4, body_y, split_x - 8, body_h, COL_BORDER);

    int cx = 10, cy = body_y + 8;
    int line_is_preproc = 0;
    int line_is_comment = 0;

    int i = 0;
    while (i <= g_code_len) {
        if (i == g_cursor)
            fill_rect_gfx(&g_gfx, cx, cy - 1, 2, 10, COL_CURSOR);
        if (i == g_code_len) break;

        if (cx == 10) {
            line_is_preproc = (g_code[i] == '#');
            line_is_comment = (i + 1 < g_code_len &&
                               g_code[i] == '/' && g_code[i + 1] == '/');
        }

        if (g_code[i] == '\n') {
            i++;
            cx = 10;
            cy += 11;
            if (cy + 10 > body_y + body_h) break;
        } else {
            const char* ptr = g_code + i;
            u32 cp = utf8_next_cp(&ptr);
            int step = (int)(ptr - (g_code + i));
            if (step <= 0) step = 1;
            i += step;

            if (cx + 8 < split_x - 8) {
                u32 col = COL_TEXT;
                if (line_is_preproc)      col = COL_PREPROC;
                else if (line_is_comment) col = COL_COMMENT;
                draw_char_unicode_gfx(&g_gfx, cp, cx, cy, col);
                cx += 8;
            }
        }
    }
}

static void draw_preview(int do_run, int vx, int body_y, int body_h, int vw) {
    fill_rect_gfx(&g_gfx, vx, body_y, vw, body_h, COL_PREVIEW);
    draw_rect_outline_gfx(&g_gfx, vx, body_y, vw, body_h, COL_BORDER);
    draw_text_gfx(&g_gfx, "Native Output:", vx + 8, body_y + 8, COL_STATUS_OK);

    int pw = vw - 8;
    int ph = body_h - 24;
    if (pw <= 16 || ph <= 16) return;

    static u32* s_prev_buf = 0;
    static int  s_prev_w = 0, s_prev_h = 0;

    if (!s_prev_buf || s_prev_w != pw || s_prev_h != ph) {
        if (s_prev_buf) free(s_prev_buf);
        s_prev_buf = (u32*)malloc((u64)pw * (u64)ph * sizeof(u32));
        s_prev_w = pw;
        s_prev_h = ph;
        do_run = 1;
    }
    if (!s_prev_buf) return;

    gfx_t p_gfx;
    gfx_init(&p_gfx, s_prev_buf, pw, ph);
    if (do_run) build_and_run_jit(&p_gfx);

    for (int py = 0; py < ph; py++) {
        for (int px = 0; px < pw; px++) {
            put_pixel_gfx(&g_gfx, vx + 4 + px, body_y + 20 + py,
                          s_prev_buf[py * pw + px]);
        }
    }
}

static void render(int do_run) {
    int w = g_win.width;
    int h = g_win.height - 1;
    if (w < 220 || h < 140) return;

    // Фон и тулбар
    fill_rect_gfx(&g_gfx, 0, 0, w, h, COL_BG);
    fill_rect_gfx(&g_gfx, 0, 0, w, 28, COL_TOOLBAR);
    draw_text_gfx(&g_gfx, "AeOS JIT SDK", 10, 10, COL_TEXT);

    fill_rect_gfx(&g_gfx, 122, 4, 60, 20, COL_BTN_RUN);
    draw_text_gfx(&g_gfx, "RUN", 140, 10, 0x00FFFFFF);
    fill_rect_gfx(&g_gfx, 190, 4, 68, 20, COL_BTN_RST);
    draw_text_gfx(&g_gfx, "RESET", 204, 10, 0x00FFFFFF);

    // Основная область: редактор + предпросмотр
    int split_x = (w * 58) / 100;
    int body_y  = 30;
    int body_h  = h - 52;

    draw_editor(split_x, body_y, body_h);

    int vx = split_x + 4;
    int vw = w - split_x - 8;
    draw_preview(do_run, vx, body_y, body_h, vw);

    // Статусная строка
    fill_rect_gfx(&g_gfx, 0, h - 18, w, 18, COL_TOOLBAR);
    draw_text_gfx(&g_gfx, g_status, 8, h - 13,
                  g_status_err ? COL_STATUS_ER : COL_STATUS_OK);

    if (wm_win_present(g_win.win_id) != 0) {
        if (g_code) free(g_code);
        syscall1(SYS_EXIT, 0);
    }
}

// ===========================================================================
// Редактирование буфера кода
// ===========================================================================
static void insert_char(char c) {
    if (g_code_len >= MAX_CODE_LEN - 2) return;
    for (int i = g_code_len; i > g_cursor; i--)
        g_code[i] = g_code[i - 1];
    g_code[g_cursor++] = c;
    g_code[++g_code_len] = 0;
}

static void backspace_char(void) {
    if (g_cursor <= 0) return;
    int del_start = g_cursor - 1;
    while (del_start > 0 && ((u8)g_code[del_start] & 0xC0) == 0x80) {
        del_start--;
    }
    int del_bytes = g_cursor - del_start;
    for (int i = del_start; i <= g_code_len - del_bytes; i++) {
        g_code[i] = g_code[i + del_bytes];
    }
    g_cursor   = del_start;
    g_code_len -= del_bytes;
}