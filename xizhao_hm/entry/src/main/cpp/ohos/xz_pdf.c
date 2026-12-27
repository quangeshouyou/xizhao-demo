/* xz_pdf.c - 纯 C PDF 解析：对象/xref 流、页面树、文本层提取、扫描页图像 XObject 渲染 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "xz_pdf.h"
#include "xz_util.h"
#include "xz_zlib.h"
#include "xz_image.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>

/* ===================== PDF 对象模型 ===================== */
typedef enum {
    XT_NULL = 0, XT_BOOL, XT_NUM, XT_STR, XT_NAME, XT_ARR, XT_DICT, XT_REF, XT_STREAM
} XType;

typedef struct XObj XObj;
struct XObj {
    XType t;
    int b;
    double num;
    char* str;
    size_t slen;
    char* name;
    XObj** arr;
    int alen, acap;
    char** keys;
    XObj** vals;
    int dlen, dcap;
    int refnum, refgen;
    const uint8_t* sdata;
    size_t sdata_len;
};

static XObj* xobj_new(XType t) {
    XObj* o = (XObj*)calloc(1, sizeof(XObj));
    if (o) o->t = t;
    return o;
}

static void xobj_free(XObj* o) {
    if (!o) return;
    free(o->str);
    free(o->name);
    for (int i = 0; i < o->alen; i++) xobj_free(o->arr[i]);
    free(o->arr);
    for (int i = 0; i < o->dlen; i++) {
        free(o->keys[i]);
        xobj_free(o->vals[i]);
    }
    free(o->keys);
    free(o->vals);
    free(o);
}

static void xobj_arr_push(XObj* a, XObj* v) {
    if (!a || a->t != XT_ARR) { xobj_free(v); return; }
    if (a->alen >= a->acap) {
        int nc = a->acap ? a->acap * 2 : 4;
        XObj** na = (XObj**)realloc(a->arr, (size_t)nc * sizeof(XObj*));
        if (!na) { xobj_free(v); return; }
        a->arr = na;
        a->acap = nc;
    }
    a->arr[a->alen++] = v;
}

static void xobj_dict_put(XObj* d, char* key, XObj* v) {
    if (!d) { free(key); xobj_free(v); return; }
    if (d->dlen >= d->dcap) {
        int nc = d->dcap ? d->dcap * 2 : 4;
        char** nk = (char**)realloc(d->keys, (size_t)nc * sizeof(char*));
        if (nk) d->keys = nk;
        XObj** nv = (XObj**)realloc(d->vals, (size_t)nc * sizeof(XObj*));
        if (nv) d->vals = nv;
        if (!nk || !nv) { free(key); xobj_free(v); return; }
        d->dcap = nc;
    }
    d->keys[d->dlen] = key;
    d->vals[d->dlen] = v;
    d->dlen++;
}

static XObj* xobj_dict_get_raw(const XObj* d, const char* key) {
    if (!d || !key || (d->t != XT_DICT && d->t != XT_STREAM)) return NULL;
    for (int i = 0; i < d->dlen; i++) {
        if (d->keys[i] && strcmp(d->keys[i], key) == 0) return d->vals[i];
    }
    return NULL;
}

/* ===================== 文档与对象表 ===================== */
typedef struct {
    int num;
    int type;        /* 1=文件偏移, 2=对象流内 */
    size_t off;
    int stm_num;
    int stm_idx;
    int seq;
    XObj* obj;
    int parsing;
} XpEnt;

typedef struct XpDoc {
    const uint8_t* d;
    size_t n;
    XpEnt* ents;
    int nents, cap;
    int root_num;
    int encrypted;
    int keep_latest;
} XpDoc;

static int xp_ent_add(XpDoc* doc, int num, int type, size_t off, int stm_num, int stm_idx) {
    if (num <= 0) return 0;
    if (doc->nents >= doc->cap) {
        int nc = doc->cap ? doc->cap * 2 : 64;
        XpEnt* ne = (XpEnt*)realloc(doc->ents, (size_t)nc * sizeof(XpEnt));
        if (!ne) return 0;
        doc->ents = ne;
        doc->cap = nc;
    }
    XpEnt* e = &doc->ents[doc->nents];
    memset(e, 0, sizeof(*e));
    e->num = num;
    e->type = type;
    e->off = off;
    e->stm_num = stm_num;
    e->stm_idx = stm_idx;
    e->seq = doc->nents;
    doc->nents++;
    return 1;
}

static XpDoc* g_sort_doc = NULL;
static int ent_cmp(const void* a, const void* b) {
    const XpEnt* x = (const XpEnt*)a;
    const XpEnt* y = (const XpEnt*)b;
    if (x->num != y->num) return x->num < y->num ? -1 : 1;
    int latest = g_sort_doc && g_sort_doc->keep_latest;
    if (x->seq != y->seq) {
        if (latest) return x->seq > y->seq ? -1 : 1;
        return x->seq < y->seq ? -1 : 1;
    }
    return 0;
}

static void xp_finalize_ents(XpDoc* doc) {
    if (doc->nents <= 0) return;
    g_sort_doc = doc;
    qsort(doc->ents, (size_t)doc->nents, sizeof(XpEnt), ent_cmp);
    g_sort_doc = NULL;
    int w = 0;
    for (int i = 0; i < doc->nents; i++) {
        if (w > 0 && doc->ents[w - 1].num == doc->ents[i].num) continue;
        doc->ents[w++] = doc->ents[i];
    }
    doc->nents = w;
}

static int xp_ent_idx(const XpDoc* doc, int num) {
    int lo = 0, hi = doc->nents - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (doc->ents[mid].num == num) return mid;
        if (doc->ents[mid].num < num) lo = mid + 1;
        else hi = mid - 1;
    }
    return -1;
}

/* ===================== 词法/对象解析 ===================== */
typedef struct {
    XpDoc* doc;
    const uint8_t* d;
    size_t n;
    size_t pos;
    size_t end;
    int depth;
    int err;
} PP;

static int pdf_ws(unsigned char c) {
    return c == 0 || c == 9 || c == 10 || c == 12 || c == 13 || c == 32;
}
static int pdf_delim(unsigned char c) {
    return pdf_ws(c) || c == '(' || c == ')' || c == '<' || c == '>' || c == '[' || c == ']' || c == '{' || c == '}' || c == '/' || c == '%';
}

static void pp_skip(PP* p) {
    while (p->pos < p->end) {
        unsigned char c = p->d[p->pos];
        if (pdf_ws(c)) { p->pos++; continue; }
        if (c == '%') {
            while (p->pos < p->end && p->d[p->pos] != '\n' && p->d[p->pos] != '\r') p->pos++;
            continue;
        }
        break;
    }
}

static XObj* xf_get(XpDoc* doc, int num);
static int xp_stream_decode(XpDoc* doc, XObj* stream, uint8_t** out, size_t* outlen);

static XObj* parse_value(PP* p);

static char* parse_name(PP* p) {
    /* p->pos 指向 '/' 之后 */
    XzBuf b;
    xz_buf_init(&b);
    while (p->pos < p->end) {
        unsigned char c = p->d[p->pos];
        if (pdf_delim(c)) break;
        if (c == '#' && p->pos + 2 < p->end) {
            int h1 = -1, h2 = -1;
            unsigned char a = p->d[p->pos + 1], bb = p->d[p->pos + 2];
            if (a >= '0' && a <= '9') h1 = a - '0';
            else if (a >= 'a' && a <= 'f') h1 = a - 'a' + 10;
            else if (a >= 'A' && a <= 'F') h1 = a - 'A' + 10;
            if (bb >= '0' && bb <= '9') h2 = bb - '0';
            else if (bb >= 'a' && bb <= 'f') h2 = bb - 'a' + 10;
            else if (bb >= 'A' && bb <= 'F') h2 = bb - 'A' + 10;
            if (h1 >= 0 && h2 >= 0) {
                xz_buf_putc(&b, (char)(h1 * 16 + h2));
                p->pos += 3;
                continue;
            }
        }
        xz_buf_putc(&b, (char)c);
        p->pos++;
    }
    return xz_buf_take(&b);
}

static XObj* parse_literal_string(PP* p) {
    /* p->pos 指向 '(' 之后 */
    XzBuf b;
    xz_buf_init(&b);
    int depth = 1;
    while (p->pos < p->end) {
        unsigned char c = p->d[p->pos++];
        if (c == '(') { depth++; xz_buf_putc(&b, (char)c); continue; }
        if (c == ')') {
            depth--;
            if (depth == 0) break;
            xz_buf_putc(&b, (char)c);
            continue;
        }
        if (c == '\\') {
            if (p->pos >= p->end) break;
            unsigned char e = p->d[p->pos++];
            switch (e) {
            case 'n': xz_buf_putc(&b, '\n'); break;
            case 'r': xz_buf_putc(&b, '\r'); break;
            case 't': xz_buf_putc(&b, '\t'); break;
            case 'b': xz_buf_putc(&b, '\b'); break;
            case 'f': xz_buf_putc(&b, '\f'); break;
            case '(': xz_buf_putc(&b, '('); break;
            case ')': xz_buf_putc(&b, ')'); break;
            case '\\': xz_buf_putc(&b, '\\'); break;
            case '\r':
                if (p->pos < p->end && p->d[p->pos] == '\n') p->pos++;
                break;
            case '\n': break;
            default:
                if (e >= '0' && e <= '7') {
                    int v = e - '0';
                    for (int k = 0; k < 2 && p->pos < p->end; k++) {
                        unsigned char dg = p->d[p->pos];
                        if (dg < '0' || dg > '7') break;
                        v = v * 8 + (dg - '0');
                        p->pos++;
                    }
                    xz_buf_putc(&b, (char)(v & 0xFF));
                } else {
                    xz_buf_putc(&b, (char)e);
                }
                break;
            }
            continue;
        }
        xz_buf_putc(&b, (char)c);
    }
    XObj* o = xobj_new(XT_STR);
    if (!o) { xz_buf_free(&b); return NULL; }
    o->slen = b.len;
    o->str = xz_buf_take(&b);
    return o;
}

static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static XObj* parse_hex_string(PP* p) {
    /* p->pos 指向 '<' 之后（非 '<<'） */
    XzBuf b;
    xz_buf_init(&b);
    int half = -1;
    while (p->pos < p->end) {
        unsigned char c = p->d[p->pos++];
        if (c == '>') break;
        int h = hexval(c);
        if (h < 0) continue;
        if (half < 0) half = h;
        else {
            xz_buf_putc(&b, (char)((half << 4) | h));
            half = -1;
        }
    }
    if (half >= 0) xz_buf_putc(&b, (char)(half << 4));
    XObj* o = xobj_new(XT_STR);
    if (!o) { xz_buf_free(&b); return NULL; }
    o->slen = b.len;
    o->str = xz_buf_take(&b);
    return o;
}

static int parse_number_token(const uint8_t* d, size_t start, size_t end, double* out, int* is_int, long long* ival) {
    char tmp[64];
    size_t len = end - start;
    if (len == 0 || len >= sizeof(tmp)) return 0;
    memcpy(tmp, d + start, len);
    tmp[len] = 0;
    *is_int = 1;
    for (size_t i = 0; i < len; i++) {
        char c = tmp[i];
        if (!(c == '+' || c == '-' || (c >= '0' && c <= '9'))) { *is_int = 0; break; }
    }
    if (*is_int) {
        *ival = strtoll(tmp, NULL, 10);
        *out = (double)*ival;
        return 1;
    }
    char* ep = NULL;
    double v = strtod(tmp, &ep);
    if (!ep || ep == tmp) return 0;
    *out = v;
    *ival = 0;
    return 1;
}

static XObj* parse_value(PP* p) {
    if (p->depth > 64) { p->err = 1; return NULL; }
    pp_skip(p);
    if (p->pos >= p->end) { p->err = 1; return NULL; }
    unsigned char c = p->d[p->pos];
    if (c == '/') {
        p->pos++;
        XObj* o = xobj_new(XT_NAME);
        if (!o) return NULL;
        o->name = parse_name(p);
        return o;
    }
    if (c == '(') {
        p->pos++;
        return parse_literal_string(p);
    }
    if (c == '<') {
        if (p->pos + 1 < p->end && p->d[p->pos + 1] == '<') {
            p->pos += 2;
            XObj* d = xobj_new(XT_DICT);
            if (!d) return NULL;
            p->depth++;
            for (;;) {
                pp_skip(p);
                if (p->pos + 1 < p->end && p->d[p->pos] == '>' && p->d[p->pos + 1] == '>') {
                    p->pos += 2;
                    break;
                }
                if (p->pos >= p->end) { p->err = 1; break; }
                if (p->d[p->pos] != '/') {
                    /* 容错：跳过未知 token */
                    while (p->pos < p->end && !pdf_delim(p->d[p->pos])) p->pos++;
                    continue;
                }
                p->pos++;
                char* key = parse_name(p);
                XObj* val = parse_value(p);
                if (!val) { free(key); p->err = 1; break; }
                xobj_dict_put(d, key, val);
            }
            p->depth--;
            return d;
        }
        p->pos++;
        return parse_hex_string(p);
    }
    if (c == '[') {
        p->pos++;
        XObj* a = xobj_new(XT_ARR);
        if (!a) return NULL;
        p->depth++;
        for (;;) {
            pp_skip(p);
            if (p->pos >= p->end) { p->err = 1; break; }
            if (p->d[p->pos] == ']') { p->pos++; break; }
            XObj* v = parse_value(p);
            if (!v) { p->err = 1; break; }
            xobj_arr_push(a, v);
        }
        p->depth--;
        return a;
    }
    if (c == ']' || c == '>' || c == ')') {
        p->err = 1;
        return NULL;
    }
    /* 数字或关键字 */
    size_t start = p->pos;
    while (p->pos < p->end && !pdf_delim(p->d[p->pos])) p->pos++;
    size_t end = p->pos;
    if (end == start) { p->err = 1; return NULL; }
    if (end - start == 4 && memcmp(p->d + start, "true", 4) == 0) {
        XObj* o = xobj_new(XT_BOOL); if (o) o->b = 1; return o;
    }
    if (end - start == 5 && memcmp(p->d + start, "false", 5) == 0) {
        XObj* o = xobj_new(XT_BOOL); if (o) o->b = 0; return o;
    }
    if (end - start == 4 && memcmp(p->d + start, "null", 4) == 0) {
        return xobj_new(XT_NULL);
    }
    double num = 0;
    int is_int = 0;
    long long iv = 0;
    if (parse_number_token(p->d, start, end, &num, &is_int, &iv)) {
        if (is_int && iv >= 0) {
            size_t save = p->pos;
            pp_skip(p);
            size_t s2 = p->pos;
            int neg = (p->pos < p->end && p->d[p->pos] == '-');
            while (p->pos < p->end && p->d[p->pos] >= '0' && p->d[p->pos] <= '9') p->pos++;
            size_t e2 = p->pos;
            if (e2 > s2) {
                char tmp[32];
                size_t l2 = e2 - s2;
                if (l2 < sizeof(tmp)) {
                    memcpy(tmp, p->d + s2, l2); tmp[l2] = 0;
                    long long gen = strtoll(tmp, NULL, 10);
                    if (!neg) {
                        pp_skip(p);
                        if (p->pos < p->end && p->d[p->pos] == 'R' &&
                            (p->pos + 1 >= p->end || pdf_delim(p->d[p->pos + 1]))) {
                            p->pos++;
                            XObj* r = xobj_new(XT_REF);
                            if (!r) return NULL;
                            r->refnum = (int)iv;
                            r->refgen = (int)gen;
                            return r;
                        }
                    }
                }
                p->pos = save;
            } else {
                p->pos = save;
            }
        }
        XObj* o = xobj_new(XT_NUM);
        if (o) o->num = num;
        return o;
    }
    /* 未知关键字按 null 处理 */
    return xobj_new(XT_NULL);
}

/* 解析文件偏移处的间接对象（num gen obj ... [stream]） */
static XObj* parse_indirect_at(XpDoc* doc, size_t off) {
    if (off >= doc->n) return NULL;
    PP p;
    memset(&p, 0, sizeof(p));
    p.doc = doc;
    p.d = doc->d;
    p.n = doc->n;
    p.end = doc->n;
    p.pos = off;
    pp_skip(&p);
    /* 读取 obj 编号与代数 */
    size_t s1 = p.pos;
    while (p.pos < p.end && p.d[p.pos] >= '0' && p.d[p.pos] <= '9') p.pos++;
    if (p.pos == s1) return NULL;
    p.pos = s1;
    while (p.pos < p.end && p.d[p.pos] >= '0' && p.d[p.pos] <= '9') p.pos++;
    pp_skip(&p);
    while (p.pos < p.end && p.d[p.pos] >= '0' && p.d[p.pos] <= '9') p.pos++;
    pp_skip(&p);
    if (p.pos + 3 > p.end || memcmp(p.d + p.pos, "obj", 3) != 0) return NULL;
    if (p.pos + 3 < p.end && !pdf_delim(p.d[p.pos + 3])) return NULL;
    p.pos += 3;
    XObj* obj = parse_value(&p);
    if (!obj) return NULL;
    pp_skip(&p);
    if (p.pos + 6 <= p.end && memcmp(p.d + p.pos, "stream", 6) == 0) {
        p.pos += 6;
        if (p.pos < p.end && p.d[p.pos] == '\r') {
            p.pos++;
            if (p.pos < p.end && p.d[p.pos] == '\n') p.pos++;
        } else if (p.pos < p.end && p.d[p.pos] == '\n') {
            p.pos++;
        }
        long long len = -1;
        XObj* lv = xobj_dict_get_raw(obj, "Length");
        if (lv) {
            if (lv->t == XT_NUM) len = (long long)lv->num;
            else if (lv->t == XT_REF && doc) {
                XObj* lr = xf_get(doc, lv->refnum);
                if (lr && lr->t == XT_NUM) len = (long long)lr->num;
            }
        }
        size_t sdata = p.pos;
        size_t slen = 0;
        if (len >= 0 && (unsigned long long)len <= (unsigned long long)(doc->n - sdata)) {
            slen = (size_t)len;
        } else {
            size_t q = sdata;
            int found = 0;
            while (q + 9 <= doc->n) {
                if (memcmp(doc->d + q, "endstream", 9) == 0) { found = 1; break; }
                q++;
            }
            size_t de = found ? q : doc->n;
            while (de > sdata && (doc->d[de - 1] == '\n' || doc->d[de - 1] == '\r')) de--;
            slen = de - sdata;
        }
        obj->t = XT_STREAM;
        obj->sdata = doc->d + sdata;
        obj->sdata_len = slen;
    }
    return obj;
}

/* 解析对象流中的对象 */
static XObj* parse_from_objstm(XpDoc* doc, int stm_num, int wanted_idx) {
    XObj* stm = xf_get(doc, stm_num);
    if (!stm || stm->t != XT_STREAM) return NULL;
    uint8_t* buf = NULL;
    size_t blen = 0;
    if (xp_stream_decode(doc, stm, &buf, &blen) != 0) return NULL;
    int N = 0, First = 0;
    XObj* nv = xobj_dict_get_raw(stm, "N");
    XObj* fv = xobj_dict_get_raw(stm, "First");
    if (nv && nv->t == XT_NUM) N = (int)nv->num;
    if (fv && fv->t == XT_NUM) First = (int)fv->num;
    if (N <= 0 || First < 0 || (size_t)First > blen) { free(buf); return NULL; }
    /* 头部为 N 组 "objnum offset" */
    size_t pos = 0;
    int target_off = -1;
    for (int i = 0; i < N; i++) {
        long long onum = 0, ooff = 0;
        int got = 0;
        while (pos < (size_t)First) {
            while (pos < (size_t)First && pdf_ws(buf[pos])) pos++;
            if (pos >= (size_t)First) break;
            long long v = 0;
            int any = 0;
            while (pos < (size_t)First && buf[pos] >= '0' && buf[pos] <= '9') { v = v * 10 + (buf[pos] - '0'); pos++; any = 1; }
            if (!any) { pos++; continue; }
            if (got == 0) { onum = v; got = 1; }
            else { ooff = v; got = 2; break; }
        }
        if (got == 2 && i == wanted_idx) {
            target_off = (int)ooff;
            break;
        }
    }
    if (target_off < 0 || (size_t)First + (size_t)target_off >= blen) { free(buf); return NULL; }
    PP p;
    memset(&p, 0, sizeof(p));
    p.doc = doc;
    p.d = buf;
    p.n = blen;
    p.pos = (size_t)First + (size_t)target_off;
    p.end = blen;
    XObj* obj = parse_value(&p);
    free(buf);
    return obj;
}

static XObj* xf_get(XpDoc* doc, int num) {
    if (!doc || num <= 0) return NULL;
    int idx = xp_ent_idx(doc, num);
    if (idx < 0) return NULL;
    XpEnt* e = &doc->ents[idx];
    if (e->obj) return e->obj;
    if (e->parsing) return NULL;
    e->parsing = 1;
    XObj* obj = NULL;
    if (e->type == 1) obj = parse_indirect_at(doc, e->off);
    else if (e->type == 2) obj = parse_from_objstm(doc, e->stm_num, e->stm_idx);
    e->parsing = 0;
    if (obj) e->obj = obj;
    return e->obj;
}

/* ===================== 流解码与预测器 ===================== */
static XObj* xp_dget(XpDoc* doc, XObj* dict, const char* key) {
    XObj* v = xobj_dict_get_raw(dict, key);
    if (v && v->t == XT_REF && doc) return xf_get(doc, v->refnum);
    return v;
}

static int xp_obj_int(XpDoc* doc, XObj* o, int* out) {
    if (!o) return 0;
    if (o->t == XT_REF && doc) o = xf_get(doc, o->refnum);
    if (o && o->t == XT_NUM) { *out = (int)o->num; return 1; }
    return 0;
}

static const char* xp_obj_name(XpDoc* doc, XObj* o) {
    if (!o) return NULL;
    if (o->t == XT_REF && doc) o = xf_get(doc, o->refnum);
    if (o && o->t == XT_NAME) return o->name;
    return NULL;
}

static int apply_predictor(uint8_t** pdata, size_t* plen, int predictor, int colors, int bpc, int columns) {
    if (predictor <= 1 || !*pdata) return 0;
    if (colors <= 0) colors = 1;
    if (bpc <= 0) bpc = 8;
    if (columns <= 0) return 0;
    /* 合理上限，防止恶意参数在乘法时溢出 size_t */
    if (colors > 64 || bpc > 16 || columns > (1 << 24)) return -1;
    uint64_t bits_row = (uint64_t)columns * (uint64_t)colors * (uint64_t)bpc;
    size_t rowlen = (size_t)((bits_row + 7) / 8); /* 按位宽向上取整到字节 */
    if (rowlen == 0) return 0;
    uint8_t* in = *pdata;
    size_t inlen = *plen;
    if (predictor == 2) {
        /* TIFF 水平差分，仅支持 8-bit（其它位深不支持时显式失败，不静默返回未解码数据） */
        if (bpc != 8) return -1;
        size_t bpp = (size_t)colors;
        for (size_t row = 0; row + rowlen <= inlen; row += rowlen) {
            for (size_t i = bpp; i < rowlen; i++) in[row + i] = (uint8_t)(in[row + i] + in[row + i - bpp]);
        }
        return 0;
    }
    if (predictor >= 10) {
        size_t rows = inlen / (rowlen + 1);
        size_t outlen = rows * rowlen;
        uint8_t* out = (uint8_t*)malloc(outlen ? outlen : 1);
        if (!out) return -1;
        size_t bpp = ((size_t)colors * (size_t)bpc + 7) / 8;
        if (bpp == 0) bpp = 1;
        uint8_t* prev = (uint8_t*)calloc(1, rowlen);
        if (!prev) { free(out); return -1; }
        for (size_t r = 0; r < rows; r++) {
            const uint8_t* src = in + r * (rowlen + 1);
            uint8_t ft = src[0];
            uint8_t* cur = out + r * rowlen;
            memcpy(cur, src + 1, rowlen);
            if (ft == 1) {
                for (size_t i = bpp; i < rowlen; i++) cur[i] = (uint8_t)(cur[i] + cur[i - bpp]);
            } else if (ft == 2) {
                for (size_t i = 0; i < rowlen; i++) cur[i] = (uint8_t)(cur[i] + prev[i]);
            } else if (ft == 3) {
                for (size_t i = 0; i < rowlen; i++) {
                    int a = i >= bpp ? cur[i - bpp] : 0;
                    cur[i] = (uint8_t)(cur[i] + ((a + prev[i]) >> 1));
                }
            } else if (ft == 4) {
                for (size_t i = 0; i < rowlen; i++) {
                    int a = i >= bpp ? cur[i - bpp] : 0;
                    int bb = prev[i];
                    int c = i >= bpp ? prev[i - bpp] : 0;
                    int p = a + bb - c;
                    int pa = p > a ? p - a : a - p;
                    int pb = p > bb ? p - bb : bb - p;
                    int pc = p > c ? p - c : c - p;
                    int pr = (pa <= pb && pa <= pc) ? a : (pb <= pc ? bb : c);
                    cur[i] = (uint8_t)(cur[i] + pr);
                }
            }
            memcpy(prev, cur, rowlen);
        }
        free(prev);
        free(in);
        *pdata = out;
        *plen = outlen;
        return 0;
    }
    return 0;
}

static int decode_ascii_hex(const uint8_t* in, size_t len, uint8_t** out, size_t* outlen) {
    XzBuf b;
    xz_buf_init(&b);
    int half = -1;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = in[i];
        if (c == '>') break;
        int h = hexval(c);
        if (h < 0) continue;
        if (half < 0) half = h;
        else { xz_buf_putc(&b, (char)((half << 4) | h)); half = -1; }
    }
    if (half >= 0) xz_buf_putc(&b, (char)(half << 4));
    if (b.oom) { xz_buf_free(&b); return -1; }
    size_t n = b.len;
    *out = (uint8_t*)xz_buf_take(&b);
    *outlen = n;
    return 0;
}

static int read_decode_parms(XpDoc* doc, XObj* parms, int* predictor, int* colors, int* bpc, int* columns) {
    if (!parms) return 0;
    if (parms->t == XT_REF && doc) parms = xf_get(doc, parms->refnum);
    if (!parms || (parms->t != XT_DICT && parms->t != XT_STREAM)) return 0;
    int v;
    if (xp_obj_int(doc, xobj_dict_get_raw(parms, "Predictor"), &v)) *predictor = v;
    if (xp_obj_int(doc, xobj_dict_get_raw(parms, "Colors"), &v)) *colors = v;
    if (xp_obj_int(doc, xobj_dict_get_raw(parms, "BitsPerComponent"), &v)) *bpc = v;
    if (xp_obj_int(doc, xobj_dict_get_raw(parms, "Columns"), &v)) *columns = v;
    return 0;
}

static int xp_stream_decode(XpDoc* doc, XObj* stream, uint8_t** out, size_t* outlen) {
    if (out) *out = NULL;
    if (outlen) *outlen = 0;
    if (!stream) return -1;
    if (stream->t == XT_REF && doc) stream = xf_get(doc, stream->refnum);
    if (!stream) return -1;
    if (stream->t != XT_STREAM) {
        if (stream->t == XT_STR) {
            uint8_t* c = (uint8_t*)malloc(stream->slen + 1);
            if (!c) return -1;
            memcpy(c, stream->str, stream->slen);
            c[stream->slen] = 0;
            *out = c;
            *outlen = stream->slen;
            return 0;
        }
        return -1;
    }
    XObj* fobj = xobj_dict_get_raw(stream, "Filter");
    if (fobj && fobj->t == XT_REF) fobj = xf_get(doc, fobj->refnum);
    XObj* pobj = xobj_dict_get_raw(stream, "DecodeParms");
    if (pobj && pobj->t == XT_REF) pobj = xf_get(doc, pobj->refnum);
    if (!fobj) {
        uint8_t* c = (uint8_t*)malloc(stream->sdata_len + 1);
        if (!c) return -1;
        memcpy(c, stream->sdata, stream->sdata_len);
        c[stream->sdata_len] = 0;
        *out = c;
        *outlen = stream->sdata_len;
        return 0;
    }
    int nf = 1;
    XObj* farr = NULL;
    if (fobj->t == XT_ARR) { farr = fobj; nf = fobj->alen; }
    uint8_t* cur = NULL;
    size_t curlen = 0;
    for (int fi = 0; fi < nf; fi++) {
        XObj* fn = farr ? farr->arr[fi] : fobj;
        if (fn && fn->t == XT_REF) fn = xf_get(doc, fn->refnum);
        if (!fn || fn->t != XT_NAME) return -1;
        const char* name = fn->name;
        const uint8_t* src = fi == 0 ? stream->sdata : cur;
        size_t srclen = fi == 0 ? stream->sdata_len : curlen;
        XObj* parms = NULL;
        if (pobj) {
            if (pobj->t == XT_ARR) parms = fi < pobj->alen ? pobj->arr[fi] : NULL;
            else parms = pobj;
            if (parms && parms->t == XT_REF) parms = xf_get(doc, parms->refnum);
        }
        uint8_t* nxt = NULL;
        size_t nxtlen = 0;
        if (strcmp(name, "FlateDecode") == 0 || strcmp(name, "Fl") == 0) {
            if (xz_inflate_zlib(src, srclen, &nxt, &nxtlen, 256u * 1024u * 1024u) != 0) {
                if (fi > 0) free(cur);
                return -1;
            }
            int predictor = 0, colors = 1, bpc = 8, columns = 1;
            read_decode_parms(doc, parms, &predictor, &colors, &bpc, &columns);
            if (predictor > 1) {
                if (columns <= 0) columns = 1;
                if (apply_predictor(&nxt, &nxtlen, predictor, colors, bpc, columns) != 0) {
                    free(nxt);
                    if (fi > 0) free(cur);
                    return -1;
                }
            }
        } else if (strcmp(name, "ASCIIHexDecode") == 0 || strcmp(name, "AHx") == 0) {
            if (decode_ascii_hex(src, srclen, &nxt, &nxtlen) != 0) {
                if (fi > 0) free(cur);
                return -1;
            }
        } else if (strcmp(name, "DCTDecode") == 0 || strcmp(name, "DCT") == 0) {
            nxt = (uint8_t*)malloc(srclen + 1);
            if (!nxt) { if (fi > 0) free(cur); return -1; }
            memcpy(nxt, src, srclen);
            nxt[srclen] = 0;
            nxtlen = srclen;
        } else {
            if (fi > 0) free(cur);
            return -1;
        }
        if (fi > 0) free(cur);
        cur = nxt;
        curlen = nxtlen;
    }
    *out = cur;
    if (outlen) *outlen = curlen;
    return 0;
}

/* ===================== xref 解析 ===================== */
static int pp_read_uint(PP* p, unsigned long long* out) {
    pp_skip(p);
    if (p->pos >= p->end) return 0;
    if (!(p->d[p->pos] >= '0' && p->d[p->pos] <= '9')) return 0;
    unsigned long long v = 0;
    while (p->pos < p->end && p->d[p->pos] >= '0' && p->d[p->pos] <= '9') {
        v = v * 10 + (unsigned long long)(p->d[p->pos] - '0');
        p->pos++;
    }
    *out = v;
    return 1;
}

static int match_word(PP* p, const char* word) {
    pp_skip(p);
    size_t wl = strlen(word);
    if (p->pos + wl > p->end) return 0;
    if (memcmp(p->d + p->pos, word, wl) != 0) return 0;
    if (p->pos + wl < p->end && !pdf_delim(p->d[p->pos + wl])) return 0;
    p->pos += wl;
    return 1;
}

static void read_ref_num(XpDoc* doc, XObj* dict, const char* key, int* out) {
    XObj* v = xobj_dict_get_raw(dict, key);
    if (!v) return;
    if (v->t == XT_REF) { *out = v->refnum; return; }
    if (v->t == XT_NUM) *out = (int)v->num;
}

static int parse_xref_at(XpDoc* doc, size_t off, int depth, int* root_out, int* prev_out) {
    if (depth > 32 || off >= doc->n) return 0;
    if (off + 4 <= doc->n && memcmp(doc->d + off, "xref", 4) == 0) {
        PP p;
        memset(&p, 0, sizeof(p));
        p.doc = doc;
        p.d = doc->d;
        p.n = doc->n;
        p.end = doc->n;
        p.pos = off + 4;
        for (;;) {
            pp_skip(&p);
            if (p.pos >= p.end) return 1;
            if (match_word(&p, "trailer")) {
                XObj* tr = parse_value(&p);
                if (tr) {
                    read_ref_num(doc, tr, "Root", root_out);
                    XObj* pv = xobj_dict_get_raw(tr, "Prev");
                    if (pv && pv->t == XT_NUM) *prev_out = (int)pv->num;
                    xobj_free(tr);
                }
                return 1;
            }
            unsigned long long start = 0, count = 0;
            if (!pp_read_uint(&p, &start)) return 0;
            if (!pp_read_uint(&p, &count)) return 0;
            if (count > 10000000ULL) return 0;
            for (unsigned long long i = 0; i < count; i++) {
                unsigned long long eoff = 0, egen = 0;
                if (!pp_read_uint(&p, &eoff)) return 0;
                if (!pp_read_uint(&p, &egen)) return 0;
                pp_skip(&p);
                if (p.pos >= p.end) return 0;
                unsigned char typ = p.d[p.pos++];
                if (typ == 'n' && eoff > 0) {
                    xp_ent_add(doc, (int)(start + i), 1, (size_t)eoff, 0, 0);
                }
            }
        }
    }
    /* xref 流 */
    XObj* xs = parse_indirect_at(doc, off);
    if (!xs) return 0;
    if (xs->t != XT_STREAM) { xobj_free(xs); return 0; }
    const char* typ = xp_obj_name(doc, xobj_dict_get_raw(xs, "Type"));
    if (!typ || strcmp(typ, "XRef") != 0) { xobj_free(xs); return 0; }
    int W[3] = { 0, 0, 0 };
    XObj* wv = xobj_dict_get_raw(xs, "W");
    if (wv && wv->t == XT_REF) wv = xf_get(doc, wv->refnum);
    if (!wv || wv->t != XT_ARR || wv->alen < 3) { xobj_free(xs); return 0; }
    for (int i = 0; i < 3; i++) {
        XObj* it = wv->arr[i];
        if (it && it->t == XT_REF) it = xf_get(doc, it->refnum);
        if (it && it->t == XT_NUM) W[i] = (int)it->num;
    }
    if (W[0] < 0 || W[0] > 8 || W[1] < 0 || W[1] > 8 || W[2] < 0 || W[2] > 8 ||
        (W[0] + W[1] + W[2]) <= 0 || (W[0] + W[1] + W[2]) > 24) {
        xobj_free(xs);
        return 0;
    }
    int size = 0;
    xp_obj_int(doc, xobj_dict_get_raw(xs, "Size"), &size);
    int index_arr[64];
    int nidx = 0;
    XObj* iv = xobj_dict_get_raw(xs, "Index");
    if (iv && iv->t == XT_REF) iv = xf_get(doc, iv->refnum);
    if (iv && iv->t == XT_ARR) {
        for (int i = 0; i + 1 < iv->alen && nidx + 2 <= 64; i += 2) {
            XObj* a = iv->arr[i];
            XObj* b = iv->arr[i + 1];
            if (a && a->t == XT_REF) a = xf_get(doc, a->refnum);
            if (b && b->t == XT_REF) b = xf_get(doc, b->refnum);
            if (a && b && a->t == XT_NUM && b->t == XT_NUM) {
                index_arr[nidx++] = (int)a->num;
                index_arr[nidx++] = (int)b->num;
            }
        }
    }
    if (nidx == 0) { index_arr[0] = 0; index_arr[1] = size; nidx = 2; }
    read_ref_num(doc, xs, "Root", root_out);
    XObj* pv = xobj_dict_get_raw(xs, "Prev");
    if (pv && pv->t == XT_NUM) *prev_out = (int)pv->num;
    uint8_t* data = NULL;
    size_t dlen = 0;
    if (xp_stream_decode(doc, xs, &data, &dlen) != 0) { xobj_free(xs); return 0; }
    size_t rowlen = (size_t)(W[0] + W[1] + W[2]);
    if (rowlen == 0) { free(data); xobj_free(xs); return 0; }
    size_t pos = 0;
    for (int pi = 0; pi + 1 < nidx; pi += 2) {
        int start = index_arr[pi], count = index_arr[pi + 1];
        for (int i = 0; i < count && pos + rowlen <= dlen; i++) {
            unsigned long long fields[3] = { 0, 0, 0 };
            size_t rp = pos;
            for (int f = 0; f < 3; f++) {
                unsigned long long v = 0;
                for (int k = 0; k < W[f]; k++) v = (v << 8) | data[rp++];
                fields[f] = v;
            }
            pos += rowlen;
            int type = W[0] == 0 ? 1 : (int)fields[0];
            int num = start + i;
            if (type == 1 && fields[1] > 0 && fields[1] < doc->n) {
                xp_ent_add(doc, num, 1, (size_t)fields[1], 0, 0);
            } else if (type == 2 && fields[1] < 0x7FFFFFFFULL && fields[2] < 0x7FFFFFFFULL) {
                xp_ent_add(doc, num, 2, 0, (int)fields[1], (int)fields[2]);
            }
        }
    }
    free(data);
    xobj_free(xs);
    return 1;
}

static void scan_objects_fallback(XpDoc* doc) {
    const uint8_t* d = doc->d;
    size_t n = doc->n;
    doc->keep_latest = 1;
    for (size_t i = 0; i + 3 < n; i++) {
        if (!(d[i] >= '0' && d[i] <= '9')) continue;
        if (i > 0 && !pdf_delim(d[i - 1]) && d[i - 1] != '>') continue;
        size_t p = i;
        long long num = 0;
        while (p < n && d[p] >= '0' && d[p] <= '9') { num = num * 10 + (d[p] - '0'); p++; }
        if (p >= n || !pdf_ws(d[p])) continue;
        while (p < n && pdf_ws(d[p])) p++;
        if (!(p < n && d[p] >= '0' && d[p] <= '9')) continue;
        while (p < n && d[p] >= '0' && d[p] <= '9') p++;
        if (p >= n || !pdf_ws(d[p])) continue;
        while (p < n && pdf_ws(d[p])) p++;
        if (p + 3 <= n && memcmp(d + p, "obj", 3) == 0 && (p + 3 == n || pdf_delim(d[p + 3]))) {
            if (num > 0 && num < 100000000) xp_ent_add(doc, (int)num, 1, i, 0, 0);
            i = p + 2;
        }
    }
    /* 查找 /Root */
    if (doc->root_num <= 0) {
        for (size_t i = 0; i + 5 < n; i++) {
            if (memcmp(d + i, "/Root", 5) == 0) {
                size_t p = i + 5;
                while (p < n && pdf_ws(d[p])) p++;
                long long num = 0;
                int any = 0;
                while (p < n && d[p] >= '0' && d[p] <= '9') { num = num * 10 + (d[p] - '0'); p++; any = 1; }
                if (any && num > 0) doc->root_num = (int)num;
            }
        }
    }
}

static int xp_doc_open(XpDoc* doc, const uint8_t* data, size_t len, char* err, size_t ecap) {
    memset(doc, 0, sizeof(*doc));
    doc->d = data;
    doc->n = len;
    if (!data || len < 8 || memcmp(data, "%PDF", 4) != 0) {
        if (err && ecap) snprintf(err, ecap, "不是有效的 PDF 文件");
        return -1;
    }
    if (len > 16 && memcmp(data, "%PDF", 4) == 0) {
        /* 检测加密字典（仅提示，不阻止尝试解析） */
        for (size_t i = len > 4096 ? len - 4096 : 0; i + 8 < len; i++) {
            if (memcmp(data + i, "/Encrypt", 8) == 0) { doc->encrypted = 1; break; }
        }
    }
    /* 找 startxref */
    size_t startxref_off = 0;
    int found_start = 0;
    size_t min = len > 4096 ? len - 4096 : 0;
    if (len >= 9) {
        size_t i = len - 9;
        for (;;) {
            if (memcmp(data + i, "startxref", 9) == 0) {
                PP p;
                memset(&p, 0, sizeof(p));
                p.doc = doc;
                p.d = data;
                p.n = len;
                p.end = len;
                p.pos = i + 9;
                unsigned long long v = 0;
                if (pp_read_uint(&p, &v)) {
                    startxref_off = (size_t)v;
                    found_start = 1;
                    break;
                }
            }
            if (i == min) break;
            i--;
        }
    }
    int root = 0, prev = 0;
    if (found_start) {
        size_t off = startxref_off;
        for (int hop = 0; hop < 32 && off < len; hop++) {
            int nr = 0, np = 0;
            if (!parse_xref_at(doc, off, hop, &nr, &np)) break;
            if (nr > 0 && root == 0) root = nr;
            if (np <= 0 || (size_t)np == off) break;
            off = (size_t)np;
            prev = np;
            (void)prev;
        }
    }
    if (doc->nents == 0) {
        scan_objects_fallback(doc);
    } else if (root == 0) {
        doc->keep_latest = 0;
    }
    doc->root_num = root;
    xp_finalize_ents(doc);
    if (doc->root_num <= 0) {
        /* 通过扫描对象查找 Catalog */
        for (int i = 0; i < doc->nents; i++) {
            XObj* o = xf_get(doc, doc->ents[i].num);
            if (!o || (o->t != XT_DICT && o->t != XT_STREAM)) continue;
            const char* t = xp_obj_name(doc, xobj_dict_get_raw(o, "Type"));
            if (t && strcmp(t, "Catalog") == 0) { doc->root_num = doc->ents[i].num; break; }
        }
    }
    if (doc->root_num <= 0) {
        if (err && ecap) snprintf(err, ecap, "PDF 缺少 Catalog/根对象");
        return -1;
    }
    return 0;
}

static void xp_doc_close(XpDoc* doc) {
    if (!doc) return;
    for (int i = 0; i < doc->nents; i++) {
        if (doc->ents[i].obj) xobj_free(doc->ents[i].obj);
    }
    free(doc->ents);
    memset(doc, 0, sizeof(*doc));
}

/* ===================== 页面树 ===================== */
typedef struct {
    XObj* page;
    XObj* resources;
    double mb[4];
} PdfPage;

typedef struct {
    PdfPage* v;
    int n, cap;
} PdfPages;

static void pages_push(PdfPages* pp, PdfPage pg) {
    if (pp->n >= pp->cap) {
        int nc = pp->cap ? pp->cap * 2 : 16;
        PdfPage* nv = (PdfPage*)realloc(pp->v, (size_t)nc * sizeof(PdfPage));
        if (!nv) return;
        pp->v = nv;
        pp->cap = nc;
    }
    pp->v[pp->n++] = pg;
}

static int read_mb(XpDoc* doc, XObj* o, double mb[4]) {
    if (!o) return 0;
    if (o->t == XT_REF) o = xf_get(doc, o->refnum);
    if (!o || o->t != XT_ARR || o->alen < 4) return 0;
    for (int i = 0; i < 4; i++) {
        XObj* it = o->arr[i];
        if (it && it->t == XT_REF) it = xf_get(doc, it->refnum);
        if (!it || it->t != XT_NUM) return 0;
        mb[i] = it->num;
    }
    return 1;
}

static void collect_pages(XpDoc* doc, XObj* node, XObj* inh_res, const double* inh_mb, PdfPages* out, int depth) {
    if (!node || depth > 64 || out->n > 5000) return;
    if (node->t == XT_REF) node = xf_get(doc, node->refnum);
    if (!node || (node->t != XT_DICT && node->t != XT_STREAM)) return;
    const char* type = xp_obj_name(doc, xobj_dict_get_raw(node, "Type"));
    XObj* r = xobj_dict_get_raw(node, "Resources");
    if (r && r->t == XT_REF) r = xf_get(doc, r->refnum);
    if (!r) r = inh_res;
    double mb[4];
    int have_mb = read_mb(doc, xobj_dict_get_raw(node, "MediaBox"), mb);
    if (!have_mb && inh_mb) { memcpy(mb, inh_mb, sizeof(mb)); have_mb = 1; }
    if (!have_mb) { mb[0] = 0; mb[1] = 0; mb[2] = 612; mb[3] = 792; }
    XObj* kids = xobj_dict_get_raw(node, "Kids");
    if (kids && kids->t == XT_REF) kids = xf_get(doc, kids->refnum);
    if ((type && strcmp(type, "Pages") == 0) || (kids && kids->t == XT_ARR)) {
        if (kids && kids->t == XT_ARR) {
            for (int i = 0; i < kids->alen; i++) {
                XObj* k = kids->arr[i];
                if (k && k->t == XT_REF) k = xf_get(doc, k->refnum);
                collect_pages(doc, k, r, mb, out, depth + 1);
            }
        }
        return;
    }
    PdfPage pg;
    pg.page = node;
    pg.resources = r;
    memcpy(pg.mb, mb, sizeof(mb));
    pages_push(out, pg);
}

static int build_pages(XpDoc* doc, PdfPages* out, char* err, size_t ecap) {
    memset(out, 0, sizeof(*out));
    XObj* cat = xf_get(doc, doc->root_num);
    if (!cat) {
        if (err && ecap) snprintf(err, ecap, "无法解析 PDF 根对象");
        return -1;
    }
    XObj* pages = xobj_dict_get_raw(cat, "Pages");
    if (pages && pages->t == XT_REF) pages = xf_get(doc, pages->refnum);
    collect_pages(doc, pages, NULL, NULL, out, 0);
    return 0;
}

static void free_pages(PdfPages* pp) {
    free(pp->v);
    pp->v = NULL;
    pp->n = pp->cap = 0;
}

/* 读取一页内容流拼接字节 */
static uint8_t* page_content_bytes(XpDoc* doc, XObj* page, size_t* outlen) {
    if (outlen) *outlen = 0;
    XObj* c = xobj_dict_get_raw(page, "Contents");
    if (c && c->t == XT_REF) c = xf_get(doc, c->refnum);
    if (!c) return NULL;
    XzBuf b;
    xz_buf_init(&b);
    if (c->t == XT_STREAM) {
        uint8_t* data = NULL;
        size_t dlen = 0;
        if (xp_stream_decode(doc, c, &data, &dlen) == 0) {
            xz_buf_append(&b, data, dlen);
            free(data);
        }
    } else if (c->t == XT_ARR) {
        for (int i = 0; i < c->alen; i++) {
            XObj* it = c->arr[i];
            if (it && it->t == XT_REF) it = xf_get(doc, it->refnum);
            if (it && it->t == XT_STREAM) {
                uint8_t* data = NULL;
                size_t dlen = 0;
                if (xp_stream_decode(doc, it, &data, &dlen) == 0) {
                    xz_buf_append(&b, data, dlen);
                    xz_buf_putc(&b, '\n');
                    free(data);
                }
            }
        }
    }
    if (!b.p) return NULL;
    *outlen = b.len;
    return (uint8_t*)xz_buf_take(&b);
}

/* ===================== 内容流词法与字体 ===================== */
typedef struct VTok VTok;
struct VTok {
    int type; /* 0 数字, 1 字符串, 2 名字, 3 操作符, 4 数组 */
    double num;
    uint8_t* str;
    size_t slen;
    char* name;
    VTok** items;
    int n, cap;
};

static void vt_free(VTok* v) {
    if (!v) return;
    free(v->str);
    free(v->name);
    for (int i = 0; i < v->n; i++) { vt_free(v->items[i]); free(v->items[i]); }
    free(v->items);
    v->items = NULL;
    v->n = v->cap = 0;
}

typedef struct {
    const uint8_t* d;
    size_t n;
    size_t pos;
    int depth; /* 数组/内联字典嵌套深度，防止恶意深嵌套导致栈溢出 */
} CtP;

static void ct_skip_ws(CtP* p) {
    while (p->pos < p->n) {
        unsigned char c = p->d[p->pos];
        if (pdf_ws(c)) { p->pos++; continue; }
        if (c == '%') {
            while (p->pos < p->n && p->d[p->pos] != '\n' && p->d[p->pos] != '\r') p->pos++;
            continue;
        }
        break;
    }
}

static int ct_hexval(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void ct_skip_inline_image(CtP* p) {
    /* 查找 ID 标记 */
    while (p->pos + 2 < p->n) {
        if (p->d[p->pos] == 'I' && p->d[p->pos + 1] == 'D' &&
            (p->pos == 0 || pdf_ws(p->d[p->pos - 1])) && pdf_ws(p->d[p->pos + 2])) {
            p->pos += 3;
            if (p->pos < p->n) p->pos++;
            break;
        }
        p->pos++;
    }
    /* 查找 EI 标记（前有空白，后有空白/结尾） */
    while (p->pos + 2 < p->n) {
        if (p->d[p->pos] == 'E' && p->d[p->pos + 1] == 'I' &&
            pdf_ws(p->d[p->pos - 1]) &&
            (p->pos + 2 >= p->n || pdf_ws(p->d[p->pos + 2]))) {
            p->pos += 2;
            return;
        }
        p->pos++;
    }
    p->pos = p->n;
}

static int ct_next(CtP* p, VTok* out);

static VTok* ct_parse_array(CtP* p) {
    if (p->depth > 64) { p->pos = p->n; return NULL; }
    VTok* a = (VTok*)calloc(1, sizeof(VTok));
    if (!a) return NULL;
    a->type = 4;
    p->pos++; /* '[' */
    p->depth++;
    for (;;) {
        ct_skip_ws(p);
        if (p->pos >= p->n) break;
        if (p->d[p->pos] == ']') { p->pos++; break; }
        VTok* item = (VTok*)calloc(1, sizeof(VTok));
        if (!item) break;
        if (!ct_next(p, item)) { free(item); continue; }
        if (a->n >= a->cap) {
            int nc = a->cap ? a->cap * 2 : 4;
            VTok** ni = (VTok**)realloc(a->items, (size_t)nc * sizeof(VTok*));
            if (!ni) { vt_free(item); free(item); break; }
            a->items = ni;
            a->cap = nc;
        }
        a->items[a->n++] = item;
    }
    p->depth--;
    return a;
}

static int ct_next(CtP* p, VTok* out) {
    memset(out, 0, sizeof(*out));
    for (;;) {
        ct_skip_ws(p);
        if (p->pos >= p->n) return 0;
        unsigned char c = p->d[p->pos];
        if (c == '/') {
            p->pos++;
            XzBuf b;
            xz_buf_init(&b);
            while (p->pos < p->n) {
                unsigned char x = p->d[p->pos];
                if (pdf_delim(x)) break;
                if (x == '#' && p->pos + 2 < p->n) {
                    int h1 = ct_hexval(p->d[p->pos + 1]);
                    int h2 = ct_hexval(p->d[p->pos + 2]);
                    if (h1 >= 0 && h2 >= 0) {
                        xz_buf_putc(&b, (char)(h1 * 16 + h2));
                        p->pos += 3;
                        continue;
                    }
                }
                xz_buf_putc(&b, (char)x);
                p->pos++;
            }
            out->type = 2;
            out->name = xz_buf_take(&b);
            return 1;
        }
        if (c == '(') {
            p->pos++;
            XzBuf b;
            xz_buf_init(&b);
            int depth = 1;
            while (p->pos < p->n) {
                unsigned char x = p->d[p->pos++];
                if (x == '(') { depth++; xz_buf_putc(&b, (char)x); continue; }
                if (x == ')') { depth--; if (depth == 0) break; xz_buf_putc(&b, (char)x); continue; }
                if (x == '\\') {
                    if (p->pos >= p->n) break;
                    unsigned char e = p->d[p->pos++];
                    switch (e) {
                    case 'n': xz_buf_putc(&b, '\n'); break;
                    case 'r': xz_buf_putc(&b, '\r'); break;
                    case 't': xz_buf_putc(&b, '\t'); break;
                    case 'b': xz_buf_putc(&b, '\b'); break;
                    case 'f': xz_buf_putc(&b, '\f'); break;
                    case '(': xz_buf_putc(&b, '('); break;
                    case ')': xz_buf_putc(&b, ')'); break;
                    case '\\': xz_buf_putc(&b, '\\'); break;
                    case '\r': if (p->pos < p->n && p->d[p->pos] == '\n') p->pos++; break;
                    case '\n': break;
                    default:
                        if (e >= '0' && e <= '7') {
                            int v = e - '0';
                            for (int k = 0; k < 2 && p->pos < p->n; k++) {
                                unsigned char dg = p->d[p->pos];
                                if (dg < '0' || dg > '7') break;
                                v = v * 8 + (dg - '0');
                                p->pos++;
                            }
                            xz_buf_putc(&b, (char)(v & 0xFF));
                        } else xz_buf_putc(&b, (char)e);
                        break;
                    }
                    continue;
                }
                xz_buf_putc(&b, (char)x);
            }
            out->type = 1;
            out->slen = b.len;
            out->str = (uint8_t*)xz_buf_take(&b);
            return 1;
        }
        if (c == '<') {
            if (p->pos + 1 < p->n && p->d[p->pos + 1] == '<') {
                /* 跳过内联字典 */
                p->pos += 2;
                int depth = 1;
                if (p->depth > 64) { p->pos = p->n; continue; }
                p->depth++;
                while (p->pos < p->n && depth > 0) {
                    ct_skip_ws(p);
                    if (p->pos >= p->n) break;
                    if (p->d[p->pos] == '<' && p->pos + 1 < p->n && p->d[p->pos + 1] == '<') { depth++; p->pos += 2; continue; }
                    if (p->d[p->pos] == '>' && p->pos + 1 < p->n && p->d[p->pos + 1] == '>') { depth--; p->pos += 2; continue; }
                    VTok tmp;
                    if (!ct_next(p, &tmp)) {
                        if (p->pos < p->n) p->pos++;
                        continue;
                    }
                    vt_free(&tmp);
                }
                p->depth--;
                continue;
            }
            p->pos++;
            XzBuf b;
            xz_buf_init(&b);
            int half = -1;
            while (p->pos < p->n) {
                unsigned char x = p->d[p->pos++];
                if (x == '>') break;
                int h = ct_hexval(x);
                if (h < 0) continue;
                if (half < 0) half = h;
                else { xz_buf_putc(&b, (char)((half << 4) | h)); half = -1; }
            }
            if (half >= 0) xz_buf_putc(&b, (char)(half << 4));
            out->type = 1;
            out->slen = b.len;
            out->str = (uint8_t*)xz_buf_take(&b);
            return 1;
        }
        if (c == '[') {
            VTok* arr = ct_parse_array(p);
            if (!arr) return 0;
            *out = *arr;
            free(arr);
            return 1;
        }
        if (c == ']' || c == '>' || c == ')' || c == '{' || c == '}') {
            p->pos++;
            continue;
        }
        if (c == '+' || c == '-' || c == '.' || (c >= '0' && c <= '9')) {
            size_t s = p->pos;
            while (p->pos < p->n && !pdf_delim(p->d[p->pos])) p->pos++;
            char tmp[64];
            size_t l = p->pos - s;
            if (l >= sizeof(tmp)) l = sizeof(tmp) - 1;
            memcpy(tmp, p->d + s, l);
            tmp[l] = 0;
            out->type = 0;
            out->num = strtod(tmp, NULL);
            return 1;
        }
        /* 操作符/关键字 */
        size_t s = p->pos;
        while (p->pos < p->n && !pdf_delim(p->d[p->pos])) p->pos++;
        if (p->pos == s) { p->pos++; continue; }
        size_t l = p->pos - s;
        if (l == 2 && memcmp(p->d + s, "BI", 2) == 0) {
            ct_skip_inline_image(p);
            continue;
        }
        out->type = 3;
        out->name = xz_strndup((const char*)p->d + s, l);
        return 1;
    }
}

/* ---------------- ToUnicode CMap ---------------- */
typedef struct {
    uint32_t key;
    char* val;
} UMapSlot;

typedef struct {
    UMapSlot* tab;
    int cap, used;
} UMap;

static void umap_init(UMap* m) { m->tab = NULL; m->cap = 0; m->used = 0; }
static void umap_free(UMap* m) {
    if (m->tab) {
        for (int i = 0; i < m->cap; i++) free(m->tab[i].val);
        free(m->tab);
    }
    m->tab = NULL;
    m->cap = m->used = 0;
}

static void umap_grow(UMap* m) {
    int ncap = m->cap ? m->cap * 2 : 256;
    UMapSlot* nt = (UMapSlot*)calloc((size_t)ncap, sizeof(UMapSlot));
    if (!nt) return;
    for (int i = 0; i < m->cap; i++) {
        if (!m->tab[i].val) continue;
        uint32_t k = m->tab[i].key;
        int h = (int)((k * 2654435761u) & (uint32_t)(ncap - 1));
        while (nt[h].val) h = (h + 1) & (ncap - 1);
        nt[h] = m->tab[i];
    }
    free(m->tab);
    m->tab = nt;
    m->cap = ncap;
}

static void umap_put(UMap* m, uint32_t key, char* val) {
    if (!val) return;
    if (m->cap == 0 || (m->used + 1) * 10 >= m->cap * 7) umap_grow(m);
    if (!m->tab) { free(val); return; }
    int h = (int)((key * 2654435761u) & (uint32_t)(m->cap - 1));
    for (int i = 0; i < m->cap; i++) {
        int idx = (h + i) & (m->cap - 1);
        if (!m->tab[idx].val) {
            m->tab[idx].key = key;
            m->tab[idx].val = val;
            m->used++;
            return;
        }
        if (m->tab[idx].key == key) {
            free(m->tab[idx].val);
            m->tab[idx].val = val;
            return;
        }
    }
    free(val);
}

static const char* umap_get(const UMap* m, uint32_t key) {
    if (!m->tab || m->cap == 0) return NULL;
    int h = (int)((key * 2654435761u) & (uint32_t)(m->cap - 1));
    for (int i = 0; i < m->cap; i++) {
        int idx = (h + i) & (m->cap - 1);
        if (!m->tab[idx].val) return NULL;
        if (m->tab[idx].key == key) return m->tab[idx].val;
    }
    return NULL;
}

typedef struct {
    const uint8_t* d;
    size_t n, pos;
} CmP;

/* kind: 0=word, 1=hex(结果在 buf), 2='[', 3=']', -1=eof */
static int cm_next(CmP* p, int* kind, XzBuf* hex, char* word, size_t wcap) {
    for (;;) {
        while (p->pos < p->n && pdf_ws(p->d[p->pos])) p->pos++;
        if (p->pos >= p->n) { *kind = -1; return 0; }
        if (p->d[p->pos] == '%') {
            while (p->pos < p->n && p->d[p->pos] != '\n' && p->d[p->pos] != '\r') p->pos++;
            continue;
        }
        break;
    }
    unsigned char c = p->d[p->pos];
    if (c == '[') { p->pos++; *kind = 2; return 1; }
    if (c == ']') { p->pos++; *kind = 3; return 1; }
    if (c == '<') {
        p->pos++;
        XzBuf b;
        xz_buf_init(&b);
        int half = -1;
        while (p->pos < p->n) {
            unsigned char x = p->d[p->pos++];
            if (x == '>') break;
            int h = ct_hexval(x);
            if (h < 0) continue;
            if (half < 0) half = h;
            else { xz_buf_putc(&b, (char)((half << 4) | h)); half = -1; }
        }
        if (half >= 0) xz_buf_putc(&b, (char)(half << 4));
        if (hex) {
            if (hex->p) xz_buf_free(hex);
            *hex = b;
        } else xz_buf_free(&b);
        *kind = 1;
        return 1;
    }
    if (c == '(') {
        /* CMap 中的字符串/注释忽略，跳过平衡括号 */
        int depth = 1;
        p->pos++;
        while (p->pos < p->n && depth > 0) {
            unsigned char x = p->d[p->pos++];
            if (x == '\\' && p->pos < p->n) { p->pos++; continue; }
            if (x == '(') depth++;
            else if (x == ')') depth--;
        }
        *kind = 4;
        return 1;
    }
    size_t s = p->pos;
    while (p->pos < p->n) {
        unsigned char x = p->d[p->pos];
        if (pdf_ws(x) || x == '<' || x == '>' || x == '[' || x == ']' || x == '(' || x == ')' || x == '/' || x == '%') break;
        p->pos++;
    }
    if (p->pos == s) { p->pos++; *kind = 4; return 1; }
    size_t l = p->pos - s;
    if (word && wcap) {
        if (l >= wcap) l = wcap - 1;
        memcpy(word, p->d + s, l);
        word[l] = 0;
    }
    *kind = 0;
    return 1;
}

static uint32_t bytes_to_u32(const uint8_t* b, size_t n) {
    uint32_t v = 0;
    size_t lim = n > 4 ? 4 : n;
    for (size_t i = 0; i < lim; i++) v = (v << 8) | b[i];
    return v;
}

static char* utf16be_to_utf8(const uint8_t* b, size_t n) {
    XzBuf out;
    xz_buf_init(&out);
    size_t i = 0;
    while (i + 1 < n) {
        uint32_t u = ((uint32_t)b[i] << 8) | b[i + 1];
        i += 2;
        if (u >= 0xD800 && u <= 0xDBFF && i + 1 < n) {
            uint32_t lo = ((uint32_t)b[i] << 8) | b[i + 1];
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                i += 2;
            }
        }
        if (u != 0) xz_utf8_append_cp(&out, u);
    }
    if (n == 1) xz_utf8_append_cp(&out, b[0]);
    return xz_buf_take(&out);
}

static void increment_utf16be(uint8_t* b, size_t n) {
    if (n == 0) return;
    if (n % 2 == 0) {
        for (size_t i = n; i >= 2; i -= 2) {
            unsigned v = ((unsigned)b[i - 2] << 8) | b[i - 1];
            v++;
            b[i - 2] = (uint8_t)((v >> 8) & 0xFF);
            b[i - 1] = (uint8_t)(v & 0xFF);
            if (v <= 0xFFFF) break;
        }
    } else {
        for (size_t i = n; i > 0; i--) {
            if (++b[i - 1] != 0) break;
        }
    }
}

typedef struct {
    char* resname;
    int is_type0;
    int code_len;
    int has_tounicode;
    double missing_width;
    int first_char, nwidths;
    double* widths;
    double dw;
    struct { int cid; double w; }* cw;
    int ncw, capcw;
    UMap umap;
} PdfFont;

static void font_free(PdfFont* f) {
    if (!f) return;
    free(f->resname);
    free(f->widths);
    free(f->cw);
    umap_free(&f->umap);
}

static void cmap_parse(PdfFont* f, const uint8_t* data, size_t len) {
    CmP p;
    p.d = data;
    p.n = len;
    p.pos = 0;
    char word[128];
    XzBuf a, b, c;
    xz_buf_init(&a); xz_buf_init(&b); xz_buf_init(&c);
    int kind = 0;
    int code_len_set = 0;
    while (cm_next(&p, &kind, &a, word, sizeof(word))) {
        if (kind != 0) continue;
        if (strcmp(word, "begincodespacerange") == 0) {
            for (;;) {
                if (!cm_next(&p, &kind, &a, word, sizeof(word))) break;
                if (kind == 0 && strcmp(word, "endcodespacerange") == 0) break;
                if (kind != 1) continue;
                size_t l1 = a.len;
                if (!cm_next(&p, &kind, &b, word, sizeof(word))) break;
                if (kind == 1 && l1 >= 1 && l1 <= 4 && !code_len_set) {
                    f->code_len = (int)l1;
                    code_len_set = 1;
                }
            }
        } else if (strcmp(word, "beginbfchar") == 0) {
            for (;;) {
                if (!cm_next(&p, &kind, &a, word, sizeof(word))) break;
                if (kind == 0 && strcmp(word, "endbfchar") == 0) break;
                if (kind != 1) continue;
                uint32_t code = bytes_to_u32((const uint8_t*)a.p, a.len);
                if (!cm_next(&p, &kind, &b, word, sizeof(word))) break;
                if (kind == 0 && strcmp(word, "endbfchar") == 0) break;
                if (kind != 1) continue;
                umap_put(&f->umap, code, utf16be_to_utf8((const uint8_t*)b.p, b.len));
            }
        } else if (strcmp(word, "beginbfrange") == 0) {
            for (;;) {
                if (!cm_next(&p, &kind, &a, word, sizeof(word))) break;
                if (kind == 0 && strcmp(word, "endbfrange") == 0) break;
                if (kind != 1) continue;
                uint32_t lo = bytes_to_u32((const uint8_t*)a.p, a.len);
                if (!cm_next(&p, &kind, &b, word, sizeof(word))) break;
                if (kind == 0 && strcmp(word, "endbfrange") == 0) break;
                if (kind != 1) continue;
                uint32_t hi = bytes_to_u32((const uint8_t*)b.p, b.len);
                if (!cm_next(&p, &kind, &c, word, sizeof(word))) break;
                if (hi < lo || hi - lo > 65535) {
                    if (kind == 2) {
                        int depth = 1;
                        while (depth > 0 && cm_next(&p, &kind, &c, word, sizeof(word))) {
                            if (kind == 2) depth++;
                            else if (kind == 3) depth--;
                        }
                    }
                    continue;
                }
                if (kind == 1) {
                    uint8_t tmp[16];
                    size_t n = c.len < sizeof(tmp) ? c.len : sizeof(tmp);
                    memcpy(tmp, c.p, n);
                    for (uint32_t code = lo; code <= hi; code++) {
                        umap_put(&f->umap, code, utf16be_to_utf8(tmp, n));
                        if (code != hi) increment_utf16be(tmp, n);
                    }
                } else if (kind == 2) {
                    uint32_t code = lo;
                    for (;;) {
                        int k2 = 0;
                        if (!cm_next(&p, &k2, &c, word, sizeof(word))) break;
                        if (k2 == 3) break;
                        if (k2 == 1) {
                            umap_put(&f->umap, code, utf16be_to_utf8((const uint8_t*)c.p, c.len));
                            code++;
                        }
                    }
                }
            }
        }
    }
    xz_buf_free(&a); xz_buf_free(&b); xz_buf_free(&c);
}

typedef struct {
    PdfFont* v;
    int n, cap;
} PdfFonts;

static void fonts_free(PdfFonts* fs) {
    if (!fs) return;
    for (int i = 0; i < fs->n; i++) font_free(&fs->v[i]);
    free(fs->v);
    fs->v = NULL;
    fs->n = fs->cap = 0;
}

static PdfFont* fonts_find(PdfFonts* fs, const char* name) {
    if (!name) return NULL;
    for (int i = 0; i < fs->n; i++) {
        if (fs->v[i].resname && strcmp(fs->v[i].resname, name) == 0) return &fs->v[i];
    }
    return NULL;
}

static void font_add_cw(PdfFont* f, int cid, double w) {
    if (f->ncw >= f->capcw) {
        int nc = f->capcw ? f->capcw * 2 : 32;
        void* np = realloc(f->cw, (size_t)nc * sizeof(*f->cw));
        if (!np) return;
        f->cw = np;
        f->capcw = nc;
    }
    f->cw[f->ncw].cid = cid;
    f->cw[f->ncw].w = w;
    f->ncw++;
}

static void font_load(XpDoc* doc, PdfFont* f, const char* resname, XObj* fdict) {
    memset(f, 0, sizeof(*f));
    f->resname = xz_strdup(resname);
    umap_init(&f->umap);
    f->missing_width = 500;
    f->code_len = 1;
    f->dw = 1000;
    if (!fdict || (fdict->t != XT_DICT && fdict->t != XT_STREAM)) return;
    const char* subtype = xp_obj_name(doc, xobj_dict_get_raw(fdict, "Subtype"));
    if (subtype && strcmp(subtype, "Type0") == 0) { f->is_type0 = 1; f->code_len = 2; }
    if (f->is_type0) {
        XObj* desc = xobj_dict_get_raw(fdict, "DescendantFonts");
        if (desc && desc->t == XT_REF) desc = xf_get(doc, desc->refnum);
        if (desc && desc->t == XT_ARR && desc->alen > 0) {
            XObj* cf = desc->arr[0];
            if (cf && cf->t == XT_REF) cf = xf_get(doc, cf->refnum);
            if (cf && (cf->t == XT_DICT || cf->t == XT_STREAM)) {
                double dv = 1000;
                XObj* dwn = xobj_dict_get_raw(cf, "DW");
                if (dwn && dwn->t == XT_REF) dwn = xf_get(doc, dwn->refnum);
                if (dwn && dwn->t == XT_NUM) dv = dwn->num;
                f->dw = dv;
                XObj* wv = xobj_dict_get_raw(cf, "W");
                if (wv && wv->t == XT_REF) wv = xf_get(doc, wv->refnum);
                if (wv && wv->t == XT_ARR) {
                    int i = 0;
                    while (i < wv->alen) {
                        XObj* a = wv->arr[i++];
                        if (a && a->t == XT_REF) a = xf_get(doc, a->refnum);
                        if (!a || a->t != XT_NUM) continue;
                        int c1 = (int)a->num;
                        if (i >= wv->alen) break;
                        XObj* b = wv->arr[i++];
                        if (b && b->t == XT_REF) b = xf_get(doc, b->refnum);
                        if (!b) continue;
                        if (b->t == XT_ARR) {
                            for (int k = 0; k < b->alen; k++) {
                                XObj* wv2 = b->arr[k];
                                if (wv2 && wv2->t == XT_REF) wv2 = xf_get(doc, wv2->refnum);
                                if (wv2 && wv2->t == XT_NUM) font_add_cw(f, c1 + k, wv2->num);
                            }
                        } else if (b->t == XT_NUM) {
                            if (i >= wv->alen) break;
                            XObj* c = wv->arr[i++];
                            if (c && c->t == XT_REF) c = xf_get(doc, c->refnum);
                            if (c && c->t == XT_NUM) {
                                int c2 = (int)b->num;
                                for (int cc = c1; cc <= c2 && cc - c1 < 65536; cc++) font_add_cw(f, cc, c->num);
                            }
                        }
                    }
                }
            }
        }
    } else {
        XObj* fc = xobj_dict_get_raw(fdict, "FirstChar");
        if (fc && fc->t == XT_REF) fc = xf_get(doc, fc->refnum);
        if (fc && fc->t == XT_NUM) f->first_char = (int)fc->num;
        XObj* widths = xobj_dict_get_raw(fdict, "Widths");
        if (widths && widths->t == XT_REF) widths = xf_get(doc, widths->refnum);
        if (widths && widths->t == XT_ARR) {
            f->nwidths = widths->alen;
            f->widths = (double*)calloc((size_t)(f->nwidths > 0 ? f->nwidths : 1), sizeof(double));
            if (f->widths) {
                for (int i = 0; i < f->nwidths; i++) {
                    XObj* wv = widths->arr[i];
                    if (wv && wv->t == XT_REF) wv = xf_get(doc, wv->refnum);
                    if (wv && wv->t == XT_NUM) f->widths[i] = wv->num;
                }
            }
        }
    }
    XObj* tu = xobj_dict_get_raw(fdict, "ToUnicode");
    if (tu && tu->t == XT_REF) tu = xf_get(doc, tu->refnum);
    if (tu && tu->t == XT_STREAM) {
        uint8_t* data = NULL;
        size_t dlen = 0;
        if (xp_stream_decode(doc, tu, &data, &dlen) == 0) {
            f->has_tounicode = 1;
            cmap_parse(f, data, dlen);
            free(data);
        }
    }
}

static void fonts_load(XpDoc* doc, XObj* resources, PdfFonts* fs) {
    memset(fs, 0, sizeof(*fs));
    if (!resources) return;
    XObj* fd = xobj_dict_get_raw(resources, "Font");
    if (fd && fd->t == XT_REF) fd = xf_get(doc, fd->refnum);
    if (!fd || (fd->t != XT_DICT && fd->t != XT_STREAM)) return;
    for (int i = 0; i < fd->dlen; i++) {
        XObj* v = fd->vals[i];
        if (v && v->t == XT_REF) v = xf_get(doc, v->refnum);
        if (fs->n >= fs->cap) {
            int nc = fs->cap ? fs->cap * 2 : 8;
            PdfFont* nv = (PdfFont*)realloc(fs->v, (size_t)nc * sizeof(PdfFont));
            if (!nv) break;
            fs->v = nv;
            fs->cap = nc;
        }
        font_load(doc, &fs->v[fs->n], fd->keys[i], v);
        fs->n++;
    }
}

static double font_width(PdfFont* f, int code) {
    if (!f) return 500;
    if (f->is_type0) {
        for (int i = 0; i < f->ncw; i++) {
            if (f->cw[i].cid == code) return f->cw[i].w;
        }
        return f->dw;
    }
    if (f->widths && (long long)code >= (long long)f->first_char &&
        (long long)code < (long long)f->first_char + (long long)f->nwidths) {
        double w = f->widths[(size_t)((long long)code - (long long)f->first_char)];
        if (w > 0) return w;
    }
    return f->missing_width;
}

static uint32_t simple_char_to_cp(int b) {
    static const uint32_t cp1252[32] = {
        0x20AC,0,0x201A,0x0192,0x201E,0x2026,0x2020,0x2021,
        0x02C6,0x2030,0x0160,0x2039,0x0152,0,0x017D,0,
        0,0x2018,0x2019,0x201C,0x201D,0x2022,0x2013,0x2014,
        0x02DC,0x2122,0x0161,0x203A,0x0153,0,0x017E,0x0178
    };
    if (b >= 0x80 && b <= 0x9F) return cp1252[b - 0x80];
    if (b >= 0xA0) return (uint32_t)b;
    if (b >= 0x20) return (uint32_t)b;
    return 0;
}

/* ---------------- 文本运行收集 ---------------- */
typedef struct {
    double x, y, x_end, size;
    char* text;
} TxtRun;

typedef struct {
    TxtRun* v;
    int n, cap;
} RunList;

static void runs_push(RunList* rl, double x, double y, double x_end, double size, XzBuf* text) {
    if (!text || text->len == 0) { if (text) { xz_buf_free(text); } return; }
    if (rl->n >= rl->cap) {
        int nc = rl->cap ? rl->cap * 2 : 32;
        TxtRun* nv = (TxtRun*)realloc(rl->v, (size_t)nc * sizeof(TxtRun));
        if (!nv) { xz_buf_free(text); return; }
        rl->v = nv;
        rl->cap = nc;
    }
    TxtRun* r = &rl->v[rl->n];
    r->x = x;
    r->y = y;
    r->x_end = x_end;
    r->size = size > 0 ? size : 10;
    r->text = xz_buf_take(text);
    rl->n++;
}

typedef struct {
    XpDoc* doc;
    PdfFonts* fonts;
    RunList* runs;
    double tm[6], tlm[6];
    double leading;
    double font_size;
    PdfFont* cur_font;
} TcState;

static void tm_translate(TcState* st, double tx, double ty) {
    double e = tx * st->tlm[0] + ty * st->tlm[2] + st->tlm[4];
    double f = tx * st->tlm[1] + ty * st->tlm[3] + st->tlm[5];
    st->tlm[4] = e;
    st->tlm[5] = f;
    memcpy(st->tm, st->tlm, sizeof(st->tm));
}

static void show_string(TcState* st, const uint8_t* s, size_t len, XzBuf* out, double* xoff) {
    if (!st->cur_font) {
        double fs = st->font_size > 0 ? st->font_size : 10;
        for (size_t i = 0; i < len; i++) {
            uint32_t cp = simple_char_to_cp(s[i]);
            if (cp) xz_utf8_append_cp(out, cp);
            *xoff += 500.0 / 1000.0 * fs;
        }
        return;
    }
    PdfFont* f = st->cur_font;
    double fs = st->font_size;
    if (fs == 0) fs = 10;
    if (f->has_tounicode) {
        int cl = f->code_len >= 1 && f->code_len <= 2 ? f->code_len : 2;
        for (size_t i = 0; i + (size_t)cl <= len; i += (size_t)cl) {
            uint32_t code = 0;
            for (int k = 0; k < cl; k++) code = (code << 8) | s[i + k];
            const char* u = umap_get(&f->umap, code);
            if (u) xz_buf_puts(out, u);
            *xoff += font_width(f, (int)code) / 1000.0 * fs;
        }
    } else if (f->is_type0) {
        for (size_t i = 0; i + 2 <= len; i += 2) {
            uint32_t code = ((uint32_t)s[i] << 8) | s[i + 1];
            *xoff += font_width(f, (int)code) / 1000.0 * fs;
        }
    } else {
        for (size_t i = 0; i < len; i++) {
            int b = s[i];
            uint32_t cp = simple_char_to_cp(b);
            if (cp) xz_utf8_append_cp(out, cp);
            *xoff += font_width(f, b) / 1000.0 * fs;
        }
    }
}

static void process_content(XpDoc* doc, const uint8_t* data, size_t len, XObj* resources,
                            RunList* runs, int depth);

static void handle_xobject_do(TcState* st, XObj* resources, const char* name, RunList* runs, int depth) {
    if (!resources || !name || depth > 4) return;
    XObj* xo = xobj_dict_get_raw(resources, "XObject");
    if (xo && xo->t == XT_REF) xo = xf_get(st->doc, xo->refnum);
    if (!xo || (xo->t != XT_DICT && xo->t != XT_STREAM)) return;
    XObj* obj = xobj_dict_get_raw(xo, name);
    if (obj && obj->t == XT_REF) obj = xf_get(st->doc, obj->refnum);
    if (!obj || obj->t != XT_STREAM) return;
    const char* subtype = xp_obj_name(st->doc, xobj_dict_get_raw(obj, "Subtype"));
    if (!subtype || strcmp(subtype, "Form") != 0) return;
    uint8_t* buf = NULL;
    size_t blen = 0;
    if (xp_stream_decode(st->doc, obj, &buf, &blen) != 0) return;
    XObj* subres = xobj_dict_get_raw(obj, "Resources");
    if (subres && subres->t == XT_REF) subres = xf_get(st->doc, subres->refnum);
    process_content(st->doc, buf, blen, subres ? subres : resources, runs, depth + 1);
    free(buf);
}

static void process_content(XpDoc* doc, const uint8_t* data, size_t len, XObj* resources,
                            RunList* runs, int depth) {
    TcState st;
    memset(&st, 0, sizeof(st));
    st.doc = doc;
    st.runs = runs;
    st.tm[0] = st.tm[3] = 1;
    st.tlm[0] = st.tlm[3] = 1;
    st.font_size = 12;
    PdfFonts fonts;
    fonts_load(doc, resources, &fonts);
    st.fonts = &fonts;
    CtP cp;
    memset(&cp, 0, sizeof(cp));
    cp.d = data;
    cp.n = len;
    cp.pos = 0;
    VTok* stack[64];
    int sn = 0;
    for (int i = 0; i < 64; i++) stack[i] = NULL;
    VTok tok;
    while (ct_next(&cp, &tok)) {
        if (tok.type != 3) {
            if (sn < 64) {
                VTok* cpv = (VTok*)malloc(sizeof(VTok));
                if (cpv) {
                    *cpv = tok;
                    stack[sn++] = cpv;
                } else {
                    vt_free(&tok);
                }
            } else {
                vt_free(&tok);
            }
            continue;
        }
        const char* op = tok.name ? tok.name : "";
        if (strcmp(op, "BT") == 0) {
            st.tm[0] = st.tm[3] = 1; st.tm[1] = st.tm[2] = st.tm[4] = st.tm[5] = 0;
            memcpy(st.tlm, st.tm, sizeof(st.tm));
        } else if (strcmp(op, "Tf") == 0) {
            if (sn >= 2 && stack[sn - 2]->type == 2 && stack[sn - 1]->type == 0) {
                st.cur_font = fonts_find(&fonts, stack[sn - 2]->name);
                st.font_size = stack[sn - 1]->num;
            }
        } else if (strcmp(op, "Tm") == 0) {
            if (sn >= 6) {
                for (int k = 0; k < 6; k++) st.tm[k] = stack[sn - 6 + k]->num;
                memcpy(st.tlm, st.tm, sizeof(st.tm));
            }
        } else if (strcmp(op, "Td") == 0 || strcmp(op, "TD") == 0) {
            if (sn >= 2) {
                double tx = stack[sn - 2]->num, ty = stack[sn - 1]->num;
                if (strcmp(op, "TD") == 0) st.leading = -ty;
                tm_translate(&st, tx, ty);
            }
        } else if (strcmp(op, "T*") == 0) {
            tm_translate(&st, 0, -st.leading);
        } else if (strcmp(op, "TL") == 0) {
            if (sn >= 1) st.leading = stack[sn - 1]->num;
        } else if (strcmp(op, "Tj") == 0 || strcmp(op, "'") == 0) {
            if (strcmp(op, "'") == 0) tm_translate(&st, 0, -st.leading);
            if (sn >= 1 && stack[sn - 1]->type == 1) {
                VTok* sv = stack[sn - 1];
                XzBuf out;
                xz_buf_init(&out);
                double xoff = 0;
                double sx = st.tm[4], sy = st.tm[5];
                double scale = sqrt(st.tm[2] * st.tm[2] + st.tm[3] * st.tm[3]);
                show_string(&st, sv->str, sv->slen, &out, &xoff);
                double xscale = st.tm[0] != 0 ? fabs(st.tm[0]) : 1.0;
                runs_push(runs, sx, sy, sx + xoff * xscale, fabs(st.font_size) * (scale > 0 ? scale : 1),
                          &out);
                st.tm[4] += xoff * st.tm[0];
                st.tm[5] += xoff * st.tm[1];
            }
        } else if (strcmp(op, "\"") == 0) {
            if (sn >= 3 && stack[sn - 1]->type == 1) {
                tm_translate(&st, 0, -st.leading);
                VTok* sv = stack[sn - 1];
                XzBuf out;
                xz_buf_init(&out);
                double xoff = 0;
                double sx = st.tm[4], sy = st.tm[5];
                double scale = sqrt(st.tm[2] * st.tm[2] + st.tm[3] * st.tm[3]);
                show_string(&st, sv->str, sv->slen, &out, &xoff);
                double xscale = st.tm[0] != 0 ? fabs(st.tm[0]) : 1.0;
                runs_push(runs, sx, sy, sx + xoff * xscale, fabs(st.font_size) * (scale > 0 ? scale : 1), &out);
                st.tm[4] += xoff * st.tm[0];
                st.tm[5] += xoff * st.tm[1];
            }
        } else if (strcmp(op, "TJ") == 0) {
            if (sn >= 1 && stack[sn - 1]->type == 4) {
                VTok* arr = stack[sn - 1];
                XzBuf out;
                xz_buf_init(&out);
                double xoff = 0;
                double sx = st.tm[4], sy = st.tm[5];
                double fs = st.font_size != 0 ? st.font_size : 10;
                for (int k = 0; k < arr->n; k++) {
                    VTok* it = arr->items[k];
                    if (it->type == 0) {
                        double adj = -it->num / 1000.0 * fs;
                        if (it->num < -180 && out.len > 0 && out.p[out.len - 1] != ' ') xz_buf_putc(&out, ' ');
                        xoff += adj;
                    } else if (it->type == 1) {
                        show_string(&st, it->str, it->slen, &out, &xoff);
                    }
                }
                double scale = sqrt(st.tm[2] * st.tm[2] + st.tm[3] * st.tm[3]);
                double xscale = st.tm[0] != 0 ? fabs(st.tm[0]) : 1.0;
                runs_push(runs, sx, sy, sx + xoff * xscale, fabs(st.font_size) * (scale > 0 ? scale : 1), &out);
                st.tm[4] += xoff * st.tm[0];
                st.tm[5] += xoff * st.tm[1];
            }
        } else if (strcmp(op, "Do") == 0) {
            if (sn >= 1 && stack[sn - 1]->type == 2) {
                handle_xobject_do(&st, resources, stack[sn - 1]->name, runs, depth);
            }
        }
        for (int k = 0; k < sn; k++) {
            if (stack[k]) { vt_free(stack[k]); free(stack[k]); stack[k] = NULL; }
        }
        sn = 0;
        vt_free(&tok);
    }
    for (int k = 0; k < sn; k++) {
        if (stack[k]) { vt_free(stack[k]); free(stack[k]); }
    }
    fonts_free(&fonts);
}

static int run_cmp(const void* a, const void* b) {
    const TxtRun* x = (const TxtRun*)a;
    const TxtRun* y = (const TxtRun*)b;
    if (y->y > x->y + 0.01) return 1;
    if (y->y < x->y - 0.01) return -1;
    if (x->x < y->x) return -1;
    if (x->x > y->x) return 1;
    return 0;
}

/* 将文本运行按行组装为页面文本 */
static char* assemble_page_text(RunList* rl) {
    XzBuf out;
    xz_buf_init(&out);
    if (rl->n <= 0) return xz_buf_take(&out);
    qsort(rl->v, (size_t)rl->n, sizeof(TxtRun), run_cmp);
    XzBuf line;
    xz_buf_init(&line);
    int have_line = 0;
    double line_y = 0, line_size = 10, line_end = 0;
    for (int i = 0; i < rl->n; i++) {
        TxtRun* r = &rl->v[i];
        double tol = line_size > r->size ? line_size : r->size;
        if (tol < 4) tol = 4;
        if (!have_line || fabs(r->y - line_y) > tol * 0.35 + 2.0) {
            if (have_line && line.len > 0) {
                while (line.len > 0 && (line.p[line.len - 1] == ' ' || line.p[line.len - 1] == '\t')) line.len--;
                xz_buf_append(&out, line.p ? line.p : "", line.len);
                xz_buf_putc(&out, '\n');
            }
            line.len = 0;
            if (line.p) line.p[0] = 0;
            have_line = 1;
            line_y = r->y;
            line_size = r->size;
            line_end = r->x;
        } else {
            double gap = r->x - line_end;
            if (gap > 0.25 * (line_size > r->size ? line_size : r->size) && line.len > 0 &&
                line.p[line.len - 1] != ' ') {
                xz_buf_putc(&line, ' ');
            }
        }
        if (r->text) xz_buf_puts(&line, r->text);
        if (r->x_end > line_end) line_end = r->x_end;
    }
    if (have_line && line.len > 0) {
        while (line.len > 0 && (line.p[line.len - 1] == ' ' || line.p[line.len - 1] == '\t')) line.len--;
        xz_buf_append(&out, line.p ? line.p : "", line.len);
        xz_buf_putc(&out, '\n');
    }
    xz_buf_free(&line);
    return xz_buf_take(&out);
}

static char* extract_page_text(XpDoc* doc, PdfPage* pg) {
    size_t clen = 0;
    uint8_t* content = page_content_bytes(doc, pg->page, &clen);
    RunList runs;
    memset(&runs, 0, sizeof(runs));
    if (content) {
        process_content(doc, content, clen, pg->resources, &runs, 0);
        free(content);
    }
    char* text = assemble_page_text(&runs);
    for (int i = 0; i < runs.n; i++) free(runs.v[i].text);
    free(runs.v);
    return text;
}

/* ===================== 对外：文本提取 ===================== */
int xz_pdf_extract_text(const uint8_t* data, size_t len, char*** pages_out, int* npages_out,
                        char* err, size_t ecap) {
    if (pages_out) *pages_out = NULL;
    if (npages_out) *npages_out = 0;
    if (err && ecap) err[0] = 0;
    XpDoc doc;
    if (xp_doc_open(&doc, data, len, err, ecap) != 0) return -1;
    PdfPages pages;
    if (build_pages(&doc, &pages, err, ecap) != 0) { xp_doc_close(&doc); return -1; }
    int n = pages.n;
    if (n == 0) {
        char** arr = (char**)malloc(sizeof(char*));
        if (!arr) { free_pages(&pages); xp_doc_close(&doc); return -1; }
        arr[0] = xz_strdup("");
        if (pages_out) *pages_out = arr;
        if (npages_out) *npages_out = 1;
        free_pages(&pages);
        xp_doc_close(&doc);
        return 0;
    }
    char** arr = (char**)calloc((size_t)n, sizeof(char*));
    if (!arr) { free_pages(&pages); xp_doc_close(&doc); return -1; }
    for (int i = 0; i < n; i++) {
        arr[i] = extract_page_text(&doc, &pages.v[i]);
        if (!arr[i]) arr[i] = xz_strdup("");
    }
    if (pages_out) *pages_out = arr; else xz_pdf_free_pages(arr, n);
    if (npages_out) *npages_out = n;
    free_pages(&pages);
    xp_doc_close(&doc);
    return 0;
}

void xz_pdf_free_pages(char** pages, int npages) {
    if (!pages) return;
    for (int i = 0; i < npages; i++) free(pages[i]);
    free(pages);
}

/* ===================== 对外：扫描页图像提取/渲染 ===================== */
static void collect_do_names(const uint8_t* data, size_t len, char*** names, int* n, int* cap) {
    CtP cp;
    memset(&cp, 0, sizeof(cp));
    cp.d = data;
    cp.n = len;
    cp.pos = 0;
    VTok tok;
    VTok last;
    memset(&last, 0, sizeof(last));
    int have_last = 0;
    while (ct_next(&cp, &tok)) {
        if (tok.type == 3) {
            if (tok.name && strcmp(tok.name, "Do") == 0 && have_last && last.type == 2 && last.name) {
                if (*n >= *cap) {
                    int nc = *cap ? *cap * 2 : 8;
                    char** nn = (char**)realloc(*names, (size_t)nc * sizeof(char*));
                    if (nn) { *names = nn; *cap = nc; }
                }
                if (*n < *cap) (*names)[(*n)++] = xz_strdup(last.name);
                have_last = 0;
                vt_free(&last);
                memset(&last, 0, sizeof(last));
            }
            vt_free(&tok);
        } else {
            if (have_last) { vt_free(&last); memset(&last, 0, sizeof(last)); }
            last = tok;
            have_last = 1;
        }
    }
    if (have_last) vt_free(&last);
}

static void find_img_rec(XpDoc* doc, XObj* resources, char** do_names, int filter_names, int depth,
                         XObj** best, long long* best_area) {
    if (!resources || depth > 8) return;
    if (resources->t == XT_REF) resources = xf_get(doc, resources->refnum);
    if (!resources || (resources->t != XT_DICT && resources->t != XT_STREAM)) return;
    XObj* xo = xobj_dict_get_raw(resources, "XObject");
    if (xo && xo->t == XT_REF) xo = xf_get(doc, xo->refnum);
    if (!xo || (xo->t != XT_DICT && xo->t != XT_STREAM)) return;
    for (int i = 0; i < xo->dlen; i++) {
        const char* nm = xo->keys[i];
        if (filter_names && do_names) {
            int referenced = 0;
            for (int k = 0; k < filter_names; k++) {
                if (do_names[k] && nm && strcmp(do_names[k], nm) == 0) { referenced = 1; break; }
            }
            if (!referenced) continue;
        }
        XObj* ob = xo->vals[i];
        if (ob && ob->t == XT_REF) ob = xf_get(doc, ob->refnum);
        if (!ob || ob->t != XT_STREAM) continue;
        const char* subtype = xp_obj_name(doc, xobj_dict_get_raw(ob, "Subtype"));
        if (!subtype) continue;
        if (strcmp(subtype, "Image") == 0) {
            int w = 0, h = 0;
            xp_obj_int(doc, xobj_dict_get_raw(ob, "Width"), &w);
            xp_obj_int(doc, xobj_dict_get_raw(ob, "Height"), &h);
            long long area = (long long)w * (long long)h;
            if (area > *best_area) { *best_area = area; *best = ob; }
        } else if (strcmp(subtype, "Form") == 0) {
            XObj* fres = xobj_dict_get_raw(ob, "Resources");
            if (fres && fres->t == XT_REF) fres = xf_get(doc, fres->refnum);
            if (!fres) fres = resources;
            find_img_rec(doc, fres, NULL, 0, depth + 1, best, best_area);
        }
    }
}

static int find_xobj_image(XpDoc* doc, XObj* resources, char** do_names, int ndo,
                           XObj** out_img, const char** out_resname) {
    if (out_resname) *out_resname = NULL;
    XObj* best = NULL;
    long long best_area = -1;
    if (ndo > 0) find_img_rec(doc, resources, do_names, ndo, 0, &best, &best_area);
    if (!best) find_img_rec(doc, resources, NULL, 0, 0, &best, &best_area);
    if (best) {
        *out_img = best;
        return 1;
    }
    return 0;
}

static int image_colorspace_comps(XpDoc* doc, XObj* cs) {
    if (!cs) return 0;
    if (cs->t == XT_REF) cs = xf_get(doc, cs->refnum);
    if (!cs) return 0;
    if (cs->t == XT_NAME) {
        if (strcmp(cs->name, "DeviceGray") == 0 || strcmp(cs->name, "G") == 0 || strcmp(cs->name, "CalGray") == 0) return 1;
        if (strcmp(cs->name, "DeviceRGB") == 0 || strcmp(cs->name, "RGB") == 0 || strcmp(cs->name, "CalRGB") == 0) return 3;
        if (strcmp(cs->name, "DeviceCMYK") == 0 || strcmp(cs->name, "CMYK") == 0) return 4;
        return 0;
    }
    if (cs->t == XT_ARR && cs->alen > 0) {
        XObj* first = cs->arr[0];
        if (first && first->t == XT_REF) first = xf_get(doc, first->refnum);
        if (first && first->t == XT_NAME) {
            if (strcmp(first->name, "ICCBased") == 0 && cs->alen > 1) {
                XObj* st = cs->arr[1];
                if (st && st->t == XT_REF) st = xf_get(doc, st->refnum);
                if (st && (st->t == XT_STREAM || st->t == XT_DICT)) {
                    int n = 0;
                    if (xp_obj_int(doc, xobj_dict_get_raw(st, "N"), &n)) return n;
                }
            }
            if (strcmp(first->name, "DeviceGray") == 0) return 1;
            if (strcmp(first->name, "DeviceRGB") == 0) return 3;
            if (strcmp(first->name, "DeviceCMYK") == 0) return 4;
        }
    }
    return 0;
}

static int load_image_pixels(XpDoc* doc, XObj* img, uint8_t** out_px, int* out_w, int* out_h, int* out_ch,
                             char* err, size_t ecap) {
    int w = 0, h = 0, bpc = 8;
    if (!xp_obj_int(doc, xobj_dict_get_raw(img, "Width"), &w) ||
        !xp_obj_int(doc, xobj_dict_get_raw(img, "Height"), &h) || w <= 0 || h <= 0) {
        if (err && ecap) snprintf(err, ecap, "图像 XObject 缺少宽高");
        return -1;
    }
    xp_obj_int(doc, xobj_dict_get_raw(img, "BitsPerComponent"), &bpc);
    XObj* cs = xobj_dict_get_raw(img, "ColorSpace");
    int comps = image_colorspace_comps(doc, cs);
    if (comps != 1 && comps != 3 && comps != 4) {
        if (err && ecap) snprintf(err, ecap, "不支持的图像色彩空间");
        return -1;
    }
    uint8_t* raw = NULL;
    size_t rawlen = 0;
    if (xp_stream_decode(doc, img, &raw, &rawlen) != 0) {
        if (err && ecap) snprintf(err, ecap, "图像流解码失败");
        return -1;
    }
    if (bpc != 8 && !(bpc == 1 && comps == 1)) {
        free(raw);
        if (err && ecap) snprintf(err, ecap, "不支持的位深 %d", bpc);
        return -1;
    }
    uint8_t* px = NULL;
    int ch = 1;
    if (bpc == 1) {
        size_t rowbytes = ((size_t)w + 7) / 8;
        if (rawlen < rowbytes * (size_t)h) { free(raw); if (err && ecap) snprintf(err, ecap, "图像数据长度不足"); return -1; }
        px = (uint8_t*)malloc((size_t)w * h);
        if (!px) { free(raw); return -1; }
        for (int y = 0; y < h; y++) {
            const uint8_t* row = raw + (size_t)y * rowbytes;
            for (int x = 0; x < w; x++) {
                int bit = (row[x / 8] >> (7 - (x % 8))) & 1;
                px[(size_t)y * w + x] = bit ? 255 : 0;
            }
        }
        ch = 1;
    } else {
        size_t need = (size_t)w * h * (size_t)comps;
        if (rawlen < need) { free(raw); if (err && ecap) snprintf(err, ecap, "图像数据长度不足"); return -1; }
        if (comps == 1) {
            px = (uint8_t*)malloc((size_t)w * h);
            if (!px) { free(raw); return -1; }
            memcpy(px, raw, (size_t)w * h);
            ch = 1;
        } else if (comps == 3) {
            px = (uint8_t*)malloc((size_t)w * h * 3);
            if (!px) { free(raw); return -1; }
            memcpy(px, raw, (size_t)w * h * 3);
            ch = 3;
        } else {
            px = (uint8_t*)malloc((size_t)w * h * 3);
            if (!px) { free(raw); return -1; }
            for (size_t i = 0, p = 0; p < (size_t)w * h; p++, i += 4) {
                int c = raw[i], m = raw[i + 1], yv = raw[i + 2], k = raw[i + 3];
                int r = 255 - (c + k); if (r < 0) r = 0;
                int g = 255 - (m + k); if (g < 0) g = 0;
                int b = 255 - (yv + k); if (b < 0) b = 0;
                px[p * 3] = (uint8_t)r; px[p * 3 + 1] = (uint8_t)g; px[p * 3 + 2] = (uint8_t)b;
            }
            ch = 3;
        }
    }
    free(raw);
    *out_px = px;
    *out_w = w;
    *out_h = h;
    *out_ch = ch;
    return 0;
}

int xz_pdf_render_page_image(const uint8_t* data, size_t len, int page_index, int dpi, int max_edge,
                             uint8_t** out, size_t* outlen, const char** out_mime,
                             int* out_w, int* out_h, char* err, size_t ecap) {
    if (out) *out = NULL;
    if (outlen) *outlen = 0;
    if (out_mime) *out_mime = "image/png";
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (err && ecap) err[0] = 0;
    XpDoc doc;
    if (xp_doc_open(&doc, data, len, err, ecap) != 0) return -1;
    PdfPages pages;
    if (build_pages(&doc, &pages, err, ecap) != 0) { xp_doc_close(&doc); return -1; }
    if (page_index < 0 || page_index >= pages.n) {
        if (err && ecap) snprintf(err, ecap, "页码越界（0-based %d，共 %d 页）", page_index, pages.n);
        free_pages(&pages);
        xp_doc_close(&doc);
        return -1;
    }
    PdfPage* pg = &pages.v[page_index];
    size_t clen = 0;
    uint8_t* content = page_content_bytes(&doc, pg->page, &clen);
    char** do_names = NULL;
    int ndo = 0, cdo = 0;
    if (content) {
        collect_do_names(content, clen, &do_names, &ndo, &cdo);
        free(content);
    }
    XObj* img = NULL;
    if (!find_xobj_image(&doc, pg->resources, do_names, ndo, &img, NULL)) {
        if (err && ecap) snprintf(err, ecap, "页面无可提取的扫描图像 XObject");
        for (int i = 0; i < ndo; i++) free(do_names[i]);
        free(do_names);
        free_pages(&pages);
        xp_doc_close(&doc);
        return -1;
    }
    for (int i = 0; i < ndo; i++) free(do_names[i]);
    free(do_names);

    /* 计算目标尺寸（基于 MediaBox 与 dpi） */
    double mbw = fabs(pg->mb[2] - pg->mb[0]);
    double mbh = fabs(pg->mb[3] - pg->mb[1]);
    if (dpi <= 0) dpi = 300;
    double scale = (double)dpi / 72.0;
    double tw = mbw * scale, th = mbh * scale;
    if (max_edge > 0 && (tw > max_edge || th > max_edge)) {
        double mx = tw > th ? tw : th;
        if (mx > 0) {
            double f = (double)max_edge / mx;
            tw *= f;
            th *= f;
        }
    }
    if (!(tw > 0.0) || !isfinite(tw)) tw = 1.0;
    if (!(th > 0.0) || !isfinite(th)) th = 1.0;
    if (tw > 32768.0) tw = 32768.0;
    if (th > 32768.0) th = 32768.0;
    int outw = (int)(tw + 0.5);
    int outh = (int)(th + 0.5);
    if (outw < 1) outw = 1;
    if (outh < 1) outh = 1;

    /* 判断是否 DCTDecode（JPEG 原样透传） */
    XObj* fobj = xobj_dict_get_raw(img, "Filter");
    if (fobj && fobj->t == XT_REF) fobj = xf_get(&doc, fobj->refnum);
    int is_jpeg = 0;
    if (fobj && fobj->t == XT_NAME && (strcmp(fobj->name, "DCTDecode") == 0 || strcmp(fobj->name, "DCT") == 0)) is_jpeg = 1;
    if (!is_jpeg && fobj && fobj->t == XT_ARR && fobj->alen == 1) {
        XObj* f0 = fobj->arr[0];
        if (f0 && f0->t == XT_REF) f0 = xf_get(&doc, f0->refnum);
        if (f0 && f0->t == XT_NAME && (strcmp(f0->name, "DCTDecode") == 0 || strcmp(f0->name, "DCT") == 0)) is_jpeg = 1;
    }
    if (is_jpeg) {
        int jw = 0, jh = 0;
        xz_image_dims_mem(img->sdata, img->sdata_len > 65536 ? 65536 : img->sdata_len, &jw, &jh);
        if (jw <= 0 || jh <= 0) {
            xp_obj_int(&doc, xobj_dict_get_raw(img, "Width"), &jw);
            xp_obj_int(&doc, xobj_dict_get_raw(img, "Height"), &jh);
        }
        if (max_edge > 0 && (jw > max_edge || jh > max_edge)) {
            if (err && ecap) snprintf(err, ecap, "JPEG 扫描页尺寸 %dx%d 超过上限 %d，当前环境不支持缩放重编码", jw, jh, max_edge);
            free_pages(&pages);
            xp_doc_close(&doc);
            return -1;
        }
        uint8_t* buf = (uint8_t*)malloc(img->sdata_len + 1);
        if (!buf) { free_pages(&pages); xp_doc_close(&doc); return -1; }
        memcpy(buf, img->sdata, img->sdata_len);
        buf[img->sdata_len] = 0;
        if (out) *out = buf; else free(buf);
        if (outlen) *outlen = img->sdata_len;
        if (out_mime) *out_mime = "image/jpeg";
        if (out_w) *out_w = jw;
        if (out_h) *out_h = jh;
        free_pages(&pages);
        xp_doc_close(&doc);
        return 0;
    }

    uint8_t* px = NULL;
    int sw = 0, sh = 0, sch = 0;
    if (load_image_pixels(&doc, img, &px, &sw, &sh, &sch, err, ecap) != 0) {
        free_pages(&pages);
        xp_doc_close(&doc);
        return -1;
    }
    uint8_t* final_px = px;
    int fw = sw, fh = sh;
    if (outw != sw || outh != sh) {
        uint8_t* np = xz_image_resize(px, sw, sh, sch, outw, outh);
        if (!np) {
            free(px);
            if (err && ecap) snprintf(err, ecap, "图像缩放失败");
            free_pages(&pages);
            xp_doc_close(&doc);
            return -1;
        }
        final_px = np;
        fw = outw;
        fh = outh;
    }
    uint8_t* png = NULL;
    size_t pnglen = 0;
    int rc = xz_png_encode(final_px, fw, fh, sch, &png, &pnglen);
    if (final_px != px) free(final_px);
    else free(px);
    if (rc != 0) {
        if (err && ecap) snprintf(err, ecap, "PNG 编码失败");
        free_pages(&pages);
        xp_doc_close(&doc);
        return -1;
    }
    if (out) *out = png; else free(png);
    if (outlen) *outlen = pnglen;
    if (out_mime) *out_mime = "image/png";
    if (out_w) *out_w = fw;
    if (out_h) *out_h = fh;
    free_pages(&pages);
    xp_doc_close(&doc);
    return 0;
}
