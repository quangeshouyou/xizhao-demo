/* xz_doccheck.c - 犀照「文书合规校验（确定性规则 + 可选大模型审核建议，反幻觉逐字校验）」
 * 建议 HTTP：POST /doc/check（只读计算，不写库/不写文件；仅通过 ai.c 访问模型）。
 * 详细契约/规则/阈值/限制见 xz_doccheck.h。 */

#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "db.h"
#include "cJSON.h"
#include "ai.h"
#include "xz_doccheck.h"

#define DC_MAX_ISSUES       96
#define DC_MAX_CHECKS       32
#define DC_MAX_QUOTE        300
#define DC_TEXT_LIMIT       20000
#define DC_LLM_TEXT         8000
#define DC_LLM_TEXT_COMPACT 3500
#define DC_MODEL_OUT_CAP    (64 * 1024)
#define DC_MAX_LLM_ISSUES   20
#define DC_MAX_WARN         8
#define DC_WARN_CAP         360
#define DC_MSG_CAP          1024

#define DC_PARA_LIMIT       500
#define DC_SENT_LIMIT       120

#define DC_SEV_HIGH   "high"
#define DC_SEV_MEDIUM "medium"
#define DC_SEV_LOW    "low"

#define DC_CAT_PLACEHOLDER "placeholder"
#define DC_CAT_REQUIRED    "required_element"
#define DC_CAT_DATE        "date"
#define DC_CAT_WORDING     "wording"
#define DC_CAT_FORMAT      "format"
#define DC_CAT_LOGIC       "logic"
#define DC_CAT_OTHER       "other"

/* 输出条文说明（不编造条文号） */
#define DC_LAW_NOTE "具体条文请人工核对"

typedef struct {
    char category[20];
    char severity[8];
    char message[480];
    char quote[DC_MAX_QUOTE];
    char suggestion[420];
    char rule[40];
    int from_llm;
} DcIssue;

typedef struct {
    DcIssue* arr;
    int n;
    int cap;
} DcList;

typedef struct {
    char item[64];
    int ok; /* 1=true, 0=false, -1=null */
    char detail[360];
} DcCheck;

typedef struct {
    DcCheck arr[DC_MAX_CHECKS];
    int n;
} DcChecks;

typedef struct {
    char text[DC_WARN_CAP];
} DcWarn;

/* ================= 基础工具 ================= */
static void dc_err(char* err, int ecap, const char* msg) {
    if (err && ecap > 0) snprintf(err, (size_t)ecap, "%s", msg ? msg : "");
}

static char* dc_err_json(const char* code, const char* msg, char* err, int ecap) {
    cJSON* r;
    char* out;
    dc_err(err, ecap, msg);
    r = cJSON_CreateObject();
    if (!r) return NULL;
    cJSON_AddBoolToObject(r, "ok", 0);
    cJSON_AddStringToObject(r, "tool", "doc_check");
    cJSON_AddStringToObject(r, "code", code ? code : "BAD_REQUEST");
    cJSON_AddStringToObject(r, "message", msg ? msg : "未知错误");
    out = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return out;
}

static cJSON* dc_get(cJSON* o, const char* k) {
    return (o && cJSON_IsObject(o)) ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
}

static const char* dc_jstr(cJSON* o, const char* k) {
    cJSON* v = dc_get(o, k);
    if (v && cJSON_IsString(v) && v->valuestring) return v->valuestring;
    return "";
}

/* UTF-8 安全截断 + 控制字符清洗（不切坏汉字） */
static void dc_clip_utf8(char* dst, size_t cap, const char* src, size_t max_bytes) {
    size_t i = 0, j = 0;
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src) return;
    if (max_bytes > cap - 1) max_bytes = cap - 1;
    while (src[i] && j < max_bytes) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x20 || c == 0x7f) { dst[j++] = ' '; i++; continue; }
        if (c < 0x80) { dst[j++] = (char)c; i++; continue; }
        {
            size_t need = 0, k;
            unsigned char cc;
            if ((c & 0xE0) == 0xC0) need = 2;
            else if ((c & 0xF0) == 0xE0) need = 3;
            else if ((c & 0xF8) == 0xF0) need = 4;
            else { i++; continue; }
            if (j + need > max_bytes) break;
            for (k = 1; k < need; k++) {
                cc = (unsigned char)src[i + k];
                if (cc == 0 || (cc & 0xC0) != 0x80) break;
            }
            if (k < need) { i++; continue; }
            memcpy(dst + j, src + i, need);
            j += need;
            i += need;
        }
    }
    dst[j] = '\0';
}

/* 原文保留式截断：不替换控制字符（换行等原样保留，保证 quote/子串性质） */
static void dc_copy_utf8_raw(char* dst, size_t cap, const char* src, size_t max_bytes) {
    size_t n, k;
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src) return;
    if (max_bytes > cap - 1) max_bytes = cap - 1;
    n = strlen(src);
    if (n > max_bytes) {
        n = max_bytes;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    for (k = 0; k < n; ) {
        unsigned char c = (unsigned char)src[k];
        size_t need = 1;
        if (c < 0x80) need = 1;
        else if ((c & 0xE0) == 0xC0) need = 2;
        else if ((c & 0xF0) == 0xE0) need = 3;
        else if ((c & 0xF8) == 0xF0) need = 4;
        if (k + need > n) { n = k; break; }
        k += need;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* 去首尾空白（ASCII）并保留内部字符（含换行）；返回 1 表示非空 */
static int dc_trim_copy_raw(char* dst, size_t cap, const char* src, size_t max_bytes) {
    char tmp[DC_MAX_QUOTE + 8];
    char* p;
    size_t n;
    if (!dst || cap == 0) return 0;
    dst[0] = '\0';
    if (!src) return 0;
    dc_copy_utf8_raw(tmp, sizeof(tmp), src, max_bytes < sizeof(tmp) - 1 ? max_bytes : sizeof(tmp) - 1);
    p = tmp;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    n = strlen(p);
    while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t' || p[n - 1] == '\r' || p[n - 1] == '\n')) p[--n] = '\0';
    if (!n) return 0;
    snprintf(dst, cap, "%s", p);
    return dst[0] ? 1 : 0;
}

static int dc_trim_copy(char* dst, size_t cap, const char* src, size_t max_bytes) {
    char tmp[1024];
    char* p;
    size_t n;
    if (!dst || cap == 0) return 0;
    dst[0] = '\0';
    if (!src) return 0;
    dc_clip_utf8(tmp, sizeof(tmp), src, max_bytes < sizeof(tmp) - 1 ? max_bytes : sizeof(tmp) - 1);
    p = tmp;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    n = strlen(p);
    while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t' || p[n - 1] == '\r' || p[n - 1] == '\n')) p[--n] = '\0';
    if (!n) return 0;
    snprintf(dst, cap, "%s", p);
    return dst[0] ? 1 : 0;
}

static void dc_sappend(char* buf, size_t cap, const char* s) {
    size_t n;
    if (!buf || cap == 0 || !s || !s[0]) return;
    n = strlen(buf);
    if (n + 1 >= cap) return;
    snprintf(buf + n, cap - n, "%s", s);
}

static int dc_has_nonws(const char* s) {
    if (!s) return 0;
    while (*s) {
        if (*s != ' ' && *s != '\t' && *s != '\r' && *s != '\n') return 1;
        s++;
    }
    return 0;
}

/* 三态布尔解析：0 类型错误；1 成功（has/val 取 0/1，null/缺省 has=0） */
static int dc_tri_bool(cJSON* o, const char* k, int* has, int* val) {
    cJSON* v = dc_get(o, k);
    *has = 0;
    *val = 0;
    if (!v || cJSON_IsNull(v)) return 1;
    if (cJSON_IsBool(v)) { *has = 1; *val = cJSON_IsTrue(v) ? 1 : 0; return 1; }
    if (cJSON_IsNumber(v)) { *has = 1; *val = v->valuedouble != 0.0 ? 1 : 0; return 1; }
    if (cJSON_IsString(v) && v->valuestring) {
        if (!strcmp(v->valuestring, "true") || !strcmp(v->valuestring, "1")) { *has = 1; *val = 1; return 1; }
        if (!strcmp(v->valuestring, "false") || !strcmp(v->valuestring, "0")) { *has = 1; *val = 0; return 1; }
        if (!v->valuestring[0]) return 1;
        return 0;
    }
    return 0;
}

static int dc_is_digit(char c) { return c >= '0' && c <= '9'; }

static size_t dc_count_chars(const char* s, size_t n) {
    size_t i, cnt = 0;
    for (i = 0; i < n; i++) {
        if (((unsigned char)s[i] & 0xC0) != 0x80) cnt++;
    }
    return cnt;
}

/* 取前缀字节数：不超过 max_chars 个 UTF-8 字符且不超过 max_bytes 字节（不切坏汉字） */
static size_t dc_prefix_bytes(const char* s, size_t n, size_t max_chars, size_t max_bytes) {
    size_t i = 0, chars = 0;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        size_t need, k;
        if (c < 0x80) need = 1;
        else if ((c & 0xE0) == 0xC0) need = 2;
        else if ((c & 0xF0) == 0xE0) need = 3;
        else if ((c & 0xF8) == 0xF0) need = 4;
        else { i++; continue; }
        if (chars >= max_chars || i + need > n || i + need > max_bytes) break;
        for (k = 1; k < need; k++) {
            if (((unsigned char)s[i + k] & 0xC0) != 0x80) break;
        }
        if (k < need) { i++; continue; }
        i += need;
        chars++;
    }
    return i;
}

/* 取自 src 开头最多 80 字符的逐字子串作为 quote */
static void dc_quote_prefix(const char* src, size_t n, char* out, size_t cap) {
    size_t take;
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!src || n == 0) return;
    if (cap - 1 < 250) take = dc_prefix_bytes(src, n, 80, cap - 1);
    else take = dc_prefix_bytes(src, n, 80, 240);
    if (take == 0) return;
    memcpy(out, src, take);
    out[take] = '\0';
}

static int dc_str_at(const char* text, size_t tlen, size_t pos, const char* lit) {
    size_t n = strlen(lit);
    return pos + n <= tlen && memcmp(text + pos, lit, n) == 0;
}

/* 截取命中位置前后各约 12 个 UTF-8 字符的原文片段（逐字节子串，不改写；总字符数 <=80） */
static void dc_quote_around(const char* text, size_t tlen, size_t hit, size_t kwlen,
                            char* out, size_t cap) {
    size_t s = hit, e;
    int steps;
    if (!out || cap == 0) return;
    out[0] = '\0';
    for (steps = 0; steps < 12 && s > 0; steps++) {
        s--;
        while (s > 0 && ((unsigned char)text[s] & 0xC0) == 0x80) s--;
    }
    e = hit + kwlen;
    if (e > tlen) e = tlen;
    for (steps = 0; steps < 12 && e < tlen; steps++) {
        unsigned char c = (unsigned char)text[e];
        size_t cl = 1;
        if (c < 0x80) cl = 1;
        else if ((c & 0xE0) == 0xC0) cl = 2;
        else if ((c & 0xF0) == 0xE0) cl = 3;
        else if ((c & 0xF8) == 0xF0) cl = 4;
        if (e + cl > tlen) break;
        e += cl;
    }
    if (e <= s) return;
    if (e - s > cap - 1) {
        e = s + cap - 1;
        while (e > s && ((unsigned char)text[e] & 0xC0) == 0x80) e--;
    }
    /* 总字符数限制 <=80 */
    {
        size_t take = dc_prefix_bytes(text + s, e - s, 80, cap - 1);
        if (take >= e - s) {
            memcpy(out, text + s, e - s);
            out[e - s] = '\0';
        } else {
            /* 80 字符前缀可能切掉命中词尾部；若命中词较短仍保留原文前缀，保持逐字子串 */
            memcpy(out, text + s, take);
            out[take] = '\0';
        }
    }
}

/* ================= 问题/检查项容器 ================= */
static void dc_list_free(DcList* L) {
    if (!L) return;
    free(L->arr);
    L->arr = NULL;
    L->n = 0;
    L->cap = 0;
}

/* 追加一条问题；按 (category, quote) 或（空 quote 时 rule+message）去重；返回 1 表示新增 */
static int dc_add_issue(DcList* L, const char* cat, const char* sev, const char* msg,
                        const char* quote, const char* sugg, const char* rule, int from_llm) {
    int i;
    DcIssue* nv;
    char qbuf[DC_MAX_QUOTE];
    if (!L || L->n >= DC_MAX_ISSUES) return 0;
    qbuf[0] = '\0';
    if (quote && quote[0]) dc_copy_utf8_raw(qbuf, sizeof(qbuf), quote, DC_MAX_QUOTE - 1);
    for (i = 0; i < L->n; i++) {
        if (qbuf[0]) {
            if (!strcmp(L->arr[i].quote, qbuf) && !strcmp(L->arr[i].category, cat)) return 0;
        } else {
            if (!L->arr[i].quote[0] && !strcmp(L->arr[i].rule, rule) &&
                !strcmp(L->arr[i].message, msg ? msg : "")) return 0;
        }
    }
    if (L->n >= L->cap) {
        int nc = L->cap ? L->cap * 2 : 16;
        if (nc > DC_MAX_ISSUES) nc = DC_MAX_ISSUES;
        if (nc <= L->n) return 0;
        nv = (DcIssue*)realloc(L->arr, (size_t)nc * sizeof(DcIssue));
        if (!nv) return 0;
        L->arr = nv;
        L->cap = nc;
    }
    memset(&L->arr[L->n], 0, sizeof(DcIssue));
    snprintf(L->arr[L->n].category, sizeof(L->arr[L->n].category), "%s", cat ? cat : DC_CAT_OTHER);
    snprintf(L->arr[L->n].severity, sizeof(L->arr[L->n].severity), "%s", sev ? sev : DC_SEV_MEDIUM);
    dc_clip_utf8(L->arr[L->n].message, sizeof(L->arr[L->n].message), msg ? msg : "", 460);
    snprintf(L->arr[L->n].quote, sizeof(L->arr[L->n].quote), "%s", qbuf);
    dc_clip_utf8(L->arr[L->n].suggestion, sizeof(L->arr[L->n].suggestion), sugg ? sugg : "", 400);
    snprintf(L->arr[L->n].rule, sizeof(L->arr[L->n].rule), "%s", rule ? rule : "rule");
    L->arr[L->n].from_llm = from_llm ? 1 : 0;
    L->n++;
    return 1;
}

static void dc_add_check(DcChecks* C, const char* item, int ok, const char* detail) {
    if (!C || C->n >= DC_MAX_CHECKS) return;
    memset(&C->arr[C->n], 0, sizeof(DcCheck));
    dc_clip_utf8(C->arr[C->n].item, sizeof(C->arr[C->n].item), item ? item : "", 60);
    C->arr[C->n].ok = ok;
    dc_clip_utf8(C->arr[C->n].detail, sizeof(C->arr[C->n].detail), detail ? detail : "", 340);
    C->n++;
}

static void dc_add_warn(DcWarn* W, int* n, const char* msg) {
    if (!W || !n || *n >= DC_MAX_WARN) return;
    dc_clip_utf8(W[*n].text, sizeof(W[*n].text), msg ? msg : "", DC_WARN_CAP - 1);
    if (W[*n].text[0]) (*n)++;
}

/* ================= 文种规范化 ================= */
static int dc_is_interrog_type(const char* dt) {
    return dt && (strstr(dt, "询问笔录") || strstr(dt, "讯问笔录")) ? 1 : 0;
}

static void dc_norm_doc_type(const char* in, char* out, int cap, int* changed) {
    char t[128];
    if (changed) *changed = 0;
    if (out && cap > 0) out[0] = '\0';
    if (!in || !dc_has_nonws(in)) {
        if (out && cap > 0) snprintf(out, (size_t)cap, "%s", "其他");
        return;
    }
    dc_trim_copy(t, sizeof(t), in, 120);
    if (!t[0]) {
        if (out && cap > 0) snprintf(out, (size_t)cap, "%s", "其他");
        return;
    }
    if (!strcmp(t, "起诉意见书") || !strcmp(t, "询问笔录") || !strcmp(t, "讯问笔录") ||
        !strcmp(t, "案件小结") || !strcmp(t, "工作汇报") || !strcmp(t, "立案决定书") ||
        !strcmp(t, "其他")) {
        if (out && cap > 0) snprintf(out, (size_t)cap, "%s", t);
        return;
    }
    if (changed) *changed = 1;
    if (out && cap > 0) {
        if (strstr(t, "起诉意见书")) snprintf(out, (size_t)cap, "%s", "起诉意见书");
        else if (strstr(t, "讯问笔录")) snprintf(out, (size_t)cap, "%s", "讯问笔录");
        else if (strstr(t, "询问笔录")) snprintf(out, (size_t)cap, "%s", "询问笔录");
        else if (strstr(t, "案件小结")) snprintf(out, (size_t)cap, "%s", "案件小结");
        else if (strstr(t, "工作汇报") || strstr(t, "工作情况汇报")) snprintf(out, (size_t)cap, "%s", "工作汇报");
        else if (strstr(t, "立案决定书")) snprintf(out, (size_t)cap, "%s", "立案决定书");
        else snprintf(out, (size_t)cap, "%s", "其他");
    }
}

/* ================= 占位符扫描 ================= */
typedef struct {
    const char* tok;
    const char* sev;
    const char* rule;
    const char* kind; /* "tbd" | "confirm" | "mask" */
    int max_hits;
} DcPhRule;

static const DcPhRule DC_PH_RULES[] = {
    { "待补充", DC_SEV_HIGH, "placeholder.tbd", "tbd", 3 },
    { "待核实", DC_SEV_LOW, "placeholder.pending_confirm", "confirm", 2 },
    { "待确认", DC_SEV_LOW, "placeholder.pending_confirm", "confirm", 2 },
    { "待填", DC_SEV_HIGH, "placeholder.tbd", "tbd", 3 },
    { "XXX", DC_SEV_HIGH, "placeholder.xxx", "mask", 3 },
    { "xxx", DC_SEV_HIGH, "placeholder.xxx", "mask", 3 },
    { "____", DC_SEV_HIGH, "placeholder.underscore", "mask", 3 },
    { "TODO", DC_SEV_HIGH, "placeholder.todo", "mask", 3 },
    { "todo", DC_SEV_HIGH, "placeholder.todo", "mask", 2 },
    { "\xC3\x97\xC3\x97", DC_SEV_HIGH, "placeholder.mask", "mask", 3 },
    { "{{", DC_SEV_HIGH, "placeholder.braces", "mask", 3 }
};

static void dc_scan_placeholders(const char* text, size_t tlen, DcList* L) {
    int ri, n_rules;
    if (!text || !text[0] || !L) return;
    n_rules = (int)(sizeof(DC_PH_RULES) / sizeof(DC_PH_RULES[0]));
    for (ri = 0; ri < n_rules; ri++) {
        const char* tok = DC_PH_RULES[ri].tok;
        size_t kwlen = strlen(tok);
        const char* p = text;
        int cnt = 0;
        if (!kwlen) continue;
        while (cnt < DC_PH_RULES[ri].max_hits && L->n < DC_MAX_ISSUES) {
            const char* hit = strstr(p, tok);
            char quote[DC_MAX_QUOTE];
            char msg[480], sugg[420];
            size_t hitpos;
            const DcPhRule* r = &DC_PH_RULES[ri];
            if (!hit) break;
            hitpos = (size_t)(hit - text);
            dc_quote_around(text, tlen, hitpos, kwlen, quote, sizeof(quote));
            if (!strcmp(r->kind, "tbd")) {
                snprintf(msg, sizeof(msg), "发现占位符“%s”，文书内容可能未补充完整", tok);
                snprintf(sugg, sizeof(sugg), "补充完整并删除占位符，确保签章前文本完整准确");
            } else if (!strcmp(r->kind, "confirm")) {
                snprintf(msg, sizeof(msg), "文本含“%s”，属待人工确认事项（提示性，不代表错误）", tok);
                snprintf(sugg, sizeof(sugg), "请人工核实相关表述后再定稿");
            } else {
                snprintf(msg, sizeof(msg), "发现占位符/空值标记“%s”，正式文书不应保留", tok);
                snprintf(sugg, sizeof(sugg), "补充完整并删除占位符，确保签章前文本完整准确");
            }
            if (dc_add_issue(L, DC_CAT_PLACEHOLDER, r->sev, msg, quote, sugg, r->rule, 0)) cnt++;
            p = hit + kwlen;
            if (kwlen == 4 && tok[0] == '_') {
                while (*p == '_') p++; /* 连续下划线视为同一处 */
            }
        }
    }
}

/* ================= 必备要素检查 ================= */
static int dc_has_any(const char* text, const char* const* kws) {
    int i;
    for (i = 0; kws[i]; i++) {
        if (strstr(text, kws[i])) return 1;
    }
    return 0;
}

static void dc_elem_result(const char* doc_type, DcChecks* C, DcList* L,
                           const char* item, const char* rule, const char* sev,
                           int ok, const char* hit_detail, const char* miss_detail) {
    if (ok) {
        dc_add_check(C, item, 1, hit_detail);
        return;
    }
    {
        char msg[480], sugg[420], mb[360];
        dc_add_check(C, item, 0, miss_detail ? miss_detail : "未检出相关要素");
        snprintf(msg, sizeof(msg), "缺少必备要素“%s”或未明确体现（文种：%s）", item, doc_type ? doc_type : "其他");
        dc_clip_utf8(mb, sizeof(mb), msg, 440);
        snprintf(sugg, sizeof(sugg), "请按文书规范补充“%s”相关内容（具体格式要求请人工核对）", item);
        dc_add_issue(L, DC_CAT_REQUIRED, sev, mb, "", sugg, rule, 0);
    }
}

static void dc_elem_kw(const char* text, const char* doc_type, DcChecks* C, DcList* L,
                       const char* item, const char* rule, const char* sev,
                       const char* const* kws) {
    int ok = dc_has_any(text, kws);
    char hit[360], miss[360];
    snprintf(hit, sizeof(hit), "检出“%s”相关表述", item);
    snprintf(miss, sizeof(miss), "未检出“%s”相关关键词，可能缺失或表述不明确", item);
    dc_elem_result(doc_type, C, L, item, rule, sev, ok, hit, miss);
}

static int dc_title_line_ok(const char* text, size_t tlen) {
    size_t i = 0;
    while (i < tlen) {
        size_t e = i, s, ee;
        size_t chars;
        while (e < tlen && text[e] != '\n') e++;
        s = i;
        while (s < e && (text[s] == ' ' || text[s] == '\t' || text[s] == '\r')) s++;
        ee = e;
        while (ee > s && (text[ee - 1] == ' ' || text[ee - 1] == '\t' || text[ee - 1] == '\r')) ee--;
        if (ee > s) {
            chars = dc_count_chars(text + s, ee - s);
            if (chars < 4) return 0;
            if (ee - s >= 3 && memcmp(text + ee - 3, "\xE3\x80\x82", 3) == 0) return 0; /* 。结尾 */
            return 1;
        }
        i = (e < tlen) ? e + 1 : e;
    }
    return 0;
}

static int dc_has_time_hm(const char* text) {
    size_t i;
    int has_shi = 0, has_fen = 0;
    size_t n = strlen(text);
    for (i = 0; text[i]; i++) {
        if (dc_is_digit(text[i]) && i + 4 < n &&
            dc_is_digit(text[i + 1]) && text[i + 2] == ':' &&
            dc_is_digit(text[i + 3]) && dc_is_digit(text[i + 4])) {
            return 1; /* HH:MM */
        }
    }
    /* 中文时分：数字+时 且 数字+分 */
    for (i = 0; i + 3 <= n; i++) {
        if (dc_str_at(text, n, i, "\xE6\x97\xB6") && i > 0 && dc_is_digit(text[i - 1])) has_shi = 1; /* 时 */
        if (dc_str_at(text, n, i, "\xE5\x88\x86") && i > 0 && dc_is_digit(text[i - 1])) has_fen = 1; /* 分 */
    }
    return (has_shi && has_fen) ? 1 : 0;
}

static const char* const DC_K_PARTY[] = {
    "当事人", "犯罪嫌疑人", "被告人", "被询问人", "被讯问人", "嫌疑人",
    "报案人", "被害人", "姓名", "甲方", "乙方", NULL
};
static const char* const DC_K_SIGN[] = {
    "签名", "签字", "签章", "盖章", "落款", "承办人", "办案人",
    "制作人", "制表人", "记录人", "询问人", "讯问人", "侦查员", "民警", "公章", NULL
};
static const char* const DC_K_DOCNO[] = {
    "案号", "文号", "字号", "编号", "\xE3\x80\x94", NULL /* 〔 */
};
static const char* const DC_K_SUSPECT[] = {
    "犯罪嫌疑人", "嫌疑人", "姓名", NULL
};
static const char* const DC_K_SOURCE[] = {
    "案件来源", "来源", "报案", "移送", "接警", "立案", "发案", "发现", "控告", "自首", NULL
};
static const char* const DC_K_FACTS[] = {
    "犯罪事实", "经侦查", "侦查查明", "查明", "事实", NULL
};
static const char* const DC_K_EVIDENCE[] = {
    "证据", "证人证言", "书证", "物证", "鉴定意见", "被害人陈述", "供述", "勘验", NULL
};
static const char* const DC_K_OPINION[] = {
    "处理意见", "移送审查起诉", "移送起诉", "依法追究刑事责任", "提请", "建议", "法律依据", "依据", NULL
};
static const char* const DC_K_PLACE[] = {
    "地点", "询问室", "办案区", "派出所", "办公室", "住所", "现场", "村委会", "居委会", NULL
};
static const char* const DC_K_INQUIRER[] = {
    "询问人", "询问民警", "侦查员", "民警", "侦查人员", NULL
};
static const char* const DC_K_INTERROGATOR[] = {
    "讯问人", "侦查员", "民警", "侦查人员", NULL
};
static const char* const DC_K_RECORDER[] = {
    "记录人", "记录员", NULL
};
static const char* const DC_K_INQUIRED[] = {
    "被询问人", "询问对象", "证人", "被害人", "报案人", "姓名", NULL
};
static const char* const DC_K_SUSPECTED[] = {
    "犯罪嫌疑人", "被讯问人", "嫌疑人", "姓名", NULL
};
static const char* const DC_K_RIGHTS_INQ[] = {
    "权利义务", "如实陈述", "如实提供", "如实回答", "作伪证", "法律责任", "申请回避", NULL
};
static const char* const DC_K_RIGHTS_ITR[] = {
    "权利义务", "如实供述", "如实回答", "如实陈述", "申请回避", "辩护", "律师", NULL
};
static const char* const DC_K_VERIFY[] = {
    "核对无误", "核对", "签名", "签字", "捺印", "按手印", NULL
};
static const char* const DC_K_BASIC[] = {
    "基本情况", "案情", "概况", "情况概述", "简要情况", NULL
};
static const char* const DC_K_WORK[] = {
    "工作内容", "工作开展", "主要工作", "工作情况", "工作措施", "开展情况", "侦查工作", "工作汇报", NULL
};
static const char* const DC_K_PROBLEM[] = {
    "存在问题", "问题", "不足", "困难", "短板", "薄弱环节", NULL
};
static const char* const DC_K_NEXT[] = {
    "下一步", "下步", "工作计划", "工作打算", "打算", "改进措施", "意见建议", NULL
};
static const char* const DC_K_FILING_BASIS[] = {
    "案件来源", "经审查", "报案", "控告", "自首", "移送", "来源", NULL
};
static const char* const DC_K_LEGAL_BASIS[] = {
    "依据", "根据", "规定", "刑事诉讼法", NULL
};
static const char* const DC_K_DECISION[] = {
    "决定立案", "立案侦查", "决定", NULL
};

static void dc_elem_time(const char* text, const char* doc_type, DcChecks* C, DcList* L,
                         int date_valid, int has_time) {
    int ok = (date_valid > 0 && has_time) ? 1 : 0;
    char hit[360], miss[360];
    if (ok) {
        snprintf(hit, sizeof(hit), "检出有效日期与时分（日期 %d 处）", date_valid);
        dc_elem_result(doc_type, C, L, "时间", "required.time", DC_SEV_HIGH, 1, hit, NULL);
    } else {
        if (date_valid <= 0 && !has_time) snprintf(miss, sizeof(miss), "未检出有效日期与时分（应含年月日及时:分或“X时X分”）");
        else if (date_valid <= 0) snprintf(miss, sizeof(miss), "检出时分但未检出有效日期");
        else snprintf(miss, sizeof(miss), "检出有效日期但未检出时分（时:分 或 X时X分）");
        dc_elem_result(doc_type, C, L, "时间", "required.time", DC_SEV_HIGH, 0, NULL, miss);
    }
}

static void dc_check_elements(const char* text, size_t tlen, const char* doc_type,
                              int date_total, int date_valid, int has_time,
                              DcChecks* C, DcList* L) {
    if (!strcmp(doc_type, "起诉意见书")) {
        dc_elem_kw(text, doc_type, C, L, "文号/案由", "required.doc_no", DC_SEV_MEDIUM, DC_K_DOCNO);
        dc_elem_kw(text, doc_type, C, L, "犯罪嫌疑人信息", "required.suspect_info", DC_SEV_MEDIUM, DC_K_SUSPECT);
        dc_elem_kw(text, doc_type, C, L, "案件来源/经过", "required.case_source", DC_SEV_MEDIUM, DC_K_SOURCE);
        dc_elem_kw(text, doc_type, C, L, "犯罪事实", "required.facts", DC_SEV_HIGH, DC_K_FACTS);
        dc_elem_kw(text, doc_type, C, L, "证据", "required.evidence", DC_SEV_HIGH, DC_K_EVIDENCE);
        dc_elem_kw(text, doc_type, C, L, "处理意见/法律依据", "required.opinion", DC_SEV_HIGH, DC_K_OPINION);
        dc_elem_kw(text, doc_type, C, L, "落款/签章", "required.signature", DC_SEV_MEDIUM, DC_K_SIGN);
    } else if (!strcmp(doc_type, "询问笔录")) {
        dc_elem_time(text, doc_type, C, L, date_valid, has_time);
        dc_elem_kw(text, doc_type, C, L, "地点", "required.place", DC_SEV_MEDIUM, DC_K_PLACE);
        dc_elem_kw(text, doc_type, C, L, "询问人", "required.inquirer", DC_SEV_MEDIUM, DC_K_INQUIRER);
        dc_elem_kw(text, doc_type, C, L, "记录人", "required.recorder", DC_SEV_MEDIUM, DC_K_RECORDER);
        dc_elem_kw(text, doc_type, C, L, "被询问人", "required.inquired", DC_SEV_MEDIUM, DC_K_INQUIRED);
        dc_elem_kw(text, doc_type, C, L, "权利义务告知", "required.rights_notice", DC_SEV_HIGH, DC_K_RIGHTS_INQ);
        dc_elem_kw(text, doc_type, C, L, "核对无误签名", "required.verify_sign", DC_SEV_HIGH, DC_K_VERIFY);
    } else if (!strcmp(doc_type, "讯问笔录")) {
        dc_elem_time(text, doc_type, C, L, date_valid, has_time);
        dc_elem_kw(text, doc_type, C, L, "地点", "required.place", DC_SEV_MEDIUM, DC_K_PLACE);
        dc_elem_kw(text, doc_type, C, L, "讯问人", "required.interrogator", DC_SEV_MEDIUM, DC_K_INTERROGATOR);
        dc_elem_kw(text, doc_type, C, L, "记录人", "required.recorder", DC_SEV_MEDIUM, DC_K_RECORDER);
        dc_elem_kw(text, doc_type, C, L, "犯罪嫌疑人", "required.suspect", DC_SEV_MEDIUM, DC_K_SUSPECTED);
        dc_elem_kw(text, doc_type, C, L, "权利义务告知", "required.rights_notice", DC_SEV_HIGH, DC_K_RIGHTS_ITR);
        dc_elem_kw(text, doc_type, C, L, "核对无误签名", "required.verify_sign", DC_SEV_HIGH, DC_K_VERIFY);
    } else if (!strcmp(doc_type, "案件小结") || !strcmp(doc_type, "工作汇报")) {
        dc_elem_kw(text, doc_type, C, L, "基本情况", "required.basic", DC_SEV_MEDIUM, DC_K_BASIC);
        dc_elem_kw(text, doc_type, C, L, "工作内容", "required.work", DC_SEV_HIGH, DC_K_WORK);
        dc_elem_kw(text, doc_type, C, L, "存在问题", "required.problem", DC_SEV_MEDIUM, DC_K_PROBLEM);
        dc_elem_kw(text, doc_type, C, L, "下一步", "required.next_step", DC_SEV_MEDIUM, DC_K_NEXT);
    } else if (!strcmp(doc_type, "立案决定书")) {
        dc_elem_kw(text, doc_type, C, L, "文号/案号", "required.doc_no", DC_SEV_MEDIUM, DC_K_DOCNO);
        dc_elem_kw(text, doc_type, C, L, "案件来源/立案依据", "required.filing_basis", DC_SEV_MEDIUM, DC_K_FILING_BASIS);
        dc_elem_kw(text, doc_type, C, L, "犯罪事实/嫌疑信息", "required.facts", DC_SEV_HIGH, DC_K_FACTS);
        dc_elem_kw(text, doc_type, C, L, "法律依据说明", "required.legal_basis", DC_SEV_MEDIUM, DC_K_LEGAL_BASIS);
        dc_elem_kw(text, doc_type, C, L, "决定事项", "required.decision", DC_SEV_HIGH, DC_K_DECISION);
        dc_elem_kw(text, doc_type, C, L, "落款/签章", "required.signature", DC_SEV_MEDIUM, DC_K_SIGN);
    } else {
        /* 通用（其他） */
        int tok = dc_title_line_ok(text, tlen);
        dc_elem_result(doc_type, C, L, "标题/首部", "required.title", DC_SEV_MEDIUM, tok,
                       "首行作为标题（长度不少于 4 字）", "未识别到规范标题行（首行应非空、不少于 4 字且非句子）");
        dc_elem_kw(text, doc_type, C, L, "当事人信息", "required.party", DC_SEV_MEDIUM, DC_K_PARTY);
        dc_elem_result(doc_type, C, L, "日期", "required.date", DC_SEV_MEDIUM, date_total > 0 ? 1 : 0,
                       "检出日期表述", "未识别到日期（支持 YYYY-MM-DD、YYYY年M月D日、YYYY/M/D、YYYY.M.D）");
        dc_elem_kw(text, doc_type, C, L, "落款/签名或盖章", "required.signature", DC_SEV_MEDIUM, DC_K_SIGN);
    }
}

/* ================= 日期扫描 ================= */
static int dc_days_in_month(int y, int m) {
    static const int dm[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (m < 1 || m > 12) return 0;
    if (m == 2) {
        int leap = ((y % 4 == 0 && y % 100 != 0) || (y % 400 == 0)) ? 1 : 0;
        return 28 + leap;
    }
    return dm[m - 1];
}

static int dc_take_num(const char* s, size_t tlen, size_t* pos, int maxd, int* out) {
    int v = 0, n = 0;
    size_t p = *pos;
    while (n < maxd && p < tlen && dc_is_digit(s[p])) {
        v = v * 10 + (s[p] - '0');
        p++;
        n++;
    }
    if (n == 0) return 0;
    *pos = p;
    *out = v;
    return 1;
}

/* 扫描日期；非法日期产生 high issue；返回 total/valid/invalid/style_mask/mixed */
static void dc_scan_dates(const char* text, size_t tlen, DcList* L,
                          int* out_total, int* out_valid, int* out_invalid,
                          int* out_mixed, char* mixed_quote, size_t mqcap) {
    size_t i = 0;
    int total = 0, valid = 0, invalid = 0, mask = 0, mixed = 0;
    int first_style = -1;
    char first_quote[DC_MAX_QUOTE];
    first_quote[0] = '\0';
    if (mixed_quote && mqcap) mixed_quote[0] = '\0';

    while (i < tlen) {
        int y = 0, m = 0, d = 0, style = -1, matched = 0;
        size_t start = i, end = i + 1;
        if (dc_is_digit(text[i]) && i + 4 <= tlen && !(i > 0 && dc_is_digit(text[i - 1])) &&
            dc_is_digit(text[i + 1]) && dc_is_digit(text[i + 2]) && dc_is_digit(text[i + 3])) {
            int yy = (text[i] - '0') * 1000 + (text[i + 1] - '0') * 100 +
                     (text[i + 2] - '0') * 10 + (text[i + 3] - '0');
            size_t p = i + 4;
            if (dc_str_at(text, tlen, p, "\xE5\xB9\xB4")) { /* 年 */
                int mm = 0, dd = 0;
                p += 3;
                if (dc_take_num(text, tlen, &p, 2, &mm) &&
                    dc_str_at(text, tlen, p, "\xE6\x9C\x88")) { /* 月 */
                    p += 3;
                    if (dc_take_num(text, tlen, &p, 2, &dd) &&
                        dc_str_at(text, tlen, p, "\xE6\x97\xA5")) { /* 日 */
                        p += 3;
                        y = yy; m = mm; d = dd; style = 3; matched = 1; end = p;
                    }
                }
            } else if (p < tlen && (text[p] == '-' || text[p] == '/' || text[p] == '.')) {
                char sep = text[p];
                int st = (sep == '-') ? 0 : ((sep == '/') ? 1 : 2);
                int mm = 0, dd = 0;
                p++;
                if (dc_take_num(text, tlen, &p, 2, &mm) && p < tlen && text[p] == sep) {
                    p++;
                    if (dc_take_num(text, tlen, &p, 2, &dd) && !(p < tlen && dc_is_digit(text[p]))) {
                        y = yy; m = mm; d = dd; style = st; matched = 1; end = p;
                    }
                }
            }
        }
        if (!matched) { i++; continue; }

        total++;
        mask |= (1 << style);
        {
            int okdate = 1;
            const char* why = "";
            char q[DC_MAX_QUOTE];
            char qshort[120];
            if (y < 1900 || y > 2100) { okdate = 0; why = "年份超出合理范围（1900-2100）"; }
            else if (m < 1 || m > 12) { okdate = 0; why = "月份不在 1-12 范围内"; }
            else if (d < 1 || d > dc_days_in_month(y, m)) { okdate = 0; why = "日期与当月的实际天数不符"; }
            dc_quote_around(text, tlen, start, end - start, q, sizeof(q));
            dc_clip_utf8(qshort, sizeof(qshort), q, 70);
            if (!first_quote[0]) {
                snprintf(first_quote, sizeof(first_quote), "%s", q);
                first_style = style;
            } else if (style != first_style && mixed_quote && !mixed_quote[0]) {
                snprintf(mixed_quote, mqcap, "%s", q);
            }
            if (!okdate) {
                char msg[480];
                invalid++;
                snprintf(msg, sizeof(msg), "疑似非法日期「%s」：%s，请核对", qshort, why);
                dc_add_issue(L, DC_CAT_DATE, DC_SEV_HIGH, msg, q,
                             "核对并更正为真实、规范、有效的日期（不得出现不存在的月/日）",
                             "date.invalid", 0);
            } else {
                valid++;
            }
        }
        i = end;
    }

    /* 多格式混用检查（风格位图 count>=2） */
    {
        int bits = 0, k;
        for (k = 0; k < 4; k++) if (mask & (1 << k)) bits++;
        if (bits >= 2) {
            char msg[480];
            const char* q = (mixed_quote && mixed_quote[0]) ? mixed_quote : first_quote;
            mixed = 1;
            snprintf(msg, sizeof(msg),
                     "日期格式混用（同时出现连字符/斜杠/点分隔/年月日等 %d 种写法），建议全文统一", bits);
            dc_add_issue(L, DC_CAT_DATE, DC_SEV_LOW, msg, q,
                         "统一全文日期书写格式（推荐 YYYY年M月D日 或 YYYY-MM-DD）",
                         "date.mixed_format", 0);
        }
    }

    if (out_total) *out_total = total;
    if (out_valid) *out_valid = valid;
    if (out_invalid) *out_invalid = invalid;
    if (out_mixed) *out_mixed = mixed;
}

/* ================= 格式/版面检查与统计 ================= */
static int dc_is_ws_byte(char c) { return c == ' ' || c == '\t' || c == '\r'; }

static void dc_scan_format(const char* text, size_t tlen, DcList* L,
                           int* out_chars, int* out_paras, int* out_sents,
                           int* out_format_issues) {
    int chars, paras = 0, sents = 0, long_para = 0, long_sent = 0;
    int fmt_issues = 0;
    size_t i = 0;

    chars = (int)dc_count_chars(text, tlen);

    /* 段落/句子 */
    while (i < tlen) {
        size_t le = i, ts, te;
        while (le < tlen && text[le] != '\n') le++;
        ts = i;
        te = le;
        while (ts < te && dc_is_ws_byte(text[ts])) ts++;
        while (te > ts && dc_is_ws_byte(text[te - 1])) te--;
        if (te > ts) {
            int pc = (int)dc_count_chars(text + ts, te - ts);
            size_t ss, k;
            paras++;
            if (pc > DC_PARA_LIMIT && long_para < 3) {
                char q[DC_MAX_QUOTE], msg[480];
                dc_quote_prefix(text + ts, te - ts, q, sizeof(q));
                snprintf(msg, sizeof(msg), "段落过长（%d 字，阈值 %d 字），建议按层次拆分", pc, DC_PARA_LIMIT);
                if (dc_add_issue(L, DC_CAT_FORMAT, DC_SEV_LOW, msg, q,
                                 "按事实/层次拆分为多个自然段，便于阅读与审核", "format.long_paragraph", 0)) {
                    long_para++;
                    fmt_issues++;
                }
            }
            ss = ts;
            k = ts;
            while (k < te) {
                int term = 0;
                if (dc_str_at(text, te, k, "\xE3\x80\x82") || /* 。 */
                    dc_str_at(text, te, k, "\xEF\xBC\x81") || /* ！ */
                    dc_str_at(text, te, k, "\xEF\xBC\x9F")) {  /* ？ */
                    term = 1;
                }
                if (term) {
                    size_t a = ss, b = k + 3;
                    while (a < b && dc_is_ws_byte(text[a])) a++;
                    while (b > a && dc_is_ws_byte(text[b - 1])) b--;
                    if (b > a) {
                        int sc = (int)dc_count_chars(text + a, b - a);
                        sents++;
                        if (sc > DC_SENT_LIMIT && long_sent < 3) {
                            char q[DC_MAX_QUOTE], msg[480];
                            dc_quote_prefix(text + a, b - a, q, sizeof(q));
                            snprintf(msg, sizeof(msg), "句子过长（%d 字，阈值 %d 字），建议断句拆分", sc, DC_SENT_LIMIT);
                            if (dc_add_issue(L, DC_CAT_FORMAT, DC_SEV_LOW, msg, q,
                                             "在语义完整处断句拆分，长句可改为分句或分条表述",
                                             "format.long_sentence", 0)) {
                                long_sent++;
                                fmt_issues++;
                            }
                        }
                    }
                    k += 3;
                    ss = k;
                } else {
                    k++;
                }
            }
            if (ss < te) {
                size_t a = ss, b = te;
                int sc;
                while (a < b && dc_is_ws_byte(text[a])) a++;
                while (b > a && dc_is_ws_byte(text[b - 1])) b--;
                if (b > a) {
                    sc = (int)dc_count_chars(text + a, b - a);
                    if (sc > DC_SENT_LIMIT && long_sent < 3) {
                        char q[DC_MAX_QUOTE], msg[480];
                        dc_quote_prefix(text + a, b - a, q, sizeof(q));
                        snprintf(msg, sizeof(msg), "句子过长（%d 字，阈值 %d 字），建议断句拆分", sc, DC_SENT_LIMIT);
                        if (dc_add_issue(L, DC_CAT_FORMAT, DC_SEV_LOW, msg, q,
                                         "在语义完整处断句拆分，长句可改为分句或分条表述",
                                         "format.long_sentence", 0)) {
                            long_sent++;
                            fmt_issues++;
                        }
                    }
                }
            }
        }
        i = (le < tlen) ? le + 1 : le;
    }
    if (sents == 0 && chars > 0) sents = 1;

    /* 连续空行：连续 >=2 行纯空白行（忽略文末） */
    {
        size_t pos = 0;
        int blank_run = 0, runs = 0;
        size_t run_start = 0, run_end = 0;
        char run_quote[DC_MAX_QUOTE];
        run_quote[0] = '\0';
        while (1) {
            size_t le = pos, q;
            int blank = 1;
            while (le < tlen && text[le] != '\n') le++;
            for (q = pos; q < le; q++) {
                if (!dc_is_ws_byte(text[q])) { blank = 0; break; }
            }
            if (blank) {
                if (blank_run == 0) run_start = pos;
                blank_run++;
                run_end = le;
            } else {
                if (blank_run >= 2) {
                    runs++;
                    if (runs == 1) {
                        size_t hitlen = (run_end > run_start) ? (run_end - run_start) : 1;
                        if (hitlen > 40) hitlen = 40;
                        dc_quote_around(text, tlen, run_start, hitlen, run_quote, sizeof(run_quote));
                    }
                }
                blank_run = 0;
            }
            if (le >= tlen) break;
            pos = le + 1;
        }
        if (runs > 0) {
            char msg[480];
            snprintf(msg, sizeof(msg), "存在连续空行（%d 处，连续 2 行及以上纯空白行），影响版面规范", runs);
            if (dc_add_issue(L, DC_CAT_FORMAT, DC_SEV_LOW, msg, run_quote,
                             "删除多余空行，保持段落紧凑规范", "format.blank_lines", 0)) fmt_issues++;
        }
    }

    /* 制表符 */
    {
        const char* tab = strchr(text, '\t');
        if (tab) {
            int cnt = 0;
            const char* p = text;
            char q[DC_MAX_QUOTE], msg[480];
            while ((p = strchr(p, '\t')) != NULL) { cnt++; p++; }
            dc_quote_around(text, tlen, (size_t)(tab - text), 1, q, sizeof(q));
            snprintf(msg, sizeof(msg), "正文含制表符（%d 个），建议改用空格或规范缩进", cnt);
            if (dc_add_issue(L, DC_CAT_FORMAT, DC_SEV_LOW, msg, q,
                             "将制表符替换为空格/统一缩进后提交", "format.tab_char", 0)) fmt_issues++;
        }
    }

    /* 异常重复标点 */
    {
        static const char* const pairs[] = {
            "\xE3\x80\x82\xE3\x80\x82", /* 。。 */
            "\xEF\xBC\x8C\xEF\xBC\x8C", /* ，， */
            "\xE3\x80\x81\xE3\x80\x81", /* 、、 */
            "\xEF\xBC\x9B\xEF\xBC\x9B", /* ；； */
            "\xEF\xBC\x9A\xEF\xBC\x9A", /* ：： */
            "\xEF\xBC\x81\xEF\xBC\x81", /* ！！ */
            "\xEF\xBC\x9F\xEF\xBC\x9F", /* ？？ */
            "\xEF\xBC\x8C\xE3\x80\x82", /* ，。 */
            "\xE3\x80\x82\xEF\xBC\x8C", /* 。， */
            "\xE3\x80\x81\xEF\xBC\x8C"  /* 、， */
        };
        static const char* const labels[] = {
            "\xE3\x80\x82\xE3\x80\x82", "\xEF\xBC\x8C\xEF\xBC\x8C", "\xE3\x80\x81\xE3\x80\x81",
            "\xEF\xBC\x9B\xEF\xBC\x9B", "\xEF\xBC\x9A\xEF\xBC\x9A", "\xEF\xBC\x81\xEF\xBC\x81",
            "\xEF\xBC\x9F\xEF\xBC\x9F", "\xEF\xBC\x8C\xE3\x80\x82", "\xE3\x80\x82\xEF\xBC\x8C",
            "\xE3\x80\x81\xEF\xBC\x8C"
        };
        int pi, n_pairs = (int)(sizeof(pairs) / sizeof(pairs[0]));
        int reported = 0;
        for (pi = 0; pi < n_pairs && reported < 5 && L->n < DC_MAX_ISSUES; pi++) {
            const char* tok = pairs[pi];
            size_t kwlen = strlen(tok);
            const char* p = text;
            int cnt = 0;
            const char* first = NULL;
            while ((p = strstr(p, tok)) != NULL) {
                if (!first) first = p;
                cnt++;
                p += kwlen;
            }
            if (cnt > 0 && first) {
                char q[DC_MAX_QUOTE], msg[480];
                char lab[40];
                dc_clip_utf8(lab, sizeof(lab), labels[pi], 30);
                dc_quote_around(text, tlen, (size_t)(first - text), kwlen, q, sizeof(q));
                snprintf(msg, sizeof(msg), "出现异常重复标点“%s”（%d 处），建议核对删除", lab, cnt);
                if (dc_add_issue(L, DC_CAT_FORMAT, DC_SEV_LOW, msg, q,
                                 "删除重复标点，保持标点规范", "format.repeated_punct", 0)) {
                    reported++;
                    fmt_issues++;
                }
            }
        }
    }

    /* 半角标点混入中文语境（保守：两侧为数字的时间/小数/千分位不报） */
    {
        int hw_cnt = 0;
        size_t first_pos = 0;
        char first_ch = 0;
        size_t k;
        for (k = 0; k < tlen; k++) {
            char c = text[k];
            int prev_cjk, next_cjk;
            if (c != ',' && c != ';' && c != '!' && c != '?' && c != ':' && c != '.') continue;
            /* 前一字符是否为 CJK 统一汉字（UTF-8 首字节 E4-E9） */
            prev_cjk = 0;
            if (k > 0) {
                size_t b = k - 1;
                while (b > 0 && ((unsigned char)text[b] & 0xC0) == 0x80 && k - b < 4) b--;
                {
                    unsigned char lead = (unsigned char)text[b];
                    if (lead >= 0xE4 && lead <= 0xE9) prev_cjk = 1;
                }
            }
            next_cjk = 0;
            if (k + 1 < tlen) {
                unsigned char lead = (unsigned char)text[k + 1];
                if (lead >= 0xE4 && lead <= 0xE9) next_cjk = 1;
            }
            if (!(prev_cjk || next_cjk)) continue;
            /* 排除数字间的 . : , */
            {
                int pd = (k > 0 && dc_is_digit(text[k - 1]));
                int nd = (k + 1 < tlen && dc_is_digit(text[k + 1]));
                if ((c == '.' || c == ':' || c == ',') && pd && nd) continue;
            }
            if (hw_cnt == 0) { first_pos = k; first_ch = c; }
            hw_cnt++;
        }
        if (hw_cnt > 0) {
            char q[DC_MAX_QUOTE], msg[480], chs[8];
            snprintf(chs, sizeof(chs), "%c", first_ch);
            dc_quote_around(text, tlen, first_pos, 1, q, sizeof(q));
            snprintf(msg, sizeof(msg), "中文语境混入半角标点“%s”（共 %d 处），建议改为全角中文标点", chs, hw_cnt);
            if (dc_add_issue(L, DC_CAT_FORMAT, DC_SEV_LOW, msg, q,
                             "将中文语句中的半角标点替换为全角标点（、，。；：！？）", "format.halfwidth_punct", 0)) {
                fmt_issues++;
            }
        }
    }

    if (out_chars) *out_chars = chars;
    if (out_paras) *out_paras = paras;
    if (out_sents) *out_sents = sents;
    if (out_format_issues) *out_format_issues = fmt_issues;
}

/* ================= 用语确定性扫描 ================= */
typedef struct {
    const char* kw;
    int max_hits;
} DcWordRule;

/* 较长词在前，便于优先命中更具体的表达 */
static const DcWordRule DC_WORD_ALL[] = {
    { "大概可能", 2 }, { "应该是吧", 2 }, { "可能吧", 2 }, { "估计是", 2 },
    { "大概是", 2 }, { "似乎", 2 }, { "大致上", 2 }, { "差不多", 2 },
    { "据称", 2 }, { "据说", 2 }, { "听说", 2 }, { "好像", 2 },
    { "也许", 2 }, { "或许", 2 }, { "大概", 2 }
};
/* 笔录类：仅检查明显不确定的填充式表述，避免误伤陈述原文口语 */
static const DcWordRule DC_WORD_INTERROG[] = {
    { "大概可能", 2 }, { "应该是吧", 2 }, { "可能吧", 2 }
};

static void dc_scan_wording(const char* text, size_t tlen, const char* doc_type, DcList* L,
                            int* out_issues) {
    const DcWordRule* rules;
    int n_rules, ri, total = 0;
    if (out_issues) *out_issues = 0;
    if (dc_is_interrog_type(doc_type)) {
        rules = DC_WORD_INTERROG;
        n_rules = (int)(sizeof(DC_WORD_INTERROG) / sizeof(DC_WORD_INTERROG[0]));
    } else {
        rules = DC_WORD_ALL;
        n_rules = (int)(sizeof(DC_WORD_ALL) / sizeof(DC_WORD_ALL[0]));
    }
    for (ri = 0; ri < n_rules && total < 8; ri++) {
        const char* kw = rules[ri].kw;
        size_t kwlen = strlen(kw);
        const char* p = text;
        int cnt = 0;
        while (cnt < rules[ri].max_hits && total < 8 && L->n < DC_MAX_ISSUES) {
            const char* hit = strstr(p, kw);
            char q[DC_MAX_QUOTE], msg[480];
            int occ = 0;
            const char* q2;
            size_t hitpos;
            if (!hit) break;
            hitpos = (size_t)(hit - text);
            /* 统计该词全文出现次数（仅用于提示） */
            q2 = text;
            while ((q2 = strstr(q2, kw)) != NULL) { occ++; q2 += kwlen; }
            dc_quote_around(text, tlen, hitpos, kwlen, q, sizeof(q));
            snprintf(msg, sizeof(msg),
                     "出现口语化/不确定表述“%s”（全文 %d 处），正式文书建议改为客观、确定的表述",
                     kw, occ);
            if (dc_add_issue(L, DC_CAT_WORDING, DC_SEV_LOW, msg, q,
                             "核实后改为确定表述；如属笔录中当事人原始陈述引用，请人工判断是否保留",
                             "wording.vague", 0)) {
                cnt++;
                total++;
            }
            p = hit + kwlen;
        }
    }

    /* 金额单位不一致：万元 与 独立元 混用 */
    if (L->n < DC_MAX_ISSUES) {
        const char* wan = strstr(text, "\xE4\xB8\x87\xE5\x85\x83"); /* 万元 */
        if (wan) {
            int plain_yuan = 0;
            size_t k;
            for (k = 0; k + 3 <= tlen; k++) {
                if (memcmp(text + k, "\xE5\x85\x83", 3) == 0) { /* 元 */
                    int is_wan = (k >= 3 && memcmp(text + k - 3, "\xE4\xB8\x87", 3) == 0);
                    char prev = (k > 0) ? text[k - 1] : 0;
                    if (!is_wan && (dc_is_digit(prev) || prev == '.')) plain_yuan++;
                }
            }
            if (plain_yuan > 0) {
                char q[DC_MAX_QUOTE], msg[480];
                dc_quote_around(text, tlen, (size_t)(wan - text), 6, q, sizeof(q));
                snprintf(msg, sizeof(msg),
                         "金额单位疑似混用（同时出现“万元”与以“元”计的金额），请统一单位并核对数值");
                if (dc_add_issue(L, DC_CAT_WORDING, DC_SEV_LOW, msg, q,
                                 "全文统一金额单位（元或万元），核对换算与数额准确",
                                 "wording.amount_unit", 0)) total++;
            }
        }
    }
    if (out_issues) *out_issues = total;
}

/* ================= 只读 DB 辅助 ================= */
static const char* dc_txt_col(sqlite3_stmt* st, int idx) {
    const unsigned char* v = S.column_text(st, idx);
    return v ? (const char*)v : "";
}

static int dc_table_exists_locked(const char* name) {
    sqlite3_stmt* st = NULL;
    int found = 0;
    if (!g_db || !name) return 0;
    if (S.prepare_v2(g_db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) found = 1;
        S.finalize(st);
    }
    return found;
}

/* 读取 documents 一行。返回 1 成功 / 0 不存在 / -1 未就绪 / -2 缺表或 SQL 失败。 */
static int dc_load_document(const char* doc_id,
                            char* out_case, int case_cap,
                            char* out_type, int type_cap,
                            char* out_title, int title_cap,
                            char** out_content, int* out_content_len,
                            char* msg, int mcap) {
    sqlite3_stmt* st = NULL;
    int found = 0;
    if (out_content) *out_content = NULL;
    if (out_content_len) *out_content_len = 0;
    if (out_case && case_cap > 0) out_case[0] = '\0';
    if (out_type && type_cap > 0) out_type[0] = '\0';
    if (out_title && title_cap > 0) out_title[0] = '\0';
    if (!g_db) {
        snprintf(msg, (size_t)mcap, "数据库未就绪：无法按 document_id 读取文书");
        return -1;
    }
    DbLock();
    if (!dc_table_exists_locked("documents")) {
        DbUnlock();
        snprintf(msg, (size_t)mcap, "数据库缺少 documents 表，无法按 document_id 读取文书");
        return -2;
    }
    if (S.prepare_v2(g_db,
                     "SELECT COALESCE(case_id,''), COALESCE(type,''), COALESCE(title,''), COALESCE(content,'') "
                     "FROM documents WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, doc_id, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            found = 1;
            if (out_case && case_cap > 0) dc_trim_copy(out_case, (size_t)case_cap, dc_txt_col(st, 0), 120);
            if (out_type && type_cap > 0) dc_trim_copy(out_type, (size_t)type_cap, dc_txt_col(st, 1), 60);
            if (out_title && title_cap > 0) dc_trim_copy(out_title, (size_t)title_cap, dc_txt_col(st, 2), 240);
            if (out_content) {
                const char* c = dc_txt_col(st, 3);
                size_t cl = strlen(c);
                char* buf = (char*)malloc(cl + 1);
                if (buf) {
                    memcpy(buf, c, cl + 1);
                    *out_content = buf;
                    if (out_content_len) *out_content_len = (int)cl;
                } else {
                    DbUnlock();
                    snprintf(msg, (size_t)mcap, "内存不足，无法读取文书正文");
                    return -2;
                }
            }
        }
        S.finalize(st);
        st = NULL;
    } else {
        DbUnlock();
        snprintf(msg, (size_t)mcap, "读取 documents 表失败（SQL 准备失败）");
        return -2;
    }
    DbUnlock();
    (void)found;
    return found ? 1 : 0;
}

/* ================= 大模型审核 ================= */
static const char* const DC_AI_SYS =
    "你是「犀照」公安/刑侦文书合规审校辅助助手，仅提供辅助提示，不构成法律意见，不替代法制审核。"
    "任务：依据用户给出的文种、确定性规则初筛结果与文书正文，从要素完整性、格式规范、日期、占位符、"
    "逻辑一致性与表述确定性等方面提出审核建议。\n"
    "【护栏】1. 只依据给定正文，不得编造原文、事实、法条或条文号；不确定条文号时写明“具体条文请人工核对”。"
    "2. quote 必须逐字摘自输入正文的连续片段（不得改写、不得增删标点），找不到的条目会被丢弃。"
    "3. 不得输出有罪推定、量刑建议、案件定性或其他结论性法律意见。"
    "4. 不要重复确定性规则已列出的同类同引语问题。"
    "5. 只输出严格 JSON（不要 Markdown 代码块、不要任何额外文字），直接以 { 开头："
    "{\"issues\":[{\"category\":\"placeholder|required_element|date|wording|format|logic|other\","
    "\"severity\":\"high|medium|low\","
    "\"message\":\"问题说明（中文）\","
    "\"quote\":\"必须逐字摘自输入正文的连续片段，不得改写\","
    "\"suggestion\":\"修改建议（中文）\"}],"
    "\"summary\":\"总体评价（中文，1-3 句，仅辅助，不构成法律意见）\","
    "\"overall\":\"pass|needs_revision|reject\"}。"
    "issues 最多 15 条；无问题时 issues 为空数组。";

static const char* dc_norm_cat(const char* s) {
    char t[32];
    char* p;
    dc_clip_utf8(t, sizeof(t), s ? s : "", 24);
    for (p = t; *p; p++) {
        if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
    }
    if (!strcmp(t, "placeholder") || !strcmp(t, "tbd") || !strcmp(t, "todo")) return DC_CAT_PLACEHOLDER;
    if (!strcmp(t, "required_element") || !strcmp(t, "required") || !strcmp(t, "element") ||
        !strcmp(t, "elements") || !strcmp(t, "completeness")) return DC_CAT_REQUIRED;
    if (!strcmp(t, "date") || !strcmp(t, "dates")) return DC_CAT_DATE;
    if (!strcmp(t, "wording") || !strcmp(t, "language") || !strcmp(t, "tone") || !strcmp(t, "vague"))
        return DC_CAT_WORDING;
    if (!strcmp(t, "format") || !strcmp(t, "formatting") || !strcmp(t, "punctuation") ||
        !strcmp(t, "layout") || !strcmp(t, "style")) return DC_CAT_FORMAT;
    if (!strcmp(t, "logic") || !strcmp(t, "consistency") || !strcmp(t, "fact") || !strcmp(t, "factual"))
        return DC_CAT_LOGIC;
    return DC_CAT_OTHER;
}

static const char* dc_norm_severity(const char* s) {
    char t[24];
    char* p;
    dc_clip_utf8(t, sizeof(t), s ? s : "", 16);
    for (p = t; *p; p++) {
        if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
    }
    if (!strcmp(t, "high") || !strcmp(t, "critical") || !strcmp(t, "severe")) return DC_SEV_HIGH;
    if (!strcmp(t, "low") || !strcmp(t, "minor") || !strcmp(t, "info") || !strcmp(t, "trivial")) return DC_SEV_LOW;
    return DC_SEV_MEDIUM;
}

static void dc_norm_overall(const char* s, char* out, size_t cap) {
    char t[24];
    char* p;
    if (out && cap) out[0] = '\0';
    if (!s || !s[0]) return;
    dc_trim_copy(t, sizeof(t), s, 20);
    for (p = t; *p; p++) {
        if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
        if (*p == '-') *p = '_';
    }
    if (!strcmp(t, "pass") || !strcmp(t, "passed") || !strcmp(t, "ok")) snprintf(out, cap, "%s", "pass");
    else if (!strcmp(t, "needs_revision") || !strcmp(t, "needs_review") || !strcmp(t, "revise") ||
             !strcmp(t, "review")) snprintf(out, cap, "%s", "needs_revision");
    else if (!strcmp(t, "reject") || !strcmp(t, "rejected") || !strcmp(t, "fail") || !strcmp(t, "failed"))
        snprintf(out, cap, "%s", "reject");
}

static char* dc_strip_fence(const char* s) {
    const char* a;
    const char* b;
    char* out;
    size_t n;
    if (!s) return NULL;
    a = strchr(s, '{');
    b = strrchr(s, '}');
    if (a && b && b >= a) {
        n = (size_t)(b - a + 1);
    } else {
        /* 无完整花括号（可能被截断）：返回原文，交给 cJSON 解析失败 */
        a = s;
        n = strlen(s);
    }
    out = (char*)malloc(n + 1);
    if (!out) return NULL;
    memcpy(out, a, n);
    out[n] = '\0';
    return out;
}

/* 构造大模型 user prompt。compact=0: 文本<=8000；compact=1: 文本<=3500、更少问题。 */
static char* dc_build_ai_user(const char* doc_type, const char* title, const char* case_id,
                              const char* text, size_t tlen, const DcList* L,
                              int compact, int chars, int paras, int sents) {
    size_t text_cap = compact ? DC_LLM_TEXT_COMPACT : DC_LLM_TEXT;
    size_t cap = text_cap + 12000;
    char* buf;
    char* clipped;
    char head[600];
    int i, listed = 0, max_list = compact ? 8 : 20;
    int truncated = 0;

    buf = (char*)malloc(cap);
    clipped = (char*)malloc(text_cap + 1);
    if (!buf || !clipped) {
        free(buf);
        free(clipped);
        return NULL;
    }
    buf[0] = '\0';
    clipped[0] = '\0';
    if (text && text[0]) {
        dc_copy_utf8_raw(clipped, text_cap + 1, text, text_cap);
        if (strlen(clipped) < tlen) truncated = 1;
    }
    snprintf(head, sizeof(head),
             "【文种】%s\n【标题】%s\n【案件】%s\n【统计】字符 %d，段落 %d，句子 %d\n",
             doc_type && doc_type[0] ? doc_type : "其他",
             title && title[0] ? title : "（未提供）",
             case_id && case_id[0] ? case_id : "（未提供）",
             chars, paras, sents);
    dc_sappend(buf, cap, head);
    dc_sappend(buf, cap, "【确定性规则初筛问题（关键词/阈值规则，可能不完整，仅供参考）】\n");
    if (L && L->n > 0) {
        for (i = 0; i < L->n && listed < max_list; i++) {
            const DcIssue* it = &L->arr[i];
            char line[900];
            char q[180], m[360];
            dc_clip_utf8(q, sizeof(q), it->quote, 120);
            dc_clip_utf8(m, sizeof(m), it->message, 220);
            snprintf(line, sizeof(line), "- [%s/%s] %s: %s%s%s",
                     it->category, it->severity, it->rule, m,
                     q[0] ? " | quote=「" : "",
                     q[0] ? q : "");
            if (q[0]) dc_sappend(line, sizeof(line), "」");
            dc_sappend(line, sizeof(line), "\n");
            dc_sappend(buf, cap, line);
            listed++;
        }
    } else {
        dc_sappend(buf, cap, "（无）\n");
    }
    {
        char t[220];
        snprintf(t, sizeof(t),
                 "【文书正文（%s；quote 必须逐字摘自下方 TEXT 区域，不得改写）】\n<<<TEXT\n",
                 truncated ? (compact ? "已压缩截断至 3500 字节以内" : "已截断至 8000 字节以内")
                           : "完整");
        dc_sappend(buf, cap, t);
    }
    dc_sappend(buf, cap, clipped);
    dc_sappend(buf, cap, "\nTEXT>>>\n");
    if (compact) {
        dc_sappend(buf, cap,
                   "【重试提示】上次返回无法解析或可能被截断。请输出更紧凑的 JSON：issues 最多 8 条，"
                   "message/suggestion 每条不超过 40 字，summary 不超过 60 字，确保括号完整闭合。"
                   "请严格按系统要求仅输出 JSON（issues + summary + overall），quote 必须逐字存在。\n");
    } else {
        dc_sappend(buf, cap,
                   "请严格按系统要求仅输出 JSON（issues + summary + overall），"
                   "quote 必须逐字存在于上面文本中，不得编造法条条文号。\n");
    }
    free(clipped);
    return buf;
}

/* 规范化模型输出：quote 必须逐字存在于 full_text；返回 1 表示可用 */
static int dc_sanitize_llm(cJSON* model, const char* full_text, DcList* L,
                           char* llm_summary, size_t smcap,
                           char* overall_out, size_t ocap) {
    cJSON* ja;
    int cnt = 0, i, added = 0;
    char summary[1400];
    if (!model || !cJSON_IsObject(model)) return 0;
    dc_clip_utf8(summary, sizeof(summary), dc_jstr(model, "summary"), 1200);
    if (overall_out && ocap) dc_norm_overall(dc_jstr(model, "overall"), overall_out, ocap);

    ja = dc_get(model, "issues");
    cnt = (ja && cJSON_IsArray(ja)) ? cJSON_GetArraySize(ja) : 0;
    for (i = 0; i < cnt && added < DC_MAX_LLM_ISSUES; i++) {
        cJSON* it = cJSON_GetArrayItem(ja, i);
        char qbuf[DC_MAX_QUOTE];
        char msg[480], sugg[420];
        const char* cat;
        const char* sev;
        cJSON* jq;
        if (!it || !cJSON_IsObject(it)) continue;
        jq = dc_get(it, "quote");
        if (!jq || !cJSON_IsString(jq) || !jq->valuestring) continue;
        {
            const char* qp = jq->valuestring;
            const char* qe;
            size_t qn;
            /* 仅裁剪首尾空白（保留内部换行），逐字校验后再按 UTF-8 边界截断存储 */
            while (*qp == ' ' || *qp == '\t' || *qp == '\r' || *qp == '\n') qp++;
            qe = qp + strlen(qp);
            while (qe > qp && (qe[-1] == ' ' || qe[-1] == '\t' || qe[-1] == '\r' || qe[-1] == '\n')) qe--;
            qn = (size_t)(qe - qp);
            if (qn < 2) continue;
            if (qn < DC_MAX_QUOTE) {
                memcpy(qbuf, qp, qn);
                qbuf[qn] = '\0';
            } else {
                dc_trim_copy_raw(qbuf, sizeof(qbuf), qp, DC_MAX_QUOTE - 1);
            }
        }
        if (strlen(qbuf) < 2) continue;
        if (!strstr(full_text, qbuf)) continue; /* 反幻觉：必须逐字存在于输入文本 */
        cat = dc_norm_cat(dc_jstr(it, "category"));
        sev = dc_norm_severity(dc_jstr(it, "severity"));
        dc_clip_utf8(msg, sizeof(msg), dc_jstr(it, "message"), 360);
        if (!msg[0]) dc_clip_utf8(msg, sizeof(msg), dc_jstr(it, "description"), 360);
        if (!msg[0]) snprintf(msg, sizeof(msg), "大模型审校提示的问题（须人工复核）");
        dc_clip_utf8(sugg, sizeof(sugg), dc_jstr(it, "suggestion"), 360);
        if (!sugg[0]) dc_clip_utf8(sugg, sizeof(sugg), dc_jstr(it, "advice"), 360);
        if (!sugg[0]) snprintf(sugg, sizeof(sugg), "请结合文书规范人工复核并修改（具体条文请人工核对）");
        if (dc_add_issue(L, cat, sev, msg, qbuf, sugg, "llm.review", 1)) added++;
    }
    if (!summary[0] && (!overall_out || !overall_out[0]) && added == 0) return 0;
    if (llm_summary && smcap) snprintf(llm_summary, smcap, "%s", summary);
    return 1;
}

/* 调用大模型审核（4096 首次；解析/截断失败用 8192 + 压缩提示重试 1 次）。失败透明写 ai_error。 */
static void dc_run_ai(const char* case_id, const char* doc_type, const char* title,
                      const char* text, size_t tlen, DcList* L,
                      int chars, int paras, int sents,
                      int* ai_enhanced, char* ai_error, size_t aecap,
                      char* llm_summary, size_t lscap, char* llm_overall, size_t locap) {
    int tier;
    char bad_snip[220];
    char* model_out;
    bad_snip[0] = '\0';
    if (ai_enhanced) *ai_enhanced = 0;
    if (ai_error && aecap) ai_error[0] = '\0';
    if (llm_summary && lscap) llm_summary[0] = '\0';
    if (llm_overall && locap) llm_overall[0] = '\0';

    if (!AiHasDeepSeek()) {
        if (ai_error && aecap)
            snprintf(ai_error, aecap, "大模型未配置：未配置 DeepSeek API Key（已返回确定性校验结果，请配置后重试）");
        return;
    }
    model_out = (char*)malloc(DC_MODEL_OUT_CAP);
    if (!model_out) {
        if (ai_error && aecap) snprintf(ai_error, aecap, "内存不足，无法调用大模型（已返回确定性校验结果）");
        return;
    }
    for (tier = 0; tier < 2; tier++) {
        char* user = dc_build_ai_user(doc_type, title, case_id, text, tlen, L, tier, chars, paras, sents);
        char lerr[600];
        int rc;
        int max_tok = tier ? 8192 : 4096;
        if (!user) {
            if (ai_error && aecap) snprintf(ai_error, aecap, "内存不足，无法构造大模型请求（已返回确定性校验结果）");
            free(model_out);
            return;
        }
        model_out[0] = '\0';
        lerr[0] = '\0';
        rc = AiJsonSimpleRoleMax("chat", case_id, DC_AI_SYS, user, max_tok,
                                 model_out, DC_MODEL_OUT_CAP, lerr, (int)sizeof(lerr));
        free(user);
        if (!rc) {
            char em[420];
            dc_clip_utf8(em, sizeof(em), lerr[0] ? lerr : "未知错误", 360);
            if (!AiHasDeepSeek() || strstr(lerr, "未配置") || strstr(lerr, "API Key")) {
                if (ai_error && aecap)
                    snprintf(ai_error, aecap, "大模型未配置：%s（已返回确定性校验结果，请配置后重试）", em);
            } else {
                if (ai_error && aecap)
                    snprintf(ai_error, aecap,
                             "调用大模型失败：%s（已返回确定性校验结果；请检查网络与模型配置后重试）", em);
            }
            free(model_out);
            return;
        }
        {
            char* cleaned = dc_strip_fence(model_out);
            cJSON* parsed = NULL;
            if (cleaned && cleaned[0]) parsed = cJSON_Parse(cleaned);
            if (parsed && !cJSON_IsObject(parsed)) {
                cJSON_Delete(parsed);
                parsed = NULL;
            }
            if (parsed) {
                char lsum[1400];
                char lov[24];
                lsum[0] = '\0';
                lov[0] = '\0';
                if (dc_sanitize_llm(parsed, text, L, lsum, sizeof(lsum), lov, sizeof(lov))) {
                    if (ai_enhanced) *ai_enhanced = 1;
                    if (llm_summary && lscap) snprintf(llm_summary, lscap, "%s", lsum);
                    if (llm_overall && locap) snprintf(llm_overall, locap, "%s", lov);
                    cJSON_Delete(parsed);
                    free(cleaned);
                    free(model_out);
                    return;
                }
                cJSON_Delete(parsed);
                dc_clip_utf8(bad_snip, sizeof(bad_snip),
                             "JSON 缺少有效内容（summary 为空且无可逐字核验的问题片段）", 180);
            } else {
                dc_clip_utf8(bad_snip, sizeof(bad_snip),
                             (cleaned && cleaned[0]) ? cleaned : "（空）", 180);
            }
            free(cleaned);
        }
    }
    if (ai_error && aecap) {
        if (bad_snip[0]) {
            snprintf(ai_error, aecap,
                     "大模型返回内容无法校验为有效审核结果（已用 8192 及压缩提示重试）；返回摘要：%s",
                     bad_snip);
        } else {
            snprintf(ai_error, aecap,
                     "大模型返回内容为空或不是合法 JSON 对象（已用 8192 及压缩提示重试），已返回确定性校验结果");
        }
    }
    free(model_out);
}

/* ================= 入口 ================= */
char* XzDocCheck(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* v;
    char case_in[136];
    char real_case[136];
    int explicit_case = 0;
    char doc_id[160];
    char doc_case[136];
    char doc_type_db[64];
    char doc_title[260];
    char* doc_content = NULL;
    int doc_content_len = 0;
    const char* req_text = "";
    char doc_type_req[128];
    char doc_type[64];
    int dt_changed = 0;
    int use_ai = 1, has_use_ai = 0;
    char clipped_text[DC_TEXT_LIMIT + 8];
    const char* text = "";
    size_t tlen = 0;
    int text_truncated = 0;
    int both_inputs = 0;
    DcList L;
    DcChecks C;
    DcWarn W[DC_MAX_WARN];
    int warn_n = 0;
    int date_total = 0, date_valid = 0, date_invalid = 0, date_mixed = 0;
    char mixed_quote[DC_MAX_QUOTE];
    int has_time;
    int chars = 0, paras = 0, sents = 0, fmt_issues = 0, word_issues = 0, ph_issues = 0;
    int ai_enhanced = 0;
    char ai_error[700];
    char llm_summary[1400];
    char llm_overall[24];
    char overall[24];
    char summary[2048];
    int sh = 0, sm = 0, sl = 0, i;
    char* result = NULL;

    if (err && err_cap > 0) err[0] = '\0';
    memset(&L, 0, sizeof(L));
    memset(&C, 0, sizeof(C));
    memset(W, 0, sizeof(W));
    case_in[0] = '\0';
    real_case[0] = '\0';
    doc_id[0] = '\0';
    doc_case[0] = '\0';
    doc_type_db[0] = '\0';
    doc_title[0] = '\0';
    req_text = "";
    doc_type[0] = '\0';
    mixed_quote[0] = '\0';
    ai_error[0] = '\0';
    llm_summary[0] = '\0';
    llm_overall[0] = '\0';

    /* 1) 解析请求 */
    if (!req_json || !req_json[0]) {
        return dc_err_json("BAD_REQUEST", "请求体为空：请提供 JSON 请求体（需包含 text 或 document_id）", err, err_cap);
    }
    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return dc_err_json("BAD_REQUEST", "请求体不是合法 JSON 对象", err, err_cap);
    }

    v = dc_get(root, "case_id");
    if (v && !cJSON_IsNull(v)) {
        if (!cJSON_IsString(v)) {
            cJSON_Delete(root);
            return dc_err_json("BAD_REQUEST", "case_id 必须为字符串", err, err_cap);
        }
        dc_trim_copy(case_in, sizeof(case_in), v->valuestring, 128);
        explicit_case = case_in[0] ? 1 : 0;
    }
    v = dc_get(root, "text");
    if (v && !cJSON_IsNull(v)) {
        if (!cJSON_IsString(v)) {
            cJSON_Delete(root);
            return dc_err_json("BAD_REQUEST", "text 必须为字符串", err, err_cap);
        }
        req_text = v->valuestring ? v->valuestring : "";
    }
    v = dc_get(root, "document_id");
    if (v && !cJSON_IsNull(v)) {
        if (!cJSON_IsString(v)) {
            cJSON_Delete(root);
            return dc_err_json("BAD_REQUEST", "document_id 必须为字符串", err, err_cap);
        }
        dc_trim_copy(doc_id, sizeof(doc_id), v->valuestring, 150);
    }
    v = dc_get(root, "doc_type");
    if (v && !cJSON_IsNull(v)) {
        if (!cJSON_IsString(v)) {
            cJSON_Delete(root);
            return dc_err_json("BAD_REQUEST", "doc_type 必须为字符串", err, err_cap);
        }
        dc_trim_copy(doc_type_req, sizeof(doc_type_req), v->valuestring ? v->valuestring : "", 120);
    } else {
        doc_type_req[0] = '\0';
    }
    v = dc_get(root, "options");
    if (v && !cJSON_IsNull(v)) {
        if (!cJSON_IsObject(v)) {
            cJSON_Delete(root);
            return dc_err_json("BAD_REQUEST", "options 必须为对象", err, err_cap);
        }
        if (!dc_tri_bool(v, "use_ai", &has_use_ai, &use_ai)) {
            cJSON_Delete(root);
            return dc_err_json("BAD_REQUEST", "options.use_ai 必须为布尔值", err, err_cap);
        }
        if (!has_use_ai) use_ai = 1;
    }

    /* 2) 输入来源检查 */
    if (!dc_has_nonws(req_text) && !doc_id[0]) {
        cJSON_Delete(root);
        return dc_err_json("NO_INPUT", "缺少校验输入：请提供 text（文书正文）或 document_id（库内文书）", err, err_cap);
    }

    /* 3) 读取 document（若提供） */
    if (doc_id[0]) {
        char dmsg[400];
        int drc = dc_load_document(doc_id, doc_case, (int)sizeof(doc_case),
                                   doc_type_db, (int)sizeof(doc_type_db),
                                   doc_title, (int)sizeof(doc_title),
                                   &doc_content, &doc_content_len, dmsg, (int)sizeof(dmsg));
        if (drc == -1) {
            cJSON_Delete(root);
            return dc_err_json("DB_UNAVAILABLE", dmsg[0] ? dmsg : "数据库未就绪，无法按 document_id 读取文书", err, err_cap);
        }
        if (drc == -2) {
            cJSON_Delete(root);
            return dc_err_json("DB_ERROR", dmsg[0] ? dmsg : "读取 documents 表失败", err, err_cap);
        }
        if (drc == 0) {
            char m[300];
            snprintf(m, sizeof(m), "文书不存在：未在 documents 表中找到 document_id %s", doc_id);
            cJSON_Delete(root);
            return dc_err_json("NOT_FOUND", m, err, err_cap);
        }
        if (dc_has_nonws(req_text) && doc_content && dc_has_nonws(doc_content)) both_inputs = 1;
        if (!case_in[0] && doc_case[0]) snprintf(case_in, sizeof(case_in), "%s", doc_case);
    }

    /* 4) 确定正文 */
    if (dc_has_nonws(req_text)) {
        text = req_text;
    } else if (doc_content && dc_has_nonws(doc_content)) {
        text = doc_content;
    } else {
        free(doc_content);
        cJSON_Delete(root);
        return dc_err_json("NO_INPUT", "document_id 对应文书正文为空，无文本可校验", err, err_cap);
    }
    tlen = strlen(text);
    if (tlen > DC_TEXT_LIMIT) {
        dc_copy_utf8_raw(clipped_text, sizeof(clipped_text), text, DC_TEXT_LIMIT);
        text = clipped_text;
        tlen = strlen(text);
        text_truncated = 1;
    }
    if (both_inputs)
        dc_add_warn(W, &warn_n, "同时提供 text 与 document_id：正文以 text 为准，document_id 仅用于标题/文种回退");
    if (text_truncated)
        dc_add_warn(W, &warn_n, "文书正文超过 20000 字节，已按 UTF-8 边界截断为 20000 字节，超出部分未参与校验");

    /* 5) 文种 */
    if (doc_type_req[0]) {
        dc_norm_doc_type(doc_type_req, doc_type, (int)sizeof(doc_type), &dt_changed);
        if (dt_changed) {
            char w[DC_WARN_CAP];
            snprintf(w, sizeof(w), "doc_type“%s”不在标准文种列表，已按“%s”校验（通用/近似文种规则）",
                     doc_type_req, doc_type);
            dc_add_warn(W, &warn_n, w);
        }
    } else if (doc_type_db[0]) {
        dc_norm_doc_type(doc_type_db, doc_type, (int)sizeof(doc_type), &dt_changed);
        if (dt_changed) {
            char w[DC_WARN_CAP];
            snprintf(w, sizeof(w), "库内文书类型“%s”不在标准文种列表，已按“其他”通用文书要素校验", doc_type_db);
            dc_add_warn(W, &warn_n, w);
        }
    } else {
        snprintf(doc_type, sizeof(doc_type), "%s", "其他");
    }

    /* 6) case_id 解析与校验（只读） */
    if (case_in[0]) {
        int found = 0;
        if (!g_db) {
            snprintf(real_case, sizeof(real_case), "%s", case_in);
            dc_add_warn(W, &warn_n, "数据库未就绪，未校验 case_id（按原值回显）");
        } else {
            sqlite3_stmt* st = NULL;
            int has_cases = 0;
            DbLock();
            has_cases = dc_table_exists_locked("cases");
            if (has_cases &&
                S.prepare_v2(g_db, "SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, case_in, -1, SQLITE_TRANSIENT);
                S.bind_text(st, 2, case_in, -1, SQLITE_TRANSIENT);
                if (S.step(st) == SQLITE_ROW) {
                    dc_trim_copy(real_case, sizeof(real_case), dc_txt_col(st, 0), 120);
                    found = real_case[0] ? 1 : 0;
                }
                S.finalize(st);
            }
            DbUnlock();
            if (!has_cases) {
                snprintf(real_case, sizeof(real_case), "%s", case_in);
                dc_add_warn(W, &warn_n, "数据库缺少 cases 表，未校验 case_id（按原值回显）");
            } else if (!found) {
                if (explicit_case) {
                    char m[300];
                    snprintf(m, sizeof(m), "案件不存在：未在案件库中找到 case_id/案号 %s", case_in);
                    free(doc_content);
                    cJSON_Delete(root);
                    return dc_err_json("CASE_NOT_FOUND", m, err, err_cap);
                }
                /* case_id 来自 document 记录：不因库内缺失而失败，保留原值并提示 */
                snprintf(real_case, sizeof(real_case), "%s", case_in);
                dc_add_warn(W, &warn_n, "文书记录的 case_id 未在 cases 表中找到，按原值回显");
            }
        }
    }

    /* 7) 确定性校验 */
    dc_scan_dates(text, tlen, &L, &date_total, &date_valid, &date_invalid, &date_mixed,
                  mixed_quote, sizeof(mixed_quote));
    has_time = dc_has_time_hm(text);
    dc_check_elements(text, tlen, doc_type, date_total, date_valid, has_time, &C, &L);

    /* 日期格式 check */
    if (date_total == 0) {
        dc_add_check(&C, "日期格式", -1, "未识别到日期（支持 YYYY-MM-DD、YYYY年M月D日、YYYY/M/D、YYYY.M.D），请人工核实日期是否缺失");
    } else if (date_invalid > 0) {
        char d[340];
        snprintf(d, sizeof(d), "共识别 %d 个日期，其中 %d 个疑似非法（见问题列表）", date_total, date_invalid);
        dc_add_check(&C, "日期格式", 0, d);
    } else if (date_mixed) {
        char d[340];
        snprintf(d, sizeof(d), "共识别 %d 个有效日期，但存在多种书写格式混用", date_total);
        dc_add_check(&C, "日期格式", 0, d);
    } else {
        char d[340];
        snprintf(d, sizeof(d), "共识别 %d 个日期，格式一致且为有效日历日期", date_total);
        dc_add_check(&C, "日期格式", 1, d);
    }

    /* 格式/统计 */
    dc_scan_format(text, tlen, &L, &chars, &paras, &sents, &fmt_issues);
    /* 占位符 */
    {
        int before = L.n;
        dc_scan_placeholders(text, tlen, &L);
        ph_issues = L.n - before;
    }
    /* 用语确定性 */
    dc_scan_wording(text, tlen, doc_type, &L, &word_issues);

    /* 汇总 checks：占位符 / 文本格式 / 用语规范 */
    {
        char d[340];
        if (ph_issues == 0) {
            dc_add_check(&C, "占位符", 1, "未发现占位符（待补充/待填/XXX/____/TODO/××/{{）或待核实/待确认标记");
        } else {
            snprintf(d, sizeof(d), "发现 %d 处占位符或待确认标记（见问题列表）", ph_issues);
            dc_add_check(&C, "占位符", 0, d);
        }
        if (fmt_issues == 0) {
            dc_add_check(&C, "文本格式", 1, "未发现连续空行、制表符、重复标点、过长段落/句子、半角标点混用等问题");
        } else {
            snprintf(d, sizeof(d), "发现 %d 项版面/格式问题（见问题列表）", fmt_issues);
            dc_add_check(&C, "文本格式", 0, d);
        }
        if (word_issues == 0) {
            dc_add_check(&C, "用语规范", 1, "未发现口语化/不确定表述或金额单位混用");
        } else {
            snprintf(d, sizeof(d), "发现 %d 项用语/单位问题（见问题列表）", word_issues);
            dc_add_check(&C, "用语规范", 0, d);
        }
    }

    /* 8) 大模型审核（增强项，失败透明） */
    if (!use_ai) {
        ai_error[0] = '\0';
    } else {
        dc_run_ai(real_case, doc_type, doc_title, text, tlen, &L, chars, paras, sents,
                  &ai_enhanced, ai_error, sizeof(ai_error),
                  llm_summary, sizeof(llm_summary), llm_overall, sizeof(llm_overall));
    }

    /* 9) 统计与 overall */
    for (i = 0; i < L.n; i++) {
        if (!strcmp(L.arr[i].severity, DC_SEV_HIGH)) sh++;
        else if (!strcmp(L.arr[i].severity, DC_SEV_MEDIUM)) sm++;
        else sl++;
    }
    {
        int all_ok = (L.n == 0) ? 1 : 0;
        for (i = 0; i < C.n; i++) {
            if (C.arr[i].ok != 1) all_ok = 0;
        }
        if (all_ok) snprintf(overall, sizeof(overall), "%s", "pass");
        else snprintf(overall, sizeof(overall), "%s", "needs_revision");
        if (all_ok && ai_enhanced && llm_overall[0] && strcmp(llm_overall, "pass") != 0) {
            snprintf(overall, sizeof(overall), "%s", "needs_revision");
        }
    }

    /* 10) 确定性 summary */
    {
        char t[400];
        snprintf(summary, sizeof(summary),
                 "共发现 %d 项问题（high %d、medium %d、low %d），结论：%s。",
                 L.n, sh, sm, sl, overall);
        snprintf(t, sizeof(t), "文种：%s；正文 %d 字、%d 段、%d 句；", doc_type, chars, paras, sents);
        dc_sappend(summary, sizeof(summary), t);
        if (!use_ai) {
            dc_sappend(summary, sizeof(summary), "未启用大模型审核（options.use_ai=false）；");
        } else if (ai_enhanced) {
            dc_sappend(summary, sizeof(summary), "已附大模型审核建议；");
        } else {
            dc_sappend(summary, sizeof(summary), "大模型审核未增强（见 ai_error）；");
        }
        dc_sappend(summary, sizeof(summary),
                   "本结果仅为文书合规辅助校验提示，不构成法律意见；具体条文请人工核对，须由办案人员人工复核。");
    }

    /* 11) 组装输出 */
    {
        cJSON* out = cJSON_CreateObject();
        cJSON* iarr = cJSON_CreateArray();
        cJSON* carr = cJSON_CreateArray();
        cJSON* warr = cJSON_CreateArray();
        cJSON* stats = cJSON_CreateObject();
        if (!out || !iarr || !carr || !warr || !stats) {
            if (out) cJSON_Delete(out);
            if (iarr) cJSON_Delete(iarr);
            if (carr) cJSON_Delete(carr);
            if (warr) cJSON_Delete(warr);
            if (stats) cJSON_Delete(stats);
            free(doc_content);
            dc_list_free(&L);
            cJSON_Delete(root);
            return dc_err_json("BAD_REQUEST", "内存不足，无法构建校验结果", err, err_cap);
        }
        for (i = 0; i < L.n; i++) {
            cJSON* o = cJSON_CreateObject();
            char idbuf[16];
            if (!o) continue;
            snprintf(idbuf, sizeof(idbuf), "i%d", i + 1);
            cJSON_AddStringToObject(o, "id", idbuf);
            cJSON_AddStringToObject(o, "category", L.arr[i].category);
            cJSON_AddStringToObject(o, "severity", L.arr[i].severity);
            cJSON_AddStringToObject(o, "message", L.arr[i].message);
            cJSON_AddStringToObject(o, "quote", L.arr[i].quote);
            cJSON_AddStringToObject(o, "suggestion", L.arr[i].suggestion);
            cJSON_AddStringToObject(o, "rule", L.arr[i].rule);
            cJSON_AddStringToObject(o, "source", L.arr[i].from_llm ? "llm" : "rule");
            cJSON_AddItemToArray(iarr, o);
        }
        for (i = 0; i < C.n; i++) {
            cJSON* o = cJSON_CreateObject();
            if (!o) continue;
            cJSON_AddStringToObject(o, "item", C.arr[i].item);
            if (C.arr[i].ok < 0) cJSON_AddNullToObject(o, "ok");
            else cJSON_AddBoolToObject(o, "ok", C.arr[i].ok ? 1 : 0);
            cJSON_AddStringToObject(o, "detail", C.arr[i].detail);
            cJSON_AddItemToArray(carr, o);
        }
        for (i = 0; i < warn_n; i++) {
            cJSON_AddItemToArray(warr, cJSON_CreateString(W[i].text));
        }
        cJSON_AddNumberToObject(stats, "high", sh);
        cJSON_AddNumberToObject(stats, "medium", sm);
        cJSON_AddNumberToObject(stats, "low", sl);
        cJSON_AddNumberToObject(stats, "total", L.n);

        cJSON_AddBoolToObject(out, "ok", 1);
        cJSON_AddStringToObject(out, "tool", "doc_check");
        cJSON_AddStringToObject(out, "case_id", real_case);
        cJSON_AddStringToObject(out, "document_id", doc_id);
        cJSON_AddStringToObject(out, "doc_type", doc_type);
        cJSON_AddStringToObject(out, "title", doc_title);
        cJSON_AddNumberToObject(out, "char_count", chars);
        cJSON_AddNumberToObject(out, "paragraph_count", paras);
        cJSON_AddNumberToObject(out, "sentence_count", sents);
        cJSON_AddItemToObject(out, "stats", stats);
        cJSON_AddStringToObject(out, "overall", overall);
        cJSON_AddItemToObject(out, "issues", iarr);
        cJSON_AddItemToObject(out, "checks", carr);
        cJSON_AddStringToObject(out, "summary", summary);
        cJSON_AddBoolToObject(out, "ai_enhanced", ai_enhanced ? 1 : 0);
        cJSON_AddStringToObject(out, "ai_error", ai_error);
        cJSON_AddStringToObject(out, "ai_summary", llm_summary);
        cJSON_AddItemToObject(out, "warnings", warr);
        cJSON_AddBoolToObject(out, "requires_human_review", 1);
        result = cJSON_PrintUnformatted(out);
        cJSON_Delete(out);
    }

    free(doc_content);
    dc_list_free(&L);
    cJSON_Delete(root);
    if (!result) return dc_err_json("BAD_REQUEST", "校验结果序列化失败（内存不足）", err, err_cap);
    return result;
}
