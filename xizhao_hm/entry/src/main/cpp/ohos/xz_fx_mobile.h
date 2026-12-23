/* 犀照·鸿蒙取证插件原生实现：mobile 解析器内部共享（plist / tar） */
#pragma once
#include "xz_fx_common.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- Plist（XML + 二进制 bplist00） ---------------- */
typedef struct PlVal PlVal;
typedef struct {
    char* key;
    PlVal* val;
} PlPair;

enum {
    PL_NULL = 0, PL_BOOL, PL_INT, PL_REAL, PL_STR, PL_DATA, PL_DATE, PL_ARRAY, PL_DICT
};

struct PlVal {
    int kind;
    int b;
    long long i;
    double r;
    char* s;          /* PL_STR / PL_DATA(字节) / PL_DATE(isoformat 字符串) */
    size_t slen;
    PlVal** arr;
    int n, cap;
    PlPair* pairs;
    int np, pcap;
};

PlVal* XzFxPlistLoads(const unsigned char* raw, size_t len);
void   XzFxPlistFree(PlVal* v);
int    XzFxPlistTruthy(const PlVal* v);
const PlVal* XzFxPlistDictGet(const PlVal* dict, const char* key);
/* Python str(val)，返回 malloc 字符串 */
char*  XzFxPlistStr(const PlVal* v);

/* ---------------- TAR（ustar + GNU longname + pax path） ---------------- */
typedef struct {
    char* name;
    uint64_t size;
    size_t data_off;
    int is_file;
} XzFxTarMem;

int  XzFxTarParse(const unsigned char* d, size_t len, XzFxTarMem** out, int* outn,
                  char* err, int ecap);
void XzFxTarFree(XzFxTarMem* m, int n);

#ifdef __cplusplus
}
#endif
