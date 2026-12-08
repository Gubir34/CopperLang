#ifndef COPPER_UTIL_H
#define COPPER_UTIL_H

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Growable byte buffer used for building strings. */
typedef struct {
    char* data;
    int length;
    int capacity;
} StrBuf;

static inline void sb_init(StrBuf* b) {
    b->data = NULL;
    b->length = 0;
    b->capacity = 0;
}

static inline void sb_reserve(StrBuf* b, int extra) {
    if (b->length + extra + 1 > b->capacity) {
        int cap = b->capacity < 64 ? 64 : b->capacity;
        while (cap < b->length + extra + 1) cap *= 2;
        b->data = (char*)realloc(b->data, cap);
        if (!b->data) exit(70);
        b->capacity = cap;
    }
}

static inline void sb_append(StrBuf* b, const char* s, int len) {
    sb_reserve(b, len);
    memcpy(b->data + b->length, s, len);
    b->length += len;
    b->data[b->length] = '\0';
}

static inline void sb_puts(StrBuf* b, const char* s) { sb_append(b, s, (int)strlen(s)); }

static inline void sb_putc(StrBuf* b, char c) { sb_append(b, &c, 1); }

static inline void sb_printf(StrBuf* b, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char tmp[256];
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < (int)sizeof tmp) {
        sb_append(b, tmp, n);
        return;
    }
    sb_reserve(b, n);
    va_start(ap, fmt);
    vsnprintf(b->data + b->length, n + 1, fmt, ap);
    va_end(ap);
    b->length += n;
}

static inline void sb_free(StrBuf* b) {
    free(b->data);
    sb_init(b);
}

#endif
