/* cite_verify.c - 确定性证据引用校验内核
 *
 * 实现要点：
 *   - 纯 C99 + cJSON，无数据库/无网络依赖；
 *   - UTF-8 文本切成中文 bigram（单字退化为 unigram）与英文/数字小写词，
 *     用哈希集合去重后计算“claim token 被来源文本覆盖的比例”作为覆盖率；
 *   - 引用抽取：marker（[ref:xxx]）、编号模式（EV-xxx / A####-### / #123 /
 *     evidence.code 字面量）、文本覆盖率 > 0.35 的 overlap 候选；
 *   - 只输出能解析到输入索引实体的候选，不编造引用；
 *   - 校验：有效引用加权 + 文本覆盖率 -> support_score，按确定性阈值判定
 *     supported/pass、weak/degrade、unsupported/block；
 *   - 回复包装：只在 strict 且无有效引用时于末尾追加提示，不篡改原文。
 */
#define _CRT_SECURE_NO_WARNINGS
#include "cite_verify.h"
#include "cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>

void CiteFree(void* p) { free(p); }

#define CITE_OVERLAP_THRESHOLD 0.35
#define CITE_SUPPORT_THRESHOLD 0.50
#define CITE_NO_REF_NOTICE "\xE2\x9A\xA0 未找到可溯源证据引用，请人工核实后再采纳"
#define CITE_INVALID_REF_NOTICE "\xE2\x9A\xA0 存在无法溯源的证据引用，请人工核实后再采纳"

/* ------------------------------------------------------------------ */
/* 基础工具                                                            */
/* ------------------------------------------------------------------ */

static void SetErr(char** err_out, const char* fmt, ...) {
    char tmp[1024];
    va_list ap;
    char* p;
    if (!err_out) return;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    p = (char*)malloc(strlen(tmp) + 1);
    if (p) strcpy(p, tmp);
    *err_out = p;
}

static char* DupStr(const char* s) {
    size_t n;
    char* p;
    if (!s) return NULL;
    n = strlen(s) + 1;
    p = (char*)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static char* DupTrimRange(const char* a, const char* b) {
    char* p;
    size_t n;
    while (a < b && isspace((unsigned char)*a)) a++;
    while (b > a && isspace((unsigned char)b[-1])) b--;
    n = (size_t)(b - a);
    if (n == 0) return NULL;
    p = (char*)malloc(n + 1);
    if (!p) return NULL;
    memcpy(p, a, n);
    p[n] = '\0';
    return p;
}

static double Round4(double v) {
    if (v < 0.0) v = 0.0;
    if (v > 1.0) v = 1.0;
    return (double)((long long)(v * 10000.0 + 0.5)) / 10000.0;
}

static const char* GetStr(cJSON* obj, const char* key) {
    cJSON* it;
    if (!obj || !cJSON_IsObject(obj)) return NULL;
    it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (it && cJSON_IsString(it) && it->valuestring) return it->valuestring;
    return NULL;
}

static int ParseBoolField(cJSON* obj, const char* key, int defval) {
    cJSON* it;
    if (!obj || !cJSON_IsObject(obj)) return defval;
    it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!it) return defval;
    if (cJSON_IsBool(it)) return cJSON_IsTrue(it) ? 1 : 0;
    if (cJSON_IsNumber(it)) return it->valuedouble != 0.0 ? 1 : 0;
    if (cJSON_IsString(it) && it->valuestring) {
        if (!strcmp(it->valuestring, "false") || !strcmp(it->valuestring, "0") ||
            !strcmp(it->valuestring, "no")) return 0;
        return 1;
    }
    return defval;
}

static char* MakeErrorJson(const char* msg) {
    cJSON* root = cJSON_CreateObject();
    char* s;
    if (!root) return NULL;
    cJSON_AddNumberToObject(root, "ok", 0);
    cJSON_AddStringToObject(root, "error", msg ? msg : "未知错误");
    s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return s;
}

/* ------------------------------------------------------------------ */
/* UTF-8 token 哈希集合                                                */
/* ------------------------------------------------------------------ */

typedef struct {
    char* s;
    unsigned int len;
    unsigned int hash;
} Token;

typedef struct {
    Token* items;
    int count;
    int cap;
    int* slots;     /* 存 items 下标，-1 为空 */
    int slot_cap;
} TokenSet;

static unsigned int HashBytes(const char* p, size_t n) {
    unsigned int h = 2166136261u;
    size_t i;
    for (i = 0; i < n; i++) {
        h ^= (unsigned char)p[i];
        h *= 16777619u;
    }
    return h;
}

static void TokenSetInit(TokenSet* ts) {
    ts->items = NULL;
    ts->count = 0;
    ts->cap = 0;
    ts->slots = NULL;
    ts->slot_cap = 0;
}

static void TokenSetFree(TokenSet* ts) {
    int i;
    for (i = 0; i < ts->count; i++) free(ts->items[i].s);
    free(ts->items);
    free(ts->slots);
    TokenSetInit(ts);
}

static void TokenSetRehash(TokenSet* ts, int new_cap) {
    int* ns;
    int i;
    unsigned int mask;
    ns = (int*)malloc((size_t)new_cap * sizeof(int));
    if (!ns) return;
    for (i = 0; i < new_cap; i++) ns[i] = -1;
    mask = (unsigned int)new_cap - 1u;
    for (i = 0; i < ts->count; i++) {
        unsigned int pos = ts->items[i].hash & mask;
        while (ns[pos] != -1) pos = (pos + 1u) & mask;
        ns[pos] = i;
    }
    free(ts->slots);
    ts->slots = ns;
    ts->slot_cap = new_cap;
}

static int TokenSetContains(const TokenSet* ts, const Token* t) {
    unsigned int mask, pos;
    if (ts->slot_cap <= 0 || !ts->slots) return 0;
    mask = (unsigned int)ts->slot_cap - 1u;
    pos = t->hash & mask;
    while (ts->slots[pos] != -1) {
        const Token* x = &ts->items[ts->slots[pos]];
        if (x->hash == t->hash && x->len == t->len &&
            memcmp(x->s, t->s, t->len) == 0) return 1;
        pos = (pos + 1u) & mask;
    }
    return 0;
}

static void TokenSetInsert(TokenSet* ts, const char* s, int len) {
    unsigned int h, mask, pos;
    int i;
    Token* t;
    if (len <= 0) return;
    h = HashBytes(s, (size_t)len);
    if (ts->slot_cap > 0 && ts->slots) {
        mask = (unsigned int)ts->slot_cap - 1u;
        pos = h & mask;
        while (ts->slots[pos] != -1) {
            const Token* x = &ts->items[ts->slots[pos]];
            if (x->hash == h && x->len == (unsigned int)len &&
                memcmp(x->s, s, (size_t)len) == 0) return;
            pos = (pos + 1u) & mask;
        }
    }
    if (ts->slot_cap == 0 || ts->count * 2 >= ts->slot_cap) {
        int nc = ts->slot_cap ? ts->slot_cap * 2 : 64;
        TokenSetRehash(ts, nc);
    }
    if (ts->count >= ts->cap) {
        int nc = ts->cap ? ts->cap * 2 : 16;
        Token* ni = (Token*)realloc(ts->items, (size_t)nc * sizeof(Token));
        if (!ni) return;
        ts->items = ni;
        ts->cap = nc;
    }
    if (!ts->slots) return;
    t = &ts->items[ts->count];
    t->s = (char*)malloc((size_t)len + 1);
    if (!t->s) return;
    memcpy(t->s, s, (size_t)len);
    t->s[len] = '\0';
    t->len = (unsigned int)len;
    t->hash = h;
    mask = (unsigned int)ts->slot_cap - 1u;
    pos = h & mask;
    while (ts->slots[pos] != -1) pos = (pos + 1u) & mask;
    ts->slots[pos] = ts->count;
    ts->count++;
    (void)i;
}

static int IsAsciiAlnumCp(int cp) {
    return (cp >= '0' && cp <= '9') || (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z');
}

static int IsCjkCp(int cp) {
    return (cp >= 0x4E00 && cp <= 0x9FFF) ||
           (cp >= 0x3400 && cp <= 0x4DBF) ||
           (cp >= 0xF900 && cp <= 0xFAFF);
}

static int DecodeUtf8(const unsigned char* s, const unsigned char* end, int* out_len) {
    unsigned char c;
    if (s >= end) { *out_len = 0; return -1; }
    c = s[0];
    if (c < 0x80) { *out_len = 1; return (int)c; }
    if ((c & 0xE0) == 0xC0) {
        if (s + 1 < end && (s[1] & 0xC0) == 0x80) {
            *out_len = 2;
            return ((c & 0x1F) << 6) | (s[1] & 0x3F);
        }
    } else if ((c & 0xF0) == 0xE0) {
        if (s + 2 < end && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
            *out_len = 3;
            return ((c & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F);
        }
    } else if ((c & 0xF8) == 0xF0) {
        if (s + 3 < end && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 &&
            (s[3] & 0xC0) == 0x80) {
            *out_len = 4;
            return ((c & 0x07) << 18) | ((s[1] & 0x3F) << 12) |
                   ((s[2] & 0x3F) << 6) | (s[3] & 0x3F);
        }
    }
    *out_len = 1;
    return -1;
}

/* 中文：连续汉字按 bigram（单字退化为 unigram）；英文/数字：小写词；其余为分隔符。 */
static void TokenSetBuild(TokenSet* ts, const char* text) {
    const unsigned char* p;
    const unsigned char* end;
    char word[128];
    int wlen = 0;
    char prev[8];
    int prev_len = 0;
    int cjk_count = 0;

    TokenSetInit(ts);
    if (!text) return;
    p = (const unsigned char*)text;
    end = p + strlen(text);

    while (p < end) {
        int clen = 0;
        int cp = DecodeUtf8(p, end, &clen);
        if (clen <= 0) break;
        if (cp >= 0 && cp < 0x80 && IsAsciiAlnumCp(cp)) {
            if (cjk_count > 0) {
                if (cjk_count == 1) TokenSetInsert(ts, prev, prev_len);
                cjk_count = 0;
            }
            if (wlen < (int)sizeof(word) - 1) {
                word[wlen++] = (char)tolower((unsigned char)cp);
            }
        } else if (cp >= 0 && IsCjkCp(cp)) {
            if (wlen > 0) {
                TokenSetInsert(ts, word, wlen);
                wlen = 0;
            }
            if (cjk_count >= 1) {
                char tmp[16];
                memcpy(tmp, prev, (size_t)prev_len);
                memcpy(tmp + prev_len, p, (size_t)clen);
                TokenSetInsert(ts, tmp, prev_len + clen);
            }
            if (clen <= (int)sizeof(prev)) {
                memcpy(prev, p, (size_t)clen);
                prev_len = clen;
            }
            cjk_count++;
        } else {
            if (wlen > 0) {
                TokenSetInsert(ts, word, wlen);
                wlen = 0;
            }
            if (cjk_count == 1) {
                TokenSetInsert(ts, prev, prev_len);
            }
            cjk_count = 0;
        }
        p += clen;
    }
    if (wlen > 0) TokenSetInsert(ts, word, wlen);
    if (cjk_count == 1) TokenSetInsert(ts, prev, prev_len);
}

/* claim 的 token 被 source 覆盖的比例 0..1 */
static double TokensCoverage(const TokenSet* claim, const TokenSet* source) {
    int i;
    int matched = 0;
    if (claim->count <= 0 || source->count <= 0) return 0.0;
    for (i = 0; i < claim->count; i++) {
        if (TokenSetContains(source, &claim->items[i])) matched++;
    }
    return (double)matched / (double)claim->count;
}

/* ------------------------------------------------------------------ */
/* 实体索引                                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    char* id;
    char* code;
    const char* type;   /* 字面量："evidence"/"document"/"utterance"/"annotation" */
    char* text;
    TokenSet tokens;
} Entity;

typedef struct {
    Entity* items;
    int count;
    int cap;
} Index;

static void IndexInit(Index* idx) {
    idx->items = NULL;
    idx->count = 0;
    idx->cap = 0;
}

static void IndexFree(Index* idx) {
    int i;
    for (i = 0; i < idx->count; i++) {
        free(idx->items[i].id);
        free(idx->items[i].code);
        free(idx->items[i].text);
        TokenSetFree(&idx->items[i].tokens);
    }
    free(idx->items);
    IndexInit(idx);
}

static void IndexAdd(Index* idx, const char* id, const char* code,
                     const char* type, const char* text) {
    Entity* e;
    int i;
    if (!id || !*id) return;
    for (i = 0; i < idx->count; i++) {
        if (strcmp(idx->items[i].id, id) == 0 && strcmp(idx->items[i].type, type) == 0) return;
    }
    if (idx->count >= idx->cap) {
        int nc = idx->cap ? idx->cap * 2 : 16;
        Entity* ni = (Entity*)realloc(idx->items, (size_t)nc * sizeof(Entity));
        if (!ni) return;
        idx->items = ni;
        idx->cap = nc;
    }
    e = &idx->items[idx->count];
    memset(e, 0, sizeof(*e));
    e->id = DupStr(id);
    e->code = (code && *code) ? DupStr(code) : NULL;
    e->type = type;
    e->text = DupStr(text ? text : "");
    TokenSetBuild(&e->tokens, e->text ? e->text : "");
    idx->count++;
}

static void BuildIndex(Index* idx, cJSON* root) {
    cJSON* arr;
    cJSON* it;
    IndexInit(idx);
    if (!root || !cJSON_IsObject(root)) return;

    arr = cJSON_GetObjectItemCaseSensitive(root, "evidence");
    if (arr && cJSON_IsArray(arr)) {
        cJSON_ArrayForEach(it, arr) {
            if (!cJSON_IsObject(it)) continue;
            IndexAdd(idx, GetStr(it, "id"), GetStr(it, "code"), "evidence",
                     GetStr(it, "description"));
        }
    }
    arr = cJSON_GetObjectItemCaseSensitive(root, "documents");
    if (arr && cJSON_IsArray(arr)) {
        cJSON_ArrayForEach(it, arr) {
            if (!cJSON_IsObject(it)) continue;
            IndexAdd(idx, GetStr(it, "id"), NULL, "document", GetStr(it, "title"));
        }
    }
    arr = cJSON_GetObjectItemCaseSensitive(root, "utterances");
    if (arr && cJSON_IsArray(arr)) {
        cJSON_ArrayForEach(it, arr) {
            if (!cJSON_IsObject(it)) continue;
            IndexAdd(idx, GetStr(it, "id"), NULL, "utterance", GetStr(it, "text"));
        }
    }
    arr = cJSON_GetObjectItemCaseSensitive(root, "annotations");
    if (arr && cJSON_IsArray(arr)) {
        cJSON_ArrayForEach(it, arr) {
            if (!cJSON_IsObject(it)) continue;
            IndexAdd(idx, GetStr(it, "id"), NULL, "annotation", GetStr(it, "label"));
        }
    }
}

/* 引用解析：先按 id，再按 evidence.code。返回索引内实体（id 为规范 id）。 */
static Entity* IndexResolve(Index* idx, const char* ref, int* via_code) {
    int i;
    if (via_code) *via_code = 0;
    if (!idx || !ref || !*ref) return NULL;
    for (i = 0; i < idx->count; i++) {
        if (idx->items[i].id && strcmp(idx->items[i].id, ref) == 0) return &idx->items[i];
    }
    for (i = 0; i < idx->count; i++) {
        if (strcmp(idx->items[i].type, "evidence") == 0 &&
            idx->items[i].code && strcmp(idx->items[i].code, ref) == 0) {
            if (via_code) *via_code = 1;
            return &idx->items[i];
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* 候选引用列表                                                        */
/* ------------------------------------------------------------------ */

typedef struct {
    char* ref_id;
    const char* ref_type;
    double score;
    const char* method;
    int method_rank;    /* marker=3, code=2, overlap=1 */
} CandItem;

typedef struct {
    CandItem* items;
    int count;
    int cap;
} CandList;

static void CandListInit(CandList* l) {
    l->items = NULL;
    l->count = 0;
    l->cap = 0;
}

static void CandListFree(CandList* l) {
    int i;
    for (i = 0; i < l->count; i++) free(l->items[i].ref_id);
    free(l->items);
    CandListInit(l);
}

static int MethodRank(const char* method) {
    if (!strcmp(method, "marker")) return 3;
    if (!strcmp(method, "code")) return 2;
    return 1;
}

/* 同一实体只保留一条候选：高分优先，同分保留方法优先级高者（marker > code > overlap）。 */
static void CandAdd(CandList* l, const char* ref_id, const char* ref_type,
                    double score, const char* method) {
    int i;
    int rank = MethodRank(method);
    for (i = 0; i < l->count; i++) {
        if (strcmp(l->items[i].ref_id, ref_id) == 0 &&
            strcmp(l->items[i].ref_type, ref_type) == 0) {
            double diff = score - l->items[i].score;
            if (diff > 1e-9 || (diff > -1e-9 && diff < 1e-9 && rank > l->items[i].method_rank)) {
                l->items[i].score = score;
                l->items[i].method = method;
                l->items[i].method_rank = rank;
            }
            return;
        }
    }
    if (l->count >= l->cap) {
        int nc = l->cap ? l->cap * 2 : 8;
        CandItem* ni = (CandItem*)realloc(l->items, (size_t)nc * sizeof(CandItem));
        if (!ni) return;
        l->items = ni;
        l->cap = nc;
    }
    l->items[l->count].ref_id = DupStr(ref_id);
    if (!l->items[l->count].ref_id) return;
    l->items[l->count].ref_type = ref_type;
    l->items[l->count].score = score;
    l->items[l->count].method = method;
    l->items[l->count].method_rank = rank;
    l->count++;
}

static int CandCmp(const void* pa, const void* pb) {
    const CandItem* a = (const CandItem*)pa;
    const CandItem* b = (const CandItem*)pb;
    double diff = b->score - a->score;
    if (diff > 1e-9) return 1;
    if (diff < -1e-9) return -1;
    if (a->method_rank != b->method_rank) return b->method_rank - a->method_rank;
    return strcmp(a->ref_id, b->ref_id);
}

static void CandSort(CandList* l) {
    if (l->count > 1) qsort(l->items, (size_t)l->count, sizeof(CandItem), CandCmp);
}

static cJSON* CandListToJson(const CandList* l) {
    cJSON* arr = cJSON_CreateArray();
    int i;
    if (!arr) return NULL;
    for (i = 0; i < l->count; i++) {
        cJSON* o = cJSON_CreateObject();
        if (!o) continue;
        cJSON_AddStringToObject(o, "ref_id", l->items[i].ref_id ? l->items[i].ref_id : "");
        cJSON_AddStringToObject(o, "ref_type", l->items[i].ref_type ? l->items[i].ref_type : "unknown");
        cJSON_AddNumberToObject(o, "score", l->items[i].score);
        cJSON_AddStringToObject(o, "method", l->items[i].method ? l->items[i].method : "overlap");
        cJSON_AddItemToArray(arr, o);
    }
    return arr;
}

/* ------------------------------------------------------------------ */
/* 文本线索扫描（marker / code）                                       */
/* ------------------------------------------------------------------ */

typedef struct {
    char* raw;
    int is_marker;
} RawRef;

typedef struct {
    RawRef* items;
    int count;
    int cap;
} RawList;

static void RawListInit(RawList* l) {
    l->items = NULL;
    l->count = 0;
    l->cap = 0;
}

static void RawListFree(RawList* l) {
    int i;
    for (i = 0; i < l->count; i++) free(l->items[i].raw);
    free(l->items);
    RawListInit(l);
}

static void RawAddRange(RawList* l, const char* a, size_t n, int is_marker) {
    char* s;
    int i;
    while (n > 0 && isspace((unsigned char)*a)) { a++; n--; }
    while (n > 0 && isspace((unsigned char)a[n - 1])) n--;
    if (n == 0 || n > 512) return;
    for (i = 0; i < l->count; i++) {
        if (strlen(l->items[i].raw) == n && memcmp(l->items[i].raw, a, n) == 0) {
            if (is_marker) l->items[i].is_marker = 1;
            return;
        }
    }
    s = (char*)malloc(n + 1);
    if (!s) return;
    memcpy(s, a, n);
    s[n] = '\0';
    if (l->count >= l->cap) {
        int nc = l->cap ? l->cap * 2 : 8;
        RawRef* ni = (RawRef*)realloc(l->items, (size_t)nc * sizeof(RawRef));
        if (!ni) { free(s); return; }
        l->items = ni;
        l->cap = nc;
    }
    l->items[l->count].raw = s;
    l->items[l->count].is_marker = is_marker ? 1 : 0;
    l->count++;
}

static void ScanMarkers(const char* text, RawList* out) {
    const char* p = text;
    if (!text) return;
    while ((p = strchr(p, '[')) != NULL) {
        const char* q = p + 1;
        while (*q == ' ' || *q == '\t') q++;
        if ((q[0] == 'r' || q[0] == 'R') && (q[1] == 'e' || q[1] == 'E') &&
            (q[2] == 'f' || q[2] == 'F') && q[3] == ':') {
            const char* start = q + 4;
            const char* end = strchr(start, ']');
            const char* seg;
            if (!end) { p++; continue; }
            seg = start;
            while (seg <= end) {
                const char* sep = seg;
                while (sep < end && *sep != ',' && *sep != ';' && *sep != '|') sep++;
                RawAddRange(out, seg, (size_t)(sep - seg), 1);
                if (sep >= end) break;
                seg = sep + 1;
            }
            p = end + 1;
        } else {
            p++;
        }
    }
}

static int IsAlnum_(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
           (c >= 'A' && c <= 'Z') || c == '_';
}

static int IsCodeChar(char c) {
    return IsAlnum_(c) || c == '-';
}

static int BoundaryBefore(const char* text, int i) {
    if (i <= 0) return 1;
    return !IsCodeChar(text[i - 1]);
}

static int IsDigitChar(char c) {
    return c >= '0' && c <= '9';
}

static void ScanCodes(const char* text, Index* idx, RawList* out) {
    int i;
    int len;
    if (!text) return;
    len = (int)strlen(text);

    for (i = 0; i < len; i++) {
        /* EV-[A-Za-z0-9-]+ */
        if (text[i] == 'E' && text[i + 1] == 'V' && text[i + 2] == '-' &&
            BoundaryBefore(text, i)) {
            int j = i + 3;
            int end;
            int has_alnum = 0;
            int k;
            while (j < len && IsCodeChar(text[j])) j++;
            end = j;
            while (end > i + 3 && text[end - 1] == '-') end--;
            for (k = i + 3; k < end; k++) {
                if (IsAlnum_(text[k])) { has_alnum = 1; break; }
            }
            if (end > i + 3 && has_alnum) {
                RawAddRange(out, text + i, (size_t)(end - i), 0);
                i = end - 1;
                continue;
            }
        }
        /* A####-### */
        if (text[i] == 'A' && BoundaryBefore(text, i) &&
            i + 6 < len &&
            IsDigitChar(text[i + 1]) && IsDigitChar(text[i + 2]) &&
            IsDigitChar(text[i + 3]) && IsDigitChar(text[i + 4]) &&
            text[i + 5] == '-' && IsDigitChar(text[i + 6])) {
            int j = i + 6;
            while (j < len && IsDigitChar(text[j])) j++;
            if (j >= len || !IsAlnum_(text[j])) {
                RawAddRange(out, text + i, (size_t)(j - i), 0);
                i = j - 1;
                continue;
            }
        }
        /* #\d+ */
        if (text[i] == '#' && (i == 0 || !IsAlnum_(text[i - 1])) &&
            i + 1 < len && IsDigitChar(text[i + 1])) {
            int j = i + 2;
            while (j < len && IsDigitChar(text[j])) j++;
            if (j >= len || !IsAlnum_(text[j])) {
                RawAddRange(out, text + i, (size_t)(j - i), 0);
                i = j - 1;
                continue;
            }
        }
    }

    /* evidence.code 字面量（覆盖非 EV-/A#### 形式的自定义编号） */
    if (idx) {
        int ei;
        for (ei = 0; ei < idx->count; ei++) {
            Entity* e = &idx->items[ei];
            size_t clen;
            const char* p = text;
            if (strcmp(e->type, "evidence") != 0 || !e->code || !*e->code) continue;
            clen = strlen(e->code);
            while ((p = strstr(p, e->code)) != NULL) {
                int pos = (int)(p - text);
                char before = pos > 0 ? text[pos - 1] : '\0';
                char after = p[clen];
                if ((pos == 0 || !IsCodeChar(before)) && !IsCodeChar(after)) {
                    RawAddRange(out, p, clen, 0);
                }
                p += clen;
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* 候选抽取                                                            */
/* ------------------------------------------------------------------ */

static void ExtractCandidatesWithTokens(Index* idx, const char* claim_text,
                                        const TokenSet* claim_tokens, CandList* out) {
    RawList raw;
    TokenSet local_tokens;
    const TokenSet* ct = claim_tokens;
    int i;

    CandListInit(out);
    if (!idx) return;
    if (!claim_text) claim_text = "";

    RawListInit(&raw);
    ScanMarkers(claim_text, &raw);
    ScanCodes(claim_text, idx, &raw);
    for (i = 0; i < raw.count; i++) {
        int via_code = 0;
        Entity* e = IndexResolve(idx, raw.items[i].raw, &via_code);
        if (!e) continue; /* 不存在于索引的编号不作为候选，避免编造 */
        if (raw.items[i].is_marker) {
            CandAdd(out, e->id, e->type, 1.0, "marker");
        } else {
            CandAdd(out, e->id, e->type, 1.0, "code");
        }
    }
    RawListFree(&raw);

    if (!ct) {
        TokenSetBuild(&local_tokens, claim_text);
        ct = &local_tokens;
    } else {
        TokenSetInit(&local_tokens);
    }

    if (ct->count > 0) {
        for (i = 0; i < idx->count; i++) {
            Entity* e = &idx->items[i];
            double cov;
            if (e->tokens.count <= 0) continue;
            cov = TokensCoverage(ct, &e->tokens);
            if (cov > CITE_OVERLAP_THRESHOLD) {
                CandAdd(out, e->id, e->type, Round4(cov), "overlap");
            }
        }
    }
    TokenSetFree(&local_tokens);
    CandSort(out);
}

/* ------------------------------------------------------------------ */
/* 公开 API 1：引用抽取                                                */
/* ------------------------------------------------------------------ */

char* CiteExtractRefs(const char* input_json, const char* claim_text, char** err_out) {
    cJSON* root;
    cJSON* out;
    cJSON* arr;
    char* s;
    Index idx;
    CandList cands;

    if (err_out) *err_out = NULL;
    if (!input_json || !*input_json) {
        SetErr(err_out, "输入 JSON 为空");
        return NULL;
    }
    root = cJSON_Parse(input_json);
    if (!root) {
        SetErr(err_out, "输入 JSON 解析失败");
        return NULL;
    }
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        SetErr(err_out, "输入 JSON 顶层必须为对象");
        return NULL;
    }
    BuildIndex(&idx, root);
    ExtractCandidatesWithTokens(&idx, claim_text ? claim_text : "", NULL, &cands);

    out = cJSON_CreateObject();
    if (!out) {
        CandListFree(&cands);
        IndexFree(&idx);
        cJSON_Delete(root);
        SetErr(err_out, "内存不足");
        return NULL;
    }
    arr = CandListToJson(&cands);
    if (arr) cJSON_AddItemToObject(out, "candidates", arr);
    s = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    CandListFree(&cands);
    IndexFree(&idx);
    cJSON_Delete(root);
    if (!s) SetErr(err_out, "生成输出 JSON 失败");
    return s;
}

/* ------------------------------------------------------------------ */
/* 公开 API 2：claims 校验                                             */
/* ------------------------------------------------------------------ */

static double EntityWeight(const Entity* e) {
    if (!strcmp(e->type, "evidence")) return 1.0;
    if (!strcmp(e->type, "document")) return 0.95;
    if (!strcmp(e->type, "utterance")) return 0.95;
    return 0.9; /* annotation */
}

char* CiteVerifyClaims(const char* input_json) {
    cJSON* root;
    cJSON* claims;
    cJSON* out;
    cJSON* out_claims;
    cJSON* counts;
    Index idx;
    const char* case_id;
    int auto_top;
    int total;
    int ci;
    int n_supported = 0, n_weak = 0, n_unsupported = 0;

    if (!input_json || !*input_json) return MakeErrorJson("输入 JSON 为空");
    root = cJSON_Parse(input_json);
    if (!root) return MakeErrorJson("输入 JSON 解析失败");
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return MakeErrorJson("输入 JSON 顶层必须为对象");
    }
    claims = cJSON_GetObjectItemCaseSensitive(root, "claims");
    if (!claims || !cJSON_IsArray(claims)) {
        cJSON_Delete(root);
        return MakeErrorJson("缺少 claims 数组");
    }

    BuildIndex(&idx, root);
    case_id = GetStr(root, "case_id");
    if (!case_id) case_id = "";
    auto_top = ParseBoolField(root, "auto_extract", 1);
    total = cJSON_GetArraySize(claims);

    out = cJSON_CreateObject();
    if (!out) {
        IndexFree(&idx);
        cJSON_Delete(root);
        return NULL;
    }
    cJSON_AddNumberToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "case_id", case_id);
    cJSON_AddNumberToObject(out, "total", total);
    out_claims = cJSON_CreateArray();

    for (ci = 0; ci < total; ci++) {
        cJSON* cl = cJSON_GetArrayItem(claims, ci);
        cJSON* item = cJSON_CreateObject();
        cJSON* out_valid = cJSON_CreateArray();
        cJSON* out_invalid = cJSON_CreateArray();
        const char* cid;
        const char* ctext;
        const char* ckind;
        char idbuf[64];
        char reason[512];
        const char* status;
        const char* action;
        int auto_flag;
        cJSON* refs;
        int refs_entries = 0;
        int n_valid = 0;
        int invalid_count = 0;
        double valid_score_sum = 0.0;
        Entity** valid_ents = NULL;
        int valid_cap = 0;
        TokenSet claim_tok;
        CandList cands;
        double max_cand = 0.0;
        double text_cov = 0.0;
        double ref_comp;
        double support;
        int i;

        if (!cl || !cJSON_IsObject(cl)) {
            snprintf(idbuf, sizeof(idbuf), "claim_%d", ci + 1);
            cid = idbuf;
            ctext = "";
            ckind = "general";
        } else {
            cid = GetStr(cl, "id");
            if (!cid || !*cid) {
                snprintf(idbuf, sizeof(idbuf), "claim_%d", ci + 1);
                cid = idbuf;
            }
            ctext = GetStr(cl, "text");
            if (!ctext) ctext = "";
            ckind = GetStr(cl, "kind");
            if (!ckind || !*ckind) ckind = "general";
        }

        TokenSetBuild(&claim_tok, ctext);
        CandListInit(&cands);

        /* refs 存在性检查 */
        refs = (cl && cJSON_IsObject(cl)) ? cJSON_GetObjectItemCaseSensitive(cl, "refs") : NULL;
        if (refs && cJSON_IsArray(refs)) {
            int nr = cJSON_GetArraySize(refs);
            int ri;
            for (ri = 0; ri < nr; ri++) {
                cJSON* r = cJSON_GetArrayItem(refs, ri);
                const char* rs;
                char* trimmed;
                int via_code = 0;
                Entity* e;
                if (!cJSON_IsString(r) || !r->valuestring) continue;
                rs = r->valuestring;
                trimmed = DupTrimRange(rs, rs + strlen(rs));
                if (!trimmed) continue;
                refs_entries++;
                e = IndexResolve(&idx, trimmed, &via_code);
                if (e) {
                    int dup = 0;
                    int k;
                    for (k = 0; k < n_valid; k++) {
                        if (valid_ents[k] == e) { dup = 1; break; }
                    }
                    if (!dup) {
                        double w = EntityWeight(e);
                        cJSON* vo = cJSON_CreateObject();
                        cJSON_AddStringToObject(vo, "ref_id", e->id);
                        cJSON_AddStringToObject(vo, "ref_type", e->type);
                        cJSON_AddNumberToObject(vo, "score", w);
                        cJSON_AddStringToObject(vo, "method", via_code ? "code" : "ref");
                        cJSON_AddItemToArray(out_valid, vo);
                        if (n_valid >= valid_cap) {
                            int nc = valid_cap ? valid_cap * 2 : 8;
                            Entity** ne = (Entity**)realloc(valid_ents, (size_t)nc * sizeof(Entity*));
                            if (ne) { valid_ents = ne; valid_cap = nc; }
                        }
                        if (n_valid < valid_cap) valid_ents[n_valid] = e;
                        n_valid++;
                        valid_score_sum += w;
                    }
                } else {
                    int dup = 0;
                    cJSON* it2;
                    cJSON_ArrayForEach(it2, out_invalid) {
                        if (cJSON_IsString(it2) && it2->valuestring &&
                            strcmp(it2->valuestring, trimmed) == 0) { dup = 1; break; }
                    }
                    if (!dup) {
                        cJSON_AddItemToArray(out_invalid, cJSON_CreateString(trimmed));
                        invalid_count++;
                    }
                }
                free(trimmed);
            }
        }

        /* 无 refs 且 auto_extract=true 时自动抽取候选 */
        auto_flag = ParseBoolField(cl, "auto_extract", auto_top);
        if (refs_entries == 0 && auto_flag) {
            ExtractCandidatesWithTokens(&idx, ctext, &claim_tok, &cands);
            for (i = 0; i < cands.count; i++) {
                if (cands.items[i].score > max_cand) max_cand = cands.items[i].score;
            }
        }

        /* 文本覆盖度 */
        if (n_valid > 0) {
            int k;
            for (k = 0; k < n_valid; k++) {
                double c = TokensCoverage(&claim_tok, &valid_ents[k]->tokens);
                if (c > text_cov) text_cov = c;
            }
        } else {
            for (i = 0; i < idx.count; i++) {
                double c = TokensCoverage(&claim_tok, &idx.items[i].tokens);
                if (c > text_cov) text_cov = c;
            }
        }

        /* 分数与判定 */
        if (n_valid > 0) {
            ref_comp = valid_score_sum;
            if (ref_comp > 1.0) ref_comp = 1.0;
        } else {
            ref_comp = 0.5 * max_cand;
        }
        support = 0.5 * ref_comp + 0.5 * text_cov;
        if (support < 0.0) support = 0.0;
        if (support > 1.0) support = 1.0;
        support = Round4(support);

        if (n_valid > 0 && support >= CITE_SUPPORT_THRESHOLD) {
            status = "supported";
            action = "pass";
            snprintf(reason, sizeof(reason),
                     "存在 %d 条有效引用，文本覆盖度 %.2f，支持度 %.2f，通过校验",
                     n_valid, text_cov, support);
            n_supported++;
        } else if (n_valid > 0) {
            status = "weak";
            action = "degrade";
            snprintf(reason, sizeof(reason),
                     "存在 %d 条有效引用但支持度 %.2f 低于 0.5，建议降级为待核实",
                     n_valid, support);
            n_weak++;
        } else if (cands.count > 0) {
            status = "weak";
            action = "degrade";
            snprintf(reason, sizeof(reason),
                     "无显式有效引用，自动抽取到 %d 条候选引用（最高分 %.2f），建议人工核实后采纳",
                     cands.count, max_cand);
            n_weak++;
        } else {
            status = "unsupported";
            action = "block";
            if (invalid_count > 0) {
                snprintf(reason, sizeof(reason),
                         "引用的 %d 条编号均不存在于证据索引，且未找到候选引用，拒绝入卷",
                         invalid_count);
            } else {
                snprintf(reason, sizeof(reason),
                         "无有效引用且未找到候选引用，不得入卷");
            }
            n_unsupported++;
        }

        cJSON_AddStringToObject(item, "id", cid);
        cJSON_AddStringToObject(item, "text", ctext);
        cJSON_AddStringToObject(item, "kind", ckind);
        cJSON_AddStringToObject(item, "status", status);
        cJSON_AddStringToObject(item, "action", action);
        cJSON_AddNumberToObject(item, "support_score", support);
        cJSON_AddItemToObject(item, "valid_refs", out_valid);
        cJSON_AddItemToObject(item, "invalid_refs", out_invalid);
        {
            cJSON* cj = CandListToJson(&cands);
            if (cj) cJSON_AddItemToObject(item, "candidates", cj);
        }
        cJSON_AddStringToObject(item, "reason", reason);
        cJSON_AddItemToArray(out_claims, item);

        free(valid_ents);
        TokenSetFree(&claim_tok);
        CandListFree(&cands);
    }

    counts = cJSON_CreateObject();
    cJSON_AddNumberToObject(counts, "supported", n_supported);
    cJSON_AddNumberToObject(counts, "weak", n_weak);
    cJSON_AddNumberToObject(counts, "unsupported", n_unsupported);
    cJSON_AddItemToObject(out, "counts", counts);
    cJSON_AddItemToObject(out, "claims", out_claims);

    {
        char* s = cJSON_PrintUnformatted(out);
        cJSON_Delete(out);
        IndexFree(&idx);
        cJSON_Delete(root);
        return s;
    }
}

/* ------------------------------------------------------------------ */
/* 公开 API 3：回复引用校验包装                                        */
/* ------------------------------------------------------------------ */

char* CiteSanitizeReply(const char* input_json, const char* reply_text, int strict) {
    cJSON* root;
    cJSON* out;
    cJSON* invalid_arr;
    cJSON* warnings_arr;
    Index idx;
    RawList raw;
    CandList valid;
    int i;
    int invalid_count = 0;
    int verified;
    const char* reply;
    char* combined = NULL;
    char* s;

    if (!input_json || !*input_json) return MakeErrorJson("输入 JSON 为空");
    root = cJSON_Parse(input_json);
    if (!root) return MakeErrorJson("输入 JSON 解析失败");
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return MakeErrorJson("输入 JSON 顶层必须为对象");
    }
    BuildIndex(&idx, root);
    reply = reply_text ? reply_text : "";

    RawListInit(&raw);
    ScanMarkers(reply, &raw);
    ScanCodes(reply, &idx, &raw);

    CandListInit(&valid);
    invalid_arr = cJSON_CreateArray();
    warnings_arr = cJSON_CreateArray();

    for (i = 0; i < raw.count; i++) {
        int via_code = 0;
        Entity* e = IndexResolve(&idx, raw.items[i].raw, &via_code);
        if (e) {
            CandAdd(&valid, e->id, e->type, 1.0,
                    raw.items[i].is_marker ? "marker" : "code");
        } else {
            int dup = 0;
            cJSON* it2;
            cJSON_ArrayForEach(it2, invalid_arr) {
                if (cJSON_IsString(it2) && it2->valuestring &&
                    strcmp(it2->valuestring, raw.items[i].raw) == 0) { dup = 1; break; }
            }
            if (!dup) {
                cJSON_AddItemToArray(invalid_arr, cJSON_CreateString(raw.items[i].raw));
                invalid_count++;
            }
        }
    }
    RawListFree(&raw);
    CandSort(&valid);
    /* 严格判定：必须同时满足 有效引用数>0 且 无效引用数==0 才算 verified */
    verified = (valid.count > 0 && invalid_count == 0) ? 1 : 0;

    if (invalid_count > 0) {
        char wbuf[128];
        snprintf(wbuf, sizeof(wbuf), "发现 %d 条无法溯源的引用编号", invalid_count);
        cJSON_AddItemToArray(warnings_arr, cJSON_CreateString(wbuf));
    }
    if (valid.count == 0) {
        cJSON_AddItemToArray(warnings_arr, cJSON_CreateString("回复中未找到有效的证据引用"));
    }
    if (strict && !verified) {
        cJSON_AddItemToArray(warnings_arr,
            cJSON_CreateString(invalid_count > 0
                ? "strict 模式：存在无法溯源的引用，已追加人工核实提示"
                : "strict 模式：未找到可溯源证据引用，已追加人工核实提示"));
    }

    if (strict && !verified) {
        const char* notice = (invalid_count > 0) ? CITE_INVALID_REF_NOTICE : CITE_NO_REF_NOTICE;
        if (strstr(reply, notice) != NULL) {
            combined = DupStr(reply);
        } else {
            size_t rl = strlen(reply);
            size_t nl = strlen(notice);
            size_t need = rl + (rl > 0 ? 2 : 0) + nl + 1;
            combined = (char*)malloc(need);
            if (combined) {
                strcpy(combined, reply);
                if (rl > 0) strcat(combined, "\n\n");
                strcat(combined, notice);
            }
        }
    } else {
        combined = DupStr(reply);
    }

    out = cJSON_CreateObject();
    if (!out) {
        free(combined);
        cJSON_Delete(invalid_arr);
        cJSON_Delete(warnings_arr);
        CandListFree(&valid);
        IndexFree(&idx);
        cJSON_Delete(root);
        return NULL;
    }
    cJSON_AddNumberToObject(out, "ok", 1);
    cJSON_AddBoolToObject(out, "verified", verified ? 1 : 0);
    {
        cJSON* vj = CandListToJson(&valid);
        if (vj) cJSON_AddItemToObject(out, "valid_refs", vj);
    }
    cJSON_AddItemToObject(out, "invalid_refs", invalid_arr);
    cJSON_AddItemToObject(out, "warnings", warnings_arr);
    cJSON_AddStringToObject(out, "reply_with_notice", combined ? combined : "");

    s = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    free(combined);
    CandListFree(&valid);
    IndexFree(&idx);
    cJSON_Delete(root);
    return s;
}
