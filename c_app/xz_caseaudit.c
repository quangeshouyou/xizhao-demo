/* xz_caseaudit.c - 犀照「案件终检报告」（只读确定性终检 + 大模型总结/整改建议 + 反幻觉引用）
 * 入口：char* XzCaseAudit(const char* req_json, char* err, int err_cap);
 * 建议 HTTP：POST /casefile/audit -> XzCaseAudit（详见 xz_caseaudit.h）。
 * 兼容：C99 / OHOS clang（无多字节字符常量；不用 Windows-only API；辅助函数全部 static）。 */

#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include "db.h"
#include "cJSON.h"
#include "ai.h"
#include "xz_caseaudit.h"

#define TOOL_NAME          "case_audit"
#define MAX_CAND           240
#define CAND_BYTE_BUDGET   40000
#define CAND_REF_CAP       180
#define CAND_TYPE_CAP      24
#define CAND_TITLE_CAP     130
#define CAND_SNIP_CAP      280
#define MAX_CHECK_REFS     12
#define MODEL_OUT_CAP      (128 * 1024)
#define AI_SUMMARY_CAP     1200
#define AI_TEXT_CAP        360
#define AI_NOTE_CAP        300
#define MAX_AI_RISKS       6
#define MAX_AI_RECS        8
#define MAX_AI_NOTES       6
#define MAX_AI_REFS        6

typedef struct {
    char id[128];
    char case_no[128];
    char title[320];
    char type[96];
    char status[96];
    char severity[96];
    char owner[96];
    char occurred_at[64];
    char created_at[64];
    char summary[1400];
} CaseInfo;

typedef struct {
    char ref_id[CAND_REF_CAP];
    char type[CAND_TYPE_CAP];
    char title[CAND_TITLE_CAP];
    char snippet[CAND_SNIP_CAP];
} Cand;

typedef struct {
    Cand items[MAX_CAND];
    int n;
    int used;
    int overflow;
} Pool;

typedef struct {
    const CaseInfo* ci;
    Pool* pool;
    cJSON* missing;
    cJSON* warnings;
    long long now_epoch;
    int now_y, now_m, now_d, now_hh, now_mi, now_ss;
} AuditCtx;

typedef struct {
    char* p;
    size_t n;
    size_t cap;
    int oom;
} StrBuf;

typedef struct {
    char summary[1600];
    cJSON* risks;
    cJSON* recs;
    cJSON* notes;
    cJSON* cits;
    int dropped;
    int bad_refs;
} AiOut;

/* ================= 基础工具 ================= */
static void set_err(char* err, int err_cap, const char* msg) {
    if (err && err_cap > 0) snprintf(err, (size_t)err_cap, "%s", msg ? msg : "");
}

static char* dup_str(const char* s) {
    size_t n;
    char* p;
    if (!s) s = "";
    n = strlen(s);
    p = (char*)malloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

static char* err_json(const char* code, const char* msg, char* err, int err_cap) {
    cJSON* r;
    char* out;
    set_err(err, err_cap, msg);
    r = cJSON_CreateObject();
    if (!r) return NULL;
    cJSON_AddBoolToObject(r, "ok", 0);
    cJSON_AddStringToObject(r, "tool", TOOL_NAME);
    cJSON_AddStringToObject(r, "code", code ? code : "DB_ERROR");
    cJSON_AddStringToObject(r, "message", msg ? msg : "未知错误");
    out = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return out;
}

static cJSON* obj_get(cJSON* o, const char* k) {
    return (o && cJSON_IsObject(o)) ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
}

static const char* jstr(cJSON* o, const char* k) {
    cJSON* v = obj_get(o, k);
    if (v && cJSON_IsString(v) && v->valuestring) return v->valuestring;
    return "";
}

static const char* jstr_any(cJSON* o, const char* k1, const char* k2, const char* k3) {
    const char* s = jstr(o, k1);
    if (s && s[0]) return s;
    s = jstr(o, k2);
    if (s && s[0]) return s;
    return jstr(o, k3);
}

/* UTF-8 安全截断 + 控制字符清洗：不切坏汉字，非法 UTF-8 序列跳过 */
static void clip_utf8(char* dst, size_t cap, const char* src, size_t max_bytes) {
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

/* 去首尾空白 + UTF-8 截断；返回 1 表示非空 */
static int trim_copy(char* dst, size_t cap, const char* src, size_t max_bytes) {
    char tmp[4096];
    char* p;
    size_t n;
    if (!dst || cap == 0) return 0;
    dst[0] = '\0';
    if (!src) return 0;
    if (max_bytes > sizeof(tmp) - 1) max_bytes = sizeof(tmp) - 1;
    clip_utf8(tmp, sizeof(tmp), src, max_bytes);
    p = tmp;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    n = strlen(p);
    while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t' || p[n - 1] == '\r' || p[n - 1] == '\n')) p[--n] = '\0';
    if (!n) return 0;
    snprintf(dst, cap, "%s", p);
    return 1;
}

static int has_text(const char* s) {
    if (!s) return 0;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    return *s != 0;
}

static const unsigned char* col_text(sqlite3_stmt* st, int idx) {
    const unsigned char* v = S.column_text(st, idx);
    return v ? v : (const unsigned char*)"";
}

static const char* txt_col(sqlite3_stmt* st, int idx) {
    return (const char*)col_text(st, idx);
}

static void app(char* buf, size_t cap, const char* s) {
    size_t n;
    if (!buf || cap == 0 || !s || !s[0]) return;
    n = strlen(buf);
    if (n + 1 >= cap) return;
    snprintf(buf + n, cap - n, "%s", s);
}

static void prefix_copy(char* dst, size_t cap, const char* src, size_t n) {
    size_t len;
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src) return;
    len = strlen(src);
    if (n < len) len = n;
    if (len >= cap) len = cap - 1;
    if (len) memcpy(dst, src, len);
    dst[len] = '\0';
}

static int ascii_lower(int c) {
    return (c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c;
}

/* ASCII 大小写不敏感比较（非 ASCII 字节按原值比较） */
static int ci_eq(const char* a, const char* b) {
    size_t i = 0;
    if (!a || !b) return 0;
    while (a[i] && b[i]) {
        if (ascii_lower((unsigned char)a[i]) != ascii_lower((unsigned char)b[i])) return 0;
        i++;
    }
    return a[i] == 0 && b[i] == 0;
}

static int in_list_ci(const char* s, const char* const* list, int n) {
    int i;
    if (!s) return 0;
    for (i = 0; i < n; i++) {
        if (ci_eq(s, list[i])) return 1;
    }
    return 0;
}

static int status_closed_task(const char* s) {
    static const char* const list[] = { "DONE", "COMPLETED", "CLOSED", "FINISHED", "CANCELLED", "CANCELED" };
    return in_list_ci(s, list, (int)(sizeof(list) / sizeof(list[0])));
}

static int status_resolved_conflict(const char* s) {
    static const char* const list[] = { "RESOLVED", "CLOSED", "DISMISSED", "IGNORED", "REJECTED" };
    return in_list_ci(s, list, (int)(sizeof(list) / sizeof(list[0])));
}

static int status_handled_alert(const char* s) {
    static const char* const list[] = { "RESOLVED", "CLOSED", "DISMISSED", "IGNORED", "ACKED", "HANDLED" };
    return in_list_ci(s, list, (int)(sizeof(list) / sizeof(list[0])));
}

static int status_done_health(const char* s) {
    static const char* const list[] = { "RESOLVED", "IGNORED", "CLOSED" };
    return in_list_ci(s, list, (int)(sizeof(list) / sizeof(list[0])));
}

/* ================= 动态字符串 ================= */
static void sb_init(StrBuf* b) {
    b->p = NULL;
    b->n = 0;
    b->cap = 0;
    b->oom = 0;
}

static void sb_free(StrBuf* b) {
    if (b) { free(b->p); b->p = NULL; b->n = 0; b->cap = 0; b->oom = 0; }
}

static int sb_reserve(StrBuf* b, size_t add) {
    size_t need, ncap;
    char* np;
    if (b->oom) return 0;
    need = b->n + add + 1;
    if (need <= b->cap) return 1;
    ncap = b->cap ? b->cap : 1024;
    while (ncap < need) ncap *= 2;
    np = (char*)realloc(b->p, ncap);
    if (!np) { b->oom = 1; return 0; }
    b->p = np;
    b->cap = ncap;
    return 1;
}

static void sb_addn(StrBuf* b, const char* s, size_t n) {
    if (!s || n == 0) return;
    if (!sb_reserve(b, n)) return;
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = '\0';
}

static void sb_add(StrBuf* b, const char* s) {
    if (!s) return;
    sb_addn(b, s, strlen(s));
}

static void sb_addf(StrBuf* b, const char* fmt, ...) {
    char tmp[4096];
    va_list ap;
    int w;
    if (!fmt || b->oom) return;
    va_start(ap, fmt);
    w = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (w < 0) { b->oom = 1; return; }
    if ((size_t)w >= sizeof(tmp)) {
        tmp[sizeof(tmp) - 1] = '\0';
        w = (int)sizeof(tmp) - 1;
    }
    sb_addn(b, tmp, (size_t)w);
}

/* ================= 候选池 / 引用 / 检查项 ================= */
static int pool_find(const Pool* p, const char* ref) {
    int i;
    if (!p || !ref || !ref[0]) return -1;
    for (i = 0; i < p->n; i++) {
        if (strcmp(p->items[i].ref_id, ref) == 0) return i;
    }
    return -1;
}

/* 返回 1 新增 / 0 重复或无效 / -1 超限（预算或数量） */
static int pool_add(Pool* p, const char* ref, const char* type, const char* title, const char* snippet) {
    char r[CAND_REF_CAP], t[CAND_TYPE_CAP], ti[CAND_TITLE_CAP], sn[CAND_SNIP_CAP];
    int cost;
    if (!p || !ref || !ref[0]) return 0;
    if (p->n >= MAX_CAND) { p->overflow = 1; return -1; }
    if (pool_find(p, ref) >= 0) return 0;
    if (!trim_copy(r, sizeof(r), ref, CAND_REF_CAP - 1)) return 0;
    if (pool_find(p, r) >= 0) return 0;
    clip_utf8(t, sizeof(t), type ? type : "item", CAND_TYPE_CAP - 1);
    clip_utf8(ti, sizeof(ti), title ? title : "", CAND_TITLE_CAP - 1);
    clip_utf8(sn, sizeof(sn), snippet ? snippet : "", CAND_SNIP_CAP - 1);
    if (!ti[0]) snprintf(ti, sizeof(ti), "%s", t[0] ? t : "entry");
    cost = 64 + (int)strlen(r) + (int)strlen(t) + (int)strlen(ti) + (int)strlen(sn);
    if (p->used + cost > CAND_BYTE_BUDGET) { p->overflow = 1; return -1; }
    memset(&p->items[p->n], 0, sizeof(Cand));
    snprintf(p->items[p->n].ref_id, sizeof(p->items[p->n].ref_id), "%s", r);
    snprintf(p->items[p->n].type, sizeof(p->items[p->n].type), "%s", t);
    snprintf(p->items[p->n].title, sizeof(p->items[p->n].title), "%s", ti);
    snprintf(p->items[p->n].snippet, sizeof(p->items[p->n].snippet), "%s", sn);
    p->n++;
    p->used += cost;
    return 1;
}

static void refs_add(cJSON* refs, const char* ref) {
    int i, n;
    if (!refs || !ref || !ref[0]) return;
    n = cJSON_GetArraySize(refs);
    if (n >= MAX_CHECK_REFS) return;
    for (i = 0; i < n; i++) {
        cJSON* it = cJSON_GetArrayItem(refs, i);
        if (it && cJSON_IsString(it) && it->valuestring && strcmp(it->valuestring, ref) == 0) return;
    }
    {
        cJSON* s = cJSON_CreateString(ref);
        if (s) cJSON_AddItemToArray(refs, s);
    }
}

static void array_add_unique(cJSON* arr, const char* s) {
    int i, n;
    if (!arr || !s || !s[0]) return;
    n = cJSON_GetArraySize(arr);
    for (i = 0; i < n; i++) {
        cJSON* it = cJSON_GetArrayItem(arr, i);
        if (it && cJSON_IsString(it) && it->valuestring && strcmp(it->valuestring, s) == 0) return;
    }
    {
        cJSON* v = cJSON_CreateString(s);
        if (v) cJSON_AddItemToArray(arr, v);
    }
}

static void note_warning(cJSON* warnings, const char* s) {
    array_add_unique(warnings, s);
}

static void mark_missing(cJSON* missing, cJSON* warnings, const char* table, const char* dim) {
    char w[320];
    array_add_unique(missing, table);
    snprintf(w, sizeof(w), "缺少数据表 %s：%s相关核查已跳过（status=unknown）。", table, dim ? dim : "");
    note_warning(warnings, w);
}

static cJSON* section_new(const char* dim) {
    cJSON* s = cJSON_CreateObject();
    cJSON* checks = cJSON_CreateArray();
    if (!s) { if (checks) cJSON_Delete(checks); return NULL; }
    if (!checks) { cJSON_Delete(s); return NULL; }
    cJSON_AddStringToObject(s, "dimension", dim ? dim : "");
    cJSON_AddStringToObject(s, "status", "ok");
    cJSON_AddStringToObject(s, "summary", "");
    cJSON_AddItemToObject(s, "checks", checks);
    return s;
}

static void add_check(cJSON* sec, const char* item, const char* status, const char* detail, cJSON* refs) {
    cJSON* checks;
    cJSON* c;
    char dbuf[1024];
    if (!sec) { if (refs) cJSON_Delete(refs); return; }
    checks = obj_get(sec, "checks");
    if (!checks) { if (refs) cJSON_Delete(refs); return; }
    if (!refs) refs = cJSON_CreateArray();
    c = cJSON_CreateObject();
    if (!c) { if (refs) cJSON_Delete(refs); return; }
    clip_utf8(dbuf, sizeof(dbuf), detail ? detail : "", 900);
    cJSON_AddStringToObject(c, "item", item ? item : "");
    cJSON_AddStringToObject(c, "status", status ? status : "unknown");
    cJSON_AddStringToObject(c, "detail", dbuf);
    cJSON_AddItemToObject(c, "refs", refs);
    cJSON_AddItemToArray(checks, c);
}

static int status_rank(const char* s) {
    if (!s) return 0;
    if (strcmp(s, "fail") == 0) return 3;
    if (strcmp(s, "warn") == 0) return 2;
    if (strcmp(s, "unknown") == 0) return 1;
    return 0;
}

static const char* status_worst_name(int rank) {
    if (rank >= 3) return "fail";
    if (rank == 2) return "warn";
    if (rank == 1) return "unknown";
    return "ok";
}

static void section_finish(cJSON* sec, const char* summary) {
    cJSON* checks;
    int i, n, worst = 0;
    char sbuf[1000];
    if (!sec) return;
    checks = obj_get(sec, "checks");
    n = (checks && cJSON_IsArray(checks)) ? cJSON_GetArraySize(checks) : 0;
    for (i = 0; i < n; i++) {
        cJSON* c = cJSON_GetArrayItem(checks, i);
        int r = status_rank(jstr(c, "status"));
        if (r > worst) worst = r;
    }
    cJSON_ReplaceItemInObjectCaseSensitive(sec, "status", cJSON_CreateString(status_worst_name(worst)));
    clip_utf8(sbuf, sizeof(sbuf), summary ? summary : "", 900);
    cJSON_ReplaceItemInObjectCaseSensitive(sec, "summary", cJSON_CreateString(sbuf));
}

static cJSON* compute_stats(cJSON* sections) {
    cJSON* st;
    int i, j, ok = 0, warn = 0, fail = 0, unknown = 0, total = 0, score = 0;
    int ns = (sections && cJSON_IsArray(sections)) ? cJSON_GetArraySize(sections) : 0;
    for (i = 0; i < ns; i++) {
        cJSON* sec = cJSON_GetArrayItem(sections, i);
        cJSON* checks = obj_get(sec, "checks");
        int nc = (checks && cJSON_IsArray(checks)) ? cJSON_GetArraySize(checks) : 0;
        for (j = 0; j < nc; j++) {
            const char* s = jstr(cJSON_GetArrayItem(checks, j), "status");
            total++;
            if (strcmp(s, "ok") == 0) ok++;
            else if (strcmp(s, "warn") == 0) warn++;
            else if (strcmp(s, "fail") == 0) fail++;
            else unknown++;
        }
    }
    if (total > 0) score = (int)((100.0 * (double)ok / (double)total) + 0.5);
    st = cJSON_CreateObject();
    if (!st) return NULL;
    cJSON_AddNumberToObject(st, "ok", ok);
    cJSON_AddNumberToObject(st, "warn", warn);
    cJSON_AddNumberToObject(st, "fail", fail);
    cJSON_AddNumberToObject(st, "unknown", unknown);
    cJSON_AddNumberToObject(st, "total", total);
    cJSON_AddNumberToObject(st, "score", score);
    return st;
}

/* ================= SQLite 只读辅助 ================= */
static int table_exists_locked(const char* name) {
    sqlite3_stmt* st = NULL;
    int found = 0;
    if (!g_db || !name) return 0;
    if (S.prepare_v2(g_db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) found = 1;
        S.finalize(st);
    }
    return found;
}

static int col_exists_locked(const char* table, const char* col) {
    char sql[128];
    sqlite3_stmt* st = NULL;
    int found = 0;
    if (!g_db || !table || !col) return 0;
    snprintf(sql, sizeof(sql), "PRAGMA table_info(%s)", table);
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        while (S.step(st) == SQLITE_ROW) {
            const char* nm = txt_col(st, 1);
            if (nm && strcmp(nm, col) == 0) { found = 1; break; }
        }
        S.finalize(st);
    }
    return found;
}

static void query_warning(cJSON* warnings, const char* table, const char* what) {
    char w[320];
    snprintf(w, sizeof(w), "读取 %s 表失败：%s；相关检查按 unknown 处理。", table, what ? what : "查询准备失败");
    note_warning(warnings, w);
}

/* ================= 日期时间（不依赖时区/平台扩展） ================= */
static long long days_from_civil(int y, int m, int d) {
    long long yy = (long long)y - (m <= 2 ? 1 : 0);
    long long era = (yy >= 0 ? yy : yy - 399) / 400;
    unsigned yoe = (unsigned)(yy - era * 400);
    unsigned doy = (unsigned)((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (long long)doe - 719468;
}

static int days_in_month(int y, int m) {
    static const int dm[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (m < 1 || m > 12) return 0;
    if (m == 2) {
        int leap = ((y % 4 == 0 && y % 100 != 0) || (y % 400 == 0)) ? 1 : 0;
        return 28 + leap;
    }
    return dm[m - 1];
}

/* 接受 YYYY-MM-DD[ T]HH:MM[:SS]（兼容 / 分隔与 T/t） */
static int parse_datetime_epoch(const char* raw, long long* out) {
    char b[96];
    int y = 0, m = 0, d = 0, hh = 0, mi = 0, ss = 0, n, i;
    if (!out) return 0;
    *out = 0;
    if (!trim_copy(b, sizeof(b), raw, 80)) return 0;
    for (i = 0; b[i]; i++) {
        if (b[i] == 'T' || b[i] == 't') b[i] = ' ';
        else if (b[i] == '/') b[i] = '-';
    }
    n = sscanf(b, "%d-%d-%d %d:%d:%d", &y, &m, &d, &hh, &mi, &ss);
    if (n != 3 && n != 5 && n != 6) return 0;
    if (n == 3) { hh = 0; mi = 0; ss = 0; }
    else if (n == 5) { ss = 0; }
    if (y < 1900 || y > 2200 || m < 1 || m > 12) return 0;
    if (d < 1 || d > days_in_month(y, m)) return 0;
    if (hh < 0 || hh > 23 || mi < 0 || mi > 59 || ss < 0 || ss > 59) return 0;
    *out = days_from_civil(y, m, d) * 86400LL + (long long)hh * 3600LL + (long long)mi * 60LL + ss;
    return 1;
}

static void time_fill(AuditCtx* ctx) {
    time_t t = time(NULL);
    struct tm tmv;
    struct tm* lt = localtime(&t);
    if (lt) tmv = *lt;
    else { memset(&tmv, 0, sizeof(tmv)); tmv.tm_mday = 1; tmv.tm_year = 70; }
    ctx->now_y = tmv.tm_year + 1900;
    ctx->now_m = tmv.tm_mon + 1;
    ctx->now_d = tmv.tm_mday;
    ctx->now_hh = tmv.tm_hour;
    ctx->now_mi = tmv.tm_min;
    ctx->now_ss = tmv.tm_sec;
    ctx->now_epoch = days_from_civil(ctx->now_y, ctx->now_m, ctx->now_d) * 86400LL +
                     (long long)ctx->now_hh * 3600LL + (long long)ctx->now_mi * 60LL + ctx->now_ss;
}

/* ================= 1) 证据完整性 ================= */
static cJSON* scan_evidence(AuditCtx* ctx) {
    cJSON* sec = section_new("证据完整性");
    cJSON* hash_refs = cJSON_CreateArray();
    cJSON* src_refs = cJSON_CreateArray();
    cJSON* desc_refs = cJSON_CreateArray();
    cJSON* time_refs = cJSON_CreateArray();
    cJSON* unsealed_refs = cJSON_CreateArray();
    sqlite3_stmt* q = NULL;
    int total = 0, sealed = 0, missing_hash = 0, missing_src = 0, missing_desc = 0;
    int missing_time = 0, unsealed = 0;
    char detail[800], sumb[900];

    if (!table_exists_locked("evidence")) {
        mark_missing(ctx->missing, ctx->warnings, "evidence", "证据完整性");
        add_check(sec, "证据表", "unknown", "缺少 evidence 表，未执行证据完整性检查。", NULL);
        section_finish(sec, "缺少 evidence 表，证据完整性未核查。");
        cJSON_Delete(hash_refs); cJSON_Delete(src_refs); cJSON_Delete(desc_refs);
        cJSON_Delete(time_refs); cJSON_Delete(unsealed_refs);
        return sec;
    }
    if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(code,''), COALESCE(type,''), COALESCE(status,''), COALESCE(source,''), "
            "COALESCE(hash,''), COALESCE(description,''), COALESCE(collected_at,'') "
            "FROM evidence WHERE case_id=? ORDER BY COALESCE(collected_at,''), id",
            -1, &q, NULL) != SQLITE_OK) {
        query_warning(ctx->warnings, "evidence", "证据查询准备失败");
        add_check(sec, "证据表", "unknown", "evidence 查询失败，未执行证据完整性检查。", NULL);
        section_finish(sec, "evidence 查询失败，证据完整性未核查。");
        cJSON_Delete(hash_refs); cJSON_Delete(src_refs); cJSON_Delete(desc_refs);
        cJSON_Delete(time_refs); cJSON_Delete(unsealed_refs);
        return sec;
    }
    S.bind_text(q, 1, ctx->ci->id, -1, SQLITE_TRANSIENT);
    while (S.step(q) == SQLITE_ROW) {
        char eid[160], code[160], typ[120], status[80], source[220], hash[160], desc[360], at[80];
        char ref[200], tbuf[260], snip[900];
        int is_sealed;
        clip_utf8(eid, sizeof(eid), txt_col(q, 0), 150);
        clip_utf8(code, sizeof(code), txt_col(q, 1), 150);
        clip_utf8(typ, sizeof(typ), txt_col(q, 2), 110);
        trim_copy(status, sizeof(status), txt_col(q, 3), 70);
        trim_copy(source, sizeof(source), txt_col(q, 4), 200);
        trim_copy(hash, sizeof(hash), txt_col(q, 5), 140);
        clip_utf8(desc, sizeof(desc), txt_col(q, 6), 320);
        trim_copy(at, sizeof(at), txt_col(q, 7), 70);
        total++;
        is_sealed = ci_eq(status, "SEALED") || strcmp(status, "封存") == 0 || strcmp(status, "已封存") == 0;
        if (is_sealed) sealed++; else unsealed++;
        if (!eid[0]) eid[0] = '\0';
        snprintf(ref, sizeof(ref), "evidence:%s", eid);
        if (!has_text(hash)) { missing_hash++; refs_add(hash_refs, ref); }
        if (!has_text(source)) { missing_src++; refs_add(src_refs, ref); }
        if (!has_text(desc)) { missing_desc++; refs_add(desc_refs, ref); }
        if (!has_text(at)) { missing_time++; refs_add(time_refs, ref); }
        if (!is_sealed) refs_add(unsealed_refs, ref);

        if (code[0] && typ[0]) snprintf(tbuf, sizeof(tbuf), "%s · %s", code, typ);
        else if (code[0]) snprintf(tbuf, sizeof(tbuf), "%s", code);
        else if (typ[0]) snprintf(tbuf, sizeof(tbuf), "%s证据", typ);
        else snprintf(tbuf, sizeof(tbuf), "证据");
        snip[0] = '\0';
        if (code[0]) { app(snip, sizeof(snip), "编号 "); app(snip, sizeof(snip), code); app(snip, sizeof(snip), "；"); }
        if (typ[0]) { app(snip, sizeof(snip), "类型 "); app(snip, sizeof(snip), typ); app(snip, sizeof(snip), "；"); }
        if (status[0]) { app(snip, sizeof(snip), "状态 "); app(snip, sizeof(snip), status); app(snip, sizeof(snip), "；"); }
        if (source[0]) { app(snip, sizeof(snip), "来源 "); app(snip, sizeof(snip), source); app(snip, sizeof(snip), "；"); }
        if (at[0]) { app(snip, sizeof(snip), "采集时间 "); app(snip, sizeof(snip), at); app(snip, sizeof(snip), "；"); }
        if (desc[0]) { app(snip, sizeof(snip), "描述 "); app(snip, sizeof(snip), desc); }
        pool_add(ctx->pool, ref, "evidence", tbuf, snip);
    }
    S.finalize(q);

    if (total == 0) {
        add_check(sec, "证据数量", "fail", "evidence 表中无本案证据记录（证据数=0）。", NULL);
        snprintf(sumb, sizeof(sumb), "evidence 表无本案证据记录。");
    } else {
        snprintf(detail, sizeof(detail), "共 %d 条证据，已封存 %d 条（status=SEALED 或 封存/已封存）。", total, sealed);
        add_check(sec, "证据数量", "ok", detail, NULL);

        if (missing_hash == 0) snprintf(detail, sizeof(detail), "全部 %d 条证据均已登记 hash 值。", total);
        else snprintf(detail, sizeof(detail), "%d/%d 条证据缺少 hash 值（evidence.hash 为空），证据完整性存在硬缺口。", missing_hash, total);
        add_check(sec, "证据哈希", missing_hash ? "fail" : "ok", detail, missing_hash ? hash_refs : NULL);
        if (missing_hash) hash_refs = NULL;

        if (missing_src == 0) snprintf(detail, sizeof(detail), "全部 %d 条证据均已登记来源。", total);
        else snprintf(detail, sizeof(detail), "%d/%d 条证据缺少来源（evidence.source 为空）。", missing_src, total);
        add_check(sec, "证据来源", missing_src ? "warn" : "ok", detail, missing_src ? src_refs : NULL);
        if (missing_src) src_refs = NULL;

        if (missing_desc == 0) snprintf(detail, sizeof(detail), "全部 %d 条证据均有描述。", total);
        else snprintf(detail, sizeof(detail), "%d/%d 条证据缺少描述（evidence.description 为空）。", missing_desc, total);
        add_check(sec, "证据描述", missing_desc ? "warn" : "ok", detail, missing_desc ? desc_refs : NULL);
        if (missing_desc) desc_refs = NULL;

        if (missing_time == 0) snprintf(detail, sizeof(detail), "全部 %d 条证据均有采集时间。", total);
        else snprintf(detail, sizeof(detail), "%d/%d 条证据缺少采集时间（evidence.collected_at 为空）。", missing_time, total);
        add_check(sec, "采集时间", missing_time ? "warn" : "ok", detail, missing_time ? time_refs : NULL);
        if (missing_time) time_refs = NULL;

        if (unsealed == 0) snprintf(detail, sizeof(detail), "全部 %d 条证据状态均为 SEALED（已封存）。", total);
        else snprintf(detail, sizeof(detail), "%d/%d 条证据尚未封存（status 非 SEALED）。", unsealed, total);
        add_check(sec, "封存状态", unsealed ? "warn" : "ok", detail, unsealed ? unsealed_refs : NULL);
        if (unsealed) unsealed_refs = NULL;

        snprintf(sumb, sizeof(sumb),
                 "共 %d 条证据，已封存 %d 条；缺失 hash %d、来源 %d、描述 %d、采集时间 %d；未封存 %d 条。",
                 total, sealed, missing_hash, missing_src, missing_desc, missing_time, unsealed);
    }
    section_finish(sec, sumb);
    if (hash_refs) cJSON_Delete(hash_refs);
    if (src_refs) cJSON_Delete(src_refs);
    if (desc_refs) cJSON_Delete(desc_refs);
    if (time_refs) cJSON_Delete(time_refs);
    if (unsealed_refs) cJSON_Delete(unsealed_refs);
    return sec;
}

/* ================= 2) 证据保管链 ================= */
static cJSON* scan_custody(AuditCtx* ctx) {
    cJSON* sec = section_new("证据保管链");
    cJSON* missing_refs = cJSON_CreateArray();
    cJSON* fail_refs = cJSON_CreateArray();
    sqlite3_stmt* outer = NULL;
    int ev_total = 0, with_custody = 0, no_custody = 0;
    int chain_rows = 0, fail_rows = 0;
    int inner_fail = 0;
    char first_fail[720], detail[800], sumb[900];

    first_fail[0] = '\0';
    {
        int has_ev = table_exists_locked("evidence");
        int has_cust = table_exists_locked("evidence_custody");
        if (!has_cust) mark_missing(ctx->missing, ctx->warnings, "evidence_custody", "证据保管链");
        if (!has_ev) {
            add_check(sec, "保管链核查", "unknown", "缺少 evidence 表，无法核查证据保管链。", NULL);
            section_finish(sec, "缺少 evidence 表，证据保管链未核查。");
            cJSON_Delete(missing_refs); cJSON_Delete(fail_refs);
            return sec;
        }
        if (!has_cust) {
            add_check(sec, "保管链表", "unknown", "缺少 evidence_custody 表，未核查保管记录与哈希链。", NULL);
            section_finish(sec, "缺少 evidence_custody 表，证据保管链未核查。");
            cJSON_Delete(missing_refs); cJSON_Delete(fail_refs);
            return sec;
        }
    }
    if (S.prepare_v2(g_db, "SELECT id, COALESCE(code,'') FROM evidence WHERE case_id=? ORDER BY COALESCE(collected_at,''), id",
                     -1, &outer, NULL) != SQLITE_OK) {
        query_warning(ctx->warnings, "evidence", "证据列表查询准备失败");
        add_check(sec, "保管链核查", "unknown", "evidence 查询失败，未核查保管链。", NULL);
        section_finish(sec, "evidence 查询失败，证据保管链未核查。");
        cJSON_Delete(missing_refs); cJSON_Delete(fail_refs);
        return sec;
    }
    S.bind_text(outer, 1, ctx->ci->id, -1, SQLITE_TRANSIENT);
    while (S.step(outer) == SQLITE_ROW) {
        char eid[160], code[160], evref[200];
        sqlite3_stmt* q = NULL;
        char prev[256];
        int row_count = 0;
        clip_utf8(eid, sizeof(eid), txt_col(outer, 0), 150);
        clip_utf8(code, sizeof(code), txt_col(outer, 1), 150);
        snprintf(evref, sizeof(evref), "evidence:%s", eid);
        ev_total++;
        prev[0] = '\0';
        snprintf(prev, sizeof(prev), "GENESIS");
        if (S.prepare_v2(g_db,
                "SELECT id, COALESCE(action,''), COALESCE(from_party,''), COALESCE(to_party,''), "
                "COALESCE(at,''), COALESCE(hash,''), COALESCE(prev_hash,'') "
                "FROM evidence_custody WHERE evidence_id=? ORDER BY rowid",
                -1, &q, NULL) != SQLITE_OK) {
            inner_fail = 1;
            query_warning(ctx->warnings, "evidence_custody", "保管记录查询准备失败");
            break;
        }
        S.bind_text(q, 1, eid, -1, SQLITE_TRANSIENT);
        while (S.step(q) == SQLITE_ROW) {
            const char* cid_raw = txt_col(q, 0);
            const char* act_raw = txt_col(q, 1);
            const char* from_raw = txt_col(q, 2);
            const char* to_raw = txt_col(q, 3);
            const char* at_raw = txt_col(q, 4);
            const char* ch_raw = txt_col(q, 5);
            const char* ph_raw = txt_col(q, 6);
            char cid[160], actb[120], fromb[120], tob[120], atb[72], chb[256], phb[256];
            char canon[4096], calc[65], custref[200], tbuf[260], snip[900];
            int row_ok, ncanon;
            clip_utf8(cid, sizeof(cid), cid_raw, 150);
            clip_utf8(actb, sizeof(actb), act_raw, 100);
            clip_utf8(fromb, sizeof(fromb), from_raw, 100);
            clip_utf8(tob, sizeof(tob), to_raw, 100);
            clip_utf8(atb, sizeof(atb), at_raw, 64);
            clip_utf8(chb, sizeof(chb), ch_raw, 250);
            clip_utf8(phb, sizeof(phb), ph_raw, 250);
            ncanon = snprintf(canon, sizeof(canon), "%s|%s|%s|%s|%s|%s",
                              prev, eid, act_raw, from_raw, to_raw, at_raw);
            row_ok = 0;
            calc[0] = '\0';
            if (ncanon > 0 && (size_t)ncanon < sizeof(canon)) {
                Sha256Hex(canon, calc);
                row_ok = has_text(chb) && has_text(phb) && ci_eq(phb, prev) && ci_eq(chb, calc);
            }
            chain_rows++;
            if (!row_ok) {
                fail_rows++;
                if (!first_fail[0]) {
                    char phs[20], hs[20], cps[20], pvs[20];
                    prefix_copy(phs, sizeof(phs), phb, 12);
                    prefix_copy(hs, sizeof(hs), chb, 12);
                    prefix_copy(cps, sizeof(cps), calc, 12);
                    prefix_copy(pvs, sizeof(pvs), prev, 12);
                    snprintf(first_fail, sizeof(first_fail),
                             "首次异常：证据 %s 保管记录 %s（%s）存储 prev_hash=%s/hash=%s，重算 hash=%s，期望 prev_hash=%s。",
                             code[0] ? code : eid, cid, actb[0] ? actb : "-", phs, hs, cps, pvs);
                }
                snprintf(custref, sizeof(custref), "custody:%s", cid);
                refs_add(fail_refs, custref);
                refs_add(fail_refs, evref);
            }
            snprintf(custref, sizeof(custref), "custody:%s", cid);
            snprintf(tbuf, sizeof(tbuf), "%s · %s", actb[0] ? actb : "保管记录", code[0] ? code : eid);
            snip[0] = '\0';
            if (code[0]) { app(snip, sizeof(snip), "证据 "); app(snip, sizeof(snip), code); app(snip, sizeof(snip), "；"); }
            if (actb[0]) { app(snip, sizeof(snip), "动作 "); app(snip, sizeof(snip), actb); app(snip, sizeof(snip), "；"); }
            if (fromb[0] || tob[0]) {
                app(snip, sizeof(snip), "移交 ");
                app(snip, sizeof(snip), fromb[0] ? fromb : "-");
                app(snip, sizeof(snip), " -> ");
                app(snip, sizeof(snip), tob[0] ? tob : "-");
                app(snip, sizeof(snip), "；");
            }
            if (atb[0]) { app(snip, sizeof(snip), "时间 "); app(snip, sizeof(snip), atb); app(snip, sizeof(snip), "；"); }
            app(snip, sizeof(snip), row_ok ? "哈希链校验通过；hash " : "哈希链校验异常；hash ");
            if (chb[0]) {
                char hpre[20];
                prefix_copy(hpre, sizeof(hpre), chb, 12);
                app(snip, sizeof(snip), hpre);
            }
            pool_add(ctx->pool, custref, "custody", tbuf, snip);

            if (has_text(chb)) snprintf(prev, sizeof(prev), "%s", chb);
            else prev[0] = '\0';
            row_count++;
        }
        S.finalize(q);
        if (row_count == 0) {
            no_custody++;
            refs_add(missing_refs, evref);
        } else {
            with_custody++;
        }
    }
    S.finalize(outer);

    if (inner_fail) note_warning(ctx->warnings, "保管链扫描中断：部分证据的保管记录未能读取，已读取部分的核验结果仍如实列出。");
    if (ev_total == 0) {
        add_check(sec, "保管记录覆盖", "unknown", "本案无证据记录，无法核查保管记录覆盖。", NULL);
        add_check(sec, "保管链哈希", "unknown", "无证据与保管记录可重算。", NULL);
        snprintf(sumb, sizeof(sumb), "本案无证据记录，保管链未核查。");
    } else {
        if (no_custody == 0) {
            snprintf(detail, sizeof(detail), "全部 %d 条证据均有保管/流转记录（共 %d 条记录）。", ev_total, chain_rows);
            add_check(sec, "保管记录覆盖", "ok", detail, NULL);
        } else if (with_custody == 0) {
            snprintf(detail, sizeof(detail), "%d/%d 条证据均无任何保管/流转记录（evidence_custody 为空）。", no_custody, ev_total);
            add_check(sec, "保管记录覆盖", "fail", detail, missing_refs);
            missing_refs = NULL;
        } else {
            snprintf(detail, sizeof(detail), "%d/%d 条证据无保管/流转记录（其余 %d 条共 %d 条记录）。", no_custody, ev_total, with_custody, chain_rows);
            add_check(sec, "保管记录覆盖", "warn", detail, missing_refs);
            missing_refs = NULL;
        }
        if (chain_rows == 0) {
            add_check(sec, "保管链哈希", "unknown", "无保管记录可供哈希链重算。", NULL);
        } else if (fail_rows > 0) {
            snprintf(detail, sizeof(detail), "共重算 %d 条保管记录，其中 %d 条哈希链异常。%s", chain_rows, fail_rows, first_fail);
            add_check(sec, "保管链哈希", "fail", detail, fail_refs);
            fail_refs = NULL;
        } else {
            snprintf(detail, sizeof(detail),
                     "按 canonical=prev_hash|evidence_id|action|from_party|to_party|at 重算 %d 条保管记录，哈希链全部连续（初始 prev_hash=GENESIS）。",
                     chain_rows);
            add_check(sec, "保管链哈希", "ok", detail, NULL);
        }
        snprintf(sumb, sizeof(sumb),
                 "共 %d 条证据，%d 条有保管记录（%d 条流转），%d 条无记录；哈希链核验 %d 条，异常 %d 条。",
                 ev_total, with_custody, chain_rows, no_custody, chain_rows, fail_rows);
    }
    section_finish(sec, sumb);
    if (missing_refs) cJSON_Delete(missing_refs);
    if (fail_refs) cJSON_Delete(fail_refs);
    return sec;
}

/* ================= 3) 法定期限 ================= */
static cJSON* scan_deadlines(AuditCtx* ctx) {
    cJSON* sec = section_new("法定期限");
    cJSON* overdue_refs = cJSON_CreateArray();
    cJSON* urgent_refs = cJSON_CreateArray();
    cJSON* invalid_refs = cJSON_CreateArray();
    sqlite3_stmt* q = NULL;
    int total = 0, closed = 0, open_total = 0, overdue = 0, urgent = 0, invalid_due = 0;
    char first_overdue[360] = "", first_urgent[360] = "";
    char detail[800], sumb[900];

    if (!table_exists_locked("deadlines")) {
        mark_missing(ctx->missing, ctx->warnings, "deadlines", "法定期限");
        add_check(sec, "期限表", "unknown", "缺少 deadlines 表，未核查法定期限。", NULL);
        section_finish(sec, "缺少 deadlines 表，法定期限未核查。");
        cJSON_Delete(overdue_refs); cJSON_Delete(urgent_refs); cJSON_Delete(invalid_refs);
        return sec;
    }
    if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(node_type,''), COALESCE(due_at,''), COALESCE(status,''), "
            "COALESCE(legal_basis,''), COALESCE(measure_id,'') FROM deadlines WHERE case_id=? "
            "ORDER BY COALESCE(due_at,'') ASC, id",
            -1, &q, NULL) != SQLITE_OK) {
        query_warning(ctx->warnings, "deadlines", "期限查询准备失败");
        add_check(sec, "期限表", "unknown", "deadlines 查询失败，未核查法定期限。", NULL);
        section_finish(sec, "deadlines 查询失败，法定期限未核查。");
        cJSON_Delete(overdue_refs); cJSON_Delete(urgent_refs); cJSON_Delete(invalid_refs);
        return sec;
    }
    S.bind_text(q, 1, ctx->ci->id, -1, SQLITE_TRANSIENT);
    while (S.step(q) == SQLITE_ROW) {
        char did[160], node[180], due[72], status[72], basis[280], mid[140], ref[200], tbuf[240], snip[900];
        int open;
        clip_utf8(did, sizeof(did), txt_col(q, 0), 150);
        clip_utf8(node, sizeof(node), txt_col(q, 1), 160);
        trim_copy(due, sizeof(due), txt_col(q, 2), 64);
        trim_copy(status, sizeof(status), txt_col(q, 3), 64);
        clip_utf8(basis, sizeof(basis), txt_col(q, 4), 260);
        clip_utf8(mid, sizeof(mid), txt_col(q, 5), 120);
        total++;
        open = !status_closed_task(status);
        snprintf(ref, sizeof(ref), "deadline:%s", did);
        if (!open) {
            closed++;
        } else {
            long long due_ep = 0;
            open_total++;
            if (!due[0] || !parse_datetime_epoch(due, &due_ep)) {
                invalid_due++;
                refs_add(invalid_refs, ref);
            } else if (due_ep < ctx->now_epoch) {
                overdue++;
                refs_add(overdue_refs, ref);
                if (!first_overdue[0]) {
                    snprintf(first_overdue, sizeof(first_overdue), "首次逾期：%s 到期 %s（状态 %s）。",
                             node[0] ? node : did, due, status[0] ? status : "-");
                }
            } else if (due_ep - ctx->now_epoch <= 86400LL) {
                urgent++;
                refs_add(urgent_refs, ref);
                if (!first_urgent[0]) {
                    snprintf(first_urgent, sizeof(first_urgent), "最近紧急：%s 到期 %s（状态 %s）。",
                             node[0] ? node : did, due, status[0] ? status : "-");
                }
            }
        }
        snprintf(tbuf, sizeof(tbuf), "%s", node[0] ? node : "期限内节点");
        snip[0] = '\0';
        if (due[0]) { app(snip, sizeof(snip), "到期时间 "); app(snip, sizeof(snip), due); app(snip, sizeof(snip), "；"); }
        if (status[0]) { app(snip, sizeof(snip), "状态 "); app(snip, sizeof(snip), status); app(snip, sizeof(snip), "；"); }
        if (basis[0]) { app(snip, sizeof(snip), "法律依据 "); app(snip, sizeof(snip), basis); app(snip, sizeof(snip), "；"); }
        if (mid[0]) { app(snip, sizeof(snip), "关联措施 "); app(snip, sizeof(snip), mid); }
        pool_add(ctx->pool, ref, "deadline", tbuf, snip);
    }
    S.finalize(q);

    if (total == 0) {
        add_check(sec, "期限登记", "warn", "deadlines 表中无本案期限记录，无法核查期限风险（如尚未登记请人工核对）。", NULL);
        snprintf(sumb, sizeof(sumb), "deadlines 表无本案期限记录。");
    } else {
        snprintf(detail, sizeof(detail), "共 %d 项期限：已完成/关闭 %d 项，未完成 %d 项。", total, closed, open_total);
        add_check(sec, "期限总览", "ok", detail, NULL);

        if (overdue > 0) snprintf(detail, sizeof(detail), "%d/%d 项未完成期限已逾期（当前时间 %04d-%02d-%02d %02d:%02d:%02d）。%s",
                                  overdue, total, ctx->now_y, ctx->now_m, ctx->now_d, ctx->now_hh, ctx->now_mi, ctx->now_ss, first_overdue);
        else snprintf(detail, sizeof(detail), "无未完成且已逾期的期限（共 %d 项，已完成/关闭 %d 项）。", total, closed);
        add_check(sec, "逾期期限", overdue ? "fail" : "ok", detail, overdue ? overdue_refs : NULL);
        if (overdue) overdue_refs = NULL;

        if (urgent > 0) snprintf(detail, sizeof(detail), "%d 项未完成期限将在 24 小时内到期。%s", urgent, first_urgent);
        else snprintf(detail, sizeof(detail), "无 24 小时内到期的未完成期限。");
        add_check(sec, "紧急期限", urgent ? "warn" : "ok", detail, urgent ? urgent_refs : NULL);
        if (urgent) urgent_refs = NULL;

        if (invalid_due > 0) snprintf(detail, sizeof(detail), "%d/%d 项未完成期限的 due_at 为空或无法解析，无法判定是否逾期。", invalid_due, total);
        else snprintf(detail, sizeof(detail), "所有未完成期限的 due_at 均可解析（格式 YYYY-MM-DD[ T]HH:MM[:SS]）。");
        add_check(sec, "期限时间有效性", invalid_due ? "warn" : "ok", detail, invalid_due ? invalid_refs : NULL);
        if (invalid_due) invalid_refs = NULL;

        snprintf(sumb, sizeof(sumb),
                 "共 %d 项期限：已完成/关闭 %d，未完成 %d；逾期 %d，24 小时内到期 %d，时间缺失/不可解析 %d。",
                 total, closed, open_total, overdue, urgent, invalid_due);
    }
    section_finish(sec, sumb);
    if (overdue_refs) cJSON_Delete(overdue_refs);
    if (urgent_refs) cJSON_Delete(urgent_refs);
    if (invalid_refs) cJSON_Delete(invalid_refs);
    return sec;
}

/* ================= 4) 冲突矛盾 ================= */
static cJSON* scan_conflicts(AuditCtx* ctx) {
    cJSON* sec = section_new("冲突矛盾");
    cJSON* kg_refs = cJSON_CreateArray();
    int mem_total = 0, mem_open = 0, kg_total = 0, kg_open = 0;
    char sumb[1000];

    sumb[0] = '\0';
    if (!table_exists_locked("memory_conflicts")) {
        mark_missing(ctx->missing, ctx->warnings, "memory_conflicts", "冲突矛盾");
        add_check(sec, "事实矛盾", "unknown", "缺少 memory_conflicts 表，未核查事实矛盾。", NULL);
        app(sumb, sizeof(sumb), "memory_conflicts 表缺失，未核查。");
    } else {
        sqlite3_stmt* q = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id, COALESCE(key,''), COALESCE(field,''), COALESCE(value_a,''), COALESCE(value_b,''), COALESCE(status,'') "
                "FROM memory_conflicts WHERE case_id=? ORDER BY "
                "CASE WHEN UPPER(COALESCE(status,'open')) IN ('RESOLVED','CLOSED','DISMISSED','IGNORED','REJECTED') THEN 1 ELSE 0 END, "
                "COALESCE(created_at,'') DESC, id",
                -1, &q, NULL) == SQLITE_OK) {
            cJSON* arr = cJSON_CreateArray();
            char detail[600];
            S.bind_text(q, 1, ctx->ci->id, -1, SQLITE_TRANSIENT);
            while (S.step(q) == SQLITE_ROW) {
                char cid[160], key[120], field[120], va[120], vb[120], status[64], ref[200], tbuf[260], snip[900];
                int open;
                clip_utf8(cid, sizeof(cid), txt_col(q, 0), 150);
                clip_utf8(key, sizeof(key), txt_col(q, 1), 100);
                clip_utf8(field, sizeof(field), txt_col(q, 2), 100);
                clip_utf8(va, sizeof(va), txt_col(q, 3), 100);
                clip_utf8(vb, sizeof(vb), txt_col(q, 4), 100);
                trim_copy(status, sizeof(status), txt_col(q, 5), 56);
                mem_total++;
                open = !status_resolved_conflict(status);
                if (open) mem_open++;
                snprintf(ref, sizeof(ref), "conflict:%s", cid);
                if (open) refs_add(arr, ref);
                if (key[0] || field[0]) snprintf(tbuf, sizeof(tbuf), "事实矛盾：%s%s%s", key, (key[0] && field[0]) ? "/" : "", field);
                else snprintf(tbuf, sizeof(tbuf), "事实矛盾");
                snip[0] = '\0';
                if (va[0]) { app(snip, sizeof(snip), "A: "); app(snip, sizeof(snip), va); app(snip, sizeof(snip), "；"); }
                if (vb[0]) { app(snip, sizeof(snip), "B: "); app(snip, sizeof(snip), vb); app(snip, sizeof(snip), "；"); }
                app(snip, sizeof(snip), "状态 ");
                app(snip, sizeof(snip), status[0] ? status : "open");
                pool_add(ctx->pool, ref, "conflict", tbuf, snip);
            }
            S.finalize(q);
            if (mem_total == 0) {
                snprintf(detail, sizeof(detail), "memory_conflicts 无本案记录。");
                add_check(sec, "事实矛盾", "ok", detail, NULL);
                cJSON_Delete(arr);
            } else if (mem_open == 0) {
                snprintf(detail, sizeof(detail), "memory_conflicts 共 %d 条，均已解决。", mem_total);
                add_check(sec, "事实矛盾", "ok", detail, NULL);
                cJSON_Delete(arr);
            } else {
                snprintf(detail, sizeof(detail), "memory_conflicts 共 %d 条，未解决 %d 条。", mem_total, mem_open);
                add_check(sec, "事实矛盾", "warn", detail, arr);
            }
            snprintf(sumb + strlen(sumb), sizeof(sumb) - strlen(sumb), "memory_conflicts：共 %d 条，未解决 %d 条。", mem_total, mem_open);
        } else {
            query_warning(ctx->warnings, "memory_conflicts", "矛盾查询准备失败");
            add_check(sec, "事实矛盾", "unknown", "memory_conflicts 查询失败，未核查。", NULL);
            app(sumb, sizeof(sumb), "memory_conflicts 查询失败，未核查。");
        }
    }

    if (!table_exists_locked("kg_conflicts")) {
        mark_missing(ctx->missing, ctx->warnings, "kg_conflicts", "冲突矛盾");
        add_check(sec, "知识图谱冲突", "unknown", "缺少 kg_conflicts 表，未核查知识图谱冲突。", NULL);
        app(sumb, sizeof(sumb), " kg_conflicts 表缺失，未核查。");
    } else {
        sqlite3_stmt* q = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id, COALESCE(subject,''), COALESCE(predicate,''), COALESCE(old_object,''), COALESCE(new_object,''), COALESCE(status,'') "
                "FROM kg_conflicts WHERE case_id=? ORDER BY "
                "CASE WHEN UPPER(COALESCE(status,'open')) IN ('RESOLVED','CLOSED','DISMISSED','IGNORED','REJECTED') THEN 1 ELSE 0 END, "
                "COALESCE(created_at,'') DESC, id",
                -1, &q, NULL) == SQLITE_OK) {
            S.bind_text(q, 1, ctx->ci->id, -1, SQLITE_TRANSIENT);
            while (S.step(q) == SQLITE_ROW) {
                char kid[160], subj[140], pred[140], oldv[140], newv[140], status[64], ref[200], tbuf[280], snip[900];
                int open;
                clip_utf8(kid, sizeof(kid), txt_col(q, 0), 150);
                clip_utf8(subj, sizeof(subj), txt_col(q, 1), 120);
                clip_utf8(pred, sizeof(pred), txt_col(q, 2), 120);
                clip_utf8(oldv, sizeof(oldv), txt_col(q, 3), 120);
                clip_utf8(newv, sizeof(newv), txt_col(q, 4), 120);
                trim_copy(status, sizeof(status), txt_col(q, 5), 56);
                kg_total++;
                open = !status_resolved_conflict(status);
                if (open) kg_open++;
                snprintf(ref, sizeof(ref), "kgconflict:%s", kid);
                if (open) refs_add(kg_refs, ref);
                snprintf(tbuf, sizeof(tbuf), "知识图谱冲突：%s%s%s", subj, (subj[0] && pred[0]) ? "/" : "", pred);
                snip[0] = '\0';
                if (oldv[0]) { app(snip, sizeof(snip), "旧值 "); app(snip, sizeof(snip), oldv); app(snip, sizeof(snip), "；"); }
                if (newv[0]) { app(snip, sizeof(snip), "新值 "); app(snip, sizeof(snip), newv); app(snip, sizeof(snip), "；"); }
                app(snip, sizeof(snip), "状态 ");
                app(snip, sizeof(snip), status[0] ? status : "open");
                pool_add(ctx->pool, ref, "kg_conflict", tbuf, snip);
            }
            S.finalize(q);
            {
                char detail[600];
                if (kg_total == 0) {
                    snprintf(detail, sizeof(detail), "kg_conflicts 无本案记录。");
                    add_check(sec, "知识图谱冲突", "ok", detail, NULL);
                } else if (kg_open == 0) {
                    snprintf(detail, sizeof(detail), "kg_conflicts 共 %d 条，均已解决。", kg_total);
                    add_check(sec, "知识图谱冲突", "ok", detail, NULL);
                } else {
                    snprintf(detail, sizeof(detail), "kg_conflicts 共 %d 条，未解决 %d 条。", kg_total, kg_open);
                    add_check(sec, "知识图谱冲突", "warn", detail, kg_refs);
                    kg_refs = NULL;
                }
            }
            snprintf(sumb + strlen(sumb), sizeof(sumb) - strlen(sumb), " kg_conflicts：共 %d 条，未解决 %d 条。", kg_total, kg_open);
        } else {
            query_warning(ctx->warnings, "kg_conflicts", "知识图谱冲突查询准备失败");
            add_check(sec, "知识图谱冲突", "unknown", "kg_conflicts 查询失败，未核查。", NULL);
            app(sumb, sizeof(sumb), " kg_conflicts 查询失败，未核查。");
        }
    }
    section_finish(sec, sumb[0] ? sumb : "冲突矛盾检查完成。");
    if (kg_refs) cJSON_Delete(kg_refs);
    return sec;
}

/* ================= 5) 文书 ================= */
static int text_has_either(const char* a, const char* b, const char* needle) {
    if (a && strstr(a, needle)) return 1;
    if (b && strstr(b, needle)) return 1;
    return 0;
}

static int doc_status_known(const char* s) {
    static const char* const list[] = {
        "DRAFT", "SEALED", "SERVED", "APPROVED", "ARCHIVED", "SIGNED", "FINAL",
        "PUBLISHED", "REVOKED", "CANCELLED", "CANCELED", "VOID"
    };
    return in_list_ci(s, list, (int)(sizeof(list) / sizeof(list[0])));
}

static int doc_status_finalized(const char* s) {
    static const char* const list[] = {
        "SEALED", "SERVED", "APPROVED", "ARCHIVED", "SIGNED", "FINAL", "PUBLISHED"
    };
    return in_list_ci(s, list, (int)(sizeof(list) / sizeof(list[0])));
}

static cJSON* scan_documents(AuditCtx* ctx) {
    cJSON* sec = section_new("文书");
    cJSON* draft_refs = cJSON_CreateArray();
    cJSON* abnormal_refs = cJSON_CreateArray();
    cJSON* empty_refs = cJSON_CreateArray();
    cJSON* filing_refs = cJSON_CreateArray();
    cJSON* accept_refs = cJSON_CreateArray();
    cJSON* out_refs = cJSON_CreateArray();
    sqlite3_stmt* q = NULL;
    int total = 0, draft = 0, finalized = 0, abnormal = 0, empty_content = 0;
    int filing_n = 0, filing_finalized = 0, accept_n = 0, accept_finalized = 0;
    int indictment_n = 0, indictment_finalized = 0, nonprosec_n = 0, nonprosec_finalized = 0;
    char detail[800], sumb[1000];

    if (!table_exists_locked("documents")) {
        mark_missing(ctx->missing, ctx->warnings, "documents", "文书");
        add_check(sec, "文书表", "unknown", "缺少 documents 表，未核查文书。", NULL);
        section_finish(sec, "缺少 documents 表，文书未核查。");
        cJSON_Delete(draft_refs); cJSON_Delete(abnormal_refs); cJSON_Delete(empty_refs);
        cJSON_Delete(filing_refs); cJSON_Delete(accept_refs); cJSON_Delete(out_refs);
        return sec;
    }
    if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(type,''), COALESCE(title,''), COALESCE(status,''), COALESCE(content,''), "
            "COALESCE(version,0), COALESCE(seal_hash,''), COALESCE(created_at,'') "
            "FROM documents WHERE case_id=? ORDER BY COALESCE(created_at,''), id",
            -1, &q, NULL) != SQLITE_OK) {
        query_warning(ctx->warnings, "documents", "文书查询准备失败");
        add_check(sec, "文书表", "unknown", "documents 查询失败，未核查文书。", NULL);
        section_finish(sec, "documents 查询失败，文书未核查。");
        cJSON_Delete(draft_refs); cJSON_Delete(abnormal_refs); cJSON_Delete(empty_refs);
        cJSON_Delete(filing_refs); cJSON_Delete(accept_refs); cJSON_Delete(out_refs);
        return sec;
    }
    S.bind_text(q, 1, ctx->ci->id, -1, SQLITE_TRANSIENT);
    while (S.step(q) == SQLITE_ROW) {
        char did[160], typ[160], title[260], status[72], created[64], content_snip[160], ref[200], tbuf[300], snip[900];
        char seal[100];
        const char* content_raw = txt_col(q, 4);
        int known, fin, is_draft, is_filing, is_accept, is_indict, is_nonpros;
        int version = S.column_int(q, 5);
        clip_utf8(did, sizeof(did), txt_col(q, 0), 150);
        clip_utf8(typ, sizeof(typ), txt_col(q, 1), 140);
        clip_utf8(title, sizeof(title), txt_col(q, 2), 240);
        trim_copy(status, sizeof(status), txt_col(q, 3), 64);
        clip_utf8(created, sizeof(created), txt_col(q, 7), 56);
        clip_utf8(seal, sizeof(seal), txt_col(q, 6), 80);
        total++;
        known = doc_status_known(status);
        fin = doc_status_finalized(status);
        is_draft = ci_eq(status, "DRAFT");
        snprintf(ref, sizeof(ref), "document:%s", did);
        if (is_draft) { draft++; refs_add(draft_refs, ref); }
        if (fin) finalized++;
        if (!known) { abnormal++; refs_add(abnormal_refs, ref); }
        if (!has_text(content_raw)) { empty_content++; refs_add(empty_refs, ref); }
        is_filing = text_has_either(typ, title, "立案决定书") || text_has_either(typ, title, "不予立案通知书");
        is_accept = text_has_either(typ, title, "受案");
        is_indict = text_has_either(typ, title, "起诉意见书");
        is_nonpros = text_has_either(typ, title, "不予立案") || text_has_either(typ, title, "不起诉");
        if (is_filing) { filing_n++; refs_add(filing_refs, ref); if (fin) filing_finalized = 1; }
        if (is_accept) { accept_n++; refs_add(accept_refs, ref); if (fin) accept_finalized = 1; }
        if (is_indict) { indictment_n++; refs_add(out_refs, ref); if (fin) indictment_finalized = 1; }
        if (is_nonpros) { nonprosec_n++; refs_add(out_refs, ref); if (fin) nonprosec_finalized = 1; }

        snprintf(tbuf, sizeof(tbuf), "%s", title[0] ? title : (typ[0] ? typ : "文书"));
        content_snip[0] = '\0';
        if (has_text(content_raw)) clip_utf8(content_snip, sizeof(content_snip), content_raw, 120);
        snip[0] = '\0';
        if (typ[0]) { app(snip, sizeof(snip), "类型 "); app(snip, sizeof(snip), typ); app(snip, sizeof(snip), "；"); }
        if (status[0]) { app(snip, sizeof(snip), "状态 "); app(snip, sizeof(snip), status); app(snip, sizeof(snip), "；"); }
        {
            char vb[48];
            snprintf(vb, sizeof(vb), "版本 v%d；", version > 0 ? version : 0);
            app(snip, sizeof(snip), vb);
        }
        if (seal[0]) app(snip, sizeof(snip), "有 seal_hash；");
        if (created[0]) { app(snip, sizeof(snip), "日期 "); app(snip, sizeof(snip), created); app(snip, sizeof(snip), "；"); }
        if (content_snip[0]) { app(snip, sizeof(snip), "内容 "); app(snip, sizeof(snip), content_snip); }
        pool_add(ctx->pool, ref, "document", tbuf, snip);
    }
    S.finalize(q);

    if (total == 0) {
        add_check(sec, "文书数量", "fail", "documents 表中无本案文书（文书数=0）。", NULL);
        snprintf(sumb, sizeof(sumb), "documents 表无本案文书记录。");
    } else {
        snprintf(detail, sizeof(detail), "共 %d 份文书：草稿/待定稿 DRAFT %d 份，已定稿/签章/送达 %d 份，状态不可识别 %d 份，内容为空 %d 份。",
                 total, draft, finalized, abnormal, empty_content);
        add_check(sec, "文书数量", "ok", detail, NULL);

        if (filing_n == 0) {
            add_check(sec, "立案类文书", "fail", "未发现“立案决定书”或“不予立案通知书”（按标题/类型匹配，不引用法条）。", NULL);
        } else if (!filing_finalized) {
            snprintf(detail, sizeof(detail), "已登记 %d 份立案/不予立案类文书，但均为 DRAFT 未定稿。", filing_n);
            add_check(sec, "立案类文书", "warn", detail, filing_refs);
            filing_refs = NULL;
        } else {
            snprintf(detail, sizeof(detail), "已登记 %d 份立案/不予立案类文书，至少 1 份已定稿/签章/送达。", filing_n);
            add_check(sec, "立案类文书", "ok", detail, NULL);
        }

        if (accept_n == 0) {
            add_check(sec, "受案文书", "warn",
                      "未发现标题/类型含“受案”的文书（沿用现有核心文书清单口径：受案/立案/起诉或不予立案；如本地规范不同请人工核对）。",
                      NULL);
        } else if (!accept_finalized) {
            snprintf(detail, sizeof(detail), "已登记 %d 份受案类文书，但均为 DRAFT 未定稿。", accept_n);
            add_check(sec, "受案文书", "warn", detail, accept_refs);
            accept_refs = NULL;
        } else {
            snprintf(detail, sizeof(detail), "已登记 %d 份受案类文书，至少 1 份已定稿/签章/送达。", accept_n);
            add_check(sec, "受案文书", "ok", detail, NULL);
        }

        if (ci_eq(ctx->ci->status, "TRANSFERRED") || ci_eq(ctx->ci->status, "CLOSED")) {
            if (indictment_n == 0 && nonprosec_n == 0) {
                add_check(sec, "起诉/不予立案文书", "warn",
                          "案件状态为 TRANSFERRED/CLOSED，但未发现“起诉意见书”或“不予立案通知书/不起诉”文书。", NULL);
            } else if (!indictment_finalized && !nonprosec_finalized) {
                snprintf(detail, sizeof(detail), "已登记起诉意见书 %d 份、不予立案/不起诉类 %d 份，但均为 DRAFT 未定稿。",
                         indictment_n, nonprosec_n);
                add_check(sec, "起诉/不予立案文书", "warn", detail, out_refs);
                out_refs = NULL;
            } else {
                snprintf(detail, sizeof(detail), "已登记起诉意见书 %d 份、不予立案/不起诉类 %d 份，至少 1 份已定稿/签章/送达。",
                         indictment_n, nonprosec_n);
                add_check(sec, "起诉/不予立案文书", "ok", detail, NULL);
            }
        } else {
            snprintf(detail, sizeof(detail), "案件状态为 %s，本项不强制要求起诉意见书/不予立案通知书，仅如实记录。",
                     ctx->ci->status[0] ? ctx->ci->status : "未知");
            add_check(sec, "起诉/不予立案文书", "ok", detail, NULL);
        }

        if (draft > 0) snprintf(detail, sizeof(detail), "%d/%d 份文书仍为 DRAFT 草稿，尚未定稿。", draft, total);
        else snprintf(detail, sizeof(detail), "无 DRAFT 草稿文书。");
        add_check(sec, "草稿未定稿", draft ? "warn" : "ok", detail, draft ? draft_refs : NULL);
        if (draft) draft_refs = NULL;

        if (abnormal > 0) snprintf(detail, sizeof(detail), "%d 份文书状态为空或不在可识别集合（DRAFT/SEALED/SERVED/APPROVED/ARCHIVED/SIGNED/FINAL/PUBLISHED/REVOKED/CANCELLED/VOID）。", abnormal);
        else snprintf(detail, sizeof(detail), "全部文书状态均可识别，无异常状态。");
        add_check(sec, "状态异常", abnormal ? "warn" : "ok", detail, abnormal ? abnormal_refs : NULL);
        if (abnormal) abnormal_refs = NULL;

        if (empty_content > 0) snprintf(detail, sizeof(detail), "%d/%d 份文书内容为空（documents.content 为空）。", empty_content, total);
        else snprintf(detail, sizeof(detail), "全部 %d 份文书均有正文内容。", total);
        add_check(sec, "文书内容", empty_content ? "warn" : "ok", detail, empty_content ? empty_refs : NULL);
        if (empty_content) empty_refs = NULL;

        snprintf(sumb, sizeof(sumb), "共 %d 份文书：草稿 %d，已定稿/签章/送达 %d，状态异常 %d，内容为空 %d；立案类 %d 份。",
                 total, draft, finalized, abnormal, empty_content, filing_n);
    }
    section_finish(sec, sumb);
    if (draft_refs) cJSON_Delete(draft_refs);
    if (abnormal_refs) cJSON_Delete(abnormal_refs);
    if (empty_refs) cJSON_Delete(empty_refs);
    if (filing_refs) cJSON_Delete(filing_refs);
    if (accept_refs) cJSON_Delete(accept_refs);
    if (out_refs) cJSON_Delete(out_refs);
    return sec;
}

/* ================= 6) 时间线 ================= */
static cJSON* scan_timeline(AuditCtx* ctx) {
    cJSON* sec = section_new("时间线");
    cJSON* missing_time_refs = cJSON_CreateArray();
    cJSON* fail_refs = cJSON_CreateArray();
    sqlite3_stmt* q = NULL;
    int total = 0, missing_at = 0, fail_rows = 0, legacy_b = 0;
    char prev[256];
    char first_fail[800] = "", detail[1000], sumb[1000];

    if (!table_exists_locked("case_events")) {
        mark_missing(ctx->missing, ctx->warnings, "case_events", "时间线");
        add_check(sec, "事件表", "unknown", "缺少 case_events 表，未核查时间线。", NULL);
        section_finish(sec, "缺少 case_events 表，时间线未核查。");
        cJSON_Delete(missing_time_refs); cJSON_Delete(fail_refs);
        return sec;
    }
    if (S.prepare_v2(g_db,
            "SELECT seq, COALESCE(actor,''), COALESCE(kind,''), COALESCE(detail,''), COALESCE(at,''), "
            "COALESCE(prev_hash,''), COALESCE(hash,'') FROM case_events WHERE case_id=? ORDER BY seq",
            -1, &q, NULL) != SQLITE_OK) {
        query_warning(ctx->warnings, "case_events", "事件查询准备失败");
        add_check(sec, "事件表", "unknown", "case_events 查询失败，未核查时间线。", NULL);
        section_finish(sec, "case_events 查询失败，时间线未核查。");
        cJSON_Delete(missing_time_refs); cJSON_Delete(fail_refs);
        return sec;
    }
    snprintf(prev, sizeof(prev), "GENESIS");
    S.bind_text(q, 1, ctx->ci->id, -1, SQLITE_TRANSIENT);
    while (S.step(q) == SQLITE_ROW) {
        long long seq = (long long)S.column_int64(q, 0);
        const char* actor_raw = txt_col(q, 1);
        const char* kind_raw = txt_col(q, 2);
        const char* detail_raw = txt_col(q, 3);
        const char* at_raw = txt_col(q, 4);
        const char* ph_raw = txt_col(q, 5);
        const char* h_raw = txt_col(q, 6);
        char evref[80], tbuf[260], snip[900];
        char kindc[100], actorc[100], atc[72], detc[220], hpre[20];
        char canonA[8192], canonB[8192], calcA[65], calcB[65];
        int wA, wB, row_ok = 0, used_b = 0;
        total++;
        snprintf(evref, sizeof(evref), "event:%lld", seq);
        if (!has_text(at_raw)) { missing_at++; refs_add(missing_time_refs, evref); }
        wA = snprintf(canonA, sizeof(canonA), "%s|%s|%s|%s|%s", prev, ctx->ci->id, kind_raw, detail_raw, at_raw);
        wB = snprintf(canonB, sizeof(canonB), "%s|%s|%s|%s|%s", prev, ctx->ci->id, actor_raw, kind_raw, detail_raw);
        calcA[0] = '\0'; calcB[0] = '\0';
        if (wA > 0 && (size_t)wA < sizeof(canonA) && wB > 0 && (size_t)wB < sizeof(canonB)) {
            int prev_ok = has_text(ph_raw) && ci_eq(ph_raw, prev);
            Sha256Hex(canonA, calcA);
            Sha256Hex(canonB, calcB);
            if (has_text(h_raw) && prev_ok && ci_eq(h_raw, calcA)) {
                row_ok = 1;
            } else if (has_text(h_raw) && prev_ok && ci_eq(h_raw, calcB)) {
                row_ok = 1;
                used_b = 1;
                legacy_b++;
            }
        }
        if (!row_ok) {
            fail_rows++;
            if (!first_fail[0]) {
                char phs[20], hs[20], cpa[20], cpb[20], pvs[20];
                prefix_copy(phs, sizeof(phs), ph_raw, 12);
                prefix_copy(hs, sizeof(hs), h_raw, 12);
                prefix_copy(cpa, sizeof(cpa), calcA, 12);
                prefix_copy(cpb, sizeof(cpb), calcB, 12);
                prefix_copy(pvs, sizeof(pvs), prev, 12);
                snprintf(first_fail, sizeof(first_fail),
                         "首次异常：seq %lld（%s）存储 prev_hash=%s/hash=%s，期望 prev_hash=%s，重算A=%s/B=%s。",
                         seq, kind_raw[0] ? kind_raw : "-", phs, hs, pvs, cpa, cpb);
            }
            refs_add(fail_refs, evref);
        }

        clip_utf8(kindc, sizeof(kindc), kind_raw, 80);
        clip_utf8(actorc, sizeof(actorc), actor_raw, 80);
        clip_utf8(atc, sizeof(atc), at_raw, 56);
        clip_utf8(detc, sizeof(detc), detail_raw, 180);
        prefix_copy(hpre, sizeof(hpre), h_raw, 12);
        if (kindc[0] && actorc[0]) snprintf(tbuf, sizeof(tbuf), "%s · %s", kindc, actorc);
        else if (kindc[0]) snprintf(tbuf, sizeof(tbuf), "%s", kindc);
        else snprintf(tbuf, sizeof(tbuf), "案件事件");
        snip[0] = '\0';
        {
            char nb[80];
            snprintf(nb, sizeof(nb), "seq %lld；", seq);
            app(snip, sizeof(snip), nb);
        }
        if (atc[0]) { app(snip, sizeof(snip), "时间 "); app(snip, sizeof(snip), atc); app(snip, sizeof(snip), "；"); }
        if (actorc[0]) { app(snip, sizeof(snip), "执行者 "); app(snip, sizeof(snip), actorc); app(snip, sizeof(snip), "；"); }
        if (detc[0]) { app(snip, sizeof(snip), "详情 "); app(snip, sizeof(snip), detc); app(snip, sizeof(snip), "；"); }
        if (!row_ok) app(snip, sizeof(snip), "哈希链异常");
        else if (used_b) app(snip, sizeof(snip), "哈希链校验通过(旧规范B)");
        else app(snip, sizeof(snip), "哈希链校验通过");
        if (hpre[0]) { app(snip, sizeof(snip), "；hash "); app(snip, sizeof(snip), hpre); }
        pool_add(ctx->pool, evref, "event", tbuf, snip);

        if (has_text(h_raw)) snprintf(prev, sizeof(prev), "%s", h_raw);
        else prev[0] = '\0';
    }
    S.finalize(q);

    if (total == 0) {
        add_check(sec, "事件数量", "fail", "case_events 中无本案事件（事件数=0），时间线为空。", NULL);
        snprintf(sumb, sizeof(sumb), "case_events 无本案事件记录。");
    } else {
        int pct = (missing_at * 100) / total;
        snprintf(detail, sizeof(detail), "case_events 共 %d 条事件。", total);
        add_check(sec, "事件数量", "ok", detail, NULL);

        if (missing_at == 0) snprintf(detail, sizeof(detail), "全部 %d 条事件均有时间（缺失 0 条）。", total);
        else snprintf(detail, sizeof(detail), "%d/%d 条事件缺少时间 at（缺失比例 %d%%）。", missing_at, total, pct);
        add_check(sec, "时间缺失率", missing_at == 0 ? "ok" : ((missing_at * 2 > total) ? "fail" : "warn"),
                  detail, missing_at ? missing_time_refs : NULL);
        if (missing_at) missing_time_refs = NULL;

        if (fail_rows > 0) {
            snprintf(detail, sizeof(detail), "逐条重算 %d 条事件，其中 %d 条哈希链异常（另有 %d 条按旧规范B通过）。%s",
                     total, fail_rows, legacy_b, first_fail);
            add_check(sec, "哈希链完整性", "fail", detail, fail_refs);
            fail_refs = NULL;
        } else {
            snprintf(detail, sizeof(detail),
                     "逐条重算 %d 条事件，哈希链全部连续（主规范 prev_hash|case_id|kind|detail|at；兼容取证插件旧规范 prev_hash|case_id|actor|kind|detail，其中 %d 条按旧规范通过）。",
                     total, legacy_b);
            add_check(sec, "哈希链完整性", "ok", detail, NULL);
        }
        snprintf(sumb, sizeof(sumb), "共 %d 条事件；时间缺失 %d 条；哈希链异常 %d 条（旧规范B通过 %d 条）。",
                 total, missing_at, fail_rows, legacy_b);
    }
    section_finish(sec, sumb);
    if (missing_time_refs) cJSON_Delete(missing_time_refs);
    if (fail_refs) cJSON_Delete(fail_refs);
    return sec;
}

/* ================= 7) 讯问质量 ================= */
static cJSON* scan_interrogation(AuditCtx* ctx) {
    cJSON* sec = section_new("讯问质量");
    cJSON* alert_refs = cJSON_CreateArray();
    int alerts_total = 0, alerts_open = 0, alerts_high = 0;
    int reports_total = 0;
    char detail[800], sumb[1000];

    sumb[0] = '\0';
    if (!table_exists_locked("interrogation_qc_alerts")) {
        mark_missing(ctx->missing, ctx->warnings, "interrogation_qc_alerts", "讯问质量");
        add_check(sec, "讯问质检告警", "unknown", "缺少 interrogation_qc_alerts 表，未核查质检告警。", NULL);
        app(sumb, sizeof(sumb), "interrogation_qc_alerts 表缺失，未核查。");
    } else {
        sqlite3_stmt* q = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id, COALESCE(rule_id,''), COALESCE(rule_name,''), COALESCE(severity,''), COALESCE(status,''), "
                "COALESCE(title,''), COALESCE(detail,''), COALESCE(created_at,'') "
                "FROM interrogation_qc_alerts WHERE case_id=? ORDER BY "
                "CASE WHEN UPPER(COALESCE(status,'open')) IN ('RESOLVED','CLOSED','DISMISSED','IGNORED','ACKED','HANDLED') THEN 1 ELSE 0 END, "
                "COALESCE(created_at,'') DESC, id LIMIT 300",
                -1, &q, NULL) == SQLITE_OK) {
            S.bind_text(q, 1, ctx->ci->id, -1, SQLITE_TRANSIENT);
            while (S.step(q) == SQLITE_ROW) {
                char aid[160], rule[80], rname[140], sev[64], status[64], title[200], tail[360], ref[200], tbuf[260], snip[900];
                int open;
                clip_utf8(aid, sizeof(aid), txt_col(q, 0), 150);
                clip_utf8(rule, sizeof(rule), txt_col(q, 1), 64);
                clip_utf8(rname, sizeof(rname), txt_col(q, 2), 120);
                trim_copy(sev, sizeof(sev), txt_col(q, 3), 56);
                trim_copy(status, sizeof(status), txt_col(q, 4), 56);
                clip_utf8(title, sizeof(title), txt_col(q, 5), 180);
                clip_utf8(tail, sizeof(tail), txt_col(q, 6), 320);
                alerts_total++;
                open = !status_handled_alert(status);
                if (open) alerts_open++;
                if (open && (ci_eq(sev, "high") || ci_eq(sev, "critical"))) alerts_high++;
                snprintf(ref, sizeof(ref), "alert:%s", aid);
                if (open) refs_add(alert_refs, ref);
                snprintf(tbuf, sizeof(tbuf), "%s", rname[0] ? rname : (title[0] ? title : (rule[0] ? rule : "质检告警")));
                snip[0] = '\0';
                if (rule[0]) { app(snip, sizeof(snip), "规则 "); app(snip, sizeof(snip), rule); app(snip, sizeof(snip), "；"); }
                if (sev[0]) { app(snip, sizeof(snip), "严重度 "); app(snip, sizeof(snip), sev); app(snip, sizeof(snip), "；"); }
                app(snip, sizeof(snip), "状态 ");
                app(snip, sizeof(snip), status[0] ? status : "open");
                if (title[0]) { app(snip, sizeof(snip), "；标题 "); app(snip, sizeof(snip), title); }
                if (tail[0]) { app(snip, sizeof(snip), "；详情 "); app(snip, sizeof(snip), tail); }
                pool_add(ctx->pool, ref, "alert", tbuf, snip);
            }
            S.finalize(q);
            if (alerts_total == 0) {
                add_check(sec, "讯问质检告警", "ok", "interrogation_qc_alerts 无本案告警记录。", NULL);
            } else if (alerts_open == 0) {
                snprintf(detail, sizeof(detail), "共 %d 条质检告警，均已处理/关闭。", alerts_total);
                add_check(sec, "讯问质检告警", "ok", detail, NULL);
            } else {
                snprintf(detail, sizeof(detail), "共 %d 条质检告警，未处理 %d 条（其中 high/critical %d 条）。", alerts_total, alerts_open, alerts_high);
                add_check(sec, "讯问质检告警", "warn", detail, alert_refs);
                alert_refs = NULL;
            }
            snprintf(sumb + strlen(sumb), sizeof(sumb) - strlen(sumb), "质检告警共 %d 条，未处理 %d 条。", alerts_total, alerts_open);
        } else {
            query_warning(ctx->warnings, "interrogation_qc_alerts", "质检告警查询准备失败");
            add_check(sec, "讯问质检告警", "unknown", "interrogation_qc_alerts 查询失败，未核查。", NULL);
            app(sumb, sizeof(sumb), " interrogation_qc_alerts 查询失败，未核查。");
        }
    }

    if (!table_exists_locked("interrogation_reports")) {
        mark_missing(ctx->missing, ctx->warnings, "interrogation_reports", "讯问质量");
        add_check(sec, "讯问分析报告", "unknown", "缺少 interrogation_reports 表，未核查讯问报告。", NULL);
        app(sumb, sizeof(sumb), " interrogation_reports 表缺失，未核查。");
    } else {
        sqlite3_stmt* q = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id, COALESCE(focus,''), COALESCE(overview,''), COALESCE(model,''), COALESCE(created_at,'') "
                "FROM interrogation_reports WHERE case_id=? ORDER BY COALESCE(created_at,'') DESC, id LIMIT 50",
                -1, &q, NULL) == SQLITE_OK) {
            S.bind_text(q, 1, ctx->ci->id, -1, SQLITE_TRANSIENT);
            while (S.step(q) == SQLITE_ROW) {
                char rid[160], focus[160], overview[240], model[80], created[64], ref[200], tbuf[220], snip[800];
                clip_utf8(rid, sizeof(rid), txt_col(q, 0), 150);
                clip_utf8(focus, sizeof(focus), txt_col(q, 1), 140);
                clip_utf8(overview, sizeof(overview), txt_col(q, 2), 220);
                clip_utf8(model, sizeof(model), txt_col(q, 3), 64);
                clip_utf8(created, sizeof(created), txt_col(q, 4), 56);
                reports_total++;
                snprintf(ref, sizeof(ref), "report:%s", rid);
                snprintf(tbuf, sizeof(tbuf), "%s", focus[0] ? focus : "讯问分析报告");
                snip[0] = '\0';
                if (model[0]) { app(snip, sizeof(snip), "模型 "); app(snip, sizeof(snip), model); app(snip, sizeof(snip), "；"); }
                if (created[0]) { app(snip, sizeof(snip), "时间 "); app(snip, sizeof(snip), created); app(snip, sizeof(snip), "；"); }
                if (overview[0]) app(snip, sizeof(snip), overview);
                pool_add(ctx->pool, ref, "report", tbuf, snip);
            }
            S.finalize(q);
            if (reports_total > 0) {
                snprintf(detail, sizeof(detail), "interrogation_reports 共 %d 份本案讯问分析报告。", reports_total);
                add_check(sec, "讯问分析报告", "ok", detail, NULL);
            } else {
                add_check(sec, "讯问分析报告", "warn", "interrogation_reports 无本案记录（如尚未开展讯问可忽略，请人工核对）。", NULL);
            }
            snprintf(sumb + strlen(sumb), sizeof(sumb) - strlen(sumb), "讯问分析报告 %d 份。", reports_total);
        } else {
            query_warning(ctx->warnings, "interrogation_reports", "讯问报告查询准备失败");
            add_check(sec, "讯问分析报告", "unknown", "interrogation_reports 查询失败，未核查。", NULL);
            app(sumb, sizeof(sumb), " interrogation_reports 查询失败，未核查。");
        }
    }
    section_finish(sec, sumb[0] ? sumb : "讯问质量检查完成。");
    if (alert_refs) cJSON_Delete(alert_refs);
    return sec;
}

/* ================= 8) 线索待办 ================= */
static cJSON* scan_clues_todos(AuditCtx* ctx) {
    cJSON* sec = section_new("线索待办");
    cJSON* clue_refs = cJSON_CreateArray();
    cJSON* todo_refs = cJSON_CreateArray();
    int clues_total = 0, clues_open = 0, has_clue_status = 0;
    int todos_total = 0, todos_open = 0;
    char detail[800], sumb[1000];

    sumb[0] = '\0';
    if (!table_exists_locked("inquiry_clues")) {
        mark_missing(ctx->missing, ctx->warnings, "inquiry_clues", "线索待办");
        add_check(sec, "线索", "unknown", "缺少 inquiry_clues 表，未核查线索。", NULL);
        app(sumb, sizeof(sumb), "inquiry_clues 表缺失，未核查。");
    } else {
        sqlite3_stmt* q = NULL;
        char sql[720];
        has_clue_status = col_exists_locked("inquiry_clues", "status");
        snprintf(sql, sizeof(sql),
                 "SELECT COALESCE(CAST(id AS TEXT),''), COALESCE(clue_uid,''), COALESCE(kind,''), COALESCE(label,''), "
                 "COALESCE(modality,''), COALESCE(payload,''), COALESCE(ts, created_at, ''), %s "
                 "FROM inquiry_clues WHERE case_id=? ORDER BY COALESCE(ts, created_at, '') DESC LIMIT 300",
                 has_clue_status ? "COALESCE(status,'open')" : "'open'");
        if (S.prepare_v2(g_db, sql, -1, &q, NULL) == SQLITE_OK) {
            S.bind_text(q, 1, ctx->ci->id, -1, SQLITE_TRANSIENT);
            while (S.step(q) == SQLITE_ROW) {
                char cid[160], uid[120], kind[80], label[200], modality[64], payload[320], ts[64], status[64];
                char ref[200], tbuf[260], snip[900];
                int open;
                clip_utf8(cid, sizeof(cid), txt_col(q, 0), 150);
                clip_utf8(uid, sizeof(uid), txt_col(q, 1), 100);
                clip_utf8(kind, sizeof(kind), txt_col(q, 2), 64);
                clip_utf8(label, sizeof(label), txt_col(q, 3), 180);
                clip_utf8(modality, sizeof(modality), txt_col(q, 4), 56);
                clip_utf8(payload, sizeof(payload), txt_col(q, 5), 280);
                clip_utf8(ts, sizeof(ts), txt_col(q, 6), 56);
                trim_copy(status, sizeof(status), txt_col(q, 7), 56);
                clues_total++;
                open = has_clue_status ? (!status_closed_task(status)) : 1;
                if (open) clues_open++;
                snprintf(ref, sizeof(ref), "clue:%s", cid[0] ? cid : uid);
                if (open) refs_add(clue_refs, ref);
                snprintf(tbuf, sizeof(tbuf), "%s", label[0] ? label : (kind[0] ? kind : "询问线索"));
                snip[0] = '\0';
                if (modality[0]) { app(snip, sizeof(snip), "模态 "); app(snip, sizeof(snip), modality); app(snip, sizeof(snip), "；"); }
                if (kind[0]) { app(snip, sizeof(snip), "类型 "); app(snip, sizeof(snip), kind); app(snip, sizeof(snip), "；"); }
                if (payload[0]) { app(snip, sizeof(snip), "内容 "); app(snip, sizeof(snip), payload); app(snip, sizeof(snip), "；"); }
                if (ts[0]) { app(snip, sizeof(snip), "时间 "); app(snip, sizeof(snip), ts); app(snip, sizeof(snip), "；"); }
                app(snip, sizeof(snip), "状态 ");
                app(snip, sizeof(snip), status[0] ? status : "open");
                pool_add(ctx->pool, ref, "clue", tbuf, snip);
            }
            S.finalize(q);
            if (clues_total == 0) {
                add_check(sec, "线索处理", "ok", "inquiry_clues 无本案线索记录。", NULL);
            } else if (!has_clue_status) {
                snprintf(detail, sizeof(detail), "inquiry_clues 共 %d 条线索；该表无 status 列，全部按待处理计。", clues_total);
                add_check(sec, "线索处理", "warn", detail, clue_refs);
                clue_refs = NULL;
            } else if (clues_open == 0) {
                snprintf(detail, sizeof(detail), "inquiry_clues 共 %d 条线索，均已处理/关闭。", clues_total);
                add_check(sec, "线索处理", "ok", detail, NULL);
            } else {
                snprintf(detail, sizeof(detail), "inquiry_clues 共 %d 条线索，未处理 %d 条。", clues_total, clues_open);
                add_check(sec, "线索处理", "warn", detail, clue_refs);
                clue_refs = NULL;
            }
            snprintf(sumb + strlen(sumb), sizeof(sumb) - strlen(sumb), "线索共 %d 条，待处理 %d 条%s。",
                     clues_total, clues_open, has_clue_status ? "" : "（表无 status 列，全部按待处理计）");
        } else {
            query_warning(ctx->warnings, "inquiry_clues", "线索查询准备失败");
            add_check(sec, "线索", "unknown", "inquiry_clues 查询失败，未核查。", NULL);
            app(sumb, sizeof(sumb), " inquiry_clues 查询失败，未核查。");
        }
    }

    if (!table_exists_locked("agent_todos")) {
        mark_missing(ctx->missing, ctx->warnings, "agent_todos", "线索待办");
        add_check(sec, "待办", "unknown", "缺少 agent_todos 表，未核查待办。", NULL);
        app(sumb, sizeof(sumb), " agent_todos 表缺失，未核查。");
    } else {
        sqlite3_stmt* q = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id, COALESCE(title,''), COALESCE(status,''), COALESCE(agent,''), COALESCE(priority,0), "
                "COALESCE(updated_at, created_at, '') FROM agent_todos WHERE case_id=? ORDER BY "
                "CASE WHEN UPPER(COALESCE(status,'')) IN ('DONE','COMPLETED','CANCELLED','CLOSED') THEN 1 ELSE 0 END, "
                "COALESCE(priority,9), COALESCE(updated_at, created_at, '') DESC, id LIMIT 300",
                -1, &q, NULL) == SQLITE_OK) {
            S.bind_text(q, 1, ctx->ci->id, -1, SQLITE_TRANSIENT);
            while (S.step(q) == SQLITE_ROW) {
                char tid[160], title[240], status[64], agent[80], updated[64], ref[200], tbuf[260], snip[800];
                int prio = S.column_int(q, 4);
                int open;
                clip_utf8(tid, sizeof(tid), txt_col(q, 0), 150);
                clip_utf8(title, sizeof(title), txt_col(q, 1), 220);
                trim_copy(status, sizeof(status), txt_col(q, 2), 56);
                clip_utf8(agent, sizeof(agent), txt_col(q, 3), 64);
                clip_utf8(updated, sizeof(updated), txt_col(q, 5), 56);
                todos_total++;
                open = !status_closed_task(status);
                if (open) todos_open++;
                snprintf(ref, sizeof(ref), "todo:%s", tid);
                if (open) refs_add(todo_refs, ref);
                snprintf(tbuf, sizeof(tbuf), "%s", title[0] ? title : "待办任务");
                snip[0] = '\0';
                if (status[0]) { app(snip, sizeof(snip), "状态 "); app(snip, sizeof(snip), status); app(snip, sizeof(snip), "；"); }
                {
                    char pb[48];
                    snprintf(pb, sizeof(pb), "优先级 %d；", prio);
                    app(snip, sizeof(snip), pb);
                }
                if (agent[0]) { app(snip, sizeof(snip), "来源 "); app(snip, sizeof(snip), agent); app(snip, sizeof(snip), "；"); }
                if (updated[0]) { app(snip, sizeof(snip), "更新 "); app(snip, sizeof(snip), updated); }
                pool_add(ctx->pool, ref, "todo", tbuf, snip);
            }
            S.finalize(q);
            if (todos_total == 0) {
                add_check(sec, "待办闭环", "ok", "agent_todos 无本案待办任务。", NULL);
            } else if (todos_open == 0) {
                snprintf(detail, sizeof(detail), "agent_todos 共 %d 条待办，均已完成/关闭。", todos_total);
                add_check(sec, "待办闭环", "ok", detail, NULL);
            } else {
                snprintf(detail, sizeof(detail), "agent_todos 共 %d 条待办，未完成 %d 条（状态非 DONE/COMPLETED/CANCELLED/CLOSED）。", todos_total, todos_open);
                add_check(sec, "待办闭环", "warn", detail, todo_refs);
                todo_refs = NULL;
            }
            snprintf(sumb + strlen(sumb), sizeof(sumb) - strlen(sumb), "待办共 %d 条，未完成 %d 条。", todos_total, todos_open);
        } else {
            query_warning(ctx->warnings, "agent_todos", "待办查询准备失败");
            add_check(sec, "待办", "unknown", "agent_todos 查询失败，未核查。", NULL);
            app(sumb, sizeof(sumb), " agent_todos 查询失败，未核查。");
        }
    }
    section_finish(sec, sumb[0] ? sumb : "线索待办检查完成。");
    if (clue_refs) cJSON_Delete(clue_refs);
    if (todo_refs) cJSON_Delete(todo_refs);
    return sec;
}

/* ================= 9) 现场重建 ================= */
static cJSON* scan_scene(AuditCtx* ctx) {
    cJSON* sec = section_new("现场重建");
    cJSON* recon_refs = cJSON_CreateArray();
    cJSON* model_refs = cJSON_CreateArray();
    int recon_total = 0, recon_ok = 0, recon_failed = 0, recon_running = 0;
    int models_total = 0, models_missing = 0;
    char detail[800], sumb[1000];

    sumb[0] = '\0';
    if (!table_exists_locked("recon_jobs")) {
        mark_missing(ctx->missing, ctx->warnings, "recon_jobs", "现场重建");
        add_check(sec, "重建任务", "unknown", "缺少 recon_jobs 表，未核查重建任务。", NULL);
        app(sumb, sizeof(sumb), "recon_jobs 表缺失，未核查。");
    } else {
        sqlite3_stmt* q = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id, COALESCE(status,''), COALESCE(error,''), COALESCE(created_at,''), COALESCE(updated_at,'') "
                "FROM recon_jobs WHERE case_id=? ORDER BY COALESCE(created_at,'') DESC, id LIMIT 200",
                -1, &q, NULL) == SQLITE_OK) {
            S.bind_text(q, 1, ctx->ci->id, -1, SQLITE_TRANSIENT);
            while (S.step(q) == SQLITE_ROW) {
                char rid[160], status[64], err[240], created[64], updated[64], ref[200], tbuf[200], snip[800];
                int is_ok, is_fail;
                clip_utf8(rid, sizeof(rid), txt_col(q, 0), 150);
                trim_copy(status, sizeof(status), txt_col(q, 1), 56);
                clip_utf8(err, sizeof(err), txt_col(q, 2), 220);
                clip_utf8(created, sizeof(created), txt_col(q, 3), 56);
                clip_utf8(updated, sizeof(updated), txt_col(q, 4), 56);
                recon_total++;
                is_ok = ci_eq(status, "SUCCEEDED") || ci_eq(status, "SUCCESS") || ci_eq(status, "COMPLETED") || ci_eq(status, "DONE");
                is_fail = ci_eq(status, "FAILED") || ci_eq(status, "ERROR") || ci_eq(status, "CANCELED") || ci_eq(status, "CANCELLED");
                if (is_ok) recon_ok++;
                else if (is_fail) recon_failed++;
                else recon_running++;
                snprintf(ref, sizeof(ref), "recon:%s", rid);
                if (!is_ok) refs_add(recon_refs, ref);
                snprintf(tbuf, sizeof(tbuf), "重建任务：%s", status[0] ? status : "未知状态");
                snip[0] = '\0';
                app(snip, sizeof(snip), "状态 ");
                app(snip, sizeof(snip), status[0] ? status : "未知");
                if (err[0]) { app(snip, sizeof(snip), "；错误 "); app(snip, sizeof(snip), err); }
                if (created[0]) { app(snip, sizeof(snip), "；创建 "); app(snip, sizeof(snip), created); }
                if (updated[0]) { app(snip, sizeof(snip), "；更新 "); app(snip, sizeof(snip), updated); }
                pool_add(ctx->pool, ref, "recon", tbuf, snip);
            }
            S.finalize(q);
            if (recon_total == 0) {
                add_check(sec, "重建任务", "ok", "recon_jobs 无本案重建任务记录。", NULL);
            } else if (recon_failed > 0) {
                snprintf(detail, sizeof(detail), "共 %d 个重建任务：成功 %d，失败 %d，其他/进行中 %d。", recon_total, recon_ok, recon_failed, recon_running);
                add_check(sec, "重建任务", "warn", detail, recon_refs);
                recon_refs = NULL;
            } else if (recon_running > 0) {
                snprintf(detail, sizeof(detail), "共 %d 个重建任务：成功 %d，未完成/其他状态 %d。", recon_total, recon_ok, recon_running);
                add_check(sec, "重建任务", "warn", detail, recon_refs);
                recon_refs = NULL;
            } else {
                snprintf(detail, sizeof(detail), "共 %d 个重建任务，全部为成功状态。", recon_total);
                add_check(sec, "重建任务", "ok", detail, NULL);
            }
            snprintf(sumb + strlen(sumb), sizeof(sumb) - strlen(sumb), "重建任务 %d 个（成功 %d/失败 %d/其他 %d）。",
                     recon_total, recon_ok, recon_failed, recon_running);
        } else {
            query_warning(ctx->warnings, "recon_jobs", "重建任务查询准备失败");
            add_check(sec, "重建任务", "unknown", "recon_jobs 查询失败，未核查。", NULL);
            app(sumb, sizeof(sumb), " recon_jobs 查询失败，未核查。");
        }
    }

    if (!table_exists_locked("scene_models")) {
        mark_missing(ctx->missing, ctx->warnings, "scene_models", "现场重建");
        add_check(sec, "现场三维模型", "unknown", "缺少 scene_models 表，未核查现场模型。", NULL);
        app(sumb, sizeof(sumb), " scene_models 表缺失，未核查。");
    } else {
        sqlite3_stmt* q = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id, COALESCE(name,''), COALESCE(model_path,''), COALESCE(source,''), COALESCE(created_at,'') "
                "FROM scene_models WHERE case_id=? ORDER BY COALESCE(created_at,'') DESC, id LIMIT 200",
                -1, &q, NULL) == SQLITE_OK) {
            S.bind_text(q, 1, ctx->ci->id, -1, SQLITE_TRANSIENT);
            while (S.step(q) == SQLITE_ROW) {
                char mid[160], name[200], path[300], source[100], created[64], ref[200], tbuf[240], snip[800];
                char pclip[160];
                int path_ok;
                clip_utf8(mid, sizeof(mid), txt_col(q, 0), 150);
                clip_utf8(name, sizeof(name), txt_col(q, 1), 180);
                clip_utf8(path, sizeof(path), txt_col(q, 2), 280);
                clip_utf8(source, sizeof(source), txt_col(q, 3), 80);
                clip_utf8(created, sizeof(created), txt_col(q, 4), 56);
                path_ok = has_text(path);
                models_total++;
                if (!path_ok) models_missing++;
                snprintf(ref, sizeof(ref), "model:%s", mid);
                if (!path_ok) refs_add(model_refs, ref);
                snprintf(tbuf, sizeof(tbuf), "%s", name[0] ? name : "现场三维模型");
                clip_utf8(pclip, sizeof(pclip), path, 140);
                snip[0] = '\0';
                if (source[0]) { app(snip, sizeof(snip), "来源 "); app(snip, sizeof(snip), source); app(snip, sizeof(snip), "；"); }
                if (pclip[0]) { app(snip, sizeof(snip), "路径 "); app(snip, sizeof(snip), pclip); app(snip, sizeof(snip), "；"); }
                else app(snip, sizeof(snip), "缺少 model_path；");
                if (created[0]) { app(snip, sizeof(snip), "创建 "); app(snip, sizeof(snip), created); }
                pool_add(ctx->pool, ref, "scene_model", tbuf, snip);
            }
            S.finalize(q);
            if (models_total == 0) {
                add_check(sec, "现场三维模型", "warn", "scene_models 无本案现场三维模型记录。", NULL);
            } else if (models_missing > 0) {
                snprintf(detail, sizeof(detail), "共 %d 个现场模型，其中 %d 个缺少 model_path。", models_total, models_missing);
                add_check(sec, "现场三维模型", "warn", detail, model_refs);
                model_refs = NULL;
            } else {
                snprintf(detail, sizeof(detail), "共 %d 个现场模型，均已登记 model_path。", models_total);
                add_check(sec, "现场三维模型", "ok", detail, NULL);
            }
            snprintf(sumb + strlen(sumb), sizeof(sumb) - strlen(sumb), "现场模型 %d 个（缺少路径 %d）。", models_total, models_missing);
        } else {
            query_warning(ctx->warnings, "scene_models", "现场模型查询准备失败");
            add_check(sec, "现场三维模型", "unknown", "scene_models 查询失败，未核查。", NULL);
            app(sumb, sizeof(sumb), " scene_models 查询失败，未核查。");
        }
    }
    section_finish(sec, sumb[0] ? sumb : "现场重建检查完成。");
    if (recon_refs) cJSON_Delete(recon_refs);
    if (model_refs) cJSON_Delete(model_refs);
    return sec;
}

/* ================= 10) 其他 ================= */
static cJSON* scan_other(AuditCtx* ctx) {
    cJSON* sec = section_new("其他");
    cJSON* issue_refs = cJSON_CreateArray();
    cJSON* case_ref = cJSON_CreateArray();
    int health_total = 0, health_open = 0;
    char missing[300], ref[200], detail[800], sumb[1000];

    snprintf(ref, sizeof(ref), "case:%s", ctx->ci->id);
    refs_add(case_ref, ref);
    missing[0] = '\0';
    if (!has_text(ctx->ci->case_no)) app(missing, sizeof(missing), "案号 case_no、");
    if (!has_text(ctx->ci->title)) app(missing, sizeof(missing), "标题 title、");
    if (!has_text(ctx->ci->status)) app(missing, sizeof(missing), "状态 status、");
    if (!has_text(ctx->ci->occurred_at)) app(missing, sizeof(missing), "发案时间 occurred_at、");
    if (!missing[0]) {
        snprintf(detail, sizeof(detail), "案件基础字段（案号/标题/状态/发案时间）完整。");
        add_check(sec, "案件基础信息", "ok", detail, case_ref);
        case_ref = NULL;
    } else {
        size_t ml = strlen(missing);
        /* 去掉末尾分隔顿号（3 字节 UTF-8） */
        if (ml >= 3 && (unsigned char)missing[ml - 3] == 0xE3 && (unsigned char)missing[ml - 2] == 0x80 &&
            (unsigned char)missing[ml - 1] == 0x81) {
            missing[ml - 3] = '\0';
        }
        if (!has_text(ctx->ci->case_no) || !has_text(ctx->ci->title) || !has_text(ctx->ci->status)) {
            snprintf(detail, sizeof(detail), "案件基础字段缺失：%s。", missing);
            add_check(sec, "案件基础信息", "fail", detail, case_ref);
        } else {
            snprintf(detail, sizeof(detail), "案件基础字段缺失：%s（发案时间未登记，建议核对）。", missing);
            add_check(sec, "案件基础信息", "warn", detail, case_ref);
        }
        case_ref = NULL;
    }

    sumb[0] = '\0';
    if (!table_exists_locked("health_issues")) {
        mark_missing(ctx->missing, ctx->warnings, "health_issues", "其他");
        add_check(sec, "既有健康问题", "unknown", "缺少 health_issues 表，未核查既有健康问题。", NULL);
        app(sumb, sizeof(sumb), "health_issues 表缺失，未核查。");
    } else {
        sqlite3_stmt* q = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id, COALESCE(code,''), COALESCE(severity,''), COALESCE(title,''), COALESCE(status,'') "
                "FROM health_issues WHERE case_id=? ORDER BY "
                "CASE WHEN UPPER(COALESCE(status,'open')) IN ('RESOLVED','IGNORED','CLOSED') THEN 1 ELSE 0 END, id LIMIT 200",
                -1, &q, NULL) == SQLITE_OK) {
            S.bind_text(q, 1, ctx->ci->id, -1, SQLITE_TRANSIENT);
            while (S.step(q) == SQLITE_ROW) {
                char iid[160], code[80], sev[64], title[220], status[64], iref[200], tbuf[240], snip[700];
                int open;
                clip_utf8(iid, sizeof(iid), txt_col(q, 0), 150);
                clip_utf8(code, sizeof(code), txt_col(q, 1), 64);
                clip_utf8(sev, sizeof(sev), txt_col(q, 2), 56);
                clip_utf8(title, sizeof(title), txt_col(q, 3), 200);
                trim_copy(status, sizeof(status), txt_col(q, 4), 56);
                health_total++;
                open = !status_done_health(status);
                if (open) health_open++;
                snprintf(iref, sizeof(iref), "issue:%s", iid);
                if (open) refs_add(issue_refs, iref);
                snprintf(tbuf, sizeof(tbuf), "%s", title[0] ? title : "健康问题");
                snip[0] = '\0';
                if (code[0]) { app(snip, sizeof(snip), "代码 "); app(snip, sizeof(snip), code); app(snip, sizeof(snip), "；"); }
                if (sev[0]) { app(snip, sizeof(snip), "严重度 "); app(snip, sizeof(snip), sev); app(snip, sizeof(snip), "；"); }
                app(snip, sizeof(snip), "状态 ");
                app(snip, sizeof(snip), status[0] ? status : "open");
                pool_add(ctx->pool, iref, "issue", tbuf, snip);
            }
            S.finalize(q);
            if (health_total == 0) {
                add_check(sec, "既有健康问题", "ok", "health_issues 无本案记录。", NULL);
            } else if (health_open == 0) {
                snprintf(detail, sizeof(detail), "health_issues 共 %d 项，均已关闭/忽略。", health_total);
                add_check(sec, "既有健康问题", "ok", detail, NULL);
            } else {
                snprintf(detail, sizeof(detail), "health_issues 共 %d 项，未关闭 %d 项（含 open/converted）。", health_total, health_open);
                add_check(sec, "既有健康问题", "warn", detail, issue_refs);
                issue_refs = NULL;
            }
            snprintf(sumb + strlen(sumb), sizeof(sumb) - strlen(sumb), "health_issues 共 %d 项，未关闭 %d 项。", health_total, health_open);
        } else {
            query_warning(ctx->warnings, "health_issues", "健康问题查询准备失败");
            add_check(sec, "既有健康问题", "unknown", "health_issues 查询失败，未核查。", NULL);
            app(sumb, sizeof(sumb), " health_issues 查询失败，未核查。");
        }
    }
    section_finish(sec, sumb[0] ? sumb : "其他检查完成。");
    if (issue_refs) cJSON_Delete(issue_refs);
    if (case_ref) cJSON_Delete(case_ref);
    return sec;
}

/* SECTION_SCANS */

/* ================= 候选/提示词/AI 输出规范化 ================= */
static void add_case_candidate(Pool* pool, const CaseInfo* ci) {
    char ref[180], tbuf[360], snip[1100];
    snprintf(ref, sizeof(ref), "case:%s", ci->id);
    snprintf(tbuf, sizeof(tbuf), "%s", ci->title[0] ? ci->title : (ci->case_no[0] ? ci->case_no : ci->id));
    snip[0] = '\0';
    if (ci->case_no[0]) { app(snip, sizeof(snip), "案号 "); app(snip, sizeof(snip), ci->case_no); app(snip, sizeof(snip), "；"); }
    if (ci->type[0]) { app(snip, sizeof(snip), "类型 "); app(snip, sizeof(snip), ci->type); app(snip, sizeof(snip), "；"); }
    if (ci->status[0]) { app(snip, sizeof(snip), "状态 "); app(snip, sizeof(snip), ci->status); app(snip, sizeof(snip), "；"); }
    if (ci->severity[0]) { app(snip, sizeof(snip), "严重程度 "); app(snip, sizeof(snip), ci->severity); app(snip, sizeof(snip), "；"); }
    if (ci->occurred_at[0]) { app(snip, sizeof(snip), "发案时间 "); app(snip, sizeof(snip), ci->occurred_at); app(snip, sizeof(snip), "；"); }
    if (ci->owner[0]) { app(snip, sizeof(snip), "负责人 "); app(snip, sizeof(snip), ci->owner); app(snip, sizeof(snip), "；"); }
    if (ci->summary[0]) { app(snip, sizeof(snip), "摘要 "); app(snip, sizeof(snip), ci->summary); }
    pool_add(pool, ref, "case", tbuf, snip);
}

static const char* const SYS_PROMPT =
    "你是「犀照」案件终检助手（仅作办案辅助，须人工复核）。\n"
    "你会收到确定性终检结果（stats、sections，其中 checks 含 item/status/detail/refs）、"
    "案件基础信息和真实候选池 candidates（每个含 ref_id、type、title、snippet）。\n"
    "请只依据这些真实内容，输出严格 JSON 对象（紧凑单行，不要 Markdown 代码块，不要解释，必须直接以 { 开头）：\n"
    "{\"summary\":\"总体结论（须指出主要风险，200字内）\","
    "\"top_risks\":[{\"risk\":\"风险\",\"severity\":\"high|medium|low\",\"refs\":[\"候选ref_id\"]}],"
    "\"recommendations\":[{\"action\":\"整改建议\",\"priority\":\"high|medium|low\",\"refs\":[\"候选ref_id\"]}],"
    "\"notes\":[\"说明/限制\"]}\n"
    "护栏（违反即无效）：\n"
    "- 不得编造证据、日期、案号、人员、法条或候选数据中不存在的事实；无依据处写“待核实”。\n"
    "- 不得作定罪、量刑、情绪测谎等结论；只归纳真实检查结果与候选数据。\n"
    "- top_risks 的 refs、recommendations 的 refs 只能逐字复制 candidates 中出现的 ref_id，"
    "严禁编造或改写 ref_id；每条 top_risks/recommendations 至少 1 个有效 refs。\n"
    "- top_risks 最多 6 条，recommendations 最多 8 条，notes 最多 6 条；每条 risk/action 60 字以内，"
    "每个条目 refs 最多 6 个；总输出控制在 1800 字符以内。\n"
    "- 优先引用确定性检查中 warn/fail/unknown 项对应的真实 ref；没有则如实少写，不要补全猜测。\n"
    "- 除 ref_id 与 JSON 字段名外全部用中文。\n";

static cJSON* prompt_case_obj(const CaseInfo* ci) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddStringToObject(o, "id", ci->id);
    cJSON_AddStringToObject(o, "case_no", ci->case_no);
    cJSON_AddStringToObject(o, "title", ci->title);
    cJSON_AddStringToObject(o, "type", ci->type);
    cJSON_AddStringToObject(o, "status", ci->status);
    cJSON_AddStringToObject(o, "severity", ci->severity);
    cJSON_AddStringToObject(o, "occurred_at", ci->occurred_at);
    return o;
}

static char* build_user_prompt(const CaseInfo* ci, cJSON* sections, cJSON* stats, Pool* pool, int compact) {
    cJSON* u = cJSON_CreateObject();
    cJSON* jc;
    cJSON* cands = NULL;
    cJSON* secs = NULL;
    cJSON* st = NULL;
    char* out;
    int i, j, limit;
    if (!u) return NULL;
    jc = prompt_case_obj(ci);
    if (!jc) { cJSON_Delete(u); return NULL; }
    cJSON_AddItemToObject(u, "case", jc);
    st = stats ? cJSON_Duplicate(stats, 1) : NULL;
    if (st) cJSON_AddItemToObject(u, "stats", st);

    if (!compact) {
        secs = sections ? cJSON_Duplicate(sections, 1) : NULL;
        cJSON_AddBoolToObject(u, "retry", 0);
    } else {
        int ns = sections ? cJSON_GetArraySize(sections) : 0;
        secs = cJSON_CreateArray();
        for (i = 0; secs && i < ns; i++) {
            cJSON* sec = cJSON_GetArrayItem(sections, i);
            cJSON* so = cJSON_CreateObject();
            cJSON* checks = cJSON_CreateArray();
            cJSON* src_checks = obj_get(sec, "checks");
            int nc = src_checks ? cJSON_GetArraySize(src_checks) : 0;
            if (!so || !checks) { if (so) cJSON_Delete(so); if (checks) cJSON_Delete(checks); continue; }
            cJSON_AddStringToObject(so, "dimension", jstr(sec, "dimension"));
            cJSON_AddStringToObject(so, "status", jstr(sec, "status"));
            cJSON_AddStringToObject(so, "summary", jstr(sec, "summary"));
            for (j = 0; j < nc; j++) {
                cJSON* c = cJSON_GetArrayItem(src_checks, j);
                cJSON* co = cJSON_CreateObject();
                char dclip[340];
                const char* sst = jstr(c, "status");
                if (!co) continue;
                clip_utf8(dclip, sizeof(dclip), jstr(c, "detail"), 260);
                cJSON_AddStringToObject(co, "item", jstr(c, "item"));
                cJSON_AddStringToObject(co, "status", sst);
                cJSON_AddStringToObject(co, "detail", dclip);
                if (strcmp(sst, "ok") != 0) {
                    cJSON* rr = obj_get(c, "refs");
                    if (rr && cJSON_IsArray(rr)) {
                        cJSON* r2 = cJSON_Duplicate(rr, 1);
                        if (r2) cJSON_AddItemToObject(co, "refs", r2);
                    }
                }
                cJSON_AddItemToArray(checks, co);
            }
            cJSON_AddItemToObject(so, "checks", checks);
            cJSON_AddItemToArray(secs, so);
        }
        cJSON_AddBoolToObject(u, "retry", 1);
        cJSON_AddStringToObject(u, "retry_instruction",
                                "上次输出不是合法 JSON 或缺少有效内容（可能被截断）。本次必须更精简：只输出严格 JSON 对象；"
                                "summary<=180字；top_risks<=4 条；recommendations<=4 条；notes<=4 条；每条 refs 最多 3 个；"
                                "只使用 candidates 中逐字存在的 ref_id。");
    }
    if (secs) cJSON_AddItemToObject(u, "sections", secs);
    else if (compact) cJSON_AddNullToObject(u, "sections");

    cands = cJSON_CreateArray();
    if (cands) {
        limit = pool ? pool->n : 0;
        if (compact && limit > 60) limit = 60;
        for (i = 0; i < limit; i++) {
            cJSON* co = cJSON_CreateObject();
            char tclip[100], sclip[150];
            const char* ti = pool->items[i].title;
            const char* sn = pool->items[i].snippet;
            if (!co) continue;
            if (compact) {
                clip_utf8(tclip, sizeof(tclip), ti, 72);
                clip_utf8(sclip, sizeof(sclip), sn, 100);
                ti = tclip;
                sn = sclip;
            }
            cJSON_AddStringToObject(co, "ref_id", pool->items[i].ref_id);
            cJSON_AddStringToObject(co, "type", pool->items[i].type);
            cJSON_AddStringToObject(co, "title", ti);
            cJSON_AddStringToObject(co, "snippet", sn);
            cJSON_AddItemToArray(cands, co);
        }
        cJSON_AddItemToObject(u, "candidates", cands);
    }
    out = cJSON_PrintUnformatted(u);
    cJSON_Delete(u);
    return out;
}

static char* trim_ws_ptr(char* s) {
    size_t n;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) s[--n] = '\0';
    return s;
}

static char* strip_code_fence(char* s) {
    char* p = trim_ws_ptr(s);
    if (strncmp(p, "```", 3) == 0) {
        char* nl = strchr(p, '\n');
        if (nl) p = nl + 1;
        else p = p + 3;
        p = trim_ws_ptr(p);
        {
            size_t n = strlen(p);
            if (n >= 3 && strcmp(p + n - 3, "```") == 0) {
                p[n - 3] = '\0';
                p = trim_ws_ptr(p);
            } else {
                char* last = NULL;
                char* q = p;
                while ((q = strstr(q, "```")) != NULL) { last = q; q += 3; }
                if (last) { *last = '\0'; p = trim_ws_ptr(p); }
            }
        }
    }
    return p;
}

static cJSON* parse_model_json(char* cleaned) {
    cJSON* p = cJSON_Parse(cleaned);
    if (p && cJSON_IsObject(p)) return p;
    if (p) cJSON_Delete(p);
    {
        char* a = strchr(cleaned, '{');
        char* b = strrchr(cleaned, '}');
        if (a && b && b > a) {
            char save = b[1];
            b[1] = '\0';
            p = cJSON_Parse(a);
            b[1] = save;
            if (p && cJSON_IsObject(p)) return p;
            if (p) cJSON_Delete(p);
        }
    }
    return NULL;
}

static void ascii_lower_copy(char* dst, size_t cap, const char* src) {
    size_t i = 0;
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    while (src[i] && i + 1 < cap) {
        dst[i] = (char)ascii_lower((unsigned char)src[i]);
        i++;
    }
    dst[i] = '\0';
}

static const char* norm_level(const char* raw) {
    char b[80];
    trim_copy(b, sizeof(b), raw ? raw : "", 64);
    ascii_lower_copy(b, sizeof(b), b);
    if (strstr(b, "critical") || strstr(b, "high") || strcmp(b, "h") == 0 || strstr(b, "高")) return "high";
    if (strstr(b, "low") || strcmp(b, "l") == 0 || strstr(b, "低")) return "low";
    return "medium";
}

static void aiout_init(AiOut* o) {
    if (!o) return;
    memset(o, 0, sizeof(*o));
}

static void aiout_free(AiOut* o) {
    if (!o) return;
    if (o->risks) cJSON_Delete(o->risks);
    if (o->recs) cJSON_Delete(o->recs);
    if (o->notes) cJSON_Delete(o->notes);
    if (o->cits) cJSON_Delete(o->cits);
    aiout_init(o);
}

static void cite_note_idx(int idx, int* cite_used, int* cite_order, int* cite_n) {
    if (idx < 0 || idx >= MAX_CAND) return;
    if (cite_used[idx]) return;
    cite_used[idx] = 1;
    if (*cite_n < MAX_CAND) cite_order[(*cite_n)++] = idx;
}

static void ai_add_items(cJSON* model, const char* key1, const char* key2, const char* key3,
                         int is_risk, Pool* pool, cJSON* dst, int max_items, AiOut* out,
                         int* cite_used, int* cite_order, int* cite_n) {
    cJSON* ja = obj_get(model, key1);
    int cnt, added = 0, i;
    if (!ja || !cJSON_IsArray(ja)) ja = obj_get(model, key2);
    if ((!ja || !cJSON_IsArray(ja)) && key3) ja = obj_get(model, key3);
    if (!ja || !cJSON_IsArray(ja)) return;
    cnt = cJSON_GetArraySize(ja);
    for (i = 0; i < cnt && added < max_items; i++) {
        cJSON* it = cJSON_GetArrayItem(ja, i);
        const char* raw_text = "";
        const char* raw_level = "";
        char text[720];
        cJSON* jrefs = NULL;
        int ref_idx[MAX_AI_REFS];
        int nrefs = 0, k;
        cJSON* o;
        cJSON* refs_arr;
        if (!it) continue;
        if (cJSON_IsObject(it)) {
            if (is_risk) {
                raw_text = jstr_any(it, "risk", "text", "content");
                if (!raw_text[0]) raw_text = jstr(it, "item");
                raw_level = jstr_any(it, "severity", "level", "priority");
            } else {
                raw_text = jstr_any(it, "action", "text", "content");
                if (!raw_text[0]) raw_text = jstr_any(it, "recommendation", "suggestion", "");
                raw_level = jstr_any(it, "priority", "level", "severity");
            }
            jrefs = obj_get(it, "refs");
            if (!jrefs) jrefs = obj_get(it, "ref_ids");
        } else if (cJSON_IsString(it) && it->valuestring) {
            raw_text = it->valuestring;
        } else {
            continue;
        }
        if (!trim_copy(text, sizeof(text), raw_text, AI_TEXT_CAP)) { out->dropped++; continue; }
        if (jrefs && cJSON_IsArray(jrefs)) {
            int rc = cJSON_GetArraySize(jrefs);
            for (k = 0; k < rc && nrefs < MAX_AI_REFS; k++) {
                cJSON* r = cJSON_GetArrayItem(jrefs, k);
                const char* rs = NULL;
                char rbuf[200];
                int idx, d, dup = 0;
                if (cJSON_IsString(r) && r->valuestring) rs = r->valuestring;
                else if (cJSON_IsObject(r)) {
                    rs = jstr(r, "ref_id");
                    if (!rs[0]) rs = jstr(r, "id");
                    if (!rs[0]) rs = jstr(r, "ref");
                }
                if (!rs || !rs[0]) continue;
                if (!trim_copy(rbuf, sizeof(rbuf), rs, CAND_REF_CAP - 1)) continue;
                idx = pool_find(pool, rbuf);
                if (idx < 0) { out->bad_refs++; continue; }
                for (d = 0; d < nrefs; d++) { if (ref_idx[d] == idx) { dup = 1; break; } }
                if (dup) continue;
                ref_idx[nrefs++] = idx;
                cite_note_idx(idx, cite_used, cite_order, cite_n);
            }
        }
        if (nrefs == 0) { out->dropped++; continue; }
        o = cJSON_CreateObject();
        if (!o) continue;
        cJSON_AddStringToObject(o, is_risk ? "risk" : "action", text);
        cJSON_AddStringToObject(o, is_risk ? "severity" : "priority", norm_level(raw_level));
        refs_arr = cJSON_CreateArray();
        if (refs_arr) {
            for (k = 0; k < nrefs; k++) {
                cJSON* s = cJSON_CreateString(pool->items[ref_idx[k]].ref_id);
                if (s) cJSON_AddItemToArray(refs_arr, s);
            }
            cJSON_AddItemToObject(o, "refs", refs_arr);
        }
        cJSON_AddItemToArray(dst, o);
        added++;
    }
}

static int normalize_ai(cJSON* model, Pool* pool, AiOut* out) {
    cJSON* jn;
    int cite_used[MAX_CAND];
    int cite_order[MAX_CAND];
    int cite_n = 0, i, nn;
    aiout_init(out);
    memset(cite_used, 0, sizeof(cite_used));
    out->risks = cJSON_CreateArray();
    out->recs = cJSON_CreateArray();
    out->notes = cJSON_CreateArray();
    out->cits = cJSON_CreateArray();
    if (!out->risks || !out->recs || !out->notes || !out->cits) {
        aiout_free(out);
        return 0;
    }
    if (!trim_copy(out->summary, sizeof(out->summary), jstr_any(model, "summary", "ai_summary", "overall"),
                   AI_SUMMARY_CAP)) {
        out->summary[0] = '\0';
    }
    ai_add_items(model, "top_risks", "risks", "risk_items", 1, pool, out->risks, MAX_AI_RISKS, out,
                 cite_used, cite_order, &cite_n);
    ai_add_items(model, "recommendations", "recs", "actions", 0, pool, out->recs, MAX_AI_RECS, out,
                 cite_used, cite_order, &cite_n);
    jn = obj_get(model, "notes");
    if (jn && cJSON_IsArray(jn)) {
        nn = cJSON_GetArraySize(jn);
        for (i = 0; i < nn && cJSON_GetArraySize(out->notes) < MAX_AI_NOTES; i++) {
            cJSON* it = cJSON_GetArrayItem(jn, i);
            const char* raw = NULL;
            char text[640];
            if (cJSON_IsString(it) && it->valuestring) raw = it->valuestring;
            else if (cJSON_IsObject(it)) raw = jstr_any(it, "text", "note", "content");
            if (!raw || !raw[0]) continue;
            if (!trim_copy(text, sizeof(text), raw, AI_NOTE_CAP)) continue;
            {
                cJSON* s = cJSON_CreateString(text);
                if (s) cJSON_AddItemToArray(out->notes, s);
            }
        }
    }
    for (i = 0; i < cite_n; i++) {
        int idx = cite_order[i];
        cJSON* c;
        if (idx < 0 || idx >= pool->n) continue;
        c = cJSON_CreateObject();
        if (!c) continue;
        cJSON_AddStringToObject(c, "ref_id", pool->items[idx].ref_id);
        cJSON_AddStringToObject(c, "type", pool->items[idx].type);
        cJSON_AddStringToObject(c, "title", pool->items[idx].title);
        cJSON_AddStringToObject(c, "snippet", pool->items[idx].snippet);
        cJSON_AddItemToArray(out->cits, c);
    }
    if (!out->summary[0] && cJSON_GetArraySize(out->risks) == 0 && cJSON_GetArraySize(out->recs) == 0) {
        aiout_free(out);
        return 0;
    }
    return 1;
}

/* 尝试把一次模型原始输出解析并规范化；失败返回 0 并给出返回摘要 */
static int ai_parse_and_norm(char* raw, Pool* pool, AiOut* out, char* snip, size_t snipcap) {
    char* cleaned;
    cJSON* parsed;
    AiOut tmp;
    if (snip && snipcap) snip[0] = '\0';
    if (!raw) return 0;
    cleaned = strip_code_fence(raw);
    if (!cleaned[0]) return 0;
    parsed = parse_model_json(cleaned);
    if (!parsed) {
        if (snip && snipcap) clip_utf8(snip, snipcap, cleaned, 180);
        return 0;
    }
    aiout_init(&tmp);
    if (!normalize_ai(parsed, pool, &tmp)) {
        cJSON_Delete(parsed);
        if (snip && snipcap) clip_utf8(snip, snipcap, cleaned, 180);
        return 0;
    }
    cJSON_Delete(parsed);
    *out = tmp;
    return 1;
}

/* ================= Markdown 拼装（C 侧生成，不信任模型 markdown） ================= */
static int jint_of(cJSON* o, const char* k, int def) {
    cJSON* v = obj_get(o, k);
    if (v && cJSON_IsNumber(v)) return (int)v->valuedouble;
    return def;
}

static void md_append_refs(StrBuf* b, cJSON* refs) {
    int i, n = (refs && cJSON_IsArray(refs)) ? cJSON_GetArraySize(refs) : 0;
    int first = 1;
    if (n <= 0) return;
    sb_add(b, "（refs: ");
    for (i = 0; i < n; i++) {
        cJSON* r = cJSON_GetArrayItem(refs, i);
        if (r && cJSON_IsString(r) && r->valuestring && r->valuestring[0]) {
            if (!first) sb_add(b, ", ");
            sb_add(b, r->valuestring);
            first = 0;
        }
    }
    sb_add(b, "）");
}

static char* build_markdown(const CaseInfo* ci, const char* generated_at, cJSON* stats, cJSON* sections,
                            cJSON* missing, cJSON* warnings, const char* ai_summary,
                            cJSON* risks, cJSON* recs, cJSON* notes, cJSON* cits,
                            int ai_enhanced, const char* ai_error) {
    StrBuf b;
    int i, j, n;
    sb_init(&b);
    sb_add(&b, "# 案件终检报告\n\n");
    sb_addf(&b, "- 案件：%s\n", ci->title[0] ? ci->title : ci->id);
    sb_addf(&b, "- 案号 / 案件ID：%s / %s\n", ci->case_no[0] ? ci->case_no : "（无）", ci->id);
    sb_addf(&b, "- 生成时间：%s\n", generated_at ? generated_at : "");
    sb_addf(&b, "- 确定性检查：共 %d 项（正常 %d / 提示 %d / 失败 %d / 未核查 %d），检查项通过率 %d%%\n",
            jint_of(stats, "total", 0), jint_of(stats, "ok", 0), jint_of(stats, "warn", 0),
            jint_of(stats, "fail", 0), jint_of(stats, "unknown", 0), jint_of(stats, "score", 0));
    sb_add(&b, "- 口径：score 仅为 status=ok 的检查项占比，不是案件质量、法律评价或定罪量刑依据。\n\n");
    sb_add(&b, "## 确定性终检\n\n");
    n = sections ? cJSON_GetArraySize(sections) : 0;
    for (i = 0; i < n; i++) {
        cJSON* sec = cJSON_GetArrayItem(sections, i);
        cJSON* checks = obj_get(sec, "checks");
        int nc = checks ? cJSON_GetArraySize(checks) : 0;
        sb_addf(&b, "### %s [%s]\n", jstr(sec, "dimension"), jstr(sec, "status"));
        sb_addf(&b, "%s\n", jstr(sec, "summary"));
        for (j = 0; j < nc; j++) {
            cJSON* c = cJSON_GetArrayItem(checks, j);
            sb_addf(&b, "- [%s] %s：%s", jstr(c, "status"), jstr(c, "item"), jstr(c, "detail"));
            md_append_refs(&b, obj_get(c, "refs"));
            sb_add(&b, "\n");
        }
        sb_add(&b, "\n");
    }
    sb_add(&b, "## AI 总结与整改建议\n\n");
    if (ai_enhanced) {
        sb_add(&b, "### 总体结论\n");
        sb_add(&b, (ai_summary && ai_summary[0]) ? ai_summary : "（无）");
        sb_add(&b, "\n\n");
        sb_addf(&b, "### 主要风险（%d 条）\n", risks ? cJSON_GetArraySize(risks) : 0);
        n = risks ? cJSON_GetArraySize(risks) : 0;
        if (n == 0) sb_add(&b, "- （无）\n");
        for (i = 0; i < n; i++) {
            cJSON* r = cJSON_GetArrayItem(risks, i);
            sb_addf(&b, "- [%s] %s", jstr(r, "severity"), jstr(r, "risk"));
            md_append_refs(&b, obj_get(r, "refs"));
            sb_add(&b, "\n");
        }
        sb_addf(&b, "\n### 整改建议（%d 条）\n", recs ? cJSON_GetArraySize(recs) : 0);
        n = recs ? cJSON_GetArraySize(recs) : 0;
        if (n == 0) sb_add(&b, "- （无）\n");
        for (i = 0; i < n; i++) {
            cJSON* r = cJSON_GetArrayItem(recs, i);
            sb_addf(&b, "- [%s] %s", jstr(r, "priority"), jstr(r, "action"));
            md_append_refs(&b, obj_get(r, "refs"));
            sb_add(&b, "\n");
        }
        sb_addf(&b, "\n### 说明（%d 条）\n", notes ? cJSON_GetArraySize(notes) : 0);
        n = notes ? cJSON_GetArraySize(notes) : 0;
        if (n == 0) sb_add(&b, "- （无）\n");
        for (i = 0; i < n; i++) {
            cJSON* it = cJSON_GetArrayItem(notes, i);
            if (it && cJSON_IsString(it) && it->valuestring) sb_addf(&b, "- %s\n", it->valuestring);
        }
        sb_addf(&b, "\n### 引用（%d 条）\n", cits ? cJSON_GetArraySize(cits) : 0);
        n = cits ? cJSON_GetArraySize(cits) : 0;
        if (n == 0) sb_add(&b, "- （无）\n");
        for (i = 0; i < n; i++) {
            cJSON* c = cJSON_GetArrayItem(cits, i);
            sb_addf(&b, "- [%s] %s（%s）", jstr(c, "type"), jstr(c, "title"), jstr(c, "ref_id"));
            if (jstr(c, "snippet")[0]) sb_addf(&b, "：%s", jstr(c, "snippet"));
            sb_add(&b, "\n");
        }
        sb_add(&b, "\n");
    } else {
        sb_add(&b, "未生成 AI 增强总结：");
        sb_add(&b, (ai_error && ai_error[0]) ? ai_error : "未启用（options.use_ai=false）。");
        sb_add(&b, "\n\n");
    }
    sb_add(&b, "## 缺失数据表\n");
    n = missing ? cJSON_GetArraySize(missing) : 0;
    if (n == 0) sb_add(&b, "- （无）\n");
    for (i = 0; i < n; i++) {
        cJSON* it = cJSON_GetArrayItem(missing, i);
        if (it && cJSON_IsString(it) && it->valuestring) sb_addf(&b, "- %s\n", it->valuestring);
    }
    sb_add(&b, "\n## 警告\n");
    n = warnings ? cJSON_GetArraySize(warnings) : 0;
    if (n == 0) sb_add(&b, "- （无）\n");
    for (i = 0; i < n; i++) {
        cJSON* it = cJSON_GetArrayItem(warnings, i);
        if (it && cJSON_IsString(it) && it->valuestring) sb_addf(&b, "- %s\n", it->valuestring);
    }
    sb_add(&b, "\n> 本报告为确定性规则 + 大模型辅助生成的案件终检清单，仅作办案辅助，须人工逐项复核；不构成法律结论或专业评定。\n");
    if (b.oom) { sb_free(&b); return NULL; }
    return b.p ? b.p : dup_str("");
}

/* ================= 入口 ================= */
char* XzCaseAudit(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* jcase = NULL;
    cJSON* jopts = NULL;
    cJSON* ju = NULL;
    cJSON* sections = NULL;
    cJSON* missing = NULL;
    cJSON* warnings = NULL;
    cJSON* stats = NULL;
    cJSON* risks = NULL;
    cJSON* recs = NULL;
    cJSON* notes = NULL;
    cJSON* cits = NULL;
    cJSON* out = NULL;
    sqlite3_stmt* q = NULL;
    Pool* pool = NULL;
    CaseInfo ci;
    AuditCtx ctx;
    char case_in[160];
    char generated_at[48];
    char ai_summary[AI_SUMMARY_CAP + 16];
    char ai_error[800];
    char ai_error_code[48];
    char* markdown = NULL;
    char* result = NULL;
    char* user_prompt = NULL;
    char* model_out = NULL;
    const char* fail_code = NULL;
    char fail_msg[600];
    int use_ai = 1;
    int locked = 0;
    int ai_enhanced = 0;
    int scan_alloc_ok = 1;

    memset(&ci, 0, sizeof(ci));
    memset(&ctx, 0, sizeof(ctx));
    if (err && err_cap > 0) err[0] = '\0';
    case_in[0] = '\0';
    generated_at[0] = '\0';
    ai_summary[0] = '\0';
    ai_error[0] = '\0';
    ai_error_code[0] = '\0';
    fail_msg[0] = '\0';

    if (!req_json || !req_json[0])
        return err_json("NO_INPUT", "请求体为空：请输入包含 case_id 的 JSON 请求", err, err_cap);
    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return err_json("BAD_REQUEST", "请求体不是合法 JSON 对象", err, err_cap);
    }
    jcase = obj_get(root, "case_id");
    if (!jcase || !cJSON_IsString(jcase) || !jcase->valuestring ||
        !trim_copy(case_in, sizeof(case_in), jcase->valuestring, 128)) {
        cJSON_Delete(root);
        return err_json("BAD_REQUEST", "缺少 case_id 字段或内容为空", err, err_cap);
    }
    jopts = obj_get(root, "options");
    if (jopts && !cJSON_IsNull(jopts)) {
        if (!cJSON_IsObject(jopts)) {
            cJSON_Delete(root);
            return err_json("BAD_REQUEST", "options 必须是 JSON 对象", err, err_cap);
        }
        ju = obj_get(jopts, "use_ai");
        if (ju) {
            if (cJSON_IsBool(ju)) {
                use_ai = cJSON_IsTrue(ju) ? 1 : 0;
            } else if (cJSON_IsNumber(ju) && (ju->valuedouble == 0.0 || ju->valuedouble == 1.0)) {
                use_ai = ju->valuedouble == 0.0 ? 0 : 1;
            } else {
                cJSON_Delete(root);
                return err_json("BAD_REQUEST", "options.use_ai 必须是布尔值或 0/1", err, err_cap);
            }
        }
    }
    if (!g_db) {
        cJSON_Delete(root);
        return err_json("DB_UNAVAILABLE", "数据库未就绪：无法读取案件数据", err, err_cap);
    }

    pool = (Pool*)calloc(1, sizeof(Pool));
    sections = cJSON_CreateArray();
    missing = cJSON_CreateArray();
    warnings = cJSON_CreateArray();
    if (!pool || !sections || !missing || !warnings) {
        fail_code = "DB_UNAVAILABLE";
        snprintf(fail_msg, sizeof(fail_msg), "内存不足，无法初始化终检结果。");
        goto done;
    }

    DbLock();
    locked = 1;
    if (!table_exists_locked("cases")) {
        fail_code = "DB_ERROR";
        snprintf(fail_msg, sizeof(fail_msg), "数据库缺少 cases 表，无法执行案件终检。");
        goto done;
    }
    q = NULL;
    if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(case_no,''), COALESCE(title,''), COALESCE(type,''), COALESCE(status,''), "
            "COALESCE(severity,''), COALESCE(summary,''), COALESCE(occurred_at,''), COALESCE(created_at,''), COALESCE(owner,'') "
            "FROM cases WHERE id=? OR case_no=? ORDER BY CASE WHEN id=? THEN 0 ELSE 1 END LIMIT 1",
            -1, &q, NULL) != SQLITE_OK) {
        fail_code = "DB_ERROR";
        snprintf(fail_msg, sizeof(fail_msg), "cases 表查询失败，无法读取案件信息。");
        goto done;
    }
    S.bind_text(q, 1, case_in, -1, SQLITE_TRANSIENT);
    S.bind_text(q, 2, case_in, -1, SQLITE_TRANSIENT);
    S.bind_text(q, 3, case_in, -1, SQLITE_TRANSIENT);
    if (S.step(q) != SQLITE_ROW) {
        S.finalize(q);
        q = NULL;
        fail_code = "CASE_NOT_FOUND";
        snprintf(fail_msg, sizeof(fail_msg), "案件不存在：未在案件库中找到 case_id/案号 %s", case_in);
        goto done;
    }
    trim_copy(ci.id, sizeof(ci.id), txt_col(q, 0), 127);
    trim_copy(ci.case_no, sizeof(ci.case_no), txt_col(q, 1), 127);
    trim_copy(ci.title, sizeof(ci.title), txt_col(q, 2), 300);
    trim_copy(ci.type, sizeof(ci.type), txt_col(q, 3), 90);
    trim_copy(ci.status, sizeof(ci.status), txt_col(q, 4), 90);
    trim_copy(ci.severity, sizeof(ci.severity), txt_col(q, 5), 90);
    trim_copy(ci.summary, sizeof(ci.summary), txt_col(q, 6), 1300);
    trim_copy(ci.occurred_at, sizeof(ci.occurred_at), txt_col(q, 7), 60);
    trim_copy(ci.created_at, sizeof(ci.created_at), txt_col(q, 8), 60);
    trim_copy(ci.owner, sizeof(ci.owner), txt_col(q, 9), 90);
    S.finalize(q);
    q = NULL;
    if (!ci.id[0]) {
        fail_code = "DB_ERROR";
        snprintf(fail_msg, sizeof(fail_msg), "案件记录缺少 id，无法继续终检。");
        goto done;
    }

    ctx.ci = &ci;
    ctx.pool = pool;
    ctx.missing = missing;
    ctx.warnings = warnings;
    time_fill(&ctx);
    snprintf(generated_at, sizeof(generated_at), "%04d-%02d-%02d %02d:%02d:%02d",
             ctx.now_y, ctx.now_m, ctx.now_d, ctx.now_hh, ctx.now_mi, ctx.now_ss);
    add_case_candidate(pool, &ci);

    {
        cJSON* s;
        s = scan_evidence(&ctx); if (s) cJSON_AddItemToArray(sections, s); else scan_alloc_ok = 0;
        s = scan_custody(&ctx); if (s) cJSON_AddItemToArray(sections, s); else scan_alloc_ok = 0;
        s = scan_deadlines(&ctx); if (s) cJSON_AddItemToArray(sections, s); else scan_alloc_ok = 0;
        s = scan_conflicts(&ctx); if (s) cJSON_AddItemToArray(sections, s); else scan_alloc_ok = 0;
        s = scan_documents(&ctx); if (s) cJSON_AddItemToArray(sections, s); else scan_alloc_ok = 0;
        s = scan_timeline(&ctx); if (s) cJSON_AddItemToArray(sections, s); else scan_alloc_ok = 0;
        s = scan_interrogation(&ctx); if (s) cJSON_AddItemToArray(sections, s); else scan_alloc_ok = 0;
        s = scan_clues_todos(&ctx); if (s) cJSON_AddItemToArray(sections, s); else scan_alloc_ok = 0;
        s = scan_scene(&ctx); if (s) cJSON_AddItemToArray(sections, s); else scan_alloc_ok = 0;
        s = scan_other(&ctx); if (s) cJSON_AddItemToArray(sections, s); else scan_alloc_ok = 0;
    }
    if (!scan_alloc_ok) {
        fail_code = "DB_UNAVAILABLE";
        snprintf(fail_msg, sizeof(fail_msg), "内存不足，未能完成全部终检分区。");
        goto done;
    }
    if (pool->overflow) {
        note_warning(warnings, "候选池达到上限（240 条 / 40000 字节），部分真实条目未纳入 AI 候选；确定性检查结果不受影响。");
    }
    stats = compute_stats(sections);
    if (!stats) {
        fail_code = "DB_UNAVAILABLE";
        snprintf(fail_msg, sizeof(fail_msg), "内存不足，无法统计终检结果。");
        goto done;
    }

    DbUnlock();
    locked = 0;

    risks = cJSON_CreateArray();
    recs = cJSON_CreateArray();
    notes = cJSON_CreateArray();
    cits = cJSON_CreateArray();
    if (!risks || !recs || !notes || !cits) {
        fail_code = "DB_UNAVAILABLE";
        snprintf(fail_msg, sizeof(fail_msg), "内存不足，无法初始化 AI 结果字段。");
        goto done;
    }

    if (use_ai) {
        if (!AiHasDeepSeek()) {
            snprintf(ai_error_code, sizeof(ai_error_code), "LLM_UNAVAILABLE");
            snprintf(ai_error, sizeof(ai_error),
                     "大模型未配置：未配置 DeepSeek API Key（案件 %s），请在设置中配置大模型/DeepSeek；确定性终检结果不受影响。",
                     ci.id);
        } else {
            char merr[512];
            char last_snip[240];
            int rc;
            int handled = 0;
            merr[0] = '\0';
            last_snip[0] = '\0';
            user_prompt = build_user_prompt(&ci, sections, stats, pool, 0);
            if (!user_prompt) {
                snprintf(ai_error_code, sizeof(ai_error_code), "LLM_ERROR");
                snprintf(ai_error, sizeof(ai_error), "构造大模型请求失败（内存不足）；确定性终检结果不受影响。");
                handled = 1;
            } else {
                model_out = (char*)malloc(MODEL_OUT_CAP);
                if (!model_out) {
                    snprintf(ai_error_code, sizeof(ai_error_code), "LLM_ERROR");
                    snprintf(ai_error, sizeof(ai_error), "内存不足，无法调用大模型；确定性终检结果不受影响。");
                    handled = 1;
                } else {
                    model_out[0] = '\0';
                    rc = AiJsonSimpleRoleMax("chat", ci.id, SYS_PROMPT, user_prompt, 4096,
                                             model_out, MODEL_OUT_CAP, merr, (int)sizeof(merr));
                    free(user_prompt); user_prompt = NULL;
                    if (!rc) {
                        if (!AiHasDeepSeek() || strstr(merr, "未配置")) {
                            snprintf(ai_error_code, sizeof(ai_error_code), "LLM_UNAVAILABLE");
                            snprintf(ai_error, sizeof(ai_error),
                                     "大模型未配置或不可用：%s（请在设置中配置大模型/DeepSeek 后重试）；确定性终检结果不受影响。",
                                     merr[0] ? merr : "未配置 DeepSeek API Key");
                        } else {
                            snprintf(ai_error_code, sizeof(ai_error_code), "LLM_ERROR");
                            snprintf(ai_error, sizeof(ai_error),
                                     "调用大模型失败：%s（请检查网络连接与模型配置）；确定性终检结果不受影响。",
                                     merr[0] ? merr : "未知错误");
                        }
                        handled = 1;
                    } else {
                        AiOut ao;
                        aiout_init(&ao);
                        if (ai_parse_and_norm(model_out, pool, &ao, last_snip, sizeof(last_snip))) {
                            ai_enhanced = 1;
                            ai_error[0] = '\0';
                            ai_error_code[0] = '\0';
                            snprintf(ai_summary, sizeof(ai_summary), "%s", ao.summary);
                            cJSON_Delete(risks); risks = ao.risks;
                            cJSON_Delete(recs); recs = ao.recs;
                            cJSON_Delete(notes); notes = ao.notes;
                            cJSON_Delete(cits); cits = ao.cits;
                            ao.risks = ao.recs = ao.notes = ao.cits = NULL;
                            if (ao.dropped > 0 || ao.bad_refs > 0) {
                                char w[320];
                                snprintf(w, sizeof(w),
                                         "AI 引用校验：剔除 %d 个不在候选池的 ref，丢弃 %d 条无有效引用的 top_risks/recommendations 条目。",
                                         ao.bad_refs, ao.dropped);
                                note_warning(warnings, w);
                            }
                            aiout_free(&ao);
                            handled = 1;
                        } else {
                            aiout_free(&ao);
                            /* 截断/解析失败：max_tokens=8192 + 压缩提示重试 1 次 */
                            model_out[0] = '\0';
                            merr[0] = '\0';
                            user_prompt = build_user_prompt(&ci, sections, stats, pool, 1);
                            if (!user_prompt) {
                                snprintf(ai_error_code, sizeof(ai_error_code), "LLM_ERROR");
                                snprintf(ai_error, sizeof(ai_error),
                                         "构造重试请求失败（内存不足）；确定性终检结果不受影响。");
                                handled = 1;
                            } else {
                                rc = AiJsonSimpleRoleMax("chat", ci.id, SYS_PROMPT, user_prompt, 8192,
                                                         model_out, MODEL_OUT_CAP, merr, (int)sizeof(merr));
                                free(user_prompt); user_prompt = NULL;
                                if (!rc) {
                                    if (!AiHasDeepSeek() || strstr(merr, "未配置")) {
                                        snprintf(ai_error_code, sizeof(ai_error_code), "LLM_UNAVAILABLE");
                                        snprintf(ai_error, sizeof(ai_error),
                                                 "大模型重试时不可用：%s；确定性终检结果不受影响。",
                                                 merr[0] ? merr : "未配置 DeepSeek API Key");
                                    } else {
                                        snprintf(ai_error_code, sizeof(ai_error_code), "LLM_ERROR");
                                        snprintf(ai_error, sizeof(ai_error),
                                                 "重试调用大模型失败：%s；确定性终检结果不受影响。",
                                                 merr[0] ? merr : "未知错误");
                                    }
                                    handled = 1;
                                } else {
                                    aiout_init(&ao);
                                    last_snip[0] = '\0';
                                    if (ai_parse_and_norm(model_out, pool, &ao, last_snip, sizeof(last_snip))) {
                                        ai_enhanced = 1;
                                        ai_error[0] = '\0';
                                        ai_error_code[0] = '\0';
                                        snprintf(ai_summary, sizeof(ai_summary), "%s", ao.summary);
                                        cJSON_Delete(risks); risks = ao.risks;
                                        cJSON_Delete(recs); recs = ao.recs;
                                        cJSON_Delete(notes); notes = ao.notes;
                                        cJSON_Delete(cits); cits = ao.cits;
                                        ao.risks = ao.recs = ao.notes = ao.cits = NULL;
                                        if (ao.dropped > 0 || ao.bad_refs > 0) {
                                            char w[320];
                                            snprintf(w, sizeof(w),
                                                     "AI 引用校验：剔除 %d 个不在候选池的 ref，丢弃 %d 条无有效引用的 top_risks/recommendations 条目。",
                                                     ao.bad_refs, ao.dropped);
                                            note_warning(warnings, w);
                                        }
                                        aiout_free(&ao);
                                    } else {
                                        aiout_free(&ao);
                                        snprintf(ai_error_code, sizeof(ai_error_code), "LLM_INVALID_JSON");
                                        snprintf(ai_error, sizeof(ai_error),
                                                 "大模型返回内容不是合法 JSON 或缺少有效字段（已按 8192 tokens + 压缩提示重试 1 次）：%s；确定性终检结果不受影响。",
                                                 last_snip[0] ? last_snip : "（空）");
                                    }
                                    handled = 1;
                                }
                            }
                        }
                    }
                }
            }
            (void)handled;
        }
    }

    markdown = build_markdown(&ci, generated_at, stats, sections, missing, warnings, ai_summary,
                              risks, recs, notes, cits, ai_enhanced, ai_error);
    if (!markdown) {
        fail_code = "DB_UNAVAILABLE";
        snprintf(fail_msg, sizeof(fail_msg), "内存不足，无法拼装 Markdown 终检报告。");
        goto done;
    }

    out = cJSON_CreateObject();
    if (!out) {
        fail_code = "DB_UNAVAILABLE";
        snprintf(fail_msg, sizeof(fail_msg), "内存不足，无法序列化终检结果。");
        goto done;
    }
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "tool", TOOL_NAME);
    cJSON_AddStringToObject(out, "case_id", ci.id);
    cJSON_AddStringToObject(out, "case_no", ci.case_no);
    cJSON_AddStringToObject(out, "case_title", ci.title);
    cJSON_AddStringToObject(out, "generated_at", generated_at);
    cJSON_AddItemToObject(out, "stats", stats); stats = NULL;
    cJSON_AddItemToObject(out, "sections", sections); sections = NULL;
    cJSON_AddItemToObject(out, "missing_tables", missing); missing = NULL;
    cJSON_AddItemToObject(out, "warnings", warnings); warnings = NULL;
    cJSON_AddStringToObject(out, "ai_summary", ai_summary);
    cJSON_AddItemToObject(out, "top_risks", risks); risks = NULL;
    cJSON_AddItemToObject(out, "recommendations", recs); recs = NULL;
    cJSON_AddItemToObject(out, "notes", notes); notes = NULL;
    cJSON_AddItemToObject(out, "citations", cits); cits = NULL;
    cJSON_AddNumberToObject(out, "candidate_count", pool ? pool->n : 0);
    cJSON_AddBoolToObject(out, "ai_enhanced", ai_enhanced ? 1 : 0);
    cJSON_AddStringToObject(out, "ai_error", ai_error);
    cJSON_AddStringToObject(out, "ai_error_code", ai_error_code);
    cJSON_AddStringToObject(out, "markdown", markdown);
    cJSON_AddBoolToObject(out, "requires_human_review", 1);
    result = cJSON_PrintUnformatted(out);

done:
    if (locked) DbUnlock();
    if (q) S.finalize(q);
    if (out) cJSON_Delete(out);
    if (stats) cJSON_Delete(stats);
    if (sections) cJSON_Delete(sections);
    if (missing) cJSON_Delete(missing);
    if (warnings) cJSON_Delete(warnings);
    if (risks) cJSON_Delete(risks);
    if (recs) cJSON_Delete(recs);
    if (notes) cJSON_Delete(notes);
    if (cits) cJSON_Delete(cits);
    if (markdown) free(markdown);
    if (user_prompt) free(user_prompt);
    if (model_out) free(model_out);
    if (pool) free(pool);
    if (root) cJSON_Delete(root);
    if (fail_code) {
        if (result) { free(result); result = NULL; }
        return err_json(fail_code, fail_msg[0] ? fail_msg : "案件终检失败", err, err_cap);
    }
    if (!result) {
        return err_json("DB_UNAVAILABLE", "终检结果序列化失败（内存不足）", err, err_cap);
    }
    return result;
}

