#ifndef PQ_H
#define PQ_H
struct inner { int v; };
struct outer { int a; struct inner inn; };
static inline int outer_sum(const struct outer *o) { return o->a + o->inn.v; }
#endif
