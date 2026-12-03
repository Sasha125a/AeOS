#ifndef AEOS_STRING_H
#define AEOS_STRING_H

#include "types.h"

static int str_len(const char* s) {
    int n = 0;
    while (s[n]) n++;
    return n;
}

static void str_copy(char* dst, const char* src, int max) {
    int i = 0;
    while (src[i] && i < max - 1) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

static char to_upper(char c) {
    return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
}

static int ends_with_elf(const char* name) {
    int n = str_len(name);
    if (n < 4) return 0;
    return (name[n - 4] == '.' &&
            to_upper(name[n - 3]) == 'E' &&
            to_upper(name[n - 2]) == 'L' &&
            to_upper(name[n - 1]) == 'F');
}

#endif