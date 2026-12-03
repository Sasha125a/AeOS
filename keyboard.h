// keyboard.h - Заголовочный файл драйвера клавиатуры
#ifndef KEYBOARD_H
#define KEYBOARD_H

#include "boot_info.h"

typedef enum {
    KEY_NONE = 0,
    KEY_ENTER,
    KEY_BACKSPACE,
    KEY_TAB,
    KEY_ESC,
    KEY_LSHIFT,
    KEY_RSHIFT,
    KEY_LCTRL,
    KEY_RCTRL,
    KEY_LALT,
    KEY_RALT,
    KEY_CAPS,
    KEY_NUM,
    KEY_SCROLL,
    KEY_F1, KEY_F2, KEY_F3, KEY_F4, KEY_F5, KEY_F6,
    KEY_F7, KEY_F8, KEY_F9, KEY_F10, KEY_F11, KEY_F12,
    KEY_UP, KEY_DOWN, KEY_LEFT, KEY_RIGHT,
    KEY_PGUP, KEY_PGDOWN, KEY_HOME, KEY_END,
    KEY_INSERT, KEY_DELETE,
    KEY_KP_ENTER, KEY_KP_SLASH, KEY_EXTENDED
} key_special_t;

typedef enum {
    LAYOUT_US,
    LAYOUT_RU
} layout_t;

#define MOD_SHIFT   (1 << 0)
#define MOD_CTRL    (1 << 1)
#define MOD_ALT     (1 << 2)

typedef struct {
    int modifiers;
    int caps_lock;
    int num_lock;
    int scroll_lock;
    int extended;
} keyboard_state_t;

typedef struct {
    unsigned int  character;      // Unicode codepoint (ASCII / Cyrillic / №)
    unsigned char scancode;
    key_special_t special;
    int pressed;
    int modifiers;
    int caps_lock;
    int num_lock;
    int scroll_lock;
    int extended;
    layout_t layout;
} keyboard_event_t;

typedef void (*keyboard_callback_t)(const keyboard_event_t* event);

#define CHAR_QUEUE_SIZE 1024
extern unsigned int char_queue[CHAR_QUEUE_SIZE];
extern volatile int char_queue_head;
extern volatile int char_queue_tail;
extern volatile int char_queue_has_data;

void keyboard_init(void);
void keyboard_irq_handler(void);

int keyboard_get_event(keyboard_event_t* event);
int keyboard_has_event(void);
keyboard_event_t keyboard_wait_event(void);

void keyboard_set_callback(keyboard_callback_t callback);

void keyboard_toggle_layout(void);
void keyboard_set_layout(layout_t layout);
layout_t keyboard_get_layout(void);

void keyboard_read_line(char* buffer, int max_len, int echo);

int keyboard_get_modifiers(void);
int keyboard_is_caps_lock(void);
int keyboard_is_num_lock(void);
int keyboard_is_scroll_lock(void);

int keyboard_has_char(void);
unsigned int keyboard_get_char_nonblocking(void);
unsigned int keyboard_getchar_blocking(void);

void keyboard_reset(void);

#endif // KEYBOARD_H