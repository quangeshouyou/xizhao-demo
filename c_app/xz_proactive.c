/* xz_proactive.c - 犀照「案件主动助手」（真实 DB 主动提醒扫描 + 已读确认，C99 / 双端同源）
 *
 * 入口：
 *   XzProactiveScan 只读扫描真实 DB，按确定性规则生成主动提醒（不调用大模型、不访问网络）。
 *   XzProactiveAck  重新扫描确认 id 真实存在后，真实写入 proactive_acks 并在同一事务内写审计。
 * 详细规则/请求/响应/错误码/限制见 xz_proactive.h。
 * 约束：仅依赖 db.h / cJSON；无多字节字符常量；除两个入口外全部 static。
 */
#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <time.h>
#include "db.h"
#include "cJSON.h"
#include "xz_proactive.h"

/* ================= 常量 ================= */
#define PA_MAX_ITEMS     4000
#define PA_TITLE_MAX     280
#define PA_DETAIL_MAX    1400
#define PA_ACTION_MAX    320
#define PA_CASE_MAX      128
#define PA_REF_MAX       280
#define PA_NOTE_MAX      280
#define PA_ACTOR_MAX     64
#define PA_MAX_LOAD      20000
#define PA_TODO_STUCK_HOURS 24.0
#define PA_DEFAULT_LIMIT 50
#define PA_MAX_LIMIT     500
#define PA_DEFAULT_HORIZON 72
#define PA_DEFAULT_TODO_TIMEOUT 24

static const char* const PA_TOOL_SCAN = "proactive_scan";
static const char* const PA_TOOL_ACK  = "proactive_ack";

static const char* const PA_KINDS[7] = {
    "deadline", "todo", "conflict", "evidence", "document", "recon", "other"
};
static const char* const PA_SEVS[4] = { "critical", "high", "medium", "low" };

/* ================= 数据结构 ================= */
typedef struct {
    char id[PA_REF_MAX];
    char kind[16];
    char severity[12];
    char title[PA_TITLE_MAX];
    char detail[PA_DETAIL_MAX];
    char case_id[PA_CASE_MAX];
    char case_no[96];
    char case_title[220];
    char source[40];
    char ref[PA_REF_MAX];
    char suggested_action[PA_ACTION_MAX];
    char created_at[40];
    int acked;
    char acked_at[40];
    char acked_by[80];
} PaItem;

typedef struct {
    char id[PA_CASE_MAX];
    char no[96];
    char title[220];
} PaCase;

typedef struct {
    char item_id[PA_REF_MAX];
    char acked_at[40];
    char actor[80];
} PaAck;

typedef struct {
    PaItem* items;
    int n, cap;
    PaCase* cases;
    int ncase, ccase;
    PaAck* acks;
    int nack, cack;
    char (*cust_ids)[PA_CASE_MAX];
    int ncust, ccust;
    cJSON* warnings;
    int horizon;
    int todo_timeout;
    long long now_ep;
    int case_filter;
    char real_case[PA_CASE_MAX];
    int deadline_unparsable;
    int todo_unparsable;
    int any_sql_err;
    char errm[420];
} PaCtx;

/* ================= 基础工具 ================= */
static void pa_err(char* err, int ecap, const char* code, const char* msg) {
    if (err && ecap > 0) {
        snprintf(err, (size_t)ecap, "%s: %s", code ? code : "DB_ERROR", msg ? msg : "");
        err[ecap - 1] = 0;
    }
}

static char* pa_fail_json(const char* tool, const char* code, const char* msg, char* err, int ecap) {
    cJSON* r;
    char* out;
    const char* c = (code && code[0]) ? code : "DB_ERROR";
    const char* m = (msg && msg[0]) ? msg : "主动助手处理失败";
    pa_err(err, ecap, c, m);
    r = cJSON_CreateObject();
    if (!r) return _strdup("{\"ok\":false,\"code\":\"DB_ERROR\",\"message\":\"内存不足\",\"error\":\"内存不足\"}");
    cJSON_AddBoolToObject(r, "ok", 0);
    cJSON_AddStringToObject(r, "tool", tool ? tool : PA_TOOL_SCAN);
    cJSON_AddStringToObject(r, "code", c);
    cJSON_AddStringToObject(r, "message", m);
    cJSON_AddStringToObject(r, "error", m);
    out = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return out ? out : _strdup("{\"ok\":false,\"code\":\"DB_ERROR\",\"message\":\"内存不足\",\"error\":\"内存不足\"}");
}

static cJSON* pa_get(cJSON* o, const char* k) {
    return (o && cJSON_IsObject(o)) ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
}

static const char* pa_jstr(cJSON* o, const char* k) {
    cJSON* v = pa_get(o, k);
    if (v && cJSON_IsString(v) && v->valuestring) return v->valuestring;
    return "";
}

static int pa_bool_of(cJSON* o, const char* k, int def) {
    cJSON* v = pa_get(o, k);
    if (!v) return def;
    if (cJSON_IsBool(v)) return cJSON_IsTrue(v) ? 1 : 0;
    if (cJSON_IsNumber(v)) return v->valuedouble != 0.0 ? 1 : 0;
    if (cJSON_IsString(v) && v->valuestring) {
        if (!strcmp(v->valuestring, "true") || !strcmp(v->valuestring, "1")) return 1;
        if (!strcmp(v->valuestring, "false") || !strcmp(v->valuestring, "0")) return 0;
    }
    return def;
}

/* UTF-8 安全截断 + 控制字符/非法序列清洗（不切坏汉字） */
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

static void sappend(char* buf, size_t cap, const char* s) {
    size_t n;
    if (!buf || cap == 0 || !s || !s[0]) return;
    n = strlen(buf);
    if (n + 1 >= cap) return;
    snprintf(buf + n, cap - n, "%s", s);
}

/* 去首尾空白 + UTF-8 截断；返回 1 表示结果非空 */
static int trim_copy(char* dst, size_t cap, const char* src, size_t max_bytes) {
    char tmp[2048];
    char* p;
    size_t n;
    if (!dst || cap == 0) return 0;
    dst[0] = '\0';
    if (!src) return 0;
    clip_utf8(tmp, sizeof(tmp), src, max_bytes < sizeof(tmp) - 1 ? max_bytes : sizeof(tmp) - 1);
    p = tmp;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    n = strlen(p);
    while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t' || p[n - 1] == '\r' || p[n - 1] == '\n')) p[--n] = '\0';
    if (!n) return 0;
    snprintf(dst, cap, "%s", p);
    return dst[0] ? 1 : 0;
}

static const char* pa_txt_col(sqlite3_stmt* st, int idx) {
    const unsigned char* v = S.column_text(st, idx);
    return v ? (const char*)v : "";
}

static int pa_strcaseeq(const char* a, const char* b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++; b++;
    }
    return *a == 0 && *b == 0;
}

static void pa_warn(PaCtx* c, const char* fmt, ...) {
    char buf[512];
    va_list ap;
    if (!c || !c->warnings) return;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    buf[sizeof(buf) - 1] = 0;
    cJSON_AddItemToArray(c->warnings, cJSON_CreateString(buf));
}

/* ================= 时间解析（UTC / 不依赖时区，规则同 xz_deadlinewatch） ================= */
static long long pa_days_from_civil(int y, int m, int d) {
    long long yy = (long long)y - (m <= 2 ? 1 : 0);
    long long era = (yy >= 0 ? yy : yy - 399) / 400;
    unsigned yoe = (unsigned)(yy - era * 400);
    unsigned doy = (unsigned)((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (long long)doe - 719468;
}

static void pa_civil_from_days(long long z, int* yy, int* mm, int* dd) {
    long long era;
    unsigned doe, yoe, doy, mp;
    long long y;
    z += 719468;
    era = (z >= 0 ? z : z - 146096) / 146097;
    doe = (unsigned)(z - era * 146097);
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = (long long)yoe + era * 400;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153;
    *dd = (int)(doy - (153 * mp + 2) / 5 + 1);
    *mm = (int)(mp + (mp < 10 ? 3 : -9));
    *yy = (int)(y + (*mm <= 2 ? 1 : 0));
}

static int pa_days_in_month(int y, int m) {
    static const int dm[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (m < 1 || m > 12) return 0;
    if (m == 2) {
        int leap = ((y % 4 == 0 && y % 100 != 0) || (y % 400 == 0)) ? 1 : 0;
        return 28 + leap;
    }
    return dm[m - 1];
}

static void pa_format_epoch(long long ep, char norm[24]) {
    long long days = ep / 86400;
    long long rem = ep % 86400;
    int y, m, d, hh, mi, ss;
    if (rem < 0) { rem += 86400; days -= 1; }
    pa_civil_from_days(days, &y, &m, &d);
    hh = (int)(rem / 3600);
    mi = (int)((rem % 3600) / 60);
    ss = (int)(rem % 60);
    snprintf(norm, 24, "%04d-%02d-%02d %02d:%02d:%02d", y, m, d, hh, mi, ss);
}

static int pa_read_digits(const char** p, int min_n, int max_n, int* out) {
    const char* s = *p;
    int n = 0, v = 0;
    while (n < max_n && s[n] >= '0' && s[n] <= '9') { v = v * 10 + (s[n] - '0'); n++; }
    if (n < min_n) return 0;
    *p = s + n;
    *out = v;
    return 1;
}

/* 解析时间字符串（数字时间戳 / YYYY-MM-DD HH:MM[:SS] 等，无时区按 UTC）；
 * 成功返回 1 并写 norm + epoch。 */
static int pa_parse_ts(const char* raw, char norm[24], long long* epoch_out) {
    char buf[128];
    char* p;
    size_t len;
    int i, nd = 0, numeric = 1;
    const char* q;
    int y, m, d, hh = 0, mm = 0, ss = 0;
    long long ep, days;
    int tz_min = 0;

    if (!raw || !raw[0]) return 0;
    clip_utf8(buf, sizeof(buf), raw, 110);
    p = buf;
    while (*p == ' ' || *p == '\t') p++;
    len = strlen(p);
    while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t' || p[len - 1] == '\r' || p[len - 1] == '\n')) p[--len] = '\0';
    if (!len) return 0;

    for (i = 0; i < (int)len; i++) {
        if (p[i] >= '0' && p[i] <= '9') { nd++; continue; }
        if (p[i] == '.' && nd > 0) {
            int k, ok = 1;
            for (k = i + 1; k < (int)len; k++) {
                if (!(p[k] >= '0' && p[k] <= '9')) { ok = 0; break; }
            }
            if (!ok) numeric = 0;
            break;
        }
        numeric = 0;
        break;
    }
    if (numeric && nd > 0) {
        long long v = 0;
        for (i = 0; i < (int)len && p[i] >= '0' && p[i] <= '9'; i++) {
            if (v > 400000000000000000LL) return 0;
            v = v * 10 + (p[i] - '0');
        }
        if (v >= 1000000000000000LL) v /= 1000000LL;
        else if (v >= 100000000000LL) v /= 1000LL;
        if (v < -62135596800LL || v > 253402300799LL) return 0;
        pa_format_epoch(v, norm);
        if (epoch_out) *epoch_out = v;
        return 1;
    }

    q = p;
    if (!pa_read_digits(&q, 4, 4, &y)) return 0;
    if (*q == '-' || *q == '/') q++;
    else return 0;
    if (!pa_read_digits(&q, 1, 2, &m)) return 0;
    if (*q == '-' || *q == '/') q++;
    else return 0;
    if (!pa_read_digits(&q, 1, 2, &d)) return 0;
    while (*q == ' ' || *q == '\t' || *q == 'T' || *q == 't') q++;
    if (*q >= '0' && *q <= '9') {
        if (!pa_read_digits(&q, 1, 2, &hh)) return 0;
        if (*q != ':') return 0;
        q++;
        if (!pa_read_digits(&q, 1, 2, &mm)) return 0;
        if (*q == ':') {
            q++;
            if (!pa_read_digits(&q, 1, 2, &ss)) return 0;
            if (*q == '.') {
                q++;
                while (*q >= '0' && *q <= '9') q++;
            }
        }
    }
    while (*q == ' ' || *q == '\t') q++;
    if (*q == 'Z' || *q == 'z') { q++; }
    else if (*q == '+' || *q == '-') {
        int sign = (*q == '-') ? -1 : 1;
        int th = 0, tm = 0;
        q++;
        if (pa_read_digits(&q, 1, 2, &th)) {
            if (*q == ':') q++;
            if (!pa_read_digits(&q, 0, 2, &tm)) tm = 0;
            if (th > 23 || tm > 59) return 0;
            tz_min = sign * (th * 60 + tm);
        } else return 0;
    }
    if (*q != '\0') return 0;
    if (y < 1000 || y > 9999) return 0;
    if (m < 1 || m > 12) return 0;
    if (d < 1 || d > pa_days_in_month(y, m)) return 0;
    if (hh > 23 || mm > 59 || ss > 59) return 0;
    days = pa_days_from_civil(y, m, d);
    ep = days * 86400 + (long long)hh * 3600 + (long long)mm * 60 + ss - (long long)tz_min * 60;
    pa_format_epoch(ep, norm);
    if (epoch_out) *epoch_out = ep;
    return 1;
}

/* ================= 状态判定 ================= */
static void pa_upper(char* dst, size_t cap, const char* src) {
    size_t i;
    clip_utf8(dst, cap, src ? src : "", cap - 1);
    for (i = 0; dst[i]; i++) {
        if (dst[i] >= 'a' && dst[i] <= 'z') dst[i] = (char)(dst[i] - 'a' + 'A');
    }
}

static int pa_status_is_done(const char* status) {
    char up[64];
    if (!status || !status[0]) return 0;
    pa_upper(up, sizeof(up), status);
    if (!strcmp(up, "DONE") || !strcmp(up, "COMPLETED") || !strcmp(up, "COMPLETE") ||
        !strcmp(up, "FINISHED") || !strcmp(up, "CLOSED") || !strcmp(up, "CANCELLED") ||
        !strcmp(up, "CANCELED") || !strcmp(up, "VOID") || !strcmp(up, "ARCHIVED") ||
        !strcmp(up, "已办结") || !strcmp(up, "已完成") || !strcmp(up, "已取消") ||
        !strcmp(up, "已作废") || !strcmp(up, "办结") || !strcmp(up, "完成")) return 1;
    return 0;
}

static int pa_conflict_resolved(const char* status) {
    char up[64];
    if (!status || !status[0]) return 0;
    pa_upper(up, sizeof(up), status);
    if (!strcmp(up, "RESOLVED") || !strcmp(up, "CLOSED") || !strcmp(up, "DISMISSED") ||
        !strcmp(up, "IGNORED") || !strcmp(up, "DONE") || !strcmp(up, "INVALID") ||
        !strcmp(up, "DUPLICATE") || !strcmp(up, "CANCELLED") || !strcmp(up, "CANCELED") ||
        !strcmp(up, "已解决") || !strcmp(up, "已关闭") || !strcmp(up, "已处理") ||
        !strcmp(up, "已忽略") || !strcmp(up, "已作废")) return 1;
    return 0;
}

static int pa_evidence_sealed(const char* status) {
    char up[64];
    if (!status || !status[0]) return 0;
    pa_upper(up, sizeof(up), status);
    if (!strcmp(up, "SEALED") || !strcmp(up, "ARCHIVED") || !strcmp(up, "STORED") ||
        !strcmp(up, "SEALED_FINAL") || !strcmp(up, "FROZEN") ||
        !strcmp(up, "已封存") || !strcmp(up, "封存")) return 1;
    return 0;
}

static int pa_is_draft(const char* status) {
    char up[64];
    if (!status || !status[0]) return 0;
    pa_upper(up, sizeof(up), status);
    return (!strcmp(up, "DRAFT") || !strcmp(up, "草稿") || !strcmp(up, "TODO")) ? 1 : 0;
}

static int pa_recon_failed(const char* status) {
    char up[64];
    if (!status || !status[0]) return 0;
    pa_upper(up, sizeof(up), status);
    if (!strcmp(up, "FAILED") || !strcmp(up, "ERROR") || !strcmp(up, "ERRORED") ||
        !strcmp(up, "FAILED_RETRY") || !strcmp(up, "CANCELLED") || !strcmp(up, "CANCELED") ||
        !strcmp(up, "TIMEOUT") || !strcmp(up, "ABORTED") ||
        !strcmp(up, "异常") || !strcmp(up, "失败")) return 1;
    return 0;
}

static int pa_recon_stuck_status(const char* status) {
    char up[64];
    if (!status || !status[0]) return 0;
    pa_upper(up, sizeof(up), status);
    return (!strcmp(up, "RUNNING") || !strcmp(up, "PENDING") || !strcmp(up, "QUEUED") ||
            !strcmp(up, "PROCESSING") || !strcmp(up, "IN_PROGRESS")) ? 1 : 0;
}

/* ================= DB 元信息辅助（持锁调用） ================= */
static int pa_table_exists_locked(const char* name) {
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

static int pa_col_exists_locked(const char* table, const char* col) {
    char sql[128];
    sqlite3_stmt* st = NULL;
    int found = 0;
    if (!g_db || !table || !col) return 0;
    snprintf(sql, sizeof(sql), "PRAGMA table_info(%s)", table);
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        while (S.step(st) == SQLITE_ROW) {
            const char* nm = pa_txt_col(st, 1);
            if (nm && strcmp(nm, col) == 0) { found = 1; break; }
        }
        S.finalize(st);
    }
    return found;
}

static const char* pa_pick_col_locked(const char* table, const char* const* names, int cnt) {
    int i;
    for (i = 0; i < cnt; i++) {
        if (pa_col_exists_locked(table, names[i])) return names[i];
    }
    return NULL;
}

/* ================= 容器 / 索引 ================= */
static PaItem* pa_add(PaCtx* c) {
    if (!c || c->n >= PA_MAX_ITEMS) return NULL;
    if (c->n >= c->cap) {
        int nc = c->cap ? c->cap * 2 : 64;
        PaItem* na;
        if (nc > PA_MAX_ITEMS) nc = PA_MAX_ITEMS;
        if (nc <= c->n) return NULL;
        na = (PaItem*)realloc(c->items, (size_t)nc * sizeof(PaItem));
        if (!na) return NULL;
        c->items = na;
        c->cap = nc;
    }
    memset(&c->items[c->n], 0, sizeof(PaItem));
    return &c->items[c->n++];
}

static PaCase* pa_find_case(PaCtx* c, const char* id) {
    int i;
    if (!c || !id || !id[0]) return NULL;
    for (i = 0; i < c->ncase; i++) {
        if (strcmp(c->cases[i].id, id) == 0) return &c->cases[i];
    }
    return NULL;
}

static void pa_apply_case(PaCtx* c, PaItem* it) {
    PaCase* cs;
    if (!it || !it->case_id[0]) return;
    cs = pa_find_case(c, it->case_id);
    if (cs) {
        snprintf(it->case_no, sizeof(it->case_no), "%s", cs->no);
        snprintf(it->case_title, sizeof(it->case_title), "%s", cs->title);
    }
}

static PaAck* pa_find_ack(PaCtx* c, const char* item_id) {
    int i;
    if (!c || !item_id || !item_id[0]) return NULL;
    for (i = 0; i < c->nack; i++) {
        if (strcmp(c->acks[i].item_id, item_id) == 0) return &c->acks[i];
    }
    return NULL;
}

static void pa_apply_ack(PaCtx* c, PaItem* it) {
    PaAck* a = pa_find_ack(c, it->id);
    if (a) {
        it->acked = 1;
        snprintf(it->acked_at, sizeof(it->acked_at), "%s", a->acked_at);
        snprintf(it->acked_by, sizeof(it->acked_by), "%s", a->actor);
    }
}

static int pa_has_custody(PaCtx* c, const char* ev_id) {
    int i;
    if (!c || !ev_id || !ev_id[0]) return 0;
    for (i = 0; i < c->ncust; i++) {
        if (strcmp(c->cust_ids[i], ev_id) == 0) return 1;
    }
    return 0;
}

/* 统一填充条目通用字段 */
static void pa_fill_common(PaCtx* c, PaItem* it, const char* kind, const char* severity,
                           const char* prefix, const char* pk, const char* source,
                           const char* title, const char* detail, const char* action,
                           const char* created_at, const char* case_id) {
    snprintf(it->kind, sizeof(it->kind), "%s", kind);
    snprintf(it->severity, sizeof(it->severity), "%s", severity);
    snprintf(it->ref, sizeof(it->ref), "%s%s", prefix, pk ? pk : "");
    snprintf(it->id, sizeof(it->id), "%s", it->ref);
    snprintf(it->source, sizeof(it->source), "%s", source);
    clip_utf8(it->title, sizeof(it->title), title, PA_TITLE_MAX - 4);
    clip_utf8(it->detail, sizeof(it->detail), detail, PA_DETAIL_MAX - 4);
    clip_utf8(it->suggested_action, sizeof(it->suggested_action), action, PA_ACTION_MAX - 4);
    clip_utf8(it->created_at, sizeof(it->created_at), created_at ? created_at : "", 40);
    trim_copy(it->case_id, sizeof(it->case_id), case_id, PA_CASE_MAX - 4);
    pa_apply_case(c, it);
    pa_apply_ack(c, it);
}

/* ================= 加载辅助数据（持锁） ================= */
static void pa_load_cases_locked(PaCtx* c) {
    sqlite3_stmt* st = NULL;
    int has_no, has_title;
    char sql[256];
    if (!pa_table_exists_locked("cases")) {
        pa_warn(c, "cases 表缺失：案号与案名无法显示");
        return;
    }
    has_no = pa_col_exists_locked("cases", "case_no");
    has_title = pa_col_exists_locked("cases", "title");
    snprintf(sql, sizeof(sql), "SELECT COALESCE(id,''), %s, %s FROM cases LIMIT %d",
             has_no ? "COALESCE(case_no,'')" : "''",
             has_title ? "COALESCE(title,'')" : "''", PA_MAX_LOAD);
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) return;
    while (S.step(st) == SQLITE_ROW) {
        if (c->ncase >= c->ccase) {
            int nc = c->ccase ? c->ccase * 2 : 64;
            PaCase* na = (PaCase*)realloc(c->cases, (size_t)nc * sizeof(PaCase));
            if (!na) break;
            c->cases = na;
            c->ccase = nc;
        }
        {
            PaCase* cs = &c->cases[c->ncase];
            memset(cs, 0, sizeof(*cs));
            trim_copy(cs->id, sizeof(cs->id), pa_txt_col(st, 0), PA_CASE_MAX - 4);
            trim_copy(cs->no, sizeof(cs->no), pa_txt_col(st, 1), 90);
            trim_copy(cs->title, sizeof(cs->title), pa_txt_col(st, 2), 210);
            if (cs->id[0]) c->ncase++;
        }
    }
    S.finalize(st);
}

static void pa_load_acks_locked(PaCtx* c) {
    sqlite3_stmt* st = NULL;
    if (!pa_table_exists_locked("proactive_acks")) return;
    if (!pa_col_exists_locked("proactive_acks", "item_id")) return;
    {
        int has_at = pa_col_exists_locked("proactive_acks", "acked_at");
        int has_actor = pa_col_exists_locked("proactive_acks", "actor");
        char sql[256];
        snprintf(sql, sizeof(sql), "SELECT COALESCE(item_id,''), %s, %s FROM proactive_acks LIMIT %d",
                 has_at ? "COALESCE(acked_at,'')" : "''",
                 has_actor ? "COALESCE(actor,'')" : "''", PA_MAX_LOAD);
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) return;
    }
    while (S.step(st) == SQLITE_ROW) {
        if (c->nack >= c->cack) {
            int nc = c->cack ? c->cack * 2 : 32;
            PaAck* na = (PaAck*)realloc(c->acks, (size_t)nc * sizeof(PaAck));
            if (!na) break;
            c->acks = na;
            c->cack = nc;
        }
        {
            PaAck* a = &c->acks[c->nack];
            memset(a, 0, sizeof(*a));
            trim_copy(a->item_id, sizeof(a->item_id), pa_txt_col(st, 0), PA_REF_MAX - 4);
            clip_utf8(a->acked_at, sizeof(a->acked_at), pa_txt_col(st, 1), 40);
            clip_utf8(a->actor, sizeof(a->actor), pa_txt_col(st, 2), 70);
            if (a->item_id[0]) c->nack++;
        }
    }
    S.finalize(st);
}

static void pa_load_custody_locked(PaCtx* c) {
    sqlite3_stmt* st = NULL;
    if (!pa_table_exists_locked("evidence_custody")) return;
    if (!pa_col_exists_locked("evidence_custody", "evidence_id")) return;
    if (S.prepare_v2(g_db, "SELECT DISTINCT COALESCE(evidence_id,'') FROM evidence_custody LIMIT 100000", -1, &st, NULL) != SQLITE_OK) return;
    while (S.step(st) == SQLITE_ROW) {
        char id[PA_CASE_MAX];
        if (!trim_copy(id, sizeof(id), pa_txt_col(st, 0), PA_CASE_MAX - 4)) continue;
        if (c->ncust >= c->ccust) {
            int nc = c->ccust ? c->ccust * 2 : 64;
            char (*na)[PA_CASE_MAX] = (char(*)[PA_CASE_MAX])realloc(c->cust_ids, (size_t)nc * sizeof(*c->cust_ids));
            if (!na) break;
            c->cust_ids = na;
            c->ccust = nc;
        }
        memcpy(c->cust_ids[c->ncust], id, sizeof(id));
        c->ncust++;
    }
    S.finalize(st);
}

/* ================= 规则 1：deadlines ================= */
static int pa_rule_deadlines(PaCtx* c) {
    static const char* const DUE_COLS[] = { "due_at", "due", "due_date", "deadline_at" };
    static const char* const NAME_COLS[] = { "node_type", "name", "title" };
    const char* c_due;
    const char* c_name;
    int has_case, has_status, has_done, has_completed, has_basis;
    char cols[512];
    char sql[1024];
    sqlite3_stmt* st = NULL;
    int rc, sres = SQLITE_DONE;

    if (!pa_table_exists_locked("deadlines")) {
        pa_warn(c, "deadlines 表缺失，已跳过期限检测");
        return 0;
    }
    if (!pa_col_exists_locked("deadlines", "id")) {
        pa_warn(c, "deadlines 表缺少 id 列，已跳过期限检测");
        return 0;
    }
    c_due = pa_pick_col_locked("deadlines", DUE_COLS, 4);
    if (!c_due) {
        pa_warn(c, "deadlines 表缺少到期时间列，已跳过期限检测");
        return 0;
    }
    c_name = pa_pick_col_locked("deadlines", NAME_COLS, 3);
    has_case = pa_col_exists_locked("deadlines", "case_id");
    has_status = pa_col_exists_locked("deadlines", "status");
    has_done = pa_col_exists_locked("deadlines", "done");
    has_completed = pa_col_exists_locked("deadlines", "completed_at");
    has_basis = pa_col_exists_locked("deadlines", "legal_basis");

    cols[0] = 0;
    sappend(cols, sizeof(cols), "SELECT d.id");
    sappend(cols, sizeof(cols), has_case ? ", COALESCE(d.case_id,'')" : ", ''");
    if (c_name) { sappend(cols, sizeof(cols), ", COALESCE(d."); sappend(cols, sizeof(cols), c_name); sappend(cols, sizeof(cols), ",'')"); }
    else sappend(cols, sizeof(cols), ", ''");
    sappend(cols, sizeof(cols), ", COALESCE(d.");
    sappend(cols, sizeof(cols), c_due);
    sappend(cols, sizeof(cols), ",'')");
    sappend(cols, sizeof(cols), has_status ? ", COALESCE(d.status,'')" : ", ''");
    sappend(cols, sizeof(cols), has_basis ? ", COALESCE(d.legal_basis,'')" : ", ''");
    sappend(cols, sizeof(cols), ", CASE WHEN ");
    sappend(cols, sizeof(cols), has_done ? "COALESCE(d.done,0)<>0" : "0");
    sappend(cols, sizeof(cols), " OR ");
    sappend(cols, sizeof(cols), has_completed ? "COALESCE(d.completed_at,'')<>''" : "0");
    sappend(cols, sizeof(cols), " THEN 1 ELSE 0 END");

    snprintf(sql, sizeof(sql), "%s FROM deadlines d ORDER BY d.id LIMIT %d", cols, PA_MAX_LOAD);
    rc = S.prepare_v2(g_db, sql, -1, &st, NULL);
    if (rc != SQLITE_OK) {
        snprintf(c->errm, sizeof(c->errm), "读取 deadlines 失败：%s", S.errmsg(g_db) ? S.errmsg(g_db) : "SQL 准备错误");
        return -2;
    }
    while ((sres = S.step(st)) == SQLITE_ROW) {
        char id[160], case_id[PA_CASE_MAX], name[200], due_raw[80], status[64], basis[300];
        char title[PA_TITLE_MAX], detail[PA_DETAIL_MAX];
        char norm[24];
        long long due_ep = 0;
        double rem_h;
        int done, overdue = 0;
        const char* sev = NULL;
        PaItem* it;

        trim_copy(id, sizeof(id), pa_txt_col(st, 0), 120);
        if (!id[0]) continue;
        trim_copy(case_id, sizeof(case_id), pa_txt_col(st, 1), PA_CASE_MAX - 4);
        trim_copy(name, sizeof(name), pa_txt_col(st, 2), 150);
        clip_utf8(due_raw, sizeof(due_raw), pa_txt_col(st, 3), 72);
        trim_copy(status, sizeof(status), pa_txt_col(st, 4), 48);
        trim_copy(basis, sizeof(basis), pa_txt_col(st, 5), 240);
        done = ((int)S.column_int(st, 6)) || pa_status_is_done(status);
        if (done) continue;
        if (!pa_parse_ts(due_raw, norm, &due_ep)) {
            c->deadline_unparsable++;
            continue;
        }
        rem_h = (double)(due_ep - c->now_ep) / 3600.0;
        if (due_ep < c->now_ep) { overdue = 1; sev = "critical"; }
        else if (rem_h <= 4.0) sev = "critical";
        else if (rem_h <= 12.0) sev = "high";
        else if (rem_h <= 24.0) sev = "medium";
        else if (rem_h <= (double)c->horizon) sev = "low";
        else continue;
        if (!name[0]) snprintf(name, sizeof(name), "%s", basis[0] ? basis : "期限事项");

        it = pa_add(c);
        if (!it) { c->any_sql_err = 1; break; }
        if (overdue) {
            snprintf(title, sizeof(title), "期限已逾期：%s", name);
            snprintf(detail, sizeof(detail),
                     "期限节点「%s」到期时间 %s（UTC），当前状态 %s；已逾期 %.1f 小时。法律依据：%s。",
                     name, due_raw, status[0] ? status : "未填写",
                     -rem_h, basis[0] ? basis : "未填写");
            pa_fill_common(c, it, "deadline", sev, "deadline:", id, "deadlines", title, detail,
                           "立即核查该期限履行情况，依法采取处置措施并留存书面记录。", due_raw, case_id);
        } else {
            snprintf(title, sizeof(title), "期限临期（剩余 %.1f 小时）：%s", rem_h, name);
            snprintf(detail, sizeof(detail),
                     "期限节点「%s」到期时间 %s（UTC），当前状态 %s；距到期剩余 %.1f 小时（提醒范围 %d 小时）。法律依据：%s。",
                     name, due_raw, status[0] ? status : "未填写", rem_h, c->horizon,
                     basis[0] ? basis : "未填写");
            pa_fill_common(c, it, "deadline", sev, "deadline:", id, "deadlines", title, detail,
                           "按该期限节点提前准备材料，确保按期办结并记录。", due_raw, case_id);
        }
    }
    if (sres != SQLITE_DONE && !c->any_sql_err) {
        S.finalize(st);
        snprintf(c->errm, sizeof(c->errm), "读取 deadlines 失败：%s", S.errmsg(g_db) ? S.errmsg(g_db) : "读取中断");
        return -2;
    }
    S.finalize(st);
    if (c->deadline_unparsable > 0)
        pa_warn(c, "deadlines 表有 %d 条未完成期限的到期时间不可解析，已跳过", c->deadline_unparsable);
    return 0;
}

/* ================= 规则 2：agent_todos ================= */
static int pa_rule_todos(PaCtx* c) {
    sqlite3_stmt* st = NULL;
    int rc, sres = SQLITE_DONE;
    if (!pa_table_exists_locked("agent_todos")) {
        pa_warn(c, "agent_todos 表缺失，已跳过待办检测");
        return 0;
    }
    if (!pa_col_exists_locked("agent_todos", "id") || !pa_col_exists_locked("agent_todos", "title") ||
        !pa_col_exists_locked("agent_todos", "status")) {
        pa_warn(c, "agent_todos 表缺少必需列（id/title/status），已跳过待办检测");
        return 0;
    }
    {
        int has_case = pa_col_exists_locked("agent_todos", "case_id");
        int has_agent = pa_col_exists_locked("agent_todos", "agent");
        int has_prio = pa_col_exists_locked("agent_todos", "priority");
        int has_created = pa_col_exists_locked("agent_todos", "created_at");
        char sql[512];
        snprintf(sql, sizeof(sql),
                 "SELECT t.id, %s, %s, COALESCE(t.title,''), COALESCE(t.status,''), %s, %s FROM agent_todos t ORDER BY t.id LIMIT %d",
                 has_case ? "COALESCE(t.case_id,'')" : "''",
                 has_agent ? "COALESCE(t.agent,'')" : "''",
                 has_prio ? "COALESCE(t.priority,3)" : "3",
                 has_created ? "COALESCE(t.created_at,'')" : "''",
                 PA_MAX_LOAD);
        rc = S.prepare_v2(g_db, sql, -1, &st, NULL);
        if (rc != SQLITE_OK) {
            snprintf(c->errm, sizeof(c->errm), "读取 agent_todos 失败：%s", S.errmsg(g_db) ? S.errmsg(g_db) : "SQL 准备错误");
            return -2;
        }
        if (!has_prio) pa_warn(c, "agent_todos 缺少 priority 列，优先级按 P3 处理");
        if (!has_created) pa_warn(c, "agent_todos 缺少 created_at 列，无法判断待办超时");
    }
    while ((sres = S.step(st)) == SQLITE_ROW) {
        char id[160], case_id[PA_CASE_MAX], agent[80], title_raw[260], status[64], created[48];
        char title[PA_TITLE_MAX], detail[PA_DETAIL_MAX], norm[24];
        int prio, overdue = 0, has_created_ts = 0;
        double age_h = 0.0;
        long long created_ep = 0;
        const char* sev;
        PaItem* it;

        trim_copy(id, sizeof(id), pa_txt_col(st, 0), 120);
        if (!id[0]) continue;
        trim_copy(case_id, sizeof(case_id), pa_txt_col(st, 1), PA_CASE_MAX - 4);
        trim_copy(agent, sizeof(agent), pa_txt_col(st, 2), 60);
        trim_copy(title_raw, sizeof(title_raw), pa_txt_col(st, 3), 200);
        trim_copy(status, sizeof(status), pa_txt_col(st, 4), 48);
        prio = S.column_int(st, 5);
        if (prio < 1 || prio > 99) prio = 3;
        clip_utf8(created, sizeof(created), pa_txt_col(st, 6), 40);
        if (!status[0]) continue;
        if (pa_status_is_done(status)) continue;
        has_created_ts = pa_parse_ts(created, norm, &created_ep);
        if (has_created_ts) {
            age_h = (double)(c->now_ep - created_ep) / 3600.0;
            overdue = (age_h >= (double)c->todo_timeout) ? 1 : 0;
        } else if (created[0]) {
            c->todo_unparsable++;
        }
        if (prio > 1 && !overdue) continue;
        if (prio <= 1 && overdue)
            sev = (age_h >= 3.0 * (double)c->todo_timeout) ? "critical" : "high";
        else if (prio <= 1) sev = "high";
        else sev = "medium";

        it = pa_add(c);
        if (!it) { c->any_sql_err = 1; break; }
        if (prio <= 1)
            snprintf(title, sizeof(title), "高优待办未办结：%s", title_raw[0] ? title_raw : id);
        else
            snprintf(title, sizeof(title), "待办已超时：%s", title_raw[0] ? title_raw : id);
        if (has_created_ts)
            snprintf(detail, sizeof(detail),
                     "待办「%s」由 %s 负责，状态 %s，优先级 P%d，创建于 %s（UTC），已历时 %.1f 小时（超时阈值 %d 小时）。",
                     title_raw[0] ? title_raw : id, agent[0] ? agent : "未指定", status, prio,
                     created, age_h, c->todo_timeout);
        else
            snprintf(detail, sizeof(detail),
                     "待办「%s」由 %s 负责，状态 %s，优先级 P%d，创建时间%s。",
                     title_raw[0] ? title_raw : id, agent[0] ? agent : "未指定", status, prio,
                     created[0] ? "不可解析（仅高优先级纳入提醒）" : "为空（仅高优先级纳入提醒）");
        pa_fill_common(c, it, "todo", sev, "todo:", id, "agent_todos", title, detail,
                       "核查该待办工作进展并尽快办理；办结后请及时更新待办状态。", created, case_id);
    }
    if (sres != SQLITE_DONE) {
        S.finalize(st);
        if (!c->any_sql_err) {
            snprintf(c->errm, sizeof(c->errm), "读取 agent_todos 失败：%s", S.errmsg(g_db) ? S.errmsg(g_db) : "读取中断");
            return -2;
        }
        return 0;
    }
    S.finalize(st);
    if (c->todo_unparsable > 0)
        pa_warn(c, "agent_todos 表有 %d 条待办创建时间不可解析（仅高优先级纳入提醒）", c->todo_unparsable);
    return 0;
}

/* ================= 规则 3：memory_conflicts / kg_conflicts ================= */
static int pa_rule_memory_conflicts(PaCtx* c) {
    static const char* const FIELD_COLS[] = { "field", "key" };
    sqlite3_stmt* st = NULL;
    int rc, sres = SQLITE_DONE;
    int has_status, has_case, has_resolved_at;
    const char* c_field;
    {
        char sql[640];
        int has_va, has_vb, has_created;
        if (!pa_table_exists_locked("memory_conflicts")) {
            pa_warn(c, "memory_conflicts 表缺失，已跳过记忆冲突检测");
            return 0;
        }
        if (!pa_col_exists_locked("memory_conflicts", "id")) {
            pa_warn(c, "memory_conflicts 表缺少 id 列，已跳过记忆冲突检测");
            return 0;
        }
        has_status = pa_col_exists_locked("memory_conflicts", "status");
        has_case = pa_col_exists_locked("memory_conflicts", "case_id");
        has_resolved_at = pa_col_exists_locked("memory_conflicts", "resolved_at");
        c_field = pa_pick_col_locked("memory_conflicts", FIELD_COLS, 2);
        has_va = pa_col_exists_locked("memory_conflicts", "value_a");
        has_vb = pa_col_exists_locked("memory_conflicts", "value_b");
        has_created = pa_col_exists_locked("memory_conflicts", "created_at");
        if (!has_status)
            pa_warn(c, "memory_conflicts 缺少 status 列，所有记录按未解决处理");
        snprintf(sql, sizeof(sql),
                 "SELECT m.id, %s, %s, %s, %s, %s, %s, %s FROM memory_conflicts m ORDER BY m.id LIMIT %d",
                 has_case ? "COALESCE(m.case_id,'')" : "''",
                 c_field ? (strcmp(c_field, "field") == 0 ? "COALESCE(m.field,'')" : "COALESCE(m.key,'')") : "''",
                 has_status ? "COALESCE(m.status,'')" : "''",
                 has_resolved_at ? "COALESCE(m.resolved_at,'')" : "''",
                 has_va ? "COALESCE(m.value_a,'')" : "''",
                 has_vb ? "COALESCE(m.value_b,'')" : "''",
                 has_created ? "COALESCE(m.created_at,'')" : "''",
                 PA_MAX_LOAD);
        rc = S.prepare_v2(g_db, sql, -1, &st, NULL);
        if (rc != SQLITE_OK) {
            snprintf(c->errm, sizeof(c->errm), "读取 memory_conflicts 失败：%s", S.errmsg(g_db) ? S.errmsg(g_db) : "SQL 准备错误");
            return -2;
        }
    }
    while ((sres = S.step(st)) == SQLITE_ROW) {
        char id[160], case_id[PA_CASE_MAX], field[140], status[64], resolved_at[40], va[160], vb[160], created[48];
        char title[PA_TITLE_MAX], detail[PA_DETAIL_MAX];
        PaItem* it;
        trim_copy(id, sizeof(id), pa_txt_col(st, 0), 120);
        if (!id[0]) continue;
        trim_copy(case_id, sizeof(case_id), pa_txt_col(st, 1), PA_CASE_MAX - 4);
        trim_copy(field, sizeof(field), pa_txt_col(st, 2), 100);
        trim_copy(status, sizeof(status), pa_txt_col(st, 3), 48);
        clip_utf8(resolved_at, sizeof(resolved_at), pa_txt_col(st, 4), 40);
        trim_copy(va, sizeof(va), pa_txt_col(st, 5), 120);
        trim_copy(vb, sizeof(vb), pa_txt_col(st, 6), 120);
        clip_utf8(created, sizeof(created), pa_txt_col(st, 7), 40);
        if (has_status && pa_conflict_resolved(status)) continue;
        if (resolved_at[0]) continue;
        if (!field[0]) snprintf(field, sizeof(field), "未命名字段");
        it = pa_add(c);
        if (!it) { c->any_sql_err = 1; break; }
        snprintf(title, sizeof(title), "事实矛盾待核实：%s", field);
        snprintf(detail, sizeof(detail),
                 "记忆冲突（字段：%s）存在不一致取值：A=「%s」，B=「%s」；状态：%s，尚未解决。",
                 field, va[0] ? va : "（空）", vb[0] ? vb : "（空）", status[0] ? status : "空");
        pa_fill_common(c, it, "conflict", "medium", "conflict:memory:", id, "memory_conflicts", title, detail,
                       "调取原始材料核对冲突取值，确认采信依据并记录处理结果，随后将冲突标记为已解决。",
                       created, case_id);
    }
    if (sres != SQLITE_DONE) {
        S.finalize(st);
        if (!c->any_sql_err) {
            snprintf(c->errm, sizeof(c->errm), "读取 memory_conflicts 失败：%s", S.errmsg(g_db) ? S.errmsg(g_db) : "读取中断");
            return -2;
        }
        return 0;
    }
    S.finalize(st);
    return 0;
}

static int pa_rule_kg_conflicts(PaCtx* c) {
    sqlite3_stmt* st = NULL;
    int rc, sres = SQLITE_DONE;
    int has_status, has_resolved_at;
    {
        char sql[720];
        int has_case, has_subj, has_pred, has_old, has_new, has_created;
        if (!pa_table_exists_locked("kg_conflicts")) {
            pa_warn(c, "kg_conflicts 表缺失，已跳过知识图谱冲突检测");
            return 0;
        }
        if (!pa_col_exists_locked("kg_conflicts", "id")) {
            pa_warn(c, "kg_conflicts 表缺少 id 列，已跳过知识图谱冲突检测");
            return 0;
        }
        has_case = pa_col_exists_locked("kg_conflicts", "case_id");
        has_subj = pa_col_exists_locked("kg_conflicts", "subject");
        has_pred = pa_col_exists_locked("kg_conflicts", "predicate");
        has_old = pa_col_exists_locked("kg_conflicts", "old_object");
        has_new = pa_col_exists_locked("kg_conflicts", "new_object");
        has_status = pa_col_exists_locked("kg_conflicts", "status");
        has_resolved_at = pa_col_exists_locked("kg_conflicts", "resolved_at");
        has_created = pa_col_exists_locked("kg_conflicts", "created_at");
        if (!has_status)
            pa_warn(c, "kg_conflicts 缺少 status 列，所有记录按未解决处理");
        snprintf(sql, sizeof(sql),
                 "SELECT k.id, %s, %s, %s, %s, %s, %s, %s, %s FROM kg_conflicts k ORDER BY k.id LIMIT %d",
                 has_case ? "COALESCE(k.case_id,'')" : "''",
                 has_subj ? "COALESCE(k.subject,'')" : "''",
                 has_pred ? "COALESCE(k.predicate,'')" : "''",
                 has_old ? "COALESCE(k.old_object,'')" : "''",
                 has_new ? "COALESCE(k.new_object,'')" : "''",
                 has_status ? "COALESCE(k.status,'')" : "''",
                 has_resolved_at ? "COALESCE(k.resolved_at,'')" : "''",
                 has_created ? "COALESCE(k.created_at,'')" : "''",
                 PA_MAX_LOAD);
        rc = S.prepare_v2(g_db, sql, -1, &st, NULL);
        if (rc != SQLITE_OK) {
            snprintf(c->errm, sizeof(c->errm), "读取 kg_conflicts 失败：%s", S.errmsg(g_db) ? S.errmsg(g_db) : "SQL 准备错误");
            return -2;
        }
    }
    while ((sres = S.step(st)) == SQLITE_ROW) {
        char id[160], case_id[PA_CASE_MAX], subj[140], pred[120], oldv[160], newv[160], status[64], resolved_at[40], created[48];
        char title[PA_TITLE_MAX], detail[PA_DETAIL_MAX];
        PaItem* it;
        trim_copy(id, sizeof(id), pa_txt_col(st, 0), 120);
        if (!id[0]) continue;
        trim_copy(case_id, sizeof(case_id), pa_txt_col(st, 1), PA_CASE_MAX - 4);
        trim_copy(subj, sizeof(subj), pa_txt_col(st, 2), 100);
        trim_copy(pred, sizeof(pred), pa_txt_col(st, 3), 80);
        trim_copy(oldv, sizeof(oldv), pa_txt_col(st, 4), 120);
        trim_copy(newv, sizeof(newv), pa_txt_col(st, 5), 120);
        trim_copy(status, sizeof(status), pa_txt_col(st, 6), 48);
        clip_utf8(resolved_at, sizeof(resolved_at), pa_txt_col(st, 7), 40);
        clip_utf8(created, sizeof(created), pa_txt_col(st, 8), 40);
        if (has_status && pa_conflict_resolved(status)) continue;
        if (resolved_at[0]) continue;
        it = pa_add(c);
        if (!it) { c->any_sql_err = 1; break; }
        if (subj[0] || pred[0])
            snprintf(title, sizeof(title), "知识图谱冲突待核实：%s%s%s", subj[0] ? subj : id, pred[0] ? " · " : "", pred);
        else
            snprintf(title, sizeof(title), "知识图谱冲突待核实：%s", id);
        snprintf(detail, sizeof(detail),
                 "知识图谱冲突（%s / %s）：旧值「%s」与新值「%s」不一致；状态：%s，尚未解决。",
                 subj[0] ? subj : "未知主体", pred[0] ? pred : "未知关系",
                 oldv[0] ? oldv : "（空）", newv[0] ? newv : "（空）", status[0] ? status : "空");
        pa_fill_common(c, it, "conflict", "medium", "conflict:kg:", id, "kg_conflicts", title, detail,
                       "核对知识图谱冲突事实的原始来源，确认正确事实并记录处理结论。", created, case_id);
    }
    if (sres != SQLITE_DONE) {
        S.finalize(st);
        if (!c->any_sql_err) {
            snprintf(c->errm, sizeof(c->errm), "读取 kg_conflicts 失败：%s", S.errmsg(g_db) ? S.errmsg(g_db) : "读取中断");
            return -2;
        }
        return 0;
    }
    S.finalize(st);
    return 0;
}

/* ================= 规则 4：evidence ================= */
static int pa_rule_evidence(PaCtx* c) {
    sqlite3_stmt* st = NULL;
    int rc, sres = SQLITE_DONE;
    int has_status, has_source, has_hash, has_code, has_type, has_collected, has_case;
    int custody_check = 1;
    {
        char sql[640];
        if (!pa_table_exists_locked("evidence")) {
            pa_warn(c, "evidence 表缺失，已跳过证据检测");
            return 0;
        }
        if (!pa_col_exists_locked("evidence", "id")) {
            pa_warn(c, "evidence 表缺少 id 列，已跳过证据检测");
            return 0;
        }
        has_case = pa_col_exists_locked("evidence", "case_id");
        has_code = pa_col_exists_locked("evidence", "code");
        has_type = pa_col_exists_locked("evidence", "type");
        has_status = pa_col_exists_locked("evidence", "status");
        has_source = pa_col_exists_locked("evidence", "source");
        has_hash = pa_col_exists_locked("evidence", "hash");
        has_collected = pa_col_exists_locked("evidence", "collected_at");
        if (!pa_table_exists_locked("evidence_custody") || !pa_col_exists_locked("evidence_custody", "evidence_id")) {
            custody_check = 0;
            pa_warn(c, "evidence_custody 表缺失或缺少 evidence_id 列，已跳过保管链缺失检测");
        }
        if (!has_hash) pa_warn(c, "evidence 表缺少 hash 列，已跳过哈希缺失检测");
        if (!has_source) pa_warn(c, "evidence 表缺少 source 列，已跳过来源缺失检测");
        if (!has_status) pa_warn(c, "evidence 表缺少 status 列，已跳过封存状态检测");
        snprintf(sql, sizeof(sql),
                 "SELECT e.id, %s, %s, %s, %s, %s, %s, %s FROM evidence e ORDER BY e.id LIMIT %d",
                 has_case ? "COALESCE(e.case_id,'')" : "''",
                 has_code ? "COALESCE(e.code,'')" : "''",
                 has_type ? "COALESCE(e.type,'')" : "''",
                 has_status ? "COALESCE(e.status,'')" : "''",
                 has_source ? "COALESCE(e.source,'')" : "''",
                 has_hash ? "COALESCE(e.hash,'')" : "''",
                 has_collected ? "COALESCE(e.collected_at,'')" : "''",
                 PA_MAX_LOAD);
        rc = S.prepare_v2(g_db, sql, -1, &st, NULL);
        if (rc != SQLITE_OK) {
            snprintf(c->errm, sizeof(c->errm), "读取 evidence 失败：%s", S.errmsg(g_db) ? S.errmsg(g_db) : "SQL 准备错误");
            return -2;
        }
    }
    while ((sres = S.step(st)) == SQLITE_ROW) {
        char id[160], case_id[PA_CASE_MAX], code[100], type[80], status[64], source[120], hash[160], collected[48];
        char issues[4][120];
        int ni = 0, high = 0;
        char issue_all[520];
        char title[PA_TITLE_MAX], detail[PA_DETAIL_MAX];
        PaItem* it;

        trim_copy(id, sizeof(id), pa_txt_col(st, 0), 120);
        if (!id[0]) continue;
        trim_copy(case_id, sizeof(case_id), pa_txt_col(st, 1), PA_CASE_MAX - 4);
        trim_copy(code, sizeof(code), pa_txt_col(st, 2), 70);
        trim_copy(type, sizeof(type), pa_txt_col(st, 3), 50);
        trim_copy(status, sizeof(status), pa_txt_col(st, 4), 48);
        trim_copy(source, sizeof(source), pa_txt_col(st, 5), 80);
        trim_copy(hash, sizeof(hash), pa_txt_col(st, 6), 120);
        clip_utf8(collected, sizeof(collected), pa_txt_col(st, 7), 40);

        issue_all[0] = 0;
        if (has_hash && !hash[0]) { snprintf(issues[ni++], sizeof(issues[0]), "缺少哈希"); high = 1; }
        if (has_source && !source[0]) { snprintf(issues[ni++], sizeof(issues[0]), "缺少来源"); }
        if (has_status && !pa_evidence_sealed(status)) {
            if (status[0]) snprintf(issues[ni++], sizeof(issues[0]), "未封存（状态 %s）", status);
            else snprintf(issues[ni++], sizeof(issues[0]), "未封存（状态为空）");
        }
        if (custody_check && !pa_has_custody(c, id)) { snprintf(issues[ni++], sizeof(issues[0]), "无保管链记录"); high = 1; }
        if (ni == 0) continue;
        {
            int k;
            for (k = 0; k < ni; k++) {
                if (k > 0) sappend(issue_all, sizeof(issue_all), "；");
                sappend(issue_all, sizeof(issue_all), issues[k]);
            }
        }
        it = pa_add(c);
        if (!it) { c->any_sql_err = 1; break; }
        snprintf(title, sizeof(title), "证据待完善：%s", code[0] ? code : id);
        snprintf(detail, sizeof(detail),
                 "证据 %s（类型：%s，状态：%s，来源：%s）存在以下问题：%s。",
                 code[0] ? code : id, type[0] ? type : "未填写", status[0] ? status : "空",
                 source[0] ? source : "空", issue_all);
        pa_fill_common(c, it, "evidence", high ? "high" : "medium", "evidence:", id, "evidence", title, detail,
                       "核查该证据材料并补齐封存/哈希/来源/保管链记录，确保保管链完整可追溯。",
                       collected, case_id);
    }
    if (sres != SQLITE_DONE) {
        S.finalize(st);
        if (!c->any_sql_err) {
            snprintf(c->errm, sizeof(c->errm), "读取 evidence 失败：%s", S.errmsg(g_db) ? S.errmsg(g_db) : "读取中断");
            return -2;
        }
        return 0;
    }
    S.finalize(st);
    return 0;
}

/* ================= 规则 5：documents ================= */
static int pa_rule_documents(PaCtx* c) {
    sqlite3_stmt* st = NULL;
    int rc, sres = SQLITE_DONE;
    if (!pa_table_exists_locked("documents")) {
        pa_warn(c, "documents 表缺失，已跳过文书检测");
        return 0;
    }
    if (!pa_col_exists_locked("documents", "id") || !pa_col_exists_locked("documents", "status")) {
        pa_warn(c, "documents 表缺少必需列（id/status），已跳过文书检测");
        return 0;
    }
    {
        int has_case = pa_col_exists_locked("documents", "case_id");
        int has_type = pa_col_exists_locked("documents", "type");
        int has_title = pa_col_exists_locked("documents", "title");
        int has_version = pa_col_exists_locked("documents", "version");
        int has_created = pa_col_exists_locked("documents", "created_at");
        char sql[560];
        snprintf(sql, sizeof(sql),
                 "SELECT d.id, %s, %s, %s, COALESCE(d.status,''), %s, %s FROM documents d ORDER BY d.id LIMIT %d",
                 has_case ? "COALESCE(d.case_id,'')" : "''",
                 has_type ? "COALESCE(d.type,'')" : "''",
                 has_title ? "COALESCE(d.title,'')" : "''",
                 has_version ? "COALESCE(d.version,0)" : "0",
                 has_created ? "COALESCE(d.created_at,'')" : "''",
                 PA_MAX_LOAD);
        rc = S.prepare_v2(g_db, sql, -1, &st, NULL);
        if (rc != SQLITE_OK) {
            snprintf(c->errm, sizeof(c->errm), "读取 documents 失败：%s", S.errmsg(g_db) ? S.errmsg(g_db) : "SQL 准备错误");
            return -2;
        }
    }
    while ((sres = S.step(st)) == SQLITE_ROW) {
        char id[160], case_id[PA_CASE_MAX], type[80], title_raw[240], status[64], created[48];
        int version;
        char title[PA_TITLE_MAX], detail[PA_DETAIL_MAX];
        PaItem* it;
        trim_copy(id, sizeof(id), pa_txt_col(st, 0), 120);
        if (!id[0]) continue;
        trim_copy(case_id, sizeof(case_id), pa_txt_col(st, 1), PA_CASE_MAX - 4);
        trim_copy(type, sizeof(type), pa_txt_col(st, 2), 50);
        trim_copy(title_raw, sizeof(title_raw), pa_txt_col(st, 3), 180);
        trim_copy(status, sizeof(status), pa_txt_col(st, 4), 48);
        version = S.column_int(st, 5);
        clip_utf8(created, sizeof(created), pa_txt_col(st, 6), 40);
        if (!pa_is_draft(status)) continue;
        it = pa_add(c);
        if (!it) { c->any_sql_err = 1; break; }
        snprintf(title, sizeof(title), "文书尚为草稿：%s", title_raw[0] ? title_raw : (type[0] ? type : id));
        snprintf(detail, sizeof(detail),
                 "文书「%s」（类型：%s）当前状态为 %s（版本 v%d），尚未定稿/签章。",
                 title_raw[0] ? title_raw : id, type[0] ? type : "未填写", status, version);
        pa_fill_common(c, it, "document", "medium", "document:", id, "documents", title, detail,
                       "审核该文书内容与格式，确认无误后按规定定稿/签章并留存版本。",
                       created, case_id);
    }
    if (sres != SQLITE_DONE) {
        S.finalize(st);
        if (!c->any_sql_err) {
            snprintf(c->errm, sizeof(c->errm), "读取 documents 失败：%s", S.errmsg(g_db) ? S.errmsg(g_db) : "读取中断");
            return -2;
        }
        return 0;
    }
    S.finalize(st);
    return 0;
}

/* ================= 规则 6：recon_jobs ================= */
static int pa_rule_recon(PaCtx* c) {
    sqlite3_stmt* st = NULL;
    int rc, sres = SQLITE_DONE;
    if (!pa_table_exists_locked("recon_jobs")) {
        pa_warn(c, "recon_jobs 表缺失，已跳过重建任务检测");
        return 0;
    }
    if (!pa_col_exists_locked("recon_jobs", "id")) {
        pa_warn(c, "recon_jobs 表缺少 id 列，已跳过重建任务检测");
        return 0;
    }
    {
        int has_case = pa_col_exists_locked("recon_jobs", "case_id");
        int has_status = pa_col_exists_locked("recon_jobs", "status");
        int has_error = pa_col_exists_locked("recon_jobs", "error");
        int has_created = pa_col_exists_locked("recon_jobs", "created_at");
        int has_updated = pa_col_exists_locked("recon_jobs", "updated_at");
        char sql[520];
        if (!has_status) pa_warn(c, "recon_jobs 缺少 status 列，仅按 error 文本判断失败");
        snprintf(sql, sizeof(sql),
                 "SELECT r.id, %s, %s, %s, %s, %s FROM recon_jobs r ORDER BY r.id LIMIT %d",
                 has_case ? "COALESCE(r.case_id,'')" : "''",
                 has_status ? "COALESCE(r.status,'')" : "''",
                 has_error ? "COALESCE(r.error,'')" : "''",
                 has_created ? "COALESCE(r.created_at,'')" : "''",
                 has_updated ? "COALESCE(r.updated_at,'')" : "''",
                 PA_MAX_LOAD);
        rc = S.prepare_v2(g_db, sql, -1, &st, NULL);
        if (rc != SQLITE_OK) {
            snprintf(c->errm, sizeof(c->errm), "读取 recon_jobs 失败：%s", S.errmsg(g_db) ? S.errmsg(g_db) : "SQL 准备错误");
            return -2;
        }
    }
    while ((sres = S.step(st)) == SQLITE_ROW) {
        char id[160], case_id[PA_CASE_MAX], status[64], err_raw[300], created[48], updated[48];
        char title[PA_TITLE_MAX], detail[PA_DETAIL_MAX];
        int failed_flag = 0, stuck_flag = 0;
        PaItem* it;
        trim_copy(id, sizeof(id), pa_txt_col(st, 0), 120);
        if (!id[0]) continue;
        trim_copy(case_id, sizeof(case_id), pa_txt_col(st, 1), PA_CASE_MAX - 4);
        trim_copy(status, sizeof(status), pa_txt_col(st, 2), 48);
        trim_copy(err_raw, sizeof(err_raw), pa_txt_col(st, 3), 200);
        clip_utf8(created, sizeof(created), pa_txt_col(st, 4), 40);
        clip_utf8(updated, sizeof(updated), pa_txt_col(st, 5), 40);
        failed_flag = pa_recon_failed(status) || err_raw[0];
        if (!failed_flag && pa_recon_stuck_status(status)) {
            const char* ts = updated[0] ? updated : created;
            char norm[24];
            long long ep = 0;
            if (pa_parse_ts(ts, norm, &ep) && (double)(c->now_ep - ep) >= PA_TODO_STUCK_HOURS * 3600.0)
                stuck_flag = 1;
        }
        if (!failed_flag && !stuck_flag) continue;
        it = pa_add(c);
        if (!it) { c->any_sql_err = 1; break; }
        if (failed_flag) {
            snprintf(title, sizeof(title), "现场重建任务失败：%s", id);
            snprintf(detail, sizeof(detail),
                     "现场重建任务 %s 状态：%s，创建于 %s（UTC）；错误信息：%s。",
                     id, status[0] ? status : "空", created[0] ? created : "未知",
                     err_raw[0] ? err_raw : "（空）");
            pa_fill_common(c, it, "recon", "high", "recon:", id, "recon_jobs", title, detail,
                           "查看重建任务失败原因，重新提交重建任务或补充采集数据。", created, case_id);
        } else {
            snprintf(title, sizeof(title), "现场重建任务长时间未完成：%s", id);
            snprintf(detail, sizeof(detail),
                     "现场重建任务 %s 状态：%s，最近更新时间 %s（UTC），已超过 %.0f 小时未完成。",
                     id, status, updated[0] ? updated : (created[0] ? created : "未知"), PA_TODO_STUCK_HOURS);
            pa_fill_common(c, it, "recon", "medium", "recon:", id, "recon_jobs", title, detail,
                           "核查重建任务进度，确认是否需要重试或取消。", created, case_id);
        }
    }
    if (sres != SQLITE_DONE) {
        S.finalize(st);
        if (!c->any_sql_err) {
            snprintf(c->errm, sizeof(c->errm), "读取 recon_jobs 失败：%s", S.errmsg(g_db) ? S.errmsg(g_db) : "读取中断");
            return -2;
        }
        return 0;
    }
    S.finalize(st);
    return 0;
}

/* ================= 规则 7：case_memory 高重要度未读 ================= */
static int pa_rule_memory(PaCtx* c) {
    sqlite3_stmt* st = NULL;
    int rc, sres = SQLITE_DONE;
    if (!pa_table_exists_locked("case_memory")) {
        pa_warn(c, "case_memory 表缺失，已跳过高价值记忆检测");
        return 0;
    }
    if (!pa_col_exists_locked("case_memory", "id") || !pa_col_exists_locked("case_memory", "importance")) {
        pa_warn(c, "case_memory 表缺少必需列（id/importance），已跳过高价值记忆检测");
        return 0;
    }
    if (!pa_col_exists_locked("case_memory", "access_count")) {
        pa_warn(c, "case_memory 表缺少 access_count 列，无法判断未读，已跳过高价值记忆检测");
        return 0;
    }
    {
        int has_case = pa_col_exists_locked("case_memory", "case_id");
        int has_kind = pa_col_exists_locked("case_memory", "kind");
        int has_title = pa_col_exists_locked("case_memory", "title");
        int has_created = pa_col_exists_locked("case_memory", "created_at");
        char sql[560];
        snprintf(sql, sizeof(sql),
                 "SELECT m.id, %s, %s, %s, COALESCE(m.importance,0), COALESCE(m.access_count,0), %s FROM case_memory m ORDER BY m.id LIMIT %d",
                 has_case ? "COALESCE(m.case_id,'')" : "''",
                 has_kind ? "COALESCE(m.kind,'')" : "''",
                 has_title ? "COALESCE(m.title,'')" : "''",
                 has_created ? "COALESCE(m.created_at,'')" : "''",
                 PA_MAX_LOAD);
        rc = S.prepare_v2(g_db, sql, -1, &st, NULL);
        if (rc != SQLITE_OK) {
            snprintf(c->errm, sizeof(c->errm), "读取 case_memory 失败：%s", S.errmsg(g_db) ? S.errmsg(g_db) : "SQL 准备错误");
            return -2;
        }
    }
    while ((sres = S.step(st)) == SQLITE_ROW) {
        char id[160], case_id[PA_CASE_MAX], kind[48], title_raw[220], created[48];
        double imp;
        int acc;
        char title[PA_TITLE_MAX], detail[PA_DETAIL_MAX];
        PaItem* it;
        trim_copy(id, sizeof(id), pa_txt_col(st, 0), 120);
        if (!id[0]) continue;
        trim_copy(case_id, sizeof(case_id), pa_txt_col(st, 1), PA_CASE_MAX - 4);
        trim_copy(kind, sizeof(kind), pa_txt_col(st, 2), 36);
        trim_copy(title_raw, sizeof(title_raw), pa_txt_col(st, 3), 160);
        imp = atof(pa_txt_col(st, 4));
        acc = S.column_int(st, 5);
        clip_utf8(created, sizeof(created), pa_txt_col(st, 6), 40);
        if (!(imp >= 0.8)) continue;
        if (acc > 0) continue;
        it = pa_add(c);
        if (!it) { c->any_sql_err = 1; break; }
        snprintf(title, sizeof(title), "高价值记忆尚未查阅：%s", title_raw[0] ? title_raw : id);
        snprintf(detail, sizeof(detail),
                 "案件记忆「%s」（类型：%s，重要度 %.2f）从未被查阅（access_count=0），可能含有关键事实未被应用。",
                 title_raw[0] ? title_raw : id, kind[0] ? kind : "未填写", imp);
        pa_fill_common(c, it, "other", "medium", "other:memory:", id, "case_memory", title, detail,
                       "查阅该高价值记忆并核实其内容是否已用于案件研判。", created, case_id);
    }
    if (sres != SQLITE_DONE) {
        S.finalize(st);
        if (!c->any_sql_err) {
            snprintf(c->errm, sizeof(c->errm), "读取 case_memory 失败：%s", S.errmsg(g_db) ? S.errmsg(g_db) : "读取中断");
            return -2;
        }
        return 0;
    }
    S.finalize(st);
    return 0;
}

/* ================= 采集入口（持锁由内部管理） ================= */
static int pa_collect(PaCtx* c, const char* case_in, int horizon, int todo_timeout, long long now_ep) {
    int rc;
    c->horizon = horizon;
    c->todo_timeout = todo_timeout;
    c->now_ep = now_ep;
    c->errm[0] = 0;

    DbLock();
    if (!g_db) {
        DbUnlock();
        snprintf(c->errm, sizeof(c->errm), "数据库未就绪：无法扫描主动提醒");
        return -1;
    }
    if (case_in && case_in[0]) {
        sqlite3_stmt* st = NULL;
        int found = 0;
        if (!pa_table_exists_locked("cases")) {
            DbUnlock();
            snprintf(c->errm, sizeof(c->errm), "cases 表不可用，无法校验限定案件");
            return -2;
        }
        if (S.prepare_v2(g_db, "SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, case_in, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, case_in, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                trim_copy(c->real_case, sizeof(c->real_case), pa_txt_col(st, 0), PA_CASE_MAX - 4);
                found = c->real_case[0] ? 1 : 0;
            }
            S.finalize(st);
        }
        if (!found) {
            DbUnlock();
            snprintf(c->errm, sizeof(c->errm), "案件不存在：未在案件库中找到 case_id/案号 %s", case_in);
            return -3;
        }
        c->case_filter = 1;
    }

    pa_load_cases_locked(c);
    pa_load_acks_locked(c);
    pa_load_custody_locked(c);

    rc = pa_rule_deadlines(c);
    if (rc == 0) rc = pa_rule_todos(c);
    if (rc == 0) rc = pa_rule_memory_conflicts(c);
    if (rc == 0) rc = pa_rule_kg_conflicts(c);
    if (rc == 0) rc = pa_rule_evidence(c);
    if (rc == 0) rc = pa_rule_documents(c);
    if (rc == 0) rc = pa_rule_recon(c);
    if (rc == 0) rc = pa_rule_memory(c);
    if (c->any_sql_err && rc == 0) {
        rc = -2;
        if (!c->errm[0]) snprintf(c->errm, sizeof(c->errm), "内存不足，主动提醒条目超出容量上限");
    }
    DbUnlock();

    /* 案件过滤：只保留 case_id 匹配的条目（无 case_id 的条目不纳入限定案件） */
    if (rc == 0 && c->case_filter) {
        int i, w = 0;
        for (i = 0; i < c->n; i++) {
            if (strcmp(c->items[i].case_id, c->real_case) == 0) {
                if (w != i) c->items[w] = c->items[i];
                w++;
            }
        }
        c->n = w;
    }
    return rc;
}

/* ================= 排序 ================= */
static int pa_sev_rank(const char* s) {
    int i;
    for (i = 0; i < 4; i++) {
        if (s && strcmp(s, PA_SEVS[i]) == 0) return i;
    }
    return 4;
}

static int pa_kind_rank(const char* s) {
    int i;
    for (i = 0; i < 7; i++) {
        if (s && strcmp(s, PA_KINDS[i]) == 0) return i;
    }
    return 7;
}

static int pa_cmp_items(const void* a, const void* b) {
    const PaItem* x = (const PaItem*)a;
    const PaItem* y = (const PaItem*)b;
    int rx = pa_sev_rank(x->severity), ry = pa_sev_rank(y->severity);
    int kx, ky, c;
    if (rx != ry) return rx - ry;
    kx = pa_kind_rank(x->kind); ky = pa_kind_rank(y->kind);
    if (kx != ky) return kx - ky;
    c = strcmp(x->created_at, y->created_at);
    if (c != 0) return c;
    return strcmp(x->id, y->id);
}

static void pa_item_to_json(cJSON* arr, const PaItem* it) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return;
    cJSON_AddStringToObject(o, "id", it->id);
    cJSON_AddStringToObject(o, "kind", it->kind);
    cJSON_AddStringToObject(o, "severity", it->severity);
    cJSON_AddStringToObject(o, "title", it->title);
    cJSON_AddStringToObject(o, "detail", it->detail);
    cJSON_AddStringToObject(o, "case_id", it->case_id);
    cJSON_AddStringToObject(o, "case_no", it->case_no);
    cJSON_AddStringToObject(o, "case_title", it->case_title);
    cJSON_AddStringToObject(o, "source", it->source);
    cJSON_AddStringToObject(o, "ref", it->ref);
    cJSON_AddStringToObject(o, "suggested_action", it->suggested_action);
    cJSON_AddStringToObject(o, "created_at", it->created_at);
    cJSON_AddBoolToObject(o, "acked", it->acked ? 1 : 0);
    if (it->acked) {
        cJSON_AddStringToObject(o, "acked_at", it->acked_at);
        cJSON_AddStringToObject(o, "acked_by", it->acked_by);
    }
    cJSON_AddItemToArray(arr, o);
}

/* ================= 请求参数读取 ================= */
/* 读取可选整数（数字或数字字符串）；返回 1 成功、0 缺省/null、-1 类型非法 */
static int pa_read_int_opt(cJSON* o, const char* key, int* out) {
    cJSON* v = pa_get(o, key);
    double d;
    if (!v || cJSON_IsNull(v)) return 0;
    if (cJSON_IsNumber(v)) { d = v->valuedouble; }
    else if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) {
        char* endp = NULL;
        d = strtod(v->valuestring, &endp);
        if (!endp || endp == v->valuestring) return -1;
        while (*endp == ' ' || *endp == '\t') endp++;
        if (*endp) return -1;
    } else return -1;
    if (!(d == d)) return -1; /* NaN */
    if (d < 0) d = 0;
    if (d > 1e9) d = 1e9;
    *out = (int)d;
    return 1;
}

static int pa_clamp(int v, int lo, int hi, int def) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    (void)def;
    return v;
}

/* ================= 入口 1：XzProactiveScan（只读） ================= */
char* XzProactiveScan(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* v;
    cJSON* opts = NULL;
    PaCtx ctx;
    char case_in[PA_CASE_MAX];
    int limit = PA_DEFAULT_LIMIT;
    int horizon = PA_DEFAULT_HORIZON;
    int todo_timeout = PA_DEFAULT_TODO_TIMEOUT;
    int include_acked = 0;
    int rc, i, r;
    long long now_ep;
    char generated_at[40];
    int detected_total, acked_total, eligible, out_total;
    int cnt_kind[7], cnt_sev[4];
    char summary[1400];
    cJSON* out = NULL;
    cJSON* items = NULL;
    cJSON* counts = NULL;
    char* result = NULL;

    if (err && err_cap > 0) err[0] = 0;
    memset(&ctx, 0, sizeof(ctx));
    case_in[0] = 0;
    memset(cnt_kind, 0, sizeof(cnt_kind));
    memset(cnt_sev, 0, sizeof(cnt_sev));

    if (!req_json || !req_json[0]) return pa_fail_json(PA_TOOL_SCAN, "BAD_REQUEST", "请求体为空", err, err_cap);
    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return pa_fail_json(PA_TOOL_SCAN, "BAD_REQUEST", "请求体不是合法 JSON 对象", err, err_cap);
    }

    v = pa_get(root, "case_id");
    if (v && !cJSON_IsNull(v)) {
        if (!cJSON_IsString(v) || !v->valuestring) {
            cJSON_Delete(root);
            return pa_fail_json(PA_TOOL_SCAN, "BAD_REQUEST", "case_id 必须为字符串", err, err_cap);
        }
        trim_copy(case_in, sizeof(case_in), v->valuestring, PA_CASE_MAX - 4);
    }
    r = pa_read_int_opt(root, "limit", &limit);
    if (r < 0) {
        cJSON_Delete(root);
        return pa_fail_json(PA_TOOL_SCAN, "BAD_REQUEST", "limit 必须为数字", err, err_cap);
    }
    if (r > 0) limit = pa_clamp(limit, 1, PA_MAX_LIMIT, PA_DEFAULT_LIMIT);
    else limit = PA_DEFAULT_LIMIT;

    v = pa_get(root, "options");
    if (v && !cJSON_IsNull(v)) {
        if (!cJSON_IsObject(v)) {
            cJSON_Delete(root);
            return pa_fail_json(PA_TOOL_SCAN, "BAD_REQUEST", "options 必须为对象", err, err_cap);
        }
        opts = v;
    }
    {
        int hv = 0, tv = 0;
        r = opts ? pa_read_int_opt(opts, "horizon_hours", &horizon) : 0;
        if (r < 0) {
            cJSON_Delete(root);
            return pa_fail_json(PA_TOOL_SCAN, "BAD_REQUEST", "horizon_hours 必须为数字", err, err_cap);
        }
        if (r > 0) hv = 1;
        if (r == 0) {
            r = pa_read_int_opt(root, "horizon_hours", &horizon);
            if (r < 0) {
                cJSON_Delete(root);
                return pa_fail_json(PA_TOOL_SCAN, "BAD_REQUEST", "horizon_hours 必须为数字", err, err_cap);
            }
            if (r > 0) hv = 1;
        }
        r = opts ? pa_read_int_opt(opts, "todo_timeout_hours", &todo_timeout) : 0;
        if (r < 0) {
            cJSON_Delete(root);
            return pa_fail_json(PA_TOOL_SCAN, "BAD_REQUEST", "todo_timeout_hours 必须为数字", err, err_cap);
        }
        if (r > 0) tv = 1;
        if (r == 0) {
            r = pa_read_int_opt(root, "todo_timeout_hours", &todo_timeout);
            if (r < 0) {
                cJSON_Delete(root);
                return pa_fail_json(PA_TOOL_SCAN, "BAD_REQUEST", "todo_timeout_hours 必须为数字", err, err_cap);
            }
            if (r > 0) tv = 1;
        }
        horizon = hv ? pa_clamp(horizon, 1, 8760, PA_DEFAULT_HORIZON) : PA_DEFAULT_HORIZON;
        todo_timeout = tv ? pa_clamp(todo_timeout, 1, 720, PA_DEFAULT_TODO_TIMEOUT) : PA_DEFAULT_TODO_TIMEOUT;
        include_acked = 0;
        if (opts) {
            cJSON* ia = pa_get(opts, "include_acked");
            if (ia && !cJSON_IsNull(ia)) include_acked = pa_bool_of(opts, "include_acked", 0);
            else include_acked = pa_bool_of(root, "include_acked", 0);
        } else {
            include_acked = pa_bool_of(root, "include_acked", 0);
        }
    }

    if (!g_db) {
        cJSON_Delete(root);
        return pa_fail_json(PA_TOOL_SCAN, "DB_UNAVAILABLE", "数据库未就绪：无法扫描主动提醒", err, err_cap);
    }

    now_ep = (long long)time(NULL);
    NowStr(generated_at, (int)sizeof(generated_at));

    ctx.warnings = cJSON_CreateArray();
    if (!ctx.warnings) {
        cJSON_Delete(root);
        return pa_fail_json(PA_TOOL_SCAN, "DB_ERROR", "内存不足，无法构建扫描结果", err, err_cap);
    }
    rc = pa_collect(&ctx, case_in, horizon, todo_timeout, now_ep);
    if (rc == -3) {
        char m[500];
        snprintf(m, sizeof(m), "%s", ctx.errm[0] ? ctx.errm : "案件不存在");
        free(ctx.items); free(ctx.cases); free(ctx.acks); free(ctx.cust_ids); cJSON_Delete(ctx.warnings); cJSON_Delete(root);
        return pa_fail_json(PA_TOOL_SCAN, "NOT_FOUND", m, err, err_cap);
    }
    if (rc == -1) {
        char m[500];
        snprintf(m, sizeof(m), "%s", ctx.errm[0] ? ctx.errm : "数据库未就绪");
        free(ctx.items); free(ctx.cases); free(ctx.acks); free(ctx.cust_ids); cJSON_Delete(ctx.warnings); cJSON_Delete(root);
        return pa_fail_json(PA_TOOL_SCAN, "DB_UNAVAILABLE", m, err, err_cap);
    }
    if (rc != 0) {
        char m[500];
        snprintf(m, sizeof(m), "%s", ctx.errm[0] ? ctx.errm : "读取主动提醒数据失败");
        free(ctx.items); free(ctx.cases); free(ctx.acks); free(ctx.cust_ids); cJSON_Delete(ctx.warnings); cJSON_Delete(root);
        return pa_fail_json(PA_TOOL_SCAN, "DB_ERROR", m, err, err_cap);
    }

    if (ctx.n > 1) qsort(ctx.items, (size_t)ctx.n, sizeof(PaItem), pa_cmp_items);
    detected_total = ctx.n;
    acked_total = 0;
    eligible = 0;
    for (i = 0; i < ctx.n; i++) {
        if (ctx.items[i].acked) acked_total++;
        if (include_acked || !ctx.items[i].acked) eligible++;
    }
    if (eligible > limit)
        pa_warn(&ctx, "共检测到 %d 条可展示提醒，超过 limit=%d，已按严重度截断", eligible, limit);

    out = cJSON_CreateObject();
    items = cJSON_CreateArray();
    counts = cJSON_CreateObject();
    if (!out || !items || !counts) {
        if (out) cJSON_Delete(out);
        if (items) cJSON_Delete(items);
        if (counts) cJSON_Delete(counts);
        free(ctx.items); free(ctx.cases); free(ctx.acks); free(ctx.cust_ids); cJSON_Delete(ctx.warnings); cJSON_Delete(root);
        return pa_fail_json(PA_TOOL_SCAN, "DB_ERROR", "内存不足，无法构建扫描结果", err, err_cap);
    }
    out_total = 0;
    for (i = 0; i < ctx.n && out_total < limit; i++) {
        int k;
        if (!include_acked && ctx.items[i].acked) continue;
        pa_item_to_json(items, &ctx.items[i]);
        out_total++;
        for (k = 0; k < 7; k++) {
            if (strcmp(ctx.items[i].kind, PA_KINDS[k]) == 0) { cnt_kind[k]++; break; }
        }
        for (k = 0; k < 4; k++) {
            if (strcmp(ctx.items[i].severity, PA_SEVS[k]) == 0) { cnt_sev[k]++; break; }
        }
    }

    {
        cJSON* bk = cJSON_CreateObject();
        cJSON* bs = cJSON_CreateObject();
        if (bk) {
            for (i = 0; i < 7; i++) cJSON_AddNumberToObject(bk, PA_KINDS[i], cnt_kind[i]);
            cJSON_AddItemToObject(counts, "by_kind", bk);
        }
        if (bs) {
            for (i = 0; i < 4; i++) cJSON_AddNumberToObject(bs, PA_SEVS[i], cnt_sev[i]);
            cJSON_AddItemToObject(counts, "by_severity", bs);
        }
        cJSON_AddNumberToObject(counts, "total", out_total);
        cJSON_AddNumberToObject(counts, "acked", acked_total);
    }

    summary[0] = 0;
    if (out_total <= 0) {
        if (detected_total <= 0)
            snprintf(summary, sizeof(summary), "主动扫描完成：暂无需要关注的提醒。");
        else if (!include_acked && acked_total > 0)
            snprintf(summary, sizeof(summary), "主动扫描完成：检测到 %d 条提醒，均已确认并按设置过滤（已确认 %d 条）；如需查看请启用 include_acked。", detected_total, acked_total);
        else
            snprintf(summary, sizeof(summary), "主动扫描完成：当前无可展示的提醒。");
    } else {
        snprintf(summary, sizeof(summary),
                 "主动扫描完成：共 %d 条提醒（critical %d、high %d、medium %d、low %d）；按类型：期限 %d、待办 %d、冲突 %d、证据 %d、文书 %d、重建 %d、其他 %d；检测到的条目中已确认 %d 条%s。请优先处理 critical/high 项，并人工复核。",
                 out_total, cnt_sev[0], cnt_sev[1], cnt_sev[2], cnt_sev[3],
                 cnt_kind[0], cnt_kind[1], cnt_kind[2], cnt_kind[3], cnt_kind[4], cnt_kind[5], cnt_kind[6],
                 acked_total, (!include_acked && acked_total > 0) ? "（已过滤已确认项）" : "");
    }
    summary[sizeof(summary) - 1] = 0;

    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "tool", PA_TOOL_SCAN);
    cJSON_AddStringToObject(out, "case_id", ctx.case_filter ? ctx.real_case : "");
    cJSON_AddItemToObject(out, "items", items);
    cJSON_AddItemToObject(out, "counts", counts);
    cJSON_AddNumberToObject(out, "total", out_total);
    cJSON_AddStringToObject(out, "summary", summary);
    cJSON_AddItemToObject(out, "warnings", ctx.warnings);
    ctx.warnings = NULL;
    cJSON_AddStringToObject(out, "generated_at", generated_at);
    cJSON_AddBoolToObject(out, "requires_human_review", 1);
    result = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);

    free(ctx.items); free(ctx.cases); free(ctx.acks); free(ctx.cust_ids);
    if (ctx.warnings) cJSON_Delete(ctx.warnings);
    cJSON_Delete(root);
    if (!result) return pa_fail_json(PA_TOOL_SCAN, "DB_ERROR", "扫描结果序列化失败（内存不足）", err, err_cap);
    return result;
}

/* ================= 写操作：proactive_acks UPSERT（持锁） ================= */
static void pa_copy_sql_err(char* msg, int cap) {
    const char* e = (g_db && S.errmsg(g_db)) ? S.errmsg(g_db) : "SQL 执行失败";
    if (msg && cap > 0) {
        snprintf(msg, (size_t)cap, "%s", e);
        msg[cap - 1] = 0;
    }
}

static int pa_upsert_ack_locked(const PaItem* it, const char* actor, const char* note,
                                const char* acked_at, long long* rowid_out, char* msg, int cap) {
    sqlite3_stmt* st = NULL;
    int rc, exists = 0;
    long long rowid = 0;
    if (!g_db) { snprintf(msg, (size_t)cap, "数据库未就绪"); return 0; }
    if (S.exec(g_db,
               "CREATE TABLE IF NOT EXISTS proactive_acks("
               "ack_id TEXT PRIMARY KEY, item_id TEXT, item_kind TEXT, case_id TEXT, "
               "actor TEXT, note TEXT, acked_at TEXT, created_at TEXT)",
               0, 0, 0) != SQLITE_OK) {
        pa_copy_sql_err(msg, cap);
        return 0;
    }
    rc = S.prepare_v2(g_db, "SELECT rowid FROM proactive_acks WHERE ack_id=?", -1, &st, NULL);
    if (rc != SQLITE_OK) { pa_copy_sql_err(msg, cap); return 0; }
    S.bind_text(st, 1, it->id, -1, SQLITE_TRANSIENT);
    if (S.step(st) == SQLITE_ROW) { exists = 1; rowid = S.column_int64(st, 0); }
    S.finalize(st);
    st = NULL;
    if (exists) {
        rc = S.prepare_v2(g_db,
                          "UPDATE proactive_acks SET item_id=?, item_kind=?, case_id=?, actor=?, note=?, acked_at=? WHERE ack_id=?",
                          -1, &st, NULL);
        if (rc != SQLITE_OK) { pa_copy_sql_err(msg, cap); return 0; }
        S.bind_text(st, 1, it->id, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, it->kind, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 3, it->case_id, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 4, actor, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 5, note, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 6, acked_at, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 7, it->id, -1, SQLITE_TRANSIENT);
        if (S.step(st) != SQLITE_DONE) {
            pa_copy_sql_err(msg, cap);
            S.finalize(st);
            return 0;
        }
        S.finalize(st);
        st = NULL;
    } else {
        rc = S.prepare_v2(g_db,
                          "INSERT INTO proactive_acks(ack_id, item_id, item_kind, case_id, actor, note, acked_at, created_at) "
                          "VALUES(?,?,?,?,?,?,?,?)", -1, &st, NULL);
        if (rc != SQLITE_OK) { pa_copy_sql_err(msg, cap); return 0; }
        S.bind_text(st, 1, it->id, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, it->id, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 3, it->kind, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 4, it->case_id, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 5, actor, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 6, note, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 7, acked_at, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 8, acked_at, -1, SQLITE_TRANSIENT);
        if (S.step(st) != SQLITE_DONE) {
            pa_copy_sql_err(msg, cap);
            S.finalize(st);
            return 0;
        }
        S.finalize(st);
        st = NULL;
        rc = S.prepare_v2(g_db, "SELECT rowid FROM proactive_acks WHERE ack_id=?", -1, &st, NULL);
        if (rc != SQLITE_OK) { pa_copy_sql_err(msg, cap); return 0; }
        S.bind_text(st, 1, it->id, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) rowid = S.column_int64(st, 0);
        S.finalize(st);
        st = NULL;
    }
    if (rowid <= 0) {
        snprintf(msg, (size_t)cap, "未能读取 proactive_acks 行号");
        return 0;
    }
    if (rowid_out) *rowid_out = rowid;
    return 1;
}

static void pa_rollback_tx(void) {
    DbLock();
    if (g_db) S.exec(g_db, "ROLLBACK", 0, 0, 0);
    DbUnlock();
}

/* 返回 1 成功；0 失败（msg 填原因）。同一事务内 UPSERT + Audit，任一步失败回滚。 */
static int pa_ack_write(const PaItem* it, const char* actor, const char* note,
                        const char* acked_at, long long* rowid_out, char* msg, int cap) {
    char em[300];
    char detail[900];
    char rowid_s[32];
    char t_id[180], t_case[80], t_actor[60], t_note[220];
    long long rowid = 0;
    int ok = 0, aok = 0;

    em[0] = 0;
    DbLock();
    if (!g_db) { DbUnlock(); snprintf(msg, (size_t)cap, "数据库未就绪"); return 0; }
    if (S.exec(g_db, "BEGIN IMMEDIATE", 0, 0, 0) != SQLITE_OK) {
        pa_copy_sql_err(em, sizeof(em));
        DbUnlock();
        snprintf(msg, (size_t)cap, "开启事务失败：%s", em);
        return 0;
    }
    ok = pa_upsert_ack_locked(it, actor, note, acked_at, &rowid, em, (int)sizeof(em));
    DbUnlock();
    if (!ok) {
        pa_rollback_tx();
        snprintf(msg, (size_t)cap, "写入 proactive_acks 失败：%s", em[0] ? em : "未知数据库错误");
        return 0;
    }

    /* 同一事务内写审计（Audit 检测到已在事务中，会直接加入当前事务而不自行提交） */
    snprintf(rowid_s, sizeof(rowid_s), "%lld", rowid);
    clip_utf8(t_id, sizeof(t_id), it->id, 160);
    clip_utf8(t_case, sizeof(t_case), it->case_id, 64);
    clip_utf8(t_actor, sizeof(t_actor), actor, 48);
    clip_utf8(t_note, sizeof(t_note), note, 180);
    snprintf(detail, sizeof(detail),
             "item_id=%s kind=%s case_id=%s actor=%s acked_at=%s note=%s",
             t_id, it->kind, t_case[0] ? t_case : "-", t_actor, acked_at, t_note[0] ? t_note : "-");
    detail[sizeof(detail) - 1] = 0;
    aok = Audit(actor, "PROACTIVE_ACK", "proactive_acks", rowid_s, detail);
    if (!aok) {
        pa_rollback_tx();
        snprintf(msg, (size_t)cap, "写入审计日志失败，已回滚确认操作");
        return 0;
    }

    DbLock();
    if (S.exec(g_db, "COMMIT", 0, 0, 0) != SQLITE_OK) {
        pa_copy_sql_err(em, sizeof(em));
        S.exec(g_db, "ROLLBACK", 0, 0, 0);
        DbUnlock();
        snprintf(msg, (size_t)cap, "提交确认事务失败：%s", em);
        return 0;
    }
    DbUnlock();
    if (rowid_out) *rowid_out = rowid;
    return 1;
}

/* ================= 入口 2：XzProactiveAck（写操作） ================= */
char* XzProactiveAck(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* v;
    PaCtx ctx;
    char item_id[PA_REF_MAX];
    char actor[PA_ACTOR_MAX];
    char note[PA_NOTE_MAX + 8];
    char acked_at[40];
    char msg[600];
    int rc, i, found = -1;
    long long rowid = 0;
    long long now_ep;
    cJSON* out = NULL;
    char* result = NULL;

    if (err && err_cap > 0) err[0] = 0;
    memset(&ctx, 0, sizeof(ctx));
    item_id[0] = 0;
    actor[0] = 0;
    note[0] = 0;

    if (!req_json || !req_json[0]) return pa_fail_json(PA_TOOL_ACK, "BAD_REQUEST", "请求体为空", err, err_cap);
    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return pa_fail_json(PA_TOOL_ACK, "BAD_REQUEST", "请求体不是合法 JSON 对象", err, err_cap);
    }
    v = pa_get(root, "id");
    if (!v || !cJSON_IsString(v) || !v->valuestring) {
        cJSON_Delete(root);
        return pa_fail_json(PA_TOOL_ACK, "BAD_REQUEST", "id 必须为非空字符串", err, err_cap);
    }
    if (!trim_copy(item_id, sizeof(item_id), v->valuestring, PA_REF_MAX - 4)) {
        cJSON_Delete(root);
        return pa_fail_json(PA_TOOL_ACK, "BAD_REQUEST", "id 不能为空", err, err_cap);
    }
    {
        cJSON* av = pa_get(root, "actor");
        if ((!av || !cJSON_IsString(av) || !av->valuestring || !av->valuestring[0]))
            av = pa_get(root, "user");
        if (av && cJSON_IsString(av) && av->valuestring && av->valuestring[0])
            trim_copy(actor, sizeof(actor), av->valuestring, 48);
        if (!actor[0]) snprintf(actor, sizeof(actor), "system");
        trim_copy(note, sizeof(note), pa_jstr(root, "note"), PA_NOTE_MAX);
    }
    cJSON_Delete(root);
    root = NULL;

    if (!g_db) return pa_fail_json(PA_TOOL_ACK, "DB_UNAVAILABLE", "数据库未就绪：无法确认提醒", err, err_cap);

    now_ep = (long long)time(NULL);
    NowStr(acked_at, (int)sizeof(acked_at));
    ctx.warnings = cJSON_CreateArray();
    if (!ctx.warnings) return pa_fail_json(PA_TOOL_ACK, "DB_ERROR", "内存不足，无法确认提醒", err, err_cap);

    /* 重新扫描当前可检测条目（含已确认），确认 id 真实存在 */
    rc = pa_collect(&ctx, "", PA_DEFAULT_HORIZON, PA_DEFAULT_TODO_TIMEOUT, now_ep);
    if (rc != 0) {
        char m[500];
        snprintf(m, sizeof(m), "%s", ctx.errm[0] ? ctx.errm : "读取当前提醒失败");
        free(ctx.items); free(ctx.cases); free(ctx.acks); free(ctx.cust_ids); cJSON_Delete(ctx.warnings);
        return pa_fail_json(PA_TOOL_ACK, rc == -1 ? "DB_UNAVAILABLE" : "DB_ERROR", m, err, err_cap);
    }
    for (i = 0; i < ctx.n; i++) {
        if (strcmp(ctx.items[i].id, item_id) == 0) { found = i; break; }
    }
    if (found < 0) {
        char m[500];
        snprintf(m, sizeof(m), "未在当前可检测提醒中找到该 id：%s（不会确认不存在的提醒）", item_id);
        free(ctx.items); free(ctx.cases); free(ctx.acks); free(ctx.cust_ids); cJSON_Delete(ctx.warnings);
        return pa_fail_json(PA_TOOL_ACK, "NOT_FOUND", m, err, err_cap);
    }

    msg[0] = 0;
    if (!pa_ack_write(&ctx.items[found], actor, note, acked_at, &rowid, msg, (int)sizeof(msg))) {
        char m[500];
        snprintf(m, sizeof(m), "%s", msg[0] ? msg : "确认写入失败");
        free(ctx.items); free(ctx.cases); free(ctx.acks); free(ctx.cust_ids); cJSON_Delete(ctx.warnings);
        return pa_fail_json(PA_TOOL_ACK, "DB_ERROR", m, err, err_cap);
    }

    out = cJSON_CreateObject();
    if (!out) {
        free(ctx.items); free(ctx.cases); free(ctx.acks); free(ctx.cust_ids); cJSON_Delete(ctx.warnings);
        return pa_fail_json(PA_TOOL_ACK, "DB_ERROR", "内存不足，无法构建确认结果", err, err_cap);
    }
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "tool", PA_TOOL_ACK);
    cJSON_AddStringToObject(out, "id", ctx.items[found].id);
    cJSON_AddBoolToObject(out, "acked", 1);
    cJSON_AddStringToObject(out, "kind", ctx.items[found].kind);
    cJSON_AddStringToObject(out, "severity", ctx.items[found].severity);
    cJSON_AddStringToObject(out, "case_id", ctx.items[found].case_id);
    cJSON_AddStringToObject(out, "ref", ctx.items[found].ref);
    cJSON_AddStringToObject(out, "actor", actor);
    cJSON_AddStringToObject(out, "note", note);
    cJSON_AddStringToObject(out, "acked_at", acked_at);
    cJSON_AddBoolToObject(out, "audit", 1);
    snprintf(msg, sizeof(msg),
             "已确认提醒 %s（类型 %s），已写入 proactive_acks 并记录审计日志；确认仅表示已知悉，不代表问题已实际处置。",
             ctx.items[found].ref, ctx.items[found].kind);
    msg[sizeof(msg) - 1] = 0;
    cJSON_AddStringToObject(out, "message", msg);
    result = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);

    free(ctx.items); free(ctx.cases); free(ctx.acks); free(ctx.cust_ids); cJSON_Delete(ctx.warnings);
    if (!result) return pa_fail_json(PA_TOOL_ACK, "DB_ERROR", "确认结果序列化失败（内存不足）", err, err_cap);
    return result;
}
