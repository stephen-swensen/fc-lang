#ifndef HELPER_H
#define HELPER_H
#include <stdint.h>

struct reading { int value; };

static inline int best(const struct reading *a, const struct reading *b,
                       int32_t (*cmp)(const struct reading *, const struct reading *)) {
    return cmp(a, b) > 0 ? a->value : b->value;
}

#endif
