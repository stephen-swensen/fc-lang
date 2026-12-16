#include <stdint.h>
#include <string.h>
struct point { int32_t x; int32_t y; };
static inline int32_t point_sum(struct point p) { return p.x + p.y; }
static inline int32_t sum_at(const void *at) {
    struct point p;
    memcpy(&p, at, sizeof p);
    return point_sum(p);
}
static inline uint8_t low_bits(uint8_t r) { return r & 7; }
