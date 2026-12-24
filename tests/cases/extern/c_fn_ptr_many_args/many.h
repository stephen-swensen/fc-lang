#ifndef MANY_H
#define MANY_H
#include <stdint.h>

struct many_big { int64_t a, b, c; };
struct many_pair { int64_t a, b; };

typedef int32_t (*many6)(int32_t, int32_t, int32_t, int32_t, int32_t, int32_t);
typedef double (*many9)(int32_t, int32_t, int32_t, int32_t, int32_t, int32_t,
                        int64_t, double, int8_t);
typedef struct many_big (*many_structs)(int64_t, int64_t, int64_t, int64_t,
                                        struct many_pair, struct many_big, float);

static int32_t many_call6(many6 f) { return f(1, 2, 3, 4, 5, 6); }
static double many_call9(many9 f) { return f(1, 2, 3, 4, 5, 6, 7, 0.5, -8); }
static int64_t many_call_structs(many_structs f) {
    struct many_pair p = { 5, 6 };
    struct many_big b = { 7, 8, 9 };
    struct many_big r = f(1, 2, 3, 4, p, b, 0.5f);
    return r.a * 10000 + r.b * 100 + r.c;
}

#endif
