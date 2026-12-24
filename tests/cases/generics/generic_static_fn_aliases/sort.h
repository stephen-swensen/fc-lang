#ifndef SORT_H
#define SORT_H
#include <stddef.h>
#include <stdint.h>

/* qsort with a comparator returning int32_t, which an FC function's i32 is on
 * every target. C's own returns int, which DJGPP's int32_t is not. */
static inline void sort_by(void *base, size_t n, size_t size,
                           int32_t (*cmp)(const void *, const void *)) {
    unsigned char *b = base;
    for (size_t i = 1; i < n; i++)
        for (size_t j = i; j > 0 && cmp(b + (j - 1) * size, b + j * size) > 0; j--)
            for (size_t k = 0; k < size; k++) {
                unsigned char t = b[(j - 1) * size + k];
                b[(j - 1) * size + k] = b[j * size + k];
                b[j * size + k] = t;
            }
}

#endif
