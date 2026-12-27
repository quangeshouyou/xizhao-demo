/* 犀照·鸿蒙取证插件原生实现：最小 XML 解析器实现 */
#include "xz_fx_xml.h"
#include "xz_fx_common.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

typedef struct {
    const unsigned char* p;
    size_t len;
    size_t pos;
    char* err;
    int ecap;
    int failed;
} XzXmlP;

static void xml_err(XzXmlP* x, const char* msg) {
    if (!x->failed) {
        x->failed = 1;
        if (x->err && x->ecap > 0) snprintf(x->err, (size_t)x->ecap, "%s", msg);
    }
}

static int xml_is_ws(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static void xml_skip_ws(XzXmlP* x) {
    while (x->pos < x->len && xml_is_ws(x->p[x->pos])) x->pos++;
}

static int xml_starts(XzXmlP* x, const char* lit) {
    size_t n = strlen(lit);
    if (x->pos + n > x->len) return 0;
    return memcmp(x->p + x->pos, lit, n) == 0;
}

static void elem_text_append(XzXmlElem* e, const char* s, size_t n) {
    if (!n) return;
    if (e->text_len + n + 1 > e->text_cap) {
        size_t ncap = e->text_cap ? e->text_cap * 2 : 64;
        while (ncap < e->text_len + n + 1) ncap *= 2;
        char* nt = (char*)realloc(e->text, ncap);
        if (!nt) return;
        e->text = nt;
        e->text_cap = ncap;
    }
    memcpy(e->text + e->text_len, s, n);
    e->text_len += n;
    e->text[e->text_len] = 0;
}

static void elem_add_child(XzXmlElem* parent, XzXmlElem* ch) {
    if (parent->nchild >= parent->child_cap) {
        int ncap = parent->child_cap ? parent->child_cap * 2 : 4;
        XzXmlElem** nc = (XzXmlElem**)realloc(parent->children, (size_t)ncap * sizeof(XzXmlElem*));
        if (!nc) return;
        parent->children = nc;
        parent->child_cap = ncap;
    }
    parent->children[parent->nchild++] = ch;
}

static void elem_add_attr(XzXmlElem* e, char* name, char* value) {
    XzXmlAttr* a = (XzXmlAttr*)calloc(1, sizeof(XzXmlAttr));
    if (!a) { free(name); free(value); return; }
    a->name = name;
    a->value = value;
    if (e->attrs_tail) e->attrs_tail->next = a;
    else e->attrs = a;
    e->attrs_tail = a;
}

const char* XzFxXmlAttrGet(const XzXmlElem* e, const char* name) {
    if (!e || !name) return NULL;
    for (XzXmlAttr* a = e->attrs; a; a = a->next)
        if (strcmp(a->name, name) == 0) return a->value;
    return NULL;
}

char* XzFxLocalTagDup(const char* tag) {
    if (!tag) return XzFxStrDup("");
    const char* s = tag;
    const char* br = strchr(s, '}');
    if (br) s = br + 1;
    const char* col = strchr(s, ':');
    if (col) s = col + 1;
    return XzFxStrDup(s);
}

/* 解码实体并追加到缓冲；失败返回 0 */
static int xml_decode_entities(XzXmlP* x, const char* s, size_t n, XzFxBuf* out) {
    size_t i = 0;
    while (i < n) {
        if (s[i] != '&') {
            size_t j = i;
            while (j < n && s[j] != '&') j++;
            XzFxBufAppend(out, s + i, j - i);
            i = j;
            continue;
        }
        size_t semi = i + 1;
        while (semi < n && s[semi] != ';' && semi - i < 16) semi++;
        if (semi >= n || s[semi] != ';') { xml_err(x, "not well-formed (invalid token)"); return 0; }
        size_t elen = semi - i - 1;
        const char* ent = s + i + 1;
        if (elen == 3 && memcmp(ent, "amp", 3) == 0) XzFxBufAppendc(out, '&');
        else if (elen == 2 && memcmp(ent, "lt", 2) == 0) XzFxBufAppendc(out, '<');
        else if (elen == 2 && memcmp(ent, "gt", 2) == 0) XzFxBufAppendc(out, '>');
        else if (elen == 4 && memcmp(ent, "quot", 4) == 0) XzFxBufAppendc(out, '"');
        else if (elen == 4 && memcmp(ent, "apos", 4) == 0) XzFxBufAppendc(out, '\'');
        else if (elen >= 1 && ent[0] == '#') {
            uint32_t cp = 0;
            int ok = 1;
            if (elen >= 2 && (ent[1] == 'x' || ent[1] == 'X')) {
                if (elen < 3) ok = 0;
                for (size_t k = 2; k < elen && ok; k++) {
                    char c = ent[k];
                    int d;
                    if (c >= '0' && c <= '9') d = c - '0';
                    else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
                    else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
                    else { ok = 0; break; }
                    cp = cp * 16 + (uint32_t)d;
                    if (cp > 0x10FFFF) ok = 0;
                }
            } else {
                if (elen < 2) ok = 0;
                for (size_t k = 1; k < elen && ok; k++) {
                    char c = ent[k];
                    if (c < '0' || c > '9') { ok = 0; break; }
                    cp = cp * 10 + (uint32_t)(c - '0');
                    if (cp > 0x10FFFF) ok = 0;
                }
            }
            if (!ok || (cp >= 0xD800 && cp <= 0xDFFF)) {
                xml_err(x, "reference to invalid character number");
                return 0;
            }
            XzFxBufAppendCp(out, cp);
        } else {
            xml_err(x, "undefined entity");
            return 0;
        }
        i = semi + 1;
    }
    return 1;
}

static char* xml_parse_name(XzXmlP* x) {
    size_t start = x->pos;
    while (x->pos < x->len) {
        unsigned char c = x->p[x->pos];
        if (xml_is_ws(c) || c == '/' || c == '>' || c == '=' || c == '<' || c == '"' || c == '\'') break;
        x->pos++;
    }
    if (x->pos == start) return NULL;
    size_t n = x->pos - start;
    char* s = (char*)malloc(n + 1);
    if (!s) return NULL;
    memcpy(s, x->p + start, n);
    s[n] = 0;
    return s;
}

/* 跳过 <!-- -->、<? ?>、<!DOCTYPE ...> */
static int xml_skip_misc(XzXmlP* x) {
    while (x->pos < x->len) {
        xml_skip_ws(x);
        if (xml_starts(x, "<!--")) {
            size_t end = x->pos + 4;
            while (end + 2 < x->len + 1 && !(end + 2 < x->len && x->p[end] == '-' && x->p[end+1] == '-' && x->p[end+2] == '>')) end++;
            if (end + 2 >= x->len) { xml_err(x, "unclosed comment"); return 0; }
            x->pos = end + 3;
        } else if (xml_starts(x, "<?")) {
            size_t end = x->pos + 2;
            while (end + 1 < x->len && !(x->p[end] == '?' && x->p[end+1] == '>')) end++;
            if (end + 1 >= x->len) { xml_err(x, "unclosed processing instruction"); return 0; }
            x->pos = end + 2;
        } else if (xml_starts(x, "<!DOCTYPE")) {
            size_t end = x->pos + 9;
            int depth = 0;
            while (end < x->len) {
                char c = (char)x->p[end];
                if (c == '[') depth++;
                else if (c == ']') { if (depth > 0) depth--; }
                else if (c == '>' && depth == 0) break;
                end++;
            }
            if (end >= x->len) { xml_err(x, "unclosed DOCTYPE"); return 0; }
            x->pos = end + 1;
        } else {
            break;
        }
    }
    return 1;
}

static XzXmlElem* xml_parse_element(XzXmlP* x, int depth) {
    if (depth > 512) { xml_err(x, "recursion depth exceeded"); return NULL; }
    if (x->pos >= x->len || x->p[x->pos] != '<') { xml_err(x, "not well-formed (invalid token)"); return NULL; }
    x->pos++;
    char* tag = xml_parse_name(x);
    if (!tag) { xml_err(x, "not well-formed (invalid token)"); return NULL; }
    XzXmlElem* e = (XzXmlElem*)calloc(1, sizeof(XzXmlElem));
    if (!e) { free(tag); return NULL; }
    e->tag = tag;
    int self_close = 0;
    for (;;) {
        xml_skip_ws(x);
        if (x->pos >= x->len) { xml_err(x, "no element found"); goto fail; }
        if (x->p[x->pos] == '>') { x->pos++; break; }
        if (x->p[x->pos] == '/' ) {
            if (x->pos + 1 < x->len && x->p[x->pos + 1] == '>') {
                x->pos += 2;
                self_close = 1;
                break;
            }
            xml_err(x, "not well-formed (invalid token)");
            goto fail;
        }
        char* aname = xml_parse_name(x);
        if (!aname) { xml_err(x, "not well-formed (invalid token)"); goto fail; }
        xml_skip_ws(x);
        if (x->pos >= x->len || x->p[x->pos] != '=') {
            free(aname);
            xml_err(x, "not well-formed (invalid token)");
            goto fail;
        }
        x->pos++;
        xml_skip_ws(x);
        if (x->pos >= x->len || (x->p[x->pos] != '"' && x->p[x->pos] != '\'')) {
            free(aname);
            xml_err(x, "not well-formed (invalid token)");
            goto fail;
        }
        unsigned char q = x->p[x->pos++];
        size_t vstart = x->pos;
        while (x->pos < x->len && x->p[x->pos] != q) x->pos++;
        if (x->pos >= x->len) {
            free(aname);
            xml_err(x, "unterminated attribute value");
            goto fail;
        }
        size_t vlen = x->pos - vstart;
        x->pos++;
        XzFxBuf vb;
        XzFxBufInit(&vb);
        if (!xml_decode_entities(x, (const char*)x->p + vstart, vlen, &vb)) {
            XzFxBufFree(&vb);
            free(aname);
            goto fail;
        }
        char* aval = XzFxBufTake(&vb);
        if (!aval) aval = XzFxStrDup("");
        /* ElementTree 不保留命名空间声明属性 */
        int is_ns = (strcmp(aname, "xmlns") == 0 || strncmp(aname, "xmlns:", 6) == 0);
        if (is_ns) { free(aname); free(aval); }
        else elem_add_attr(e, aname, aval);
    }
    if (self_close) return e;
    /* 解析内容直到闭合标签 */
    for (;;) {
        if (x->pos >= x->len) { xml_err(x, "no element found"); goto fail; }
        if (x->p[x->pos] == '<') {
            if (xml_starts(x, "</")) {
                x->pos += 2;
                char* cname = xml_parse_name(x);
                if (!cname) { xml_err(x, "not well-formed (invalid token)"); goto fail; }
                xml_skip_ws(x);
                if (x->pos >= x->len || x->p[x->pos] != '>') {
                    free(cname);
                    xml_err(x, "not well-formed (invalid token)");
                    goto fail;
                }
                x->pos++;
                if (strcmp(cname, e->tag) != 0) {
                    free(cname);
                    xml_err(x, "mismatched tag");
                    goto fail;
                }
                free(cname);
                return e;
            } else if (xml_starts(x, "<!--")) {
                size_t end = x->pos + 4;
                while (!(end + 2 < x->len && x->p[end] == '-' && x->p[end+1] == '-' && x->p[end+2] == '>')) {
                    if (end + 2 >= x->len) { xml_err(x, "unclosed comment"); goto fail; }
                    end++;
                }
                x->pos = end + 3;
            } else if (xml_starts(x, "<![CDATA[")) {
                x->pos += 9;
                size_t start = x->pos;
                while (!(x->pos + 2 < x->len && x->p[x->pos] == ']' && x->p[x->pos+1] == ']' && x->p[x->pos+2] == '>')) {
                    if (x->pos + 2 >= x->len) { xml_err(x, "unclosed CDATA section"); goto fail; }
                    x->pos++;
                }
                size_t clen = x->pos - start;
                if (e->nchild == 0) elem_text_append(e, (const char*)x->p + start, clen);
                x->pos += 3;
            } else if (xml_starts(x, "<?")) {
                size_t end = x->pos + 2;
                while (end + 1 < x->len && !(x->p[end] == '?' && x->p[end+1] == '>')) end++;
                if (end + 1 >= x->len) { xml_err(x, "unclosed processing instruction"); goto fail; }
                x->pos = end + 2;
            } else {
                XzXmlElem* ch = xml_parse_element(x, depth + 1);
                if (!ch) goto fail;
                elem_add_child(e, ch);
            }
        } else {
            size_t start = x->pos;
            while (x->pos < x->len && x->p[x->pos] != '<') x->pos++;
            if (e->nchild == 0) {
                XzFxBuf tb;
                XzFxBufInit(&tb);
                if (!xml_decode_entities(x, (const char*)x->p + start, x->pos - start, &tb)) {
                    XzFxBufFree(&tb);
                    goto fail;
                }
                elem_text_append(e, tb.data ? tb.data : "", tb.len);
                XzFxBufFree(&tb);
            }
            /* 子元素之后的 tail 文本不保存（与 collect_attrs 使用的 elem.text 语义足够） */
        }
    }
fail:
    XzFxXmlFree(e);
    return NULL;
}

XzXmlElem* XzFxXmlParse(const unsigned char* data, size_t len, char* err, int ecap) {
    if (err && ecap > 0) err[0] = 0;
    XzXmlP x;
    x.p = data;
    x.len = len;
    x.pos = 0;
    x.err = err;
    x.ecap = ecap;
    x.failed = 0;
    if (!data || len == 0) { xml_err(&x, "no element found"); return NULL; }
    /* UTF-8 BOM */
    if (len >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF) x.pos = 3;
    if (!xml_skip_misc(&x)) return NULL;
    if (x.pos >= x.len || x.p[x.pos] != '<') { xml_err(&x, "no element found"); return NULL; }
    XzXmlElem* root = xml_parse_element(&x, 0);
    if (!root) return NULL;
    /* 文档结束后只允许空白/注释/PI */
    if (!xml_skip_misc(&x)) { XzFxXmlFree(root); return NULL; }
    if (x.pos < x.len) {
        xml_err(&x, "junk after document element");
        XzFxXmlFree(root);
        return NULL;
    }
    return root;
}

void XzFxXmlFree(XzXmlElem* e) {
    if (!e) return;
    free(e->tag);
    XzXmlAttr* a = e->attrs;
    while (a) {
        XzXmlAttr* nx = a->next;
        free(a->name);
        free(a->value);
        free(a);
        a = nx;
    }
    free(e->text);
    for (int i = 0; i < e->nchild; i++) XzFxXmlFree(e->children[i]);
    free(e->children);
    free(e);
}
