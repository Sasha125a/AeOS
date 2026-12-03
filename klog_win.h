#ifndef KLOG_WIN_H
#define KLOG_WIN_H

#include "boot_info.h"

void klog_win_init(u64 fb_addr, u32 width, u32 height, u32 pitch_pixels);
void klog_win_putc(char c);
void klog_win_redraw(void);

#endif