// hello.c — Ring 3 shell для AeOS с навигацией по VFS, запуском ELF-программ
//          и поддержкой мыши (курсор + опрос состояния)
#include "types.h"
#include "syscall.h"
#include "ae_win.h"

static mouse_state_t g_mouse = { 400, 300, 1024, 768, 0, 0 };
static int g_mouse_active = 0;

// ---------- Курсор мыши ----------
static void mouse_cursor_show(void) {
    if (g_mouse_active) {
        make_syscall(SYS_MOUSE_CURSOR_UPDATE,
                     (u64)g_mouse.x, (u64)g_mouse.y, (u64)g_mouse.buttons);
    }
}

static void mouse_cursor_hide_u(void) {
    if (g_mouse_active) {
        make_syscall(SYS_MOUSE_CURSOR_HIDE, 0, 0, 0);
    }
}

// ---------- Обёртки системных вызовов ----------
static u64 sys_read_char_block(void) {
    return make_syscall(SYS_READ_CHAR_BLOCK, 0, 0, 0);
}

// Обновлённые обёртки терминала: прячут курсор перед выводом,
// чтобы терминал не затирал его, и показывают обратно.
static void term_putc(char c) {
    mouse_cursor_hide_u();
    make_syscall(SYS_TERM_PUTC, (u64)(unsigned char)c, 0, 0);
    mouse_cursor_show();
}

static void term_puts(const char* s) {
    u64 len = 0;
    while (s[len]) len++;
    if (len > 0) {
        mouse_cursor_hide_u();
        make_syscall(SYS_TERM_PUTS, (u64)s, len, 0);
        mouse_cursor_show();
    }
}

static void term_clear(void) {
    mouse_cursor_hide_u();
    make_syscall(SYS_TERM_CLEAR, 0, 0, 0);
    mouse_cursor_show();
}

static void term_erase_char(void) {
    mouse_cursor_hide_u();
    make_syscall(SYS_TERM_ERASE_CHAR, 0, 0, 0);
    mouse_cursor_show();
}

// ---------- Утилиты ----------
static void int_to_str(int v, char* buf) {
    char tmp[16];
    int i = 0, p = 0;
    if (v < 0) { buf[p++] = '-'; v = -v; }
    if (v == 0) tmp[i++] = '0';
    else while (v > 0) { tmp[i++] = (char)('0' + (v % 10)); v /= 10; }
    while (i > 0) buf[p++] = tmp[--i];
    buf[p] = 0;
}

// ---------- Строковые утилиты ----------
static int str_len(const char* s) {
    int n = 0;
    while (s[n]) n++;
    return n;
}
static int str_eq(const char* a, const char* b) {
    while (*a && *b) {
        if (*a != *b) return 0;
        a++; b++;
    }
    return *a == 0 && *b == 0;
}
static int str_starts(const char* s, const char* prefix) {
    while (*prefix) {
        if (*s != *prefix) return 0;
        s++; prefix++;
    }
    return 1;
}
static int str_ends_with(const char* s, const char* suffix) {
    int sl = str_len(s);
    int sufl = str_len(suffix);
    if (sl < sufl) return 0;
    return str_eq(s + sl - sufl, suffix);
}

static const char* skip_spaces(const char* s) {
    while (*s == ' ' || *s == '\t') s++;
    return s;
}

// ---------- Команды ФС и процессов ----------
static void cmd_ls(void) {
    static char list_buf[4096];
    u64 len = make_syscall(SYS_VFS_LIST, (u64)list_buf, sizeof(list_buf), 0);
    if (len == (u64)-1) {
        term_puts("ls: failed to read directory\n");
        return;
    }
    if (len == 0) {
        term_puts("(empty)\n");
        return;
    }
    term_puts(list_buf);
}

static void cmd_cd(const char* arg) {
    arg = skip_spaces(arg);
    if (*arg == 0) {
        // Без аргументов — выход в список дисков (/)
        make_syscall(SYS_VFS_CHDIR, (u64)"/", 0, 0);
        return;
    }
    u64 rc = make_syscall(SYS_VFS_CHDIR, (u64)arg, 0, 0);
    if (rc != 0) {
        term_puts("cd: not found or not a directory: ");
        term_puts(arg);
        term_putc('\n');
    }
}

static void cmd_pwd(void) {
    char path[256];
    u64 len = make_syscall(SYS_VFS_PWD, (u64)path, sizeof(path), 0);
    if (len == (u64)-1) {
        term_puts("/\n");
    } else {
        term_puts(path);
        term_putc('\n');
    }
}

static void cmd_cat(const char* arg) {
    arg = skip_spaces(arg);
    if (*arg == 0) {
        term_puts("usage: cat FILE\n");
        return;
    }
    static char file_buf[4096];
    u64 n = make_syscall(SYS_VFS_READ_FILE, (u64)arg, (u64)file_buf, sizeof(file_buf));
    if (n == (u64)-1) {
        term_puts("cat: cannot read file: ");
        term_puts(arg);
        term_putc('\n');
        return;
    }
    for (u64 i = 0; i < n; i++) {
        if (file_buf[i] != '\r') term_putc(file_buf[i]);
    }
    term_putc('\n');
}

static void cmd_run(const char* arg) {
    arg = skip_spaces(arg);
    if (*arg == 0) {
        term_puts("usage: run FILE.ELF\n");
        return;
    }
    u64 rc = make_syscall(SYS_EXEC, (u64)arg, 0, 0);
    if (rc != 0) {
        term_puts("run: failed to execute '");
        term_puts(arg);
        term_puts("' (check if you are inside fs0/fs1 and file is valid ELF64)\n");
    } else {
        term_puts("[started ");
        term_puts(arg);
        term_puts("]\n");
    }
}

static void cmd_dmesg(const char* arg) {
    arg = skip_spaces(arg);

    if (str_eq(arg, "clear")) {
        make_syscall(SYS_DMESG_CLEAR, 0, 0, 0);
        term_puts("dmesg: log cleared\n");
        return;
    }

    if (str_eq(arg, "save") || str_starts(arg, "save ")) {
        const char* fn_arg = skip_spaces(arg + 4);
        char fname[32];
        int k = 0;

        if (*fn_arg == 0) {
            const char* def = "DMESG.TXT";
            while (def[k] && k < 31) {
                fname[k] = def[k];
                k++;
            }
        } else {
            while (fn_arg[k] && fn_arg[k] != ' ' && fn_arg[k] != '\t' && k < 31) {
                fname[k] = fn_arg[k];
                k++;
            }
        }
        fname[k] = 0;

        u64 res = make_syscall(SYS_DMESG_SAVE, (u64)fname, 0, 0);
        if (res == (u64)-2) {
            term_puts("dmesg save: enter a filesystem first (e.g. 'cd fs0')\n");
        } else if (res == (u64)-3) {
            term_puts("dmesg save: log is empty\n");
        } else if (res == (u64)-4) {
            term_puts("dmesg save: create failed (use 8.3 name like DMESG.TXT)\n");
        } else if (res == (u64)-5 || res == (u64)-1) {
            term_puts("dmesg save: write failed\n");
        } else {
            char num_buf[24];
            int_to_str((int)res, num_buf);
            term_puts("Saved ");
            term_puts(num_buf);
            term_puts(" bytes to ");
            term_puts(fname);
            term_putc('\n');
        }
        return;
    }

    char chunk[512];
    u64 offset = 0;
    u64 total_printed = 0;
    const u64 MAX_READ = 65536;

    while (offset < MAX_READ) {
        u64 got = make_syscall(SYS_DMESG_READ, offset, (u64)chunk, sizeof(chunk) - 1);
        if (got == 0 || got == (u64)-1) break;

        char clean[512];
        u64 clen = 0;
        for (u64 i = 0; i < got; i++) {
            if (chunk[i] != '\r') clean[clen++] = chunk[i];
        }
        if (clen > 0) {
            mouse_cursor_hide_u();
            make_syscall(SYS_TERM_PUTS, (u64)clean, clen, 0);
            mouse_cursor_show();
        }

        offset += got;
        total_printed += got;

        u64 key = make_syscall(SYS_READ_CHAR, 0, 0, 0);
        if (key == 'q' || key == 'Q' || key == 3) {
            term_puts("\n[aborted]\n");
            return;
        }
    }

    if (total_printed == 0) {
        term_puts("dmesg: log is empty\n");
    } else {
        term_putc('\n');
    }
}

static void cmd_help(void) {
    term_puts("AeOS Ring 3 shell — commands:\n");
    term_puts("  ls             — list disks (fs0, fs1...) or files in directory\n");
    term_puts("  cd <dir|fsN>   — enter disk/folder ('cd ..' up, 'cd /' all disks)\n");
    term_puts("  pwd            — print current disk and path\n");
    term_puts("  cat <file>     — print text file contents\n");
    term_puts("  run <file.elf> — launch ELF64 program in isolated Ring 3 space\n");
    term_puts("  dmesg [clear|save [FILE]] — show, clear or save kernel logs\n");
    term_puts("  echo <text>    — print text\n");
    term_puts("  clear          — clear screen\n");
    term_puts("  version        — OS info\n");
    term_puts("  exit           — exit shell\n");
}

static void cmd_version(void) {
    term_puts("AeOS v2 — Ring 3 userspace shell\n");
    term_puts("Built for x86-64, long mode, AHCI/xHCI/FAT32\n");
}

static void execute(char* line) {
    const char* cmd = skip_spaces(line);
    if (*cmd == 0) return;

    if (str_eq(cmd, "help"))    { cmd_help(); return; }
    if (str_eq(cmd, "version")) { cmd_version(); return; }
    if (str_eq(cmd, "clear"))   { term_clear(); return; }
    if (str_eq(cmd, "ls") || str_eq(cmd, "dir")) { cmd_ls(); return; }
    if (str_eq(cmd, "pwd"))     { cmd_pwd(); return; }

    if (str_eq(cmd, "cd")) { cmd_cd(""); return; }
    if (str_starts(cmd, "cd ")) { cmd_cd(cmd + 3); return; }

    // Быстрый переход по имени диска: "fs0", "fs1" и т.д.
    if (cmd[0] == 'f' && cmd[1] == 's' && cmd[2] >= '0' && cmd[2] <= '9' && cmd[3] == 0) {
        cmd_cd(cmd);
        return;
    }

    if (str_starts(cmd, "cat "))  { cmd_cat(cmd + 4); return; }
    if (str_starts(cmd, "run "))  { cmd_run(cmd + 4); return; }
    if (str_starts(cmd, "exec ")) { cmd_run(cmd + 5); return; }

    // Если ввели имя .elf напрямую (например "except.elf" или "daemon.elf")
    if (str_ends_with(cmd, ".elf") || str_ends_with(cmd, ".ELF")) {
        cmd_run(cmd);
        return;
    }

    if (str_eq(cmd, "exit")) {
        make_syscall(SYS_EXIT, 0, 0, 0);
        while (1) { __asm__ volatile("hlt"); }
    }

    if (str_starts(cmd, "echo ")) {
        term_puts(cmd + 5);
        term_putc('\n');
        return;
    }
    if (str_eq(cmd, "echo")) {
        term_putc('\n');
        return;
    }
    if (str_eq(cmd, "dmesg")) {
        cmd_dmesg("");
        return;
    }
    if (str_starts(cmd, "dmesg ")) {
        cmd_dmesg(cmd + 6);
        return;
    }

    term_puts("unknown command: ");
    term_puts(cmd);
    term_puts("\nTry 'help'.\n");
}

static void print_prompt(void) {
    char path[256];
    u64 len = make_syscall(SYS_VFS_PWD, (u64)path, sizeof(path), 0);
    if (len != (u64)-1 && len > 0) {
        term_puts(path);
    } else {
        term_putc('/');
    }
    term_puts("> ");
}

// ---------- Точка входа ----------
void _start(void) {
    // Инициализируем начальную позицию курсора, если мышь подключена
    if (make_syscall(SYS_MOUSE_POLL, (u64)&g_mouse, 0, 0) != (u64)-1) {
        g_mouse_active = 1;
        mouse_cursor_show();
    }

    term_clear();
    term_puts("AeOS Ring 3 shell v2 (Mouse + Keyboard active)\n");
    term_puts("Type 'help' for commands, right-click to print mouse coords\n\n");

    char line[128];
    int len = 0;
    u8 prev_buttons = 0;

    while (1) {
        print_prompt();

        len = 0;
        line[0] = 0;

        while (1) {
            // Ждём любое событие ввода: клавиатуру ИЛИ движение/клик мыши
            make_syscall(SYS_WAIT_INPUT, 0, 0, 0);

            // 1. Обрабатываем события мыши
            mouse_state_t st;
            if (make_syscall(SYS_MOUSE_POLL, (u64)&st, 0, 0) == 1) {
                g_mouse = st;
                g_mouse_active = 1;
                mouse_cursor_show();

                // Пример реакции в Ring 3: клик ПКМ (bit 1) печатает координаты курсора
                if ((st.buttons & 2) && !(prev_buttons & 2)) {
                    char xb[16], yb[16];
                    int_to_str(st.x, xb);
                    int_to_str(st.y, yb);
                    term_puts("\n[mouse click x=");
                    term_puts(xb);
                    term_puts(" y=");
                    term_puts(yb);
                    term_puts("]\n");
                    print_prompt();
                    if (len > 0) term_puts(line);
                }
                prev_buttons = st.buttons;
            }

            // 2. Обрабатываем нажатия клавиш (неблокирующе)
            u64 c = make_syscall(SYS_READ_CHAR, 0, 0, 0);
            if (c == (u64)-1) continue;

            // --- ENTER ---
            if (c == '\n' || c == '\r' || c == 13) {
                term_putc('\n');
                line[len] = 0;
                break;
            }
            // --- BACKSPACE ---
            else if (c == 8 || c == '\b' || c == 0x7F) {
                if (len > 0) {
                    len--;
                    line[len] = 0;
                    term_erase_char();
                }
            }
            // --- ОБЫЧНЫЙ ПЕЧАТНЫЙ СИМВОЛ ---
            else if (c >= 0x20 && c < 0x7F) {
                if (len < (int)sizeof(line) - 1) {
                    line[len] = (char)c;
                    len++;
                    line[len] = 0;
                    term_putc((char)c);
                }
            }
        }

        execute(line);
    }
}