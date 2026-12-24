#ifndef CFN_H
#define CFN_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>

struct cfn_widget { int32_t id; };

typedef int32_t (*cfn_op)(int32_t);
typedef void (*cfn_log)(const char *msg, struct cfn_widget *w);

/* C's own spelling of each signature: char* and unsigned char*, which are one
 * type in FC, and a named struct pointer. */
struct cfn_bytes { void (*fill)(void *, unsigned char *, int32_t); };
static int32_t cfn_fill(void (*f)(void *, unsigned char *, int32_t), const struct cfn_bytes *b) {
    unsigned char buf[4] = { 0 };
    f(NULL, buf, 2);
    b->fill(NULL, buf + 2, 2);
    return buf[0] + buf[1] + buf[2] + buf[3];
}
struct cfn_ops {
    cfn_op op;
    cfn_op maybe;
    cfn_log log;
    int32_t (*count)(const char *);
    int32_t (*const *table)(int32_t);
};

static int32_t cfn_neg(int32_t x) { return -x; }
static int32_t cfn_strlen(const char *s) { return (int32_t)strlen(s); }

static cfn_op cfn_pick(int32_t i) { return i ? cfn_neg : NULL; }
static cfn_op cfn_neg_op(void) { return cfn_neg; }
static void *cfn_symbol(const char *name) {
    return strcmp(name, "neg") == 0 ? (void *)cfn_neg : (void *)cfn_strlen;
}
static int32_t cfn_run(const struct cfn_ops *o, int32_t x) {
    struct cfn_widget w = { x };
    if (o->log) o->log("run", &w);
    if (o->count) x += o->count("four");
    return o->maybe ? o->maybe(o->op(x)) : o->op(x);
}
/* A callback that takes a callback, and one that returns one. */
static int32_t cfn_nest(int32_t (*f)(cfn_op, int32_t), int32_t x) { return f(cfn_neg, x); }
static int32_t cfn_choose(cfn_op (*f)(int32_t), int32_t x) { return f(x)(x); }
static int32_t cfn_count(int32_t (*f)(const char *), const char *s) { return f(s); }
static int8_t cfn_narrow(int8_t (*f)(int8_t, uint16_t, float), int32_t x) {
    return f((int8_t)x, (uint16_t)x, 0.5f);
}

#define CFN_DEFAULT cfn_neg

#endif
