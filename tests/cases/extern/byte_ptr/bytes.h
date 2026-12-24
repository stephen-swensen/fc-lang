#ifndef BYTES_H
#define BYTES_H
#include <stddef.h>

/* C has two byte pointers, char* and unsigned char*, where FC has u8*. */
static char gc[4] = "ab";
static unsigned char gu[4] = "ab";
static int pc(char *p) { return p[0]; }
static int pu(unsigned char *p) { return p[0]; }
static int pcc(const char *p) { return p ? p[0] : -1; }
static int puc(const unsigned char *p) { return p ? p[0] : -1; }
static int ppc(char **p) { return p[0][0]; }
static int ppu(unsigned char **p) { return p[0][0]; }
static int ppcc(const char **p) { return p[0][0]; }
static char *rc(void) { return gc; }
static unsigned char *ru(void) { return gu; }

struct sc { char *p; };
struct su { unsigned char *p; };
union uc { char *p; double d; };
struct so {
    const char *name;
    char **list;
    unsigned char *u;
    struct sc inner;
    char buf[4];
    char *arr[2];
};
static struct so so_g = { "nm", NULL, gu, { gc }, "abc", { gc, gc } };
static struct so *get(void) { return &so_g; }

#endif
