/* 犀照·鸿蒙取证插件原生实现：APK 解析（ZIP + 二进制 AXML + DEX 字符串/类表） */
#include "xz_fx_common.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>

static uint16_t le16(const unsigned char* p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t le32(const unsigned char* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ---------------- AXML ---------------- */
typedef struct {
    char* package;
    char* version_name;
    char* version_code;
    char* min_sdk;
    char* target_sdk;
    char** permissions;
    int nperm, permcap;
    cJSON* components;
    int parsed;
    char** strings;      /* 仅在回退启发式内部使用 */
    int nstrings;
} XzAxml;

static void axml_free(XzAxml* a) {
    free(a->package); free(a->version_name); free(a->version_code);
    free(a->min_sdk); free(a->target_sdk);
    for (int i = 0; i < a->nperm; i++) free(a->permissions[i]);
    free(a->permissions);
    if (a->components) cJSON_Delete(a->components);
    for (int i = 0; i < a->nstrings; i++) free(a->strings[i]);
    free(a->strings);
    memset(a, 0, sizeof(*a));
}

static void axml_set(char** dst, const char* val) {
    free(*dst);
    *dst = XzFxStrDup(val ? val : "");
}

static int axml_perm_has(XzAxml* a, const char* p) {
    for (int i = 0; i < a->nperm; i++)
        if (strcmp(a->permissions[i], p) == 0) return 1;
    return 0;
}

static void axml_perm_add(XzAxml* a, const char* p) {
    if (!p || !p[0] || axml_perm_has(a, p)) return;
    if (a->nperm >= a->permcap) {
        int ncap = a->permcap ? a->permcap * 2 : 16;
        char** np = (char**)realloc(a->permissions, (size_t)ncap * sizeof(char*));
        if (!np) return;
        a->permissions = np;
        a->permcap = ncap;
    }
    char* cp = XzFxStrDup(p);
    if (cp) a->permissions[a->nperm++] = cp;
}

static int axml_read_len8(const unsigned char* d, size_t len, size_t* p, size_t* out) {
    if (*p >= len) return 0;
    size_t n = d[*p];
    (*p)++;
    if (n & 0x80) {
        if (*p >= len) return 0;
        n = ((n & 0x7F) << 8) | d[*p];
        (*p)++;
    }
    *out = n;
    return 1;
}

static int axml_read_len16(const unsigned char* d, size_t len, size_t* p, size_t* out) {
    if (*p + 2 > len) return 0;
    size_t n = le16(d + *p);
    *p += 2;
    if (n & 0x8000) {
        if (*p + 2 > len) return 0;
        size_t n2 = le16(d + *p);
        *p += 2;
        n = ((n & 0x7FFF) << 16) | n2;
    }
    *out = n;
    return 1;
}

/* 解析字符串池；失败返回 0（不修改输出） */
static int axml_parse_string_pool(const unsigned char* d, size_t len, size_t off,
                                  char*** out_strings, int* out_count, uint32_t* out_size) {
    if (off + 8 > len) return 0;
    uint16_t ctype = le16(d + off);
    uint16_t hsz = le16(d + off + 2);
    uint32_t csize = le32(d + off + 4);
    if (ctype != 1) return 0;
    if (off + 28 > len) return 0;
    uint32_t count = le32(d + off + 8);
    uint32_t flags = le32(d + off + 16);
    uint32_t strings_start = le32(d + off + 20);
    int utf8 = (flags & 0x100) != 0;
    if (count > 200000) return 0;
    size_t p = (size_t)off + hsz;
    uint32_t* offs = (uint32_t*)malloc((size_t)count * sizeof(uint32_t));
    if (!offs && count) return 0;
    for (uint32_t i = 0; i < count; i++) {
        if (p + 4 > len) { free(offs); return 0; }
        offs[i] = le32(d + p);
        p += 4;
    }
    size_t base = (size_t)off + strings_start;
    char** strs = (char**)calloc(count ? count : 1, sizeof(char*));
    if (!strs) { free(offs); return 0; }
    for (uint32_t i = 0; i < count; i++) {
        size_t q = base + offs[i];
        if (q >= len) { strs[i] = XzFxStrDup(""); continue; }
        if (utf8) {
            size_t dummy = 0, blen = 0;
            size_t qq = q;
            if (!axml_read_len8(d, len, &qq, &dummy) || !axml_read_len8(d, len, &qq, &blen)) {
                strs[i] = XzFxStrDup("");
                continue;
            }
            size_t avail = (qq < len) ? (len - qq) : 0;
            size_t use = blen < avail ? blen : avail;
            size_t outl = 0;
            strs[i] = XzFxUtf8DecodeReplace(d + qq, use, &outl);
            if (!strs[i]) strs[i] = XzFxStrDup("");
        } else {
            size_t slen = 0;
            size_t qq = q;
            if (!axml_read_len16(d, len, &qq, &slen)) {
                strs[i] = XzFxStrDup("");
                continue;
            }
            if (slen > (size_t)100000000) slen = 100000000;
            size_t want = slen * 2;
            size_t avail = (qq < len) ? (len - qq) : 0;
            size_t use = want < avail ? want : avail;
            size_t outl = 0;
            strs[i] = XzFxUtf16leDecodeReplace(d + qq, use, &outl);
            if (!strs[i]) strs[i] = XzFxStrDup("");
        }
    }
    free(offs);
    *out_strings = strs;
    *out_count = (int)count;
    *out_size = csize;
    return 1;
}

static void axml_component_add(XzAxml* a, const char* kind, const char* name) {
    if (cJSON_GetArraySize(a->components) >= 200) return;
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "kind", kind);
    cJSON_AddStringToObject(o, "name", name);
    cJSON_AddItemToArray(a->components, o);
}

/* 包名启发式匹配：^[a-zA-Z][\w]*(\.[a-zA-Z][\w]*){2,}$ */
static int axml_is_pkg(const char* s) {
    if (!s || !s[0]) return 0;
    int segs = 0;
    const char* p = s;
    for (;;) {
        char c = *p;
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))) return 0;
        p++;
        while (*p && *p != '.') {
            unsigned char u = (unsigned char)*p;
            int ok = (u >= '0' && u <= '9') || (u >= 'A' && u <= 'Z') ||
                     (u >= 'a' && u <= 'z') || u == '_' || u >= 0x80;
            if (!ok) return 0;
            p++;
        }
        segs++;
        if (!*p) break;
        p++; /* '.' */
        if (!*p) return 0;
    }
    return segs >= 3;
}

static void axml_append_raw_pattern(const unsigned char* blob, size_t len,
                                    char*** strs, int* n, int cap) {
    size_t i = 0;
    while (i < len && *n < cap) {
        unsigned char c = blob[i];
        if (c >= 0x20 && c <= 0x7E) {
            size_t start = i;
            while (i < len && blob[i] >= 0x20 && blob[i] <= 0x7E) i++;
            size_t run = i - start;
            /* 正则 [ -~]{4,120} 非重叠分段，余量不足 4 丢弃 */
            size_t pos = start;
            size_t rem = run;
            while (rem >= 4 && *n < cap) {
                size_t take = rem > 120 ? 120 : rem;
                char* s = (char*)malloc(take + 1);
                if (!s) return;
                memcpy(s, blob + pos, take);
                s[take] = 0;
                strs[(*n)++] = s;
                pos += take;
                rem -= take;
            }
        } else {
            i++;
        }
    }
}

static void axml_heuristic(const unsigned char* blob, size_t len, XzAxml* a) {
    if (a->nstrings == 0) {
        char** arr = (char**)calloc(2000, sizeof(char*));
        int n = 0;
        if (arr) axml_append_raw_pattern(blob, len, &arr, &n, 2000);
        a->strings = arr;
        a->nstrings = n;
    }
    /* 权限：startswith("android.permission.") 去重排序取前 200 */
    const char* pfx = "android.permission.";
    size_t pl = strlen(pfx);
    const char* seen[4096];
    int nseen = 0;
    for (int i = 0; i < a->nstrings && nseen < 4096; i++) {
        const char* s = a->strings[i];
        if (strncmp(s, pfx, pl) != 0) continue;
        int dup = 0;
        for (int k = 0; k < nseen; k++)
            if (strcmp(seen[k], s) == 0) { dup = 1; break; }
        if (!dup) seen[nseen++] = s;
    }
    if (nseen > 1) {
        for (int i = 1; i < nseen; i++) {
            const char* v = seen[i];
            int j = i - 1;
            while (j >= 0 && strcmp(seen[j], v) > 0) { seen[j + 1] = seen[j]; j--; }
            seen[j + 1] = v;
        }
    }
    for (int i = 0; i < nseen && i < 200; i++) {
        if (!axml_perm_has(a, seen[i])) {
            if (a->nperm >= a->permcap) {
                int ncap = a->permcap ? a->permcap * 2 : 16;
                char** np = (char**)realloc(a->permissions, (size_t)ncap * sizeof(char*));
                if (!np) break;
                a->permissions = np;
                a->permcap = ncap;
            }
            char* cp = XzFxStrDup(seen[i]);
            if (cp) a->permissions[a->nperm++] = cp;
        }
    }
    /* 包名：出现次数最多（并列取首次出现） */
    const char* best = NULL;
    int best_count = 0;
    for (int i = 0; i < a->nstrings; i++) {
        const char* s = a->strings[i];
        if (!axml_is_pkg(s)) continue;
        int already_before = 0;
        for (int k = 0; k < i; k++) {
            if (strcmp(a->strings[k], s) == 0) { already_before = 1; break; }
        }
        if (already_before) continue;
        int cnt = 0;
        for (int k = i; k < a->nstrings; k++)
            if (strcmp(a->strings[k], s) == 0) cnt++;
        if (cnt > best_count) { best_count = cnt; best = s; }
    }
    if (best) axml_set(&a->package, best);
}

static void parse_axml(const unsigned char* blob, size_t len, XzAxml* a) {
    memset(a, 0, sizeof(*a));
    a->package = XzFxStrDup("");
    a->version_name = XzFxStrDup("");
    a->version_code = XzFxStrDup("");
    a->min_sdk = XzFxStrDup("");
    a->target_sdk = XzFxStrDup("");
    a->components = cJSON_CreateArray();
    if (len < 8) return;
    uint16_t ctype = le16(blob);
    uint16_t hsz = le16(blob + 2);
    uint32_t total = le32(blob + 4);
    if (ctype != 0x0003) return;
    size_t end = total >= 8 ? (total < len ? total : len) : len;
    size_t p = hsz >= 8 ? hsz : 8;
    char** strings = NULL;
    int nstrings = 0;
    int pool_failed = 0;
    if (p + 8 <= end && le16(blob + p) == 0x0001) {
        uint32_t sz = 0;
        if (axml_parse_string_pool(blob, len, p, &strings, &nstrings, &sz)) {
            p += sz;
        } else {
            pool_failed = 1;
            strings = NULL;
            nstrings = 0;
        }
    }
    a->strings = strings;
    a->nstrings = nstrings;
    if (!pool_failed && nstrings > 0) {
        #define STR_AT(idx) (((idx) == 0xFFFFFFFFu || (idx) >= (uint32_t)nstrings) ? "" : a->strings[(idx)])
        while (p + 8 <= end) {
            uint16_t ctype2 = le16(blob + p);
            uint16_t chsz = le16(blob + p + 2);
            uint32_t csize = le32(blob + p + 4);
            if (csize < 8 || p + csize > end) break;
            if (ctype2 == 0x0102) {
                if (p + 36 > end) break;
                uint32_t name_idx = le32(blob + p + 20);
                const char* ename = STR_AT(name_idx);
                uint16_t attr_start = le16(blob + p + 24);
                uint16_t attr_size = le16(blob + p + 26);
                uint16_t attr_count = le16(blob + p + 28);
                if (attr_size < 20) attr_size = 20;
                size_t ap = p + chsz + attr_start;
                /* 累积属性，按元素名提取所需字段 */
                char* pkg = NULL; char* vname = NULL; char* vcode = NULL;
                char* minsdk = NULL; char* targetsdk = NULL;
                char* permname = NULL; char* compname = NULL;
                uint32_t lim = attr_count < 256 ? attr_count : 256;
                for (uint32_t i = 0; i < lim; i++) {
                    size_t aa = ap + (size_t)i * attr_size;
                    if (aa + 20 > end) break;
                    /* uint32_t ans = le32(blob+aa) 未使用 */
                    uint32_t aname = le32(blob + aa + 4);
                    uint32_t rawv = le32(blob + aa + 8);
                    uint8_t tv_type = blob[aa + 15];
                    uint32_t tv_data = le32(blob + aa + 16);
                    const char* key = STR_AT(aname);
                    if (!key[0]) continue;
                    char valbuf[32];
                    const char* val = NULL;
                    if (rawv != 0xFFFFFFFFu) val = STR_AT(rawv);
                    else if (tv_type == 0x03) val = STR_AT(tv_data);
                    else if (tv_type == 0x10 || tv_type == 0x11) {
                        snprintf(valbuf, sizeof(valbuf), "%u", tv_data);
                        val = valbuf;
                    } else if (tv_type == 0x12) {
                        val = tv_data ? "true" : "false";
                    } else {
                        snprintf(valbuf, sizeof(valbuf), "%u", tv_data);
                        val = valbuf;
                    }
                    if (strcmp(ename, "manifest") == 0) {
                        if (strcmp(key, "package") == 0) { free(pkg); pkg = XzFxStrDup(val); }
                        else if (strcmp(key, "versionName") == 0) { free(vname); vname = XzFxStrDup(val); }
                        else if (strcmp(key, "versionCode") == 0) { free(vcode); vcode = XzFxStrDup(val); }
                    } else if (strcmp(ename, "uses-sdk") == 0) {
                        if (strcmp(key, "minSdkVersion") == 0) { free(minsdk); minsdk = XzFxStrDup(val); }
                        else if (strcmp(key, "targetSdkVersion") == 0) { free(targetsdk); targetsdk = XzFxStrDup(val); }
                    } else if (strcmp(ename, "uses-permission") == 0 ||
                               strcmp(ename, "uses-permission-sdk-23") == 0) {
                        if (strcmp(key, "name") == 0) { free(permname); permname = XzFxStrDup(val); }
                    } else if (strcmp(ename, "activity") == 0 || strcmp(ename, "activity-alias") == 0 ||
                               strcmp(ename, "service") == 0 || strcmp(ename, "receiver") == 0 ||
                               strcmp(ename, "provider") == 0) {
                        if (strcmp(key, "name") == 0) { free(compname); compname = XzFxStrDup(val); }
                    }
                }
                if (strcmp(ename, "manifest") == 0) {
                    if (pkg) axml_set(&a->package, pkg);
                    if (vname) axml_set(&a->version_name, vname);
                    if (vcode) axml_set(&a->version_code, vcode);
                } else if (strcmp(ename, "uses-sdk") == 0) {
                    if (minsdk) axml_set(&a->min_sdk, minsdk);
                    if (targetsdk) axml_set(&a->target_sdk, targetsdk);
                } else if (strcmp(ename, "uses-permission") == 0 ||
                           strcmp(ename, "uses-permission-sdk-23") == 0) {
                    if (permname && permname[0]) axml_perm_add(a, permname);
                } else if (strcmp(ename, "activity") == 0 || strcmp(ename, "activity-alias") == 0 ||
                           strcmp(ename, "service") == 0 || strcmp(ename, "receiver") == 0 ||
                           strcmp(ename, "provider") == 0) {
                    if (compname && compname[0]) axml_component_add(a, ename, compname);
                }
                free(pkg); free(vname); free(vcode); free(minsdk); free(targetsdk);
                free(permname); free(compname);
                a->parsed = 1;
            }
            p += csize;
        }
        #undef STR_AT
    }
    if (!a->parsed) {
        /* 字符串池解析失败时按 Python 语义落回原始字节扫描 */
        if (pool_failed || nstrings == 0) {
            /* 释放可能存在的空池并重新扫描 */
            for (int i = 0; i < a->nstrings; i++) free(a->strings[i]);
            free(a->strings);
            a->strings = NULL;
            a->nstrings = 0;
        }
        axml_heuristic(blob, len, a);
    }
}

/* ---------------- DEX ---------------- */
typedef struct {
    uint32_t string_count;
    uint32_t class_count;
    char** strings;
    int nstrings;
    char** classes;
    int nclasses;
} XzDex;

static void dex_free(XzDex* d) {
    for (int i = 0; i < d->nstrings; i++) free(d->strings[i]);
    free(d->strings);
    for (int i = 0; i < d->nclasses; i++) free(d->classes[i]);
    free(d->classes);
    memset(d, 0, sizeof(*d));
}

static int dex_uleb128(const unsigned char* d, size_t len, size_t* p, size_t* out) {
    size_t r = 0;
    int s = 0;
    for (int i = 0; i < 5; i++) {
        if (*p >= len) return 0;
        unsigned b = d[*p];
        (*p)++;
        r |= (size_t)(b & 0x7F) << s;
        if (!(b & 0x80)) break;
        s += 7;
    }
    *out = r;
    return 1;
}

/* 返回 1 表示合法 DEX */
static int parse_dex(const unsigned char* data, size_t len, XzDex* out) {
    memset(out, 0, sizeof(*out));
    if (len < 112 || memcmp(data, "dex\n", 4) != 0) return 0;
    uint32_t string_ids_size = le32(data + 56);
    uint32_t string_ids_off = le32(data + 60);
    uint32_t type_ids_size = le32(data + 64);
    uint32_t type_ids_off = le32(data + 68);
    uint32_t class_defs_size = le32(data + 96);
    uint32_t class_defs_off = le32(data + 100);
    out->string_count = string_ids_size;
    out->class_count = class_defs_size;
    size_t n = string_ids_size;
    if (string_ids_off == 0 || (uint64_t)string_ids_off + n * 4 > len) n = 0;
    size_t cap = n < 4000 ? n : 4000;
    char** strings = (char**)calloc(cap ? cap : 1, sizeof(char*));
    if (!strings) return 0;
    int ns = 0;
    for (size_t i = 0; i < cap; i++) {
        char* s = NULL;
        uint32_t off = le32(data + string_ids_off + i * 4);
        if (off == 0 || off >= len) {
            s = XzFxStrDup("");
        } else {
            size_t p = off, slen = 0;
            if (!dex_uleb128(data, len, &p, &slen)) {
                s = XzFxStrDup("");
            } else {
                size_t limit = p + 20000 < len ? p + 20000 : len;
                size_t found = (size_t)-1;
                for (size_t q = p; q < limit; q++) {
                    if (data[q] == 0) { found = q; break; }
                }
                size_t endpos;
                if (found == (size_t)-1) endpos = p + 200 < len ? p + 200 : len;
                else endpos = found;
                size_t outl = 0;
                char* dec = XzFxUtf8DecodeReplace(data + p, endpos - p, &outl);
                if (!dec) dec = XzFxStrDup("");
                size_t pb = XzFxUtf8PrefixBytes(dec, 2000);
                dec[pb] = 0;
                s = dec;
            }
        }
        strings[ns++] = s ? s : XzFxStrDup("");
    }
    out->strings = strings;
    out->nstrings = ns;
    /* type ids -> descriptor strings */
    char** type_desc = NULL;
    int nt = 0;
    size_t tn = type_ids_size;
    if (type_ids_off > 0 && (uint64_t)type_ids_off + tn * 4 <= len) {
        size_t tcap = tn < 4000 ? tn : 4000;
        type_desc = (char**)calloc(tcap ? tcap : 1, sizeof(char*));
        if (!type_desc) tcap = 0;
        for (size_t i = 0; i < tcap; i++) {
            uint32_t si = le32(data + type_ids_off + i * 4);
            if (si < (uint32_t)ns) type_desc[nt++] = XzFxStrDup(strings[si]);
            else type_desc[nt++] = XzFxStrDup("");
        }
    }
    size_t cn = class_defs_size;
    if (class_defs_off > 0 && (uint64_t)class_defs_off + cn * 32 <= len) {
        size_t ccap = cn < 1000 ? cn : 1000;
        out->classes = (char**)calloc(ccap ? ccap : 1, sizeof(char*));
        if (!out->classes) ccap = 0;
        for (size_t i = 0; i < ccap; i++) {
            uint32_t cidx = le32(data + class_defs_off + i * 32);
            if (cidx < (uint32_t)nt) {
                const char* d = type_desc[cidx];
                size_t dl = strlen(d);
                char* c;
                if (dl >= 2 && d[0] == 'L' && d[dl - 1] == ';') {
                    c = (char*)malloc(dl - 1);
                    if (c) {
                        memcpy(c, d + 1, dl - 2);
                        c[dl - 2] = 0;
                        for (char* q = c; *q; q++) if (*q == '/') *q = '.';
                    }
                } else {
                    c = XzFxStrDup(d);
                }
                out->classes[out->nclasses++] = c ? c : XzFxStrDup("");
            }
        }
    }
    if (type_desc) {
        for (int i = 0; i < nt; i++) free(type_desc[i]);
        free(type_desc);
    }
    return 1;
}

/* ---------------- 主流程 ---------------- */
static int apk_is_dex_name(const char* n) {
    if (strncmp(n, "classes", 7) != 0) return 0;
    const char* p = n + 7;
    while (*p >= '0' && *p <= '9') p++;
    return strcmp(p, ".dex") == 0;
}

static char* zip_member_trunc_name(const char* name) {
    size_t pb = XzFxUtf8PrefixBytes(name ? name : "", 120);
    char* r = (char*)malloc(pb + 1);
    if (!r) return XzFxStrDup("");
    if (pb) memcpy(r, name, pb);
    r[pb] = 0;
    return r;
}

int XzFxRunApk(XzFxCtx* c, const char* input_path) {
    XzFxZip z;
    memset(&z, 0, sizeof(z));
    char err[512] = { 0 };
    if (!XzFxZipOpenFile(input_path, &z, err, sizeof(err))) {
        char msg[700];
        snprintf(msg, sizeof(msg), "不是有效的 ZIP/APK 文件: %s", err[0] ? err : "File is not a zip file");
        XzFxFail(c, "E_BAD_INPUT", msg);
        return 2;
    }
    char lcode[64], lmsg[512];
    if (XzFxZipCheckLimits(&z, lcode, sizeof(lcode), lmsg, sizeof(lmsg))) {
        XzFxFail(c, lcode, lmsg);
        XzFxZipClose(&z);
        return 2;
    }
    XzFxMeta(c, "apk", NULL);

    XzAxml manifest;
    memset(&manifest, 0, sizeof(manifest));
    int minfo = XzFxZipFind(&z, "AndroidManifest.xml");
    if (minfo >= 0) {
        unsigned char* blob = NULL;
        size_t blen = 0;
        char rerr[256] = { 0 };
        int rr = XzFxZipReadEntry(&z, minfo, &blob, &blen, 64ULL * 1024 * 1024, rerr, sizeof(rerr));
        if (rr == -2) {
            char* tn = zip_member_trunc_name("AndroidManifest.xml");
            char msg[256];
            snprintf(msg, sizeof(msg), "ZIP 成员 %s 超过上限", tn);
            free(tn);
            XzFxFail(c, "E_LIMIT", msg);
            XzFxZipClose(&z);
            return 2;
        }
        if (rr != 0) {
            char* m = XzFxStrDup(rerr[0] ? rerr : "bad member");
            XzFxNote(c, "AndroidManifest.xml 解析失败: %s", m);
            free(m);
            c->partial = 1;
        } else {
            parse_axml(blob, blen, &manifest);
        }
        free(blob);
    } else {
        /* 默认 manifest 字段（与 Python 初始字典一致） */
        manifest.package = XzFxStrDup("");
        manifest.version_name = XzFxStrDup("");
        manifest.version_code = XzFxStrDup("");
        manifest.min_sdk = XzFxStrDup("");
        manifest.target_sdk = XzFxStrDup("");
        manifest.components = cJSON_CreateArray();
        XzFxNote(c, "缺少 AndroidManifest.xml");
        c->partial = 1;
    }
    int mparsed = manifest.parsed;
    double mconf = mparsed ? 0.9 : ((manifest.package && manifest.package[0]) ? 0.5 : 0.3);
    const char* mbasis = mparsed ? "parsed" : "heuristic";

    cJSON* app_attrs = cJSON_CreateObject();
    cJSON_AddStringToObject(app_attrs, "package", manifest.package ? manifest.package : "");
    cJSON_AddStringToObject(app_attrs, "version_name", manifest.version_name ? manifest.version_name : "");
    cJSON_AddStringToObject(app_attrs, "version_code", manifest.version_code ? manifest.version_code : "");
    cJSON_AddStringToObject(app_attrs, "min_sdk", manifest.min_sdk ? manifest.min_sdk : "");
    cJSON_AddStringToObject(app_attrs, "target_sdk", manifest.target_sdk ? manifest.target_sdk : "");
    cJSON* perm_arr = cJSON_CreateArray();
    for (int i = 0; i < manifest.nperm; i++)
        cJSON_AddItemToArray(perm_arr, cJSON_CreateString(manifest.permissions[i]));
    cJSON_AddItemToObject(app_attrs, "permissions", perm_arr);
    cJSON* comps = manifest.components ? manifest.components : cJSON_CreateArray();
    manifest.components = NULL;
    cJSON_AddItemToObject(app_attrs, "components", comps);
    cJSON_AddNumberToObject(app_attrs, "file_count", z.count);
    cJSON_AddBoolToObject(app_attrs, "manifest_parsed", mparsed ? 1 : 0);
    char app_id[512] = { 0 };
    int app_ok = XzFxEntity(c, "app", "apk-app", app_attrs, "AndroidManifest.xml",
                            mparsed ? "zip+axml" : "zip+string-heuristic",
                            mconf, mbasis, "", "", app_id, sizeof(app_id));

    /* 权限实体 */
    int maxperm = manifest.nperm < 300 ? manifest.nperm : 300;
    for (int i = 0; i < maxperm; i++) {
        cJSON* pa = cJSON_CreateObject();
        cJSON_AddStringToObject(pa, "name", manifest.permissions[i]);
        cJSON_AddBoolToObject(pa, "declared_in_manifest", 1);
        char base[64];
        snprintf(base, sizeof(base), "apk-perm-%d", i + 1);
        char pid[512] = { 0 };
        if (XzFxEntity(c, "permission", base, pa, "AndroidManifest.xml",
                       "axml-attribute", mconf, mbasis, "", "", pid, sizeof(pid))) {
            if (app_ok) XzFxLink(c, app_id, pid, "requests_permission", mconf, mbasis);
        }
    }

    /* 文件清单（前 3000 条） */
    char** file_names = (char**)calloc(3000, sizeof(char*));
    char** file_ids = (char**)calloc(3000, sizeof(char*));
    int nfiles = 0;
    for (int idx = 0; idx < z.count; idx++) {
        if (XzFxCheckDeadline(c)) break;
        XzFxZipEntry* e = &z.entries[idx];
        if (e->is_dir) continue;
        if (idx >= 3000) {
            c->partial = 1;
            c->truncated = 1;
            XzFxNote(c, "文件清单超过 3000 条已截断");
            break;
        }
        const char* fname = e->name;
        uint64_t fsize = e->uncomp_size;
        char fsha[65] = { 0 };
        if (fsize <= 64ULL * 1024 * 1024) {
            unsigned char* fb = NULL;
            size_t fl = 0;
            char rerr[128];
            if (XzFxZipReadEntry(&z, idx, &fb, &fl, 64ULL * 1024 * 1024, rerr, sizeof(rerr)) == 0) {
                XzFxSha256(fb, fl, fsha);
            }
            free(fb);
        }
        cJSON* fa = cJSON_CreateObject();
        cJSON_AddStringToObject(fa, "name", fname);
        cJSON_AddNumberToObject(fa, "size", (double)fsize);
        cJSON_AddStringToObject(fa, "sha256", fsha);
        cJSON_AddNumberToObject(fa, "compressed_size", (double)e->comp_size);
        size_t ll = strlen(fname) + 5;
        char* loc = (char*)malloc(ll);
        if (loc) snprintf(loc, ll, "zip:%s", fname);
        char base[64];
        snprintf(base, sizeof(base), "apk-file-%d", idx + 1);
        char fid[512] = { 0 };
        int ok = XzFxEntity(c, "file", base, fa, loc ? loc : "", "zip-entry+sha256",
                            0.95, "parsed", "", "", fid, sizeof(fid));
        free(loc);
        if (ok && file_names && file_ids && nfiles < 3000) {
            file_names[nfiles] = XzFxStrDup(fname);
            file_ids[nfiles] = XzFxStrDup(fid);
            if (file_names[nfiles] && file_ids[nfiles]) nfiles++;
        }
    }

    /* DEX 类/字符串：收集唯一文件名（后者覆盖前者内容但保持首次顺序） */
    typedef struct { char* name; int last_idx; } DexName;
    DexName* uniq = (DexName*)calloc((size_t)(z.count ? z.count : 1), sizeof(DexName));
    int nuniq = 0;
    for (int i = 0; i < z.count; i++) {
        const char* nm = z.entries[i].name;
        int found = -1;
        for (int k = 0; k < nuniq; k++) {
            if (strcmp(uniq[k].name, nm) == 0) { found = k; break; }
        }
        if (found >= 0) {
            uniq[found].last_idx = i;
        } else if (uniq) {
            uniq[nuniq].name = XzFxStrDup(nm);
            uniq[nuniq].last_idx = i;
            nuniq++;
        }
    }
    /* 过滤 classes\d*\.dex$ 并排序 */
    DexName* dexs = (DexName*)calloc((size_t)(nuniq ? nuniq : 1), sizeof(DexName));
    int ndex = 0;
    for (int i = 0; i < nuniq; i++) {
        if (apk_is_dex_name(uniq[i].name)) dexs[ndex++] = uniq[i];
    }
    /* 简单插入排序（字典序） */
    for (int i = 1; i < ndex; i++) {
        DexName v = dexs[i];
        int j = i - 1;
        while (j >= 0 && strcmp(dexs[j].name, v.name) > 0) { dexs[j + 1] = dexs[j]; j--; }
        dexs[j + 1] = v;
    }
    int ndex_run = ndex < 16 ? ndex : 16;
    for (int di = 0; di < ndex_run; di++) {
        if (XzFxCheckDeadline(c)) break;
        const char* dn = dexs[di].name;
        int eidx = dexs[di].last_idx;
        XzFxZipEntry* de = &z.entries[eidx];
        if (de->uncomp_size > 128ULL * 1024 * 1024) {
            XzFxNote(c, "%s 超过 128MB 跳过", dn);
            c->partial = 1;
            continue;
        }
        if (de->uncomp_size > 64ULL * 1024 * 1024) {
            char* tn = zip_member_trunc_name(dn);
            char msg[256];
            snprintf(msg, sizeof(msg), "ZIP 成员 %s 超过上限", tn);
            free(tn);
            XzFxFail(c, "E_LIMIT", msg);
            for (int k = 0; k < nfiles; k++) { free(file_names[k]); free(file_ids[k]); }
            free(file_names); free(file_ids);
            for (int k = 0; k < nuniq; k++) free(uniq[k].name);
            free(uniq); free(dexs);
            axml_free(&manifest);
            XzFxZipClose(&z);
            return 2;
        }
        unsigned char* dblob = NULL;
        size_t dlen = 0;
        char rerr[256] = { 0 };
        int rr = XzFxZipReadEntry(&z, eidx, &dblob, &dlen, 64ULL * 1024 * 1024, rerr, sizeof(rerr));
        if (rr != 0) {
            XzFxNote(c, "%s 读取失败: %s", dn, rerr[0] ? rerr : "bad member");
            c->partial = 1;
            continue;
        }
        XzDex dex;
        int okdex = parse_dex(dblob, dlen, &dex);
        char base[64];
        snprintf(base, sizeof(base), "apk-dex-%d", di + 1);
        size_t dlocl = strlen(dn) + 5;
        char* dloc = (char*)malloc(dlocl);
        if (dloc) snprintf(dloc, dlocl, "zip:%s", dn);
        if (!okdex) {
            char dsha[65];
            XzFxSha256(dblob, dlen, dsha);
            cJSON* da = cJSON_CreateObject();
            cJSON_AddStringToObject(da, "file", dn);
            cJSON_AddNumberToObject(da, "size", (double)dlen);
            cJSON_AddStringToObject(da, "sha256", dsha);
            cJSON_AddStringToObject(da, "parse_error", "not a valid DEX header");
            char did[512] = { 0 };
            if (XzFxEntity(c, "dex_artifact", base, da, dloc ? dloc : "", "dex-header",
                           0.4, "heuristic", "", "", did, sizeof(did))) {
                if (app_ok) XzFxLink(c, app_id, did, "contains", 0.5, "heuristic");
            }
            free(dloc);
            free(dblob);
            continue;
        }
        char dsha[65];
        XzFxSha256(dblob, dlen, dsha);
        /* 字符串预览：可读去重前 300 条，每条截 300 字符 */
        const char* seen[300];
        int nseen = 0;
        cJSON* preview = cJSON_CreateArray();
        for (int i = 0; i < dex.nstrings && nseen < 300; i++) {
            const char* s = dex.strings[i];
            if (!s || !s[0]) continue;
            int dup = 0;
            for (int k = 0; k < nseen; k++)
                if (strcmp(seen[k], s) == 0) { dup = 1; break; }
            if (dup) continue;
            seen[nseen++] = s;
            size_t pb = XzFxUtf8PrefixBytes(s, 300);
            char* sub = (char*)malloc(pb + 1);
            if (sub) {
                memcpy(sub, s, pb);
                sub[pb] = 0;
                cJSON_AddItemToArray(preview, cJSON_CreateString(sub));
                free(sub);
            }
        }
        cJSON* da = cJSON_CreateObject();
        cJSON_AddStringToObject(da, "file", dn);
        cJSON_AddNumberToObject(da, "size", (double)dlen);
        cJSON_AddStringToObject(da, "sha256", dsha);
        cJSON_AddNumberToObject(da, "string_count", (double)dex.string_count);
        cJSON_AddNumberToObject(da, "class_count", (double)dex.class_count);
        cJSON* cls_arr = cJSON_CreateArray();
        int ncls = dex.nclasses < 300 ? dex.nclasses : 300;
        for (int i = 0; i < ncls; i++)
            cJSON_AddItemToArray(cls_arr, cJSON_CreateString(dex.classes[i]));
        cJSON_AddItemToObject(da, "classes", cls_arr);
        cJSON_AddItemToObject(da, "strings_preview", preview);
        char did[512] = { 0 };
        if (XzFxEntity(c, "dex_artifact", base, da, dloc ? dloc : "", "dex-string-ids+class-defs",
                       0.95, "parsed", "", "", did, sizeof(did))) {
            if (app_ok) XzFxLink(c, app_id, did, "contains", 0.95, "parsed");
            const char* ffid = NULL;
            for (int k = nfiles - 1; k >= 0; k--) {
                if (strcmp(file_names[k], dn) == 0) { ffid = file_ids[k]; break; }
            }
            if (ffid) XzFxLink(c, did, ffid, "describes_file", 0.9, "parsed");
        }
        free(dloc);
        dex_free(&dex);
        free(dblob);
    }

    for (int k = 0; k < nfiles; k++) { free(file_names[k]); free(file_ids[k]); }
    free(file_names); free(file_ids);
    for (int k = 0; k < nuniq; k++) free(uniq[k].name);
    free(uniq); free(dexs);

    cJSON* lim = cJSON_CreateArray();
    cJSON_AddItemToArray(lim, cJSON_CreateString("未反编译 DEX（仅解析 string_ids/type_ids/class_defs）"));
    cJSON_AddItemToArray(lim, cJSON_CreateString("未验证 APK 签名"));
    cJSON_AddItemToArray(lim, cJSON_CreateString("AndroidManifest 使用最小 AXML 解块，复杂属性可能缺失"));
    XzFxSummary(c, lim, NULL);
    axml_free(&manifest);
    XzFxZipClose(&z);
    return 0;
}
