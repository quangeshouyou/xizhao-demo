/* xz_xml.c - 轻量 XML DOM 解析器 */
#include "xz_xml.h"
#include "xz_util.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

static void node_free(XzXmlNode* n) {
    if (!n) return;
    free(n->text);
    free(n->name);
    free(n->raw_name);
    for (int i = 0; i < n->nattr; i++) {
        free(n->attr_raw[i]);
        free(n->attr_local[i]);
        free(n->attr_val[i]);
    }
    free(n->attr_raw);
    free(n->attr_local);
    free(n->attr_val);
    for (int i = 0; i < n->nkids; i++) node_free(n->kids[i]);
    free(n->kids);
    free(n);
}

void xz_xml_free(XzXmlNode* node) {
    node_free(node);
}

static XzXmlNode* node_new(int is_text) {
    XzXmlNode* n = (XzXmlNode*)calloc(1, sizeof(XzXmlNode));
    if (n) n->is_text = is_text;
    return n;
}

static void node_add_kid(XzXmlNode* p, XzXmlNode* c) {
    if (!p || !c) return;
    if (p->nkids >= p->kcap) {
        int nc = p->kcap ? p->kcap * 2 : 4;
        XzXmlNode** nk = (XzXmlNode**)realloc(p->kids, (size_t)nc * sizeof(XzXmlNode*));
        if (!nk) { node_free(c); return; }
        p->kids = nk;
        p->kcap = nc;
    }
    p->kids[p->nkids++] = c;
}

static void node_add_attr(XzXmlNode* e, char* raw, char* local, char* val) {
    if (e->nattr >= e->acap) {
        int nc = e->acap ? e->acap * 2 : 4;
        char** nr = (char**)realloc(e->attr_raw, (size_t)nc * sizeof(char*));
        char** nl = (char**)realloc(e->attr_local, (size_t)nc * sizeof(char*));
        char** nv = (char**)realloc(e->attr_val, (size_t)nc * sizeof(char*));
        if (!nr || !nl || !nv) {
            free(raw); free(local); free(val);
            return;
        }
        e->attr_raw = nr;
        e->attr_local = nl;
        e->attr_val = nv;
        e->acap = nc;
    }
    e->attr_raw[e->nattr] = raw;
    e->attr_local[e->nattr] = local;
    e->attr_val[e->nattr] = val;
    e->nattr++;
}

static const char* local_of(const char* qname) {
    if (!qname) return "";
    const char* colon = strchr(qname, ':');
    return colon ? colon + 1 : qname;
}

const char* xz_xml_text(const XzXmlNode* node) {
    if (!node || node->is_text) return node && node->text ? node->text : "";
    if (node->nkids > 0 && node->kids[0]->is_text && node->kids[0]->text) return node->kids[0]->text;
    return "";
}

const char* xz_xml_attr(const XzXmlNode* node, const char* local_name) {
    if (!node || !local_name) return NULL;
    for (int i = 0; i < node->nattr; i++) {
        if (node->attr_local[i] && strcmp(node->attr_local[i], local_name) == 0) return node->attr_val[i];
    }
    return NULL;
}

XzXmlNode* xz_xml_find_first(XzXmlNode* root, const char* name) {
    if (!root || root->is_text) return NULL;
    if (root->name && strcmp(root->name, name) == 0) return root;
    for (int i = 0; i < root->nkids; i++) {
        XzXmlNode* r = xz_xml_find_first(root->kids[i], name);
        if (r) return r;
    }
    return NULL;
}

typedef struct {
    const unsigned char* d;
    size_t n, i;
    char* err;
    size_t ecap;
} XP;

static void xp_err(XP* p, const char* msg) {
    if (p->err && p->ecap && !p->err[0]) snprintf(p->err, p->ecap, "%s", msg);
}

static int is_ws(unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

static void xp_skip_ws(XP* p) {
    while (p->i < p->n && is_ws(p->d[p->i])) p->i++;
}

/* 实体解码追加到 b */
static void append_entity_decoded(XzBuf* b, const char* s, size_t len) {
    size_t i = 0;
    while (i < len) {
        if (s[i] != '&') { xz_buf_putc(b, s[i]); i++; continue; }
        size_t semi = i + 1;
        size_t maxs = i + 12;
        if (maxs > len) maxs = len;
        while (semi < maxs && s[semi] != ';' && s[semi] != '&') semi++;
        if (semi >= len || s[semi] != ';') { xz_buf_putc(b, s[i]); i++; continue; }
        size_t elen = semi - (i + 1);
        const char* ent = s + i + 1;
        if (elen == 3 && memcmp(ent, "amp", 3) == 0) xz_buf_putc(b, '&');
        else if (elen == 2 && memcmp(ent, "lt", 2) == 0) xz_buf_putc(b, '<');
        else if (elen == 2 && memcmp(ent, "gt", 2) == 0) xz_buf_putc(b, '>');
        else if (elen == 4 && memcmp(ent, "quot", 4) == 0) xz_buf_putc(b, '"');
        else if (elen == 4 && memcmp(ent, "apos", 4) == 0) xz_buf_putc(b, '\'');
        else if (ent[0] == '#') {
            uint32_t cp = 0;
            int ok = 0;
            if (elen >= 2 && (ent[1] == 'x' || ent[1] == 'X')) {
                for (size_t k = 2; k < elen; k++) {
                    char c = ent[k];
                    int v;
                    if (c >= '0' && c <= '9') v = c - '0';
                    else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
                    else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
                    else { ok = 0; break; }
                    cp = cp * 16 + (uint32_t)v;
                    ok = 1;
                }
            } else if (elen >= 2) {
                for (size_t k = 1; k < elen; k++) {
                    char c = ent[k];
                    if (c < '0' || c > '9') { ok = 0; break; }
                    cp = cp * 10 + (uint32_t)(c - '0');
                    ok = 1;
                }
            }
            if (ok && cp > 0) xz_utf8_append_cp(b, cp);
            else { xz_buf_append(b, s + i, semi + 1 - i); }
        } else {
            xz_buf_append(b, s + i, semi + 1 - i);
        }
        i = semi + 1;
    }
}

static char* read_name(XP* p) {
    size_t start = p->i;
    while (p->i < p->n) {
        unsigned char c = p->d[p->i];
        if (is_ws(c) || c == '>' || c == '/' || c == '=' || c == '<') break;
        p->i++;
    }
    if (p->i == start) return NULL;
    return xz_strndup((const char*)p->d + start, p->i - start);
}

static void skip_doctype(XP* p) {
    /* 跳过 <!DOCTYPE ...>，处理内部子集 [...] */
    int depth = 0;
    while (p->i < p->n) {
        unsigned char c = p->d[p->i++];
        if (c == '[') depth++;
        else if (c == ']' && depth > 0) depth--;
        else if (c == '>' && depth == 0) break;
    }
}

static void skip_until(XP* p, const char* endtok) {
    size_t elen = strlen(endtok);
    while (p->i + elen <= p->n) {
        if (memcmp(p->d + p->i, endtok, elen) == 0) {
            p->i += elen;
            return;
        }
        p->i++;
    }
    p->i = p->n;
}

static XzXmlNode* parse_element(XP* p, int depth);

static void parse_content(XP* p, XzXmlNode* elem, int depth) {
    XzBuf text;
    xz_buf_init(&text);
    while (p->i < p->n) {
        unsigned char c = p->d[p->i];
        if (c != '<') {
            size_t start = p->i;
            while (p->i < p->n && p->d[p->i] != '<') p->i++;
            append_entity_decoded(&text, (const char*)p->d + start, p->i - start);
            continue;
        }
        /* '<' */
        if (p->i + 1 < p->n && p->d[p->i + 1] == '/') {
            /* 结束标签 */
            if (text.len > 0) {
                XzXmlNode* tn = node_new(1);
                if (tn) { tn->text = xz_buf_take(&text); node_add_kid(elem, tn); }
                else xz_buf_free(&text);
            }
            xz_buf_free(&text);
            p->i += 2;
            char* cname = read_name(p);
            free(cname);
            while (p->i < p->n && p->d[p->i] != '>') p->i++;
            if (p->i < p->n) p->i++;
            return;
        }
        if (p->i + 3 < p->n && p->d[p->i + 1] == '!' && p->d[p->i + 2] == '-' && p->d[p->i + 3] == '-') {
            p->i += 4;
            skip_until(p, "-->");
            continue;
        }
        if (p->i + 8 < p->n && memcmp(p->d + p->i, "<![CDATA[", 9) == 0) {
            p->i += 9;
            size_t start = p->i;
            while (p->i + 2 < p->n && !(p->d[p->i] == ']' && p->d[p->i + 1] == ']' && p->d[p->i + 2] == '>')) p->i++;
            xz_buf_append(&text, p->d + start, p->i - start);
            if (p->i + 2 < p->n) p->i += 3;
            continue;
        }
        if (p->i + 1 < p->n && (p->d[p->i + 1] == '!' || p->d[p->i + 1] == '?')) {
            p->i += 2;
            if (p->i < p->n && p->d[p->i - 1] == '!' && p->i + 6 < p->n &&
                memcmp(p->d + p->i, "DOCTYPE", 7) == 0) {
                /* p->i 位于 DOCTYPE 后，回退一个以复用统一跳过逻辑 */
            }
            skip_until(p, ">");
            continue;
        }
        /* 子元素 */
        if (text.len > 0) {
            XzXmlNode* tn = node_new(1);
            if (tn) { tn->text = xz_buf_take(&text); node_add_kid(elem, tn); }
        }
        XzXmlNode* child = parse_element(p, depth + 1);
        if (child) node_add_kid(elem, child);
        else if (p->err && p->err[0]) break;
    }
    if (text.len > 0) {
        XzXmlNode* tn = node_new(1);
        if (tn) { tn->text = xz_buf_take(&text); node_add_kid(elem, tn); }
    }
    xz_buf_free(&text);
}

static XzXmlNode* parse_element(XP* p, int depth) {
    if (depth > 128) { xp_err(p, "XML 嵌套过深"); return NULL; }
    if (p->i >= p->n || p->d[p->i] != '<') { xp_err(p, "缺少元素起始"); return NULL; }
    p->i++;
    char* raw = read_name(p);
    if (!raw) { xp_err(p, "元素名为空"); return NULL; }
    XzXmlNode* e = node_new(0);
    if (!e) { free(raw); return NULL; }
    e->raw_name = raw;
    e->name = xz_strdup(local_of(raw));
    for (;;) {
        xp_skip_ws(p);
        if (p->i >= p->n) { xp_err(p, "标签未闭合"); break; }
        unsigned char c = p->d[p->i];
        if (c == '>' ) { p->i++; parse_content(p, e, depth); return e; }
        if (c == '/') {
            p->i++;
            if (p->i < p->n && p->d[p->i] == '>') p->i++;
            return e;
        }
        char* aname = read_name(p);
        if (!aname) { xp_err(p, "属性名非法"); break; }
        xp_skip_ws(p);
        XzBuf aval;
        xz_buf_init(&aval);
        if (p->i < p->n && p->d[p->i] == '=') {
            p->i++;
            xp_skip_ws(p);
            if (p->i < p->n && (p->d[p->i] == '"' || p->d[p->i] == '\'')) {
                unsigned char q = p->d[p->i++];
                size_t start = p->i;
                while (p->i < p->n && p->d[p->i] != q) p->i++;
                append_entity_decoded(&aval, (const char*)p->d + start, p->i - start);
                if (p->i < p->n) p->i++;
            } else {
                xp_err(p, "属性值缺少引号");
            }
        }
        node_add_attr(e, aname, xz_strdup(local_of(aname)), xz_buf_take(&aval));
        xz_buf_free(&aval);
    }
    return e;
}

XzXmlNode* xz_xml_parse(const unsigned char* data, size_t len, char* err, size_t ecap) {
    if (err && ecap) err[0] = 0;
    if (!data || !len) {
        if (err && ecap) snprintf(err, ecap, "空 XML");
        return NULL;
    }
    XP p;
    p.d = data;
    p.n = len;
    p.i = 0;
    p.err = err;
    p.ecap = ecap;
    /* 跳过 BOM */
    if (len >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF) p.i = 3;
    while (p.i < p.n) {
        xp_skip_ws(&p);
        if (p.i >= p.n) break;
        if (p.d[p.i] != '<') {
            xp_err(&p, "XML 头部存在非法内容");
            return NULL;
        }
        if (p.i + 1 < p.n && p.d[p.i + 1] == '?') {
            p.i += 2;
            skip_until(&p, "?>");
            continue;
        }
        if (p.i + 3 < p.n && p.d[p.i + 1] == '!' && p.d[p.i + 2] == '-' && p.d[p.i + 3] == '-') {
            p.i += 4;
            skip_until(&p, "-->");
            continue;
        }
        if (p.i + 1 < p.n && p.d[p.i + 1] == '!') {
            p.i += 2;
            skip_doctype(&p);
            continue;
        }
        XzXmlNode* root = parse_element(&p, 0);
        if (!root) return NULL;
        if (err && ecap && err[0]) {
            node_free(root);
            return NULL;
        }
        return root;
    }
    xp_err(&p, "XML 无根元素");
    return NULL;
}
