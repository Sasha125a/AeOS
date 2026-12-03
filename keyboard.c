// keyboard.c - Драйвер клавиатуры с поддержкой русской раскладки Unicode/UTF-8
#include "keyboard.h"
#include "graphics.h"
#include "uart.h"

#include <stddef.h>

/* Управляющие коды, которые драйвер кладёт в char_queue для стрелок и т.п. */
#define KBD_CHAR_UP      0x01
#define KBD_CHAR_DOWN    0x02
#define KBD_CHAR_PGUP    0x03
#define KBD_CHAR_PGDOWN  0x04
#define KBD_CHAR_HOME    0x05
#define KBD_CHAR_END     0x06
#define KBD_CHAR_LEFT    0x07
#define KBD_CHAR_RIGHT   0x08
#define KBD_CHAR_LAYOUT_RU  0x0E
#define KBD_CHAR_LAYOUT_US  0x0F

static keyboard_state_t kbd_state = {0};
static layout_t current_layout = LAYOUT_US;

unsigned int char_queue[CHAR_QUEUE_SIZE];
volatile int char_queue_head = 0;
volatile int char_queue_tail = 0;
volatile int char_queue_has_data = 0;

static int prev_ctrl_state = 0;
static int prev_shift_state = 0;

static const unsigned int us_keymap[128] = {
    0, 0, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', 0, 0,
    'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', 0, 0, 'a', 's',
    'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`', 0, '\\', 'z', 'x', 'c', 'v',
    'b', 'n', 'm', ',', '.', '/', 0, '*', 0, ' ', 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
};

static const unsigned int us_keymap_shift[128] = {
    0, 0, '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+', 0, 0,
    'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', 0, 0, 'A', 'S',
    'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '"', '~', 0, '|', 'Z', 'X', 'C', 'V',
    'B', 'N', 'M', '<', '>', '?', 0, '*', 0, ' ', 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
};

/* Русская раскладка ЙЦУКЕН (Unicode codepoints) */
static const unsigned int ru_keymap[128] = {
    0, 0, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', 0, 0,
    0x0439, 0x0446, 0x0443, 0x043A, 0x0435, 0x043D, 0x0433, 0x0448, 0x0449, 0x0437, 0x0445, 0x044A, 0, 0,
    0x0444, 0x044B, 0x0432, 0x0430, 0x043F, 0x0440, 0x043E, 0x043B, 0x0434, 0x0436, 0x044D, 0x0451, 0, '\\',
    0x044F, 0x0447, 0x0441, 0x043C, 0x0438, 0x0442, 0x044C, 0x0431, 0x044E, '.', 0, '*', 0, ' ', 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
};

static const unsigned int ru_keymap_shift[128] = {
    0, 0, '!', '"', 0x2116, ';', '%', ':', '?', '*', '(', ')', '_', '+', 0, 0,
    0x0419, 0x0426, 0x0423, 0x041A, 0x0415, 0x041D, 0x0413, 0x0428, 0x0429, 0x0417, 0x0425, 0x042A, 0, 0,
    0x0424, 0x042B, 0x0412, 0x0410, 0x041F, 0x0420, 0x041E, 0x041B, 0x0414, 0x0416, 0x042D, 0x0401, 0, '/',
    0x042F, 0x0427, 0x0421, 0x041C, 0x0418, 0x0422, 0x042C, 0x0411, 0x042E, ',', 0, '*', 0, ' ', 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
};

typedef struct {
    unsigned char scancode;
    key_special_t special;
} special_key_t;

static const special_key_t special_keys[] = {
    {0x0E, KEY_BACKSPACE}, {0x0F, KEY_TAB}, {0x1C, KEY_ENTER},
    {0x1D, KEY_LCTRL}, {0x2A, KEY_LSHIFT}, {0x36, KEY_RSHIFT},
    {0x38, KEY_LALT}, {0x39, KEY_CAPS},
    {0x3A, KEY_F1}, {0x3B, KEY_F2}, {0x3C, KEY_F3}, {0x3D, KEY_F4},
    {0x3E, KEY_F5}, {0x3F, KEY_F6}, {0x40, KEY_F7}, {0x41, KEY_F8},
    {0x42, KEY_F9}, {0x43, KEY_F10}, {0x44, KEY_F11}, {0x45, KEY_F12},
    {0x46, KEY_SCROLL}, {0x47, KEY_HOME}, {0x48, KEY_UP}, {0x49, KEY_PGUP},
    {0x4B, KEY_LEFT}, {0x4D, KEY_RIGHT}, {0x4E, KEY_PGDOWN}, {0x4F, KEY_END},
    {0x50, KEY_DOWN}, {0x52, KEY_INSERT}, {0x53, KEY_DELETE},
    {0x57, KEY_F11}, {0x58, KEY_F12},
};

static const special_key_t extended_keys[] = {
    {0x1C, KEY_KP_ENTER}, {0x1D, KEY_RCTRL}, {0x35, KEY_KP_SLASH},
    {0x38, KEY_RALT}, {0x47, KEY_HOME}, {0x48, KEY_UP}, {0x49, KEY_PGUP},
    {0x4B, KEY_LEFT}, {0x4D, KEY_RIGHT}, {0x4E, KEY_PGDOWN}, {0x4F, KEY_END},
    {0x50, KEY_DOWN}, {0x52, KEY_INSERT}, {0x53, KEY_DELETE},
};

#define KBD_BUFFER_SIZE 1024
static keyboard_event_t kbd_buffer[KBD_BUFFER_SIZE];
static volatile int kbd_buffer_head = 0;
static volatile int kbd_buffer_tail = 0;
static keyboard_callback_t user_callback = NULL;

static inline unsigned char inb(unsigned short port) {
    unsigned char ret;
    __asm__ volatile ("inb %1, %0" : "=a"(ret) : "d"(port));
    return ret;
}

static inline void outb(unsigned short port, unsigned char val) {
    __asm__ volatile ("outb %0, %1" : : "a"(val), "d"(port));
}

void keyboard_init(void) {
    kbd_state.modifiers = 0;
    kbd_state.caps_lock = 0;
    kbd_state.num_lock = 0;
    kbd_state.scroll_lock = 0;
    kbd_state.extended = 0;

    current_layout = LAYOUT_US;
    prev_ctrl_state = 0;
    prev_shift_state = 0;

    kbd_buffer_head = 0;
    kbd_buffer_tail = 0;
    char_queue_head = 0;
    char_queue_tail = 0;
    char_queue_has_data = 0;

    outb(0x64, 0xAE);
    outb(0x60, 0xFF);
}

static unsigned int scancode_to_unicode(unsigned char scancode, int shift, int caps, layout_t layout) {
    if (scancode >= 128) return 0;

    unsigned int res = (layout == LAYOUT_US)
        ? (shift ? us_keymap_shift[scancode] : us_keymap[scancode])
        : (shift ? ru_keymap_shift[scancode] : ru_keymap[scancode]);

    if (caps) {
        if (res >= 'a' && res <= 'z') res = res - 'a' + 'A';
        else if (res >= 0x0430 && res <= 0x044F) res = res - 0x0430 + 0x0410;
        else if (res == 0x0451) res = 0x0401;
    }
    return res;
}

static key_special_t get_special_key(unsigned char scancode, int extended) {
    const special_key_t* table = extended ? extended_keys : special_keys;
    int count = extended
        ? (int)(sizeof(extended_keys) / sizeof(extended_keys[0]))
        : (int)(sizeof(special_keys) / sizeof(special_keys[0]));

    for (int i = 0; i < count; i++) {
        if (table[i].scancode == scancode) return table[i].special;
    }
    return KEY_NONE;
}

/*
 * Проверяет нажатие комбинации Ctrl+Shift / Shift+Ctrl.
 * Возвращает 1, если раскладка была переключена именно в этом вызове.
 * Вызывать нужно один раз на каждое событие нажатия/отпускания модификатора.
 */
static int check_layout_switch(void) {
    int ctrl_now  = (kbd_state.modifiers & MOD_CTRL)  != 0;
    int shift_now = (kbd_state.modifiers & MOD_SHIFT) != 0;

    int ctrl_pressed  = ctrl_now  && !prev_ctrl_state;
    int shift_pressed = shift_now && !prev_shift_state;

    int switched = 0;

    if ((ctrl_pressed && shift_now) || (shift_pressed && ctrl_now)) {
        /* Оба «пусковых» фронта (Ctrl нажат при зажатом Shift,
         * либо Shift нажат при зажатом Ctrl) считаем переключением. */
        keyboard_toggle_layout();
        switched = 1;
    }

    prev_ctrl_state  = ctrl_now;
    prev_shift_state = shift_now;
    return switched;
}

static void handle_modifier(unsigned char scancode, int pressed) {
    switch (scancode) {
        case 0x1D:
            if (pressed) kbd_state.modifiers |= MOD_CTRL;
            else         kbd_state.modifiers &= ~MOD_CTRL;
            break;
        case 0x2A:
        case 0x36:
            if (pressed) kbd_state.modifiers |= MOD_SHIFT;
            else         kbd_state.modifiers &= ~MOD_SHIFT;
            break;
        case 0x38:
            if (pressed) kbd_state.modifiers |= MOD_ALT;
            else         kbd_state.modifiers &= ~MOD_ALT;
            break;
        default:
            break;
    }
}

static void handle_toggle_key(unsigned char scancode, int pressed) {
    if (!pressed) return;
    if (scancode == 0x3A)      kbd_state.caps_lock   = !kbd_state.caps_lock;
    else if (scancode == 0x45) kbd_state.num_lock    = !kbd_state.num_lock;
    else if (scancode == 0x46) kbd_state.scroll_lock = !kbd_state.scroll_lock;
}

static volatile int queue_lock = 0;

static void keyboard_add_char_to_queue(unsigned int cp) {
    while (__sync_lock_test_and_set(&queue_lock, 1)) {
        while (queue_lock) { __asm__ volatile ("pause"); }
    }

    int next = (char_queue_head + 1) % CHAR_QUEUE_SIZE;
    if (next != char_queue_tail) {
        char_queue[char_queue_head] = cp;
        char_queue_head = next;
        char_queue_has_data = 1;
    }

    __sync_lock_release(&queue_lock);
}

static void keyboard_add_event(keyboard_event_t event) {
    int next = (kbd_buffer_head + 1) % KBD_BUFFER_SIZE;
    if (next != kbd_buffer_tail) {
        kbd_buffer[kbd_buffer_head] = event;
        kbd_buffer_head = next;
    }
}

void keyboard_irq_handler(void) {
    unsigned char scancode = inb(0x60);
    int pressed = !(scancode & 0x80);
    unsigned char key = scancode & 0x7F;

    /* Расширенный префикс: запоминаем и выходим, не порождая события. */
    if (key == 0xE0) {
        if (pressed) kbd_state.extended = 1;
        else         kbd_state.extended = 0;
        return;
    }

    keyboard_event_t event;
    event.scancode     = key;
    event.pressed      = pressed;
    event.caps_lock    = kbd_state.caps_lock;
    event.num_lock     = kbd_state.num_lock;
    event.scroll_lock  = kbd_state.scroll_lock;
    event.extended     = kbd_state.extended;
    event.special      = get_special_key(key, kbd_state.extended);

    /* Сначала обновляем состояние модификаторов/переключателей. */
    handle_modifier(key, pressed);
    handle_toggle_key(key, pressed);

    int layout_switched = check_layout_switch();

    event.modifiers = kbd_state.modifiers;
    event.layout    = current_layout;

    int shift_active = (kbd_state.modifiers & MOD_SHIFT) != 0;
    event.character = scancode_to_unicode(key, shift_active, kbd_state.caps_lock, current_layout);

    keyboard_add_event(event);

    /*
     * В очередь символов попадают только события нажатия.
     * Если в этом же прерывании произошло переключение раскладки —
     * не эмитим символ, чтобы Ctrl+Shift не «съел» следующую букву.
     */
    if (pressed) {
        if (layout_switched) {
            keyboard_add_char_to_queue(
                current_layout == LAYOUT_RU ? KBD_CHAR_LAYOUT_RU : KBD_CHAR_LAYOUT_US
            );
        } else if (event.special == KEY_ENTER)         keyboard_add_char_to_queue('\n');
        else if (event.special == KEY_BACKSPACE) keyboard_add_char_to_queue('\b');
        else if (event.special == KEY_TAB)       keyboard_add_char_to_queue('\t');
        else if (event.special == KEY_UP)        keyboard_add_char_to_queue(KBD_CHAR_UP);
        else if (event.special == KEY_DOWN)      keyboard_add_char_to_queue(KBD_CHAR_DOWN);
        else if (event.special == KEY_LEFT)      keyboard_add_char_to_queue(KBD_CHAR_LEFT);
        else if (event.special == KEY_RIGHT)     keyboard_add_char_to_queue(KBD_CHAR_RIGHT);
        else if (event.special == KEY_PGUP)      keyboard_add_char_to_queue(KBD_CHAR_PGUP);
        else if (event.special == KEY_PGDOWN)    keyboard_add_char_to_queue(KBD_CHAR_PGDOWN);
        else if (event.special == KEY_HOME)      keyboard_add_char_to_queue(KBD_CHAR_HOME);
        else if (event.special == KEY_END)       keyboard_add_char_to_queue(KBD_CHAR_END);
        else if (event.character >= 32) {
            /* Полный Unicode codepoint: ASCII, Кириллица 0x0400..0x045F, № 0x2116 */
            keyboard_add_char_to_queue(event.character);
        }
    }

    if (user_callback) user_callback(&event);
}

void keyboard_toggle_layout(void) {
    if (current_layout == LAYOUT_US) {
        current_layout = LAYOUT_RU;
        uart_write_string("Layout switched to RUSSIAN\n");
    } else {
        current_layout = LAYOUT_US;
        uart_write_string("Layout switched to US\n");
    }
}

void keyboard_set_layout(layout_t layout) { current_layout = layout; }
layout_t keyboard_get_layout(void) { return current_layout; }

int keyboard_get_event(keyboard_event_t* event) {
    if (!event) return 0;
    if (kbd_buffer_tail == kbd_buffer_head) return 0;
    *event = kbd_buffer[kbd_buffer_tail];
    kbd_buffer_tail = (kbd_buffer_tail + 1) % KBD_BUFFER_SIZE;
    return 1;
}

int keyboard_has_event(void) { return kbd_buffer_tail != kbd_buffer_head; }

keyboard_event_t keyboard_wait_event(void) {
    keyboard_event_t event;
    while (!keyboard_get_event(&event)) __asm__ volatile ("hlt");
    return event;
}

void keyboard_set_callback(keyboard_callback_t callback) { user_callback = callback; }

int keyboard_has_char(void) { return char_queue_tail != char_queue_head; }

unsigned int keyboard_get_char_nonblocking(void) {
    unsigned int cp = 0;
    while (__sync_lock_test_and_set(&queue_lock, 1)) {
        while (queue_lock) { __asm__ volatile ("pause"); }
    }

    if (char_queue_tail != char_queue_head) {
        cp = char_queue[char_queue_tail];
        char_queue_tail = (char_queue_tail + 1) % CHAR_QUEUE_SIZE;
        if (char_queue_tail == char_queue_head) char_queue_has_data = 0;
    }

    __sync_lock_release(&queue_lock);
    return cp;
}

unsigned int keyboard_getchar_blocking(void) {
    while (!keyboard_has_char()) __asm__ volatile ("hlt");
    return keyboard_get_char_nonblocking();
}

/*
 * Простое построчное чтение. Обрабатывает только ASCII (event.character < 127),
 * как и исходная реализация. Кириллица в буфер не попадает — используйте
 * keyboard_get_char_nonblocking() для полноценного Unicode.
 */
void keyboard_read_line(char* buffer, int max_len, int echo) {
    if (!buffer || max_len <= 0) return;

    int pos = 0;
    while (pos < max_len - 1) {
        keyboard_event_t event = keyboard_wait_event();
        if (!event.pressed) continue;

        if (event.special == KEY_ENTER) {
            buffer[pos] = '\0';
            if (echo) uart_write_string("\n");
            break;
        } else if (event.special == KEY_BACKSPACE && pos > 0) {
            pos--;
            buffer[pos] = '\0';
            if (echo) uart_write_string("\b \b");
        } else if (event.character >= 32 && event.character < 127) {
            buffer[pos++] = (char)event.character;
            buffer[pos] = '\0';
            if (echo) uart_write_char((char)event.character);
        }
    }
    buffer[pos] = '\0';
}

int keyboard_get_modifiers(void)   { return kbd_state.modifiers; }
int keyboard_is_caps_lock(void)    { return kbd_state.caps_lock; }
int keyboard_is_num_lock(void)     { return kbd_state.num_lock; }
int keyboard_is_scroll_lock(void)  { return kbd_state.scroll_lock; }

void keyboard_reset(void) {
    kbd_state.modifiers = 0;
    kbd_state.caps_lock = 0;
    kbd_state.num_lock = 0;
    kbd_state.scroll_lock = 0;
    kbd_state.extended = 0;

    kbd_buffer_head = 0;
    kbd_buffer_tail = 0;
    char_queue_head = 0;
    char_queue_tail = 0;
    char_queue_has_data = 0;

    prev_ctrl_state = 0;
    prev_shift_state = 0;
}