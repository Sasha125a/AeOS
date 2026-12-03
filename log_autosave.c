/* log_autosave.c */
#include "log_autosave.h"
#include "uart.h"
#include "vfs.h"

#define LOG_NAME      "LOG.TXT"
#define LOG_BUF_SIZE  4096

static char          g_buf[LOG_BUF_SIZE];
static unsigned int  g_len       = 0;
static int           g_fs_index  = -1;   /* выбранный раздел (2/1/0) */
static int           g_active     = 0;
static int           g_in_flush   = 0;   /* защита от рекурсии */
static int           g_first_write = 1;  /* первая запись — без append */

static void log_flush(void) {
    if (g_len == 0 || g_fs_index < 0) return;
    if (g_in_flush) return;
    g_in_flush = 1;

    /* Переоткрываем раздел: контекст VFS мог уехать в другое место */
    if (vfs_chdir_fs(g_fs_index) == 0) {
        /* Корень */
        vfs_context_t* ctx = vfs_get_context();
        (void)ctx;

        if (g_first_write) {
            /* Создаём файл пустым, чтобы гарантированно был */
            vfs_create(LOG_NAME);
            g_first_write = 0;
        }
        /* append = 1 — дописываем; если файл только что создан,
           всё равно корректно отработает */
        vfs_write(LOG_NAME, g_buf, g_len, 1);

        /* Возвращаемся на корень раздела (на случай, если chdir_fs
           ставит cwd="/" — тогда это no-op) */
    }

    g_len = 0;
    g_in_flush = 0;
}

static void log_sink(char c) {
    if (!g_active || g_in_flush) return;

    if (g_len >= LOG_BUF_SIZE) log_flush();
    g_buf[g_len++] = c;

    /* Сбрасываем по переводу строки — так лог читаем в реальном времени,
       а не раз в 4 КБ. */
    if (c == '\n') log_flush();
}

int log_autosave_start(void) {
    int total = vfs_get_mount_count();
    if (total <= 0) return -1;

    /* Приоритет: fs2 -> fs1 -> fs0 */
    int want[3] = { 2, 1, 0 };
    int chosen = -1;
    for (int i = 0; i < 3; i++) {
        if (want[i] < total && vfs_get_mount(want[i]) != 0) {
            chosen = want[i];
            break;
        }
    }
    if (chosen < 0) return -1;

    g_fs_index     = chosen;
    g_len          = 0;
    g_first_write  = 1;
    g_active       = 1;
    uart_set_log_sink(log_sink);
    return 0;
}

static volatile int g_need_flush = 0;

void log_autosave_tick(void) {
    g_need_flush = 1;     /* только флаг, ничего больше */
}

/* Вызывается из sched_tick (вне прерывания, но часто) */
void log_autosave_poll(void) {
    if (!g_need_flush || g_in_flush) return;
    g_need_flush = 0;
    log_flush();
}