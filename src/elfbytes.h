#pragma once
#include "common.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* The bytes of an ELF file, for the object writer (elfobj.c) and the linker
 * (elflink.c): little-endian fields and a growable buffer. */

static inline uint64_t rd(const unsigned char *p, int w) {
    uint64_t v = 0;
    for (int i = w - 1; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}

static inline void wr(unsigned char *p, uint64_t v, int w) {
    for (int i = 0; i < w; i++) p[i] = (unsigned char)(v >> (8 * i));
}

typedef struct { unsigned char *p; size_t len, cap; } Bytes;

/* Append `n` bytes, zeros when `p` is NULL. Returns the offset they are at. */
static inline size_t by_put(Bytes *b, const void *p, size_t n) {
    size_t at = b->len;
    if (n == 0) return at;
    if (b->len + n > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 256;
        while (nc < b->len + n) nc *= 2;
        b->p = xrealloc(b->p, nc);
        b->cap = nc;
    }
    if (p) memcpy(b->p + b->len, p, n);
    else memset(b->p + b->len, 0, n);
    b->len += n;
    return at;
}

/* Append a string and its NUL. */
static inline size_t by_str(Bytes *b, const char *s) { return by_put(b, s, strlen(s) + 1); }

/* Append `v` as `w` little-endian bytes. */
static inline void by_le(Bytes *b, uint64_t v, int w) {
    unsigned char t[8];
    wr(t, v, w);
    by_put(b, t, (size_t)w);
}
