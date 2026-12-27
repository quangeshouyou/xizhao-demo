/* 犀照·鸿蒙取证插件原生实现：plist（XML/binary）与 tar 解析 */
#include "xz_fx_mobile.h"
#include "xz_fx_xml.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>

/* ------------------------------------------------------------------ */
/* Plist 基础                                                          */
/* ------------------------------------------------------------------ */
static PlVal* pl_new(int kind) {
    PlVal* v = (PlVal*)calloc(1, sizeof(PlVal));
    if (v) v->kind = kind;
    return v;
}

void XzFxPlistFree(PlVal* v) {
    if (!v) return;
    free(v->s);
    for (int i = 0; i < v->n; i++) XzFxPlistFree(v->arr[i]);
    free(v->arr);
    for (int i = 0; i < v->np; i++) {
        free(v->pairs[i].key);
        XzFxPlistFree(v->pairs[i].val);
    }
    free(v->pairs);
    free(v);
}

int XzFxPlistTruthy(const PlVal* v) {
    if (!v) return 0;
    switch (v->kind) {
        case PL_NULL: return 0;
        case PL_BOOL: return v->b != 0;
        case PL_INT: return v->i != 0;
        case PL_REAL: return v->r != 0.0;
        case PL_STR: return v->s && v->s[0] != 0;
        case PL_DATA: return v->slen > 0;
        case PL_DATE: return 1;
        case PL_ARRAY: return v->n > 0;
        case PL_DICT: return v->np > 0;
    }
    return 0;
}

const PlVal* XzFxPlistDictGet(const PlVal* dict, const char* key) {
    if (!dict || dict->kind != PL_DICT || !key) return NULL;
    for (int i = 0; i < dict->np; i++)
        if (strcmp(dict->pairs[i].key, key) == 0) return dict->pairs[i].val;
    return NULL;
}

static void pl_dict_set(PlVal* d, char* key, PlVal* val) {
    for (int i = 0; i < d->np; i++) {
        if (strcmp(d->pairs[i].key, key) == 0) {
            free(key);
            XzFxPlistFree(d->pairs[i].val);
            d->pairs[i].val = val;
            return;
        }
    }
    if (d->np >= d->pcap) {
        int ncap = d->pcap ? d->pcap * 2 : 4;
        PlPair* np = (PlPair*)realloc(d->pairs, (size_t)ncap * sizeof(PlPair));
        if (!np) { free(key); XzFxPlistFree(val); return; }
        d->pairs = np;
        d->pcap = ncap;
    }
    d->pairs[d->np].key = key;
    d->pairs[d->np].val = val;
    d->np++;
}

static void pl_arr_add(PlVal* a, PlVal* val) {
    if (a->n >= a->cap) {
        int ncap = a->cap ? a->cap * 2 : 4;
        PlVal** na = (PlVal**)realloc(a->arr, (size_t)ncap * sizeof(PlVal*));
        if (!na) { XzFxPlistFree(val); return; }
        a->arr = na;
        a->cap = ncap;
    }
    a->arr[a->n++] = val;
}

/* 最短往返 double 格式化（与 Python repr 一致） */
static void fmt_double_shortest(double r, char* out, int cap) {
    char* s = XzFxPyFloatRepr(r);
    snprintf(out, (size_t)cap, "%s", s ? s : "0.0");
    free(s);
}

static char* plist_repr_str(const char* s) {
    XzFxBuf b;
    XzFxBufInit(&b);
    XzFxBufAppendc(&b, '\'');
    for (const char* p = s ? s : ""; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '\'' || c == '\\') { XzFxBufAppendc(&b, '\\'); XzFxBufAppendc(&b, (char)c); }
        else if (c == '\n') XzFxBufAppendStr(&b, "\\n");
        else if (c == '\r') XzFxBufAppendStr(&b, "\\r");
        else if (c == '\t') XzFxBufAppendStr(&b, "\\t");
        else if (c < 0x20 || c == 0x7f) {
            char esc[8];
            snprintf(esc, sizeof(esc), "\\x%02x", c);
            XzFxBufAppendStr(&b, esc);
        } else XzFxBufAppendc(&b, (char)c);
    }
    XzFxBufAppendc(&b, '\'');
    return XzFxBufTake(&b);
}

char* XzFxPlistStr(const PlVal* v) {
    char buf[128];
    if (!v || v->kind == PL_NULL) return XzFxStrDup("None");
    switch (v->kind) {
        case PL_BOOL: return XzFxStrDup(v->b ? "True" : "False");
        case PL_INT:
            snprintf(buf, sizeof(buf), "%lld", v->i);
            return XzFxStrDup(buf);
        case PL_REAL:
            fmt_double_shortest(v->r, buf, sizeof(buf));
            return XzFxStrDup(buf);
        case PL_STR: return XzFxStrDup(v->s ? v->s : "");
        case PL_DATE: return XzFxStrDup(v->s ? v->s : "");
        case PL_DATA: {
            XzFxBuf b;
            XzFxBufInit(&b);
            XzFxBufAppendStr(&b, "b'");
            for (size_t i = 0; i < v->slen; i++) {
                unsigned char c = (unsigned char)v->s[i];
                if (c == '\'' || c == '\\') { XzFxBufAppendc(&b, '\\'); XzFxBufAppendc(&b, (char)c); }
                else if (c == '\n') XzFxBufAppendStr(&b, "\\n");
                else if (c == '\r') XzFxBufAppendStr(&b, "\\r");
                else if (c == '\t') XzFxBufAppendStr(&b, "\\t");
                else if (c >= 0x20 && c < 0x7f) XzFxBufAppendc(&b, (char)c);
                else {
                    char esc[8];
                    snprintf(esc, sizeof(esc), "\\x%02x", c);
                    XzFxBufAppendStr(&b, esc);
                }
            }
            XzFxBufAppendc(&b, '\'');
            return XzFxBufTake(&b);
        }
        case PL_ARRAY: {
            XzFxBuf b;
            XzFxBufInit(&b);
            XzFxBufAppendc(&b, '[');
            for (int i = 0; i < v->n; i++) {
                if (i) XzFxBufAppendStr(&b, ", ");
                char* s = XzFxPlistStr(v->arr[i]);
                if (s) { XzFxBufAppendStr(&b, s); free(s); }
            }
            XzFxBufAppendc(&b, ']');
            return XzFxBufTake(&b);
        }
        case PL_DICT: {
            XzFxBuf b;
            XzFxBufInit(&b);
            XzFxBufAppendc(&b, '{');
            for (int i = 0; i < v->np; i++) {
                if (i) XzFxBufAppendStr(&b, ", ");
                char* k = plist_repr_str(v->pairs[i].key);
                if (k) { XzFxBufAppendStr(&b, k); free(k); }
                XzFxBufAppendStr(&b, ": ");
                char* s = XzFxPlistStr(v->pairs[i].val);
                if (s) { XzFxBufAppendStr(&b, s); free(s); }
            }
            XzFxBufAppendc(&b, '}');
            return XzFxBufTake(&b);
        }
    }
    return XzFxStrDup("");
}

/* ------------------------------------------------------------------ */
/* 日期                                                                */
/* ------------------------------------------------------------------ */
static void fmt_naive_iso_from_us(int64_t us, char* out, int cap) {
    if (!out || cap < 20) return;
    out[0] = 0;
    int64_t secs = us / 1000000LL;
    int64_t rem = us % 1000000LL;
    if (rem < 0) { rem += 1000000LL; secs -= 1; }
    char tmp[40] = { 0 };
    if (!XzFxFmtIsoFromUs(secs * 1000000LL, 0, 0, tmp, sizeof(tmp))) return;
    size_t l = strlen(tmp);
    if (l && tmp[l - 1] == 'Z') tmp[l - 1] = 0;
    if (rem != 0) snprintf(out, (size_t)cap, "%s.%06d", tmp, (int)rem);
    else snprintf(out, (size_t)cap, "%s", tmp);
}

static char* plist_date_from_iso(const char* text) {
    if (!text) return NULL;
    char* t = XzFxStripDup(text);
    if (!t) return NULL;
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
    int n = 0;
    if (sscanf(t, "%4d-%2d-%2dT%2d:%2d:%2d%n", &y, &mo, &d, &h, &mi, &s, &n) != 6) {
        free(t);
        return NULL;
    }
    int us = 0;
    const char* p = t + n;
    if (*p == '.') {
        p++;
        int digits = 0;
        while (*p >= '0' && *p <= '9') {
            if (digits < 6) us = us * 10 + (*p - '0');
            digits++;
            p++;
        }
        while (digits < 6) { us *= 10; digits++; }
    }
    if (*p != 'Z' && *p != 0) { free(t); return NULL; }
    free(t);
    char out[64];
    if (us) snprintf(out, sizeof(out), "%04d-%02d-%02dT%02d:%02d:%02d.%06d", y, mo, d, h, mi, s, us);
    else snprintf(out, sizeof(out), "%04d-%02d-%02dT%02d:%02d:%02d", y, mo, d, h, mi, s);
    return XzFxStrDup(out);
}

/* ------------------------------------------------------------------ */
/* Base64                                                              */
/* ------------------------------------------------------------------ */
static unsigned char* b64_decode(const char* s, size_t n, size_t* outlen) {
    if (outlen) *outlen = 0;
    unsigned char* out = (unsigned char*)malloc(n + 4);
    if (!out) return NULL;
    size_t o = 0;
    int vals[4];
    int have = 0, pads = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        int v = -1;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+') v = 62;
        else if (c == '/') v = 63;
        else if (c == '=') { v = 64; }
        else if (c == ' ' || c == '\n' || c == '\r' || c == '\t') continue;
        else { free(out); return NULL; }
        if (v == 64) { pads++; vals[have++] = 0; }
        else {
            if (pads) { free(out); return NULL; }
            vals[have++] = v;
        }
        if (have == 4) {
            out[o++] = (unsigned char)((vals[0] << 2) | (vals[1] >> 4));
            if (pads < 2) out[o++] = (unsigned char)(((vals[1] & 15) << 4) | (vals[2] >> 2));
            if (pads < 1) out[o++] = (unsigned char)(((vals[2] & 3) << 6) | vals[3]);
            have = 0;
            pads = 0;
        }
    }
    if (have != 0) { free(out); return NULL; }
    out[o] = 0;
    if (outlen) *outlen = o;
    return out;
}

/* ------------------------------------------------------------------ */
/* XML plist                                                           */
/* ------------------------------------------------------------------ */
static char* tag_local_dup(const char* tag) {
    return XzFxLocalTagDup(tag);
}

static PlVal* plist_from_xml_elem(const XzXmlElem* e, int* failed);

static int plist_elem_is(const XzXmlElem* e, const char* name) {
    char* lt = tag_local_dup(e->tag);
    int r = lt && strcmp(lt, name) == 0;
    free(lt);
    return r;
}

static PlVal* plist_from_xml_elem(const XzXmlElem* e, int* failed) {
    if (*failed) return NULL;
    if (plist_elem_is(e, "dict")) {
        PlVal* d = pl_new(PL_DICT);
        if (!d) { *failed = 1; return NULL; }
        int i = 0;
        while (i < e->nchild) {
            XzXmlElem* ke = e->children[i];
            if (!plist_elem_is(ke, "key")) { *failed = 1; XzFxPlistFree(d); return NULL; }
            char* key = XzFxStrDup(ke->text ? ke->text : "");
            i++;
            if (i >= e->nchild) { free(key); *failed = 1; XzFxPlistFree(d); return NULL; }
            PlVal* val = plist_from_xml_elem(e->children[i], failed);
            if (*failed) { free(key); XzFxPlistFree(val); XzFxPlistFree(d); return NULL; }
            if (!val) val = pl_new(PL_NULL);
            pl_dict_set(d, key, val);
            i++;
        }
        return d;
    }
    if (plist_elem_is(e, "array")) {
        PlVal* a = pl_new(PL_ARRAY);
        if (!a) { *failed = 1; return NULL; }
        for (int i = 0; i < e->nchild; i++) {
            PlVal* v = plist_from_xml_elem(e->children[i], failed);
            if (*failed) { XzFxPlistFree(v); XzFxPlistFree(a); return NULL; }
            pl_arr_add(a, v ? v : pl_new(PL_NULL));
        }
        return a;
    }
    if (plist_elem_is(e, "string")) {
        PlVal* v = pl_new(PL_STR);
        v->s = XzFxStrDup(e->text ? e->text : "");
        return v;
    }
    if (plist_elem_is(e, "integer")) {
        char* t = XzFxStripDup(e->text ? e->text : "");
        char* endp = NULL;
        long long iv = t ? strtoll(t, &endp, 0) : 0;
        int ok = t && endp && *endp == 0 && endp != t;
        free(t);
        if (!ok) { *failed = 1; return NULL; }
        PlVal* v = pl_new(PL_INT);
        v->i = iv;
        return v;
    }
    if (plist_elem_is(e, "real")) {
        char* t = XzFxStripDup(e->text ? e->text : "");
        char* endp = NULL;
        double rv = t ? strtod(t, &endp) : 0.0;
        int ok = t && endp && *endp == 0 && endp != t;
        free(t);
        if (!ok) { *failed = 1; return NULL; }
        PlVal* v = pl_new(PL_REAL);
        v->r = rv;
        return v;
    }
    if (plist_elem_is(e, "true") || plist_elem_is(e, "false")) {
        PlVal* v = pl_new(PL_BOOL);
        v->b = plist_elem_is(e, "true");
        return v;
    }
    if (plist_elem_is(e, "date")) {
        char* iso = plist_date_from_iso(e->text ? e->text : "");
        if (!iso) { *failed = 1; return NULL; }
        PlVal* v = pl_new(PL_DATE);
        v->s = iso;
        return v;
    }
    if (plist_elem_is(e, "data")) {
        size_t dl = 0;
        unsigned char* dec = b64_decode(e->text ? e->text : "", e->text ? strlen(e->text) : 0, &dl);
        if (!dec) { *failed = 1; return NULL; }
        PlVal* v = pl_new(PL_DATA);
        v->s = (char*)dec;
        v->slen = dl;
        return v;
    }
    *failed = 1;
    return NULL;
}

static PlVal* plist_load_xml(const unsigned char* raw, size_t len) {
    char err[128] = { 0 };
    XzXmlElem* root = XzFxXmlParse(raw, len, err, sizeof(err));
    if (!root) return NULL;
    if (!plist_elem_is(root, "plist")) { XzFxXmlFree(root); return NULL; }
    if (root->nchild < 1) { XzFxXmlFree(root); return NULL; }
    int failed = 0;
    PlVal* v = plist_from_xml_elem(root->children[0], &failed);
    XzFxXmlFree(root);
    if (failed) { XzFxPlistFree(v); return NULL; }
    return v;
}

/* ------------------------------------------------------------------ */
/* 二进制 plist (bplist00)                                             */
/* ------------------------------------------------------------------ */
static uint64_t bin_read_be(const unsigned char* p, int n) {
    uint64_t v = 0;
    for (int i = 0; i < n; i++) v = (v << 8) | p[i];
    return v;
}

typedef struct {
    const unsigned char* d;
    size_t len;
    int off_size;
    int ref_size;
    uint64_t nobj;
    uint64_t top;
    uint64_t offset_table;
    size_t node_budget; /* 防止循环/共享引用导致指数级展开耗尽内存 */
} BinPlist;

static int bin_get_offset(const BinPlist* b, uint64_t idx, size_t* off) {
    if (idx >= b->nobj) return 0;
    uint64_t pos = b->offset_table + idx * (uint64_t)b->off_size;
    if (pos + (uint64_t)b->off_size > b->len) return 0;
    uint64_t o = bin_read_be(b->d + pos, b->off_size);
    if (o >= b->len) return 0;
    *off = (size_t)o;
    return 1;
}

/* 解析扩展长度内联对象；返回数据起始偏移与长度 */
static int bin_ext_count(const BinPlist* b, size_t off, int info, size_t* payload_off, uint64_t* count) {
    if (info != 0x0F) {
        *payload_off = off + 1;
        *count = (uint64_t)info;
        return 1;
    }
    if (off + 2 > b->len) return 0;
    unsigned char mk = b->d[off + 1];
    if ((mk >> 4) != 1) return 0;
    int sz = 1 << (mk & 0x0F);
    if (sz > 8 || off + 2 + (size_t)sz > b->len) return 0;
    *count = bin_read_be(b->d + off + 2, sz);
    *payload_off = off + 2 + (size_t)sz;
    return 1;
}

static PlVal* bin_parse_obj(const BinPlist* b, uint64_t idx, int depth);

static PlVal* bin_parse_at(const BinPlist* b, size_t off, int depth) {
    if (depth > 64 || off >= b->len) return NULL;
    if (b->node_budget == 0) return NULL;
    ((BinPlist*)b)->node_budget--;
    unsigned char mk = b->d[off];
    int type = mk >> 4;
    int info = mk & 0x0F;
    switch (type) {
        case 0x0:
            if (info == 0x08) { PlVal* v = pl_new(PL_BOOL); v->b = 0; return v; }
            if (info == 0x09) { PlVal* v = pl_new(PL_BOOL); v->b = 1; return v; }
            return pl_new(PL_NULL);
        case 0x1: {
            int sz = 1 << info;
            if (sz > 8 || off + 1 + (size_t)sz > b->len) return NULL;
            uint64_t raw = bin_read_be(b->d + off + 1, sz);
            PlVal* v = pl_new(PL_INT);
            if (sz == 8) v->i = (long long)raw;
            else v->i = (long long)raw;
            return v;
        }
        case 0x2: {
            PlVal* v = pl_new(PL_REAL);
            if (info == 2) {
                if (off + 5 > b->len) { XzFxPlistFree(v); return NULL; }
                uint32_t u = (uint32_t)bin_read_be(b->d + off + 1, 4);
                float f;
                memcpy(&f, &u, 4);
                v->r = (double)f;
                return v;
            }
            if (info == 3) {
                if (off + 9 > b->len) { XzFxPlistFree(v); return NULL; }
                uint64_t u = bin_read_be(b->d + off + 1, 8);
                double d;
                memcpy(&d, &u, 8);
                v->r = d;
                return v;
            }
            XzFxPlistFree(v);
            return NULL;
        }
        case 0x3: {
            if (info != 3 || off + 9 > b->len) return NULL;
            uint64_t u = bin_read_be(b->d + off + 1, 8);
            double secs;
            memcpy(&secs, &u, 8);
            double total = (secs + 978307200.0) * 1000000.0;
            if (!isfinite(total)) return NULL;
            int64_t us = (int64_t)llrint(total);
            char iso[64];
            fmt_naive_iso_from_us(us, iso, sizeof(iso));
            if (!iso[0]) return NULL;
            PlVal* v = pl_new(PL_DATE);
            v->s = XzFxStrDup(iso);
            return v;
        }
        case 0x4: {
            size_t poff;
            uint64_t cnt;
            if (!bin_ext_count(b, off, info, &poff, &cnt)) return NULL;
            if (cnt > b->len || poff + (size_t)cnt > b->len) return NULL;
            PlVal* v = pl_new(PL_DATA);
            v->s = (char*)malloc((size_t)cnt + 1);
            if (!v->s) { XzFxPlistFree(v); return NULL; }
            if (cnt) memcpy(v->s, b->d + poff, (size_t)cnt);
            v->s[cnt] = 0;
            v->slen = (size_t)cnt;
            return v;
        }
        case 0x5: {
            size_t poff;
            uint64_t cnt;
            if (!bin_ext_count(b, off, info, &poff, &cnt)) return NULL;
            if (cnt > b->len || poff + (size_t)cnt > b->len) return NULL;
            PlVal* v = pl_new(PL_STR);
            v->s = XzFxLatin1Decode(b->d + poff, (size_t)cnt);
            return v;
        }
        case 0x6: {
            size_t poff;
            uint64_t cnt;
            if (!bin_ext_count(b, off, info, &poff, &cnt)) return NULL;
            if (cnt > b->len || poff + (size_t)cnt * 2 > b->len) return NULL;
            /* UTF-16BE -> 翻转字节后按 LE 解码 */
            size_t bytes = (size_t)cnt * 2;
            unsigned char* tmp = (unsigned char*)malloc(bytes ? bytes : 1);
            if (!tmp) return NULL;
            for (size_t i = 0; i < (size_t)cnt; i++) {
                tmp[i * 2] = b->d[poff + i * 2 + 1];
                tmp[i * 2 + 1] = b->d[poff + i * 2];
            }
            size_t outl = 0;
            char* s = XzFxUtf16leDecodeReplace(tmp, bytes, &outl);
            free(tmp);
            PlVal* v = pl_new(PL_STR);
            v->s = s ? s : XzFxStrDup("");
            return v;
        }
        case 0x8: {
            int sz = info + 1;
            if (off + 1 + (size_t)sz > b->len) return NULL;
            PlVal* v = pl_new(PL_INT);
            v->i = (long long)bin_read_be(b->d + off + 1, sz);
            return v;
        }
        case 0xA:
        case 0xC: {
            size_t poff;
            uint64_t cnt;
            if (!bin_ext_count(b, off, info, &poff, &cnt)) return NULL;
            if (cnt > b->nobj || poff + (size_t)cnt * (size_t)b->ref_size > b->len) return NULL;
            PlVal* a = pl_new(PL_ARRAY);
            if (!a) return NULL;
            for (uint64_t i = 0; i < cnt; i++) {
                uint64_t ref = bin_read_be(b->d + poff + (size_t)i * (size_t)b->ref_size, b->ref_size);
                PlVal* ch = bin_parse_obj(b, ref, depth + 1);
                if (!ch) { XzFxPlistFree(a); return NULL; }
                pl_arr_add(a, ch);
            }
            return a;
        }
        case 0xD: {
            size_t poff;
            uint64_t cnt;
            if (!bin_ext_count(b, off, info, &poff, &cnt)) return NULL;
            uint64_t total_refs = cnt * 2;
            if (cnt > b->nobj || total_refs > b->len ||
                poff + (size_t)total_refs * (size_t)b->ref_size > b->len)
                return NULL;
            PlVal* d = pl_new(PL_DICT);
            if (!d) return NULL;
            for (uint64_t i = 0; i < cnt; i++) {
                uint64_t kref = bin_read_be(b->d + poff + (size_t)i * (size_t)b->ref_size, b->ref_size);
                uint64_t vref = bin_read_be(b->d + poff + (size_t)(cnt + i) * (size_t)b->ref_size, b->ref_size);
                PlVal* kv = bin_parse_obj(b, kref, depth + 1);
                if (!kv || kv->kind != PL_STR) { XzFxPlistFree(kv); XzFxPlistFree(d); return NULL; }
                PlVal* vv = bin_parse_obj(b, vref, depth + 1);
                if (!vv) { XzFxPlistFree(kv); XzFxPlistFree(d); return NULL; }
                char* key = kv->s; kv->s = NULL; XzFxPlistFree(kv);
                pl_dict_set(d, key, vv);
            }
            return d;
        }
        default:
            return NULL;
    }
}

static PlVal* bin_parse_obj(const BinPlist* b, uint64_t idx, int depth) {
    size_t off = 0;
    if (!bin_get_offset(b, idx, &off)) return NULL;
    return bin_parse_at(b, off, depth);
}

static PlVal* plist_load_binary(const unsigned char* raw, size_t len) {
    if (len < 8 + 32) return NULL;
    BinPlist b;
    b.d = raw;
    b.len = len;
    const unsigned char* tr = raw + len - 32;
    b.off_size = tr[6];
    b.ref_size = tr[7];
    b.nobj = bin_read_be(tr + 8, 8);
    b.top = bin_read_be(tr + 16, 8);
    b.offset_table = bin_read_be(tr + 24, 8);
    b.node_budget = 2000000;
    if (b.off_size < 1 || b.off_size > 8 || b.ref_size < 1 || b.ref_size > 8) return NULL;
    if (b.nobj == 0 || b.nobj > 10000000ULL) return NULL;
    if (b.top >= b.nobj) return NULL;
    if (b.offset_table > len - 32) return NULL;
    if (b.nobj > (len - 32 - b.offset_table) / (uint64_t)b.off_size) return NULL;
    return bin_parse_obj(&b, b.top, 0);
}

PlVal* XzFxPlistLoads(const unsigned char* raw, size_t len) {
    if (!raw || len == 0) return NULL;
    if (len >= 8 && memcmp(raw, "bplist00", 8) == 0) return plist_load_binary(raw, len);
    return plist_load_xml(raw, len);
}

/* ------------------------------------------------------------------ */
/* TAR                                                                 */
/* ------------------------------------------------------------------ */
static int tar_field_str(const unsigned char* p, size_t n, char** out) {
    size_t l = 0;
    while (l < n && p[l]) l++;
    char* s = (char*)malloc(l + 1);
    if (!s) return 0;
    memcpy(s, p, l);
    s[l] = 0;
    *out = s;
    return 1;
}

static int tar_field_octal(const unsigned char* p, size_t n, uint64_t* out) {
    /* GNU base-256 */
    if (n > 0 && (p[0] & 0x80)) {
        uint64_t v = (uint64_t)(p[0] & 0x7F);
        int neg = (p[0] & 0x40) != 0;
        for (size_t i = 1; i < n; i++) v = (v << 8) | p[i];
        if (neg) {
            /* 补码负数 -> 0 */
            *out = 0;
            return 1;
        }
        *out = v;
        return 1;
    }
    size_t i = 0;
    while (i < n && (p[i] == ' ' || p[i] == 0)) i++;
    uint64_t v = 0;
    int any = 0;
    while (i < n && p[i] >= '0' && p[i] <= '7') {
        v = v * 8 + (uint64_t)(p[i] - '0');
        any = 1;
        i++;
    }
    if (!any) {
        /* 允许字段为全 NUL/空 -> 0 */
        for (size_t k = 0; k < n; k++)
            if (p[k] != 0 && p[k] != ' ') return 0;
        *out = 0;
        return 1;
    }
    *out = v;
    return 1;
}

static void tar_apply_pax(const unsigned char* d, size_t size, char** path_override, int* has_size, uint64_t* size_override) {
    size_t pos = 0;
    while (pos < size) {
        size_t start = pos;
        size_t rec_len = 0;
        int any = 0;
        while (pos < size && d[pos] >= '0' && d[pos] <= '9') {
            rec_len = rec_len * 10 + (size_t)(d[pos] - '0');
            pos++;
            any = 1;
        }
        if (!any || pos >= size || d[pos] != ' ' || rec_len <= pos - start + 1) break;
        size_t rec_end = start + rec_len;
        if (rec_end > size) break;
        size_t payload_start = pos + 1;
        size_t payload_end = rec_end;
        if (payload_end > payload_start && d[payload_end - 1] == '\n') payload_end--;
        /* key=value */
        const unsigned char* kv = d + payload_start;
        size_t kvlen = payload_end > payload_start ? payload_end - payload_start : 0;
        const unsigned char* eq = memchr(kv, '=', kvlen);
        if (eq) {
            size_t klen = (size_t)(eq - kv);
            const unsigned char* vp = eq + 1;
            size_t vlen = kvlen - klen - 1;
            if (klen == 4 && memcmp(kv, "path", 4) == 0) {
                free(*path_override);
                *path_override = XzFxUtf8DecodeReplace(vp, vlen, NULL);
            } else if (klen == 4 && memcmp(kv, "size", 4) == 0) {
                char tmp[64];
                size_t tl = vlen < sizeof(tmp) - 1 ? vlen : sizeof(tmp) - 1;
                memcpy(tmp, vp, tl);
                tmp[tl] = 0;
                *size_override = (uint64_t)strtoull(tmp, NULL, 10);
                *has_size = 1;
            }
        }
        pos = rec_end;
    }
}

int XzFxTarParse(const unsigned char* d, size_t len, XzFxTarMem** out, int* outn, char* err, int ecap) {
    *out = NULL;
    *outn = 0;
    if (err && ecap) err[0] = 0;
    if (!d || len == 0) { snprintf(err, (size_t)ecap, "empty file"); return 0; }
    if (len < 512) { snprintf(err, (size_t)ecap, "truncated header"); return 0; }
    XzFxTarMem* mems = NULL;
    int n = 0, cap = 0;
    size_t off = 0;
    char* pending_long = NULL;
    char* pending_pax_path = NULL;
    int pending_has_size = 0;
    uint64_t pending_size = 0;
    int ok = 1;
    while (off + 512 <= len) {
        const unsigned char* h = d + off;
        int allzero = 1;
        for (size_t i = 0; i < 512; i++) if (h[i]) { allzero = 0; break; }
        if (allzero) break;
        /* 校验和 */
        uint64_t want = 0;
        if (!tar_field_octal(h + 148, 8, &want)) { snprintf(err, (size_t)ecap, "invalid header"); ok = 0; break; }
        uint64_t usum = 0;
        for (size_t i = 0; i < 512; i++) {
            if (i >= 148 && i < 156) usum += (unsigned char)' ';
            else usum += h[i];
        }
        if (usum != want) {
            /* 也尝试 signed 求和 */
            long long ssum = 0;
            for (size_t i = 0; i < 512; i++) {
                if (i >= 148 && i < 156) ssum += (long long)' ';
                else ssum += (signed char)h[i];
            }
            if ((uint64_t)ssum != want) { snprintf(err, (size_t)ecap, "invalid header"); ok = 0; break; }
        }
        uint64_t size = 0;
        if (!tar_field_octal(h + 124, 12, &size)) { snprintf(err, (size_t)ecap, "invalid header"); ok = 0; break; }
        unsigned char typeflag = h[156];
        size_t data_off = off + 512;
        if (data_off > len || size > len - data_off) {
            snprintf(err, (size_t)ecap, "unexpected end of data");
            ok = 0;
            break;
        }
        uint64_t advance = 512 + ((size + 511) / 512) * 512;
        if (typeflag == 'L' || typeflag == 'K' || typeflag == 'x' || typeflag == 'g') {
            if (typeflag == 'L') {
                free(pending_long);
                size_t l = (size_t)size;
                while (l > 0 && d[data_off + l - 1] == 0) l--;
                pending_long = XzFxUtf8DecodeReplace(d + data_off, l, NULL);
            } else if (typeflag == 'x') {
                tar_apply_pax(d + data_off, (size_t)size, &pending_pax_path, &pending_has_size, &pending_size);
            }
            off += (size_t)advance;
            continue;
        }
        /* 构造成员 */
        char* name = NULL;
        if (pending_pax_path) {
            name = pending_pax_path;
            pending_pax_path = NULL;
            free(pending_long);
            pending_long = NULL;
        } else if (pending_long) {
            name = pending_long;
            pending_long = NULL;
        } else {
            char* base = NULL;
            if (!tar_field_str(h, 100, &base)) { ok = 0; break; }
            char* prefix = NULL;
            int has_prefix = (h[257] == 'u' && h[258] == 's' && h[259] == 't' && h[260] == 'a' &&
                              h[261] == 'r') &&
                             tar_field_str(h + 345, 155, &prefix) && prefix[0];
            if (has_prefix) {
                size_t bl = strlen(base), pl = strlen(prefix);
                name = (char*)malloc(pl + 1 + bl + 1);
                if (name) { memcpy(name, prefix, pl); name[pl] = '/'; memcpy(name + pl + 1, base, bl + 1); }
                free(base);
                free(prefix);
            } else {
                free(prefix);
                name = base;
            }
            if (!name) name = XzFxStrDup("");
        }
        uint64_t eff_size = pending_has_size ? pending_size : size;
        pending_has_size = 0;
        pending_size = 0;
        if (eff_size > len - data_off) {
            snprintf(err, (size_t)ecap, "unexpected end of data");
            free(name);
            ok = 0;
            break;
        }
        int is_file = (typeflag == '0' || typeflag == 0);
        if (n >= cap) {
            int ncap = cap ? cap * 2 : 16;
            XzFxTarMem* nm = (XzFxTarMem*)realloc(mems, (size_t)ncap * sizeof(XzFxTarMem));
            if (!nm) { free(name); ok = 0; break; }
            mems = nm;
            cap = ncap;
        }
        mems[n].name = name;
        mems[n].size = eff_size;
        mems[n].data_off = data_off;
        mems[n].is_file = is_file;
        n++;
        off += (size_t)advance;
    }
    free(pending_long);
    free(pending_pax_path);
    if (!ok) {
        XzFxTarFree(mems, n);
        return 0;
    }
    *out = mems;
    *outn = n;
    return 1;
}

void XzFxTarFree(XzFxTarMem* m, int n) {
    if (!m) return;
    for (int i = 0; i < n; i++) free(m[i].name);
    free(m);
}
