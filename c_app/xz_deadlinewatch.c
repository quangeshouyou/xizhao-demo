/* xz_deadlinewatch.c - 犀照「案件到期期限督办引擎」
 * 只读汇总真实期限内未完成事项（含已逾期）-> 计算剩余时间 -> 分级预警 -> 紧急度排序
 * -> 可选大模型生成督办建议（严格校验，失败不伪造）。建议 HTTP：POST /deadline/watch。
 * 详细契约见 xz_deadlinewatch.h。不写库、不写文件；仅通过 ai.c 访问模型（可选）。 */

#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "db.h"
#include "cJSON.h"
#include "ai.h"
#include "xz_deadlinewatch.h"

#define DW_MAX_LOAD      20000      /* 最多读取的期限行数（防御性上限） */
#define DW_AI_MAX_ITEMS  60         /* 送给大模型的清单条数上限 */
#define DW_AI_MAX_BYTES  7000       /* 送给大模型的清单字节上限 */
#define DW_AI_MAX_ADVICE 30         /* 采纳的 AI 建议条数上限 */
#define DW_MODEL_OUT_CAP (64 * 1024)
#define DW_MSG_CAP       1024

/* 预警等级（字符串常量，ASCII） */
#define AL_OVERDUE  "overdue"
#define AL_CRITICAL "critical"
#define AL_HIGH     "high"
#define AL_MEDIUM   "medium"
#define AL_LOW      "low"
#define AL_NORMAL   "normal"
#define AL_UNKNOWN  "unknown"
#define AL_DONE     "done"

typedef struct {
    char id[128];
    char ref_id[160];
    char case_id[128];
    char case_no[80];
    char case_title[200];
    char name[200];
    char due[80];            /* 原始 due 文本（UTF-8 安全截断） */
    char due_ts[24];         /* 规范化 UTC "YYYY-MM-DD HH:MM:SS"，未解析为空 */
    char notes[300];         /* legal_basis 等备注 */
    long long due_epoch;
    double remaining_hours;  /* 解析失败时无意义 */
    int has_due;             /* 1 = due 解析成功 */
    int done;                /* 1 = 已完成 */
    int is_unknown;          /* 1 = 未完成且 due 不可解析（计入 unknown） */
    int in_items;            /* 1 = 进入 items */
    const char* alert;
} DwItem;

typedef struct {
    DwItem* arr;
    int n;
    int cap;
    int n_outside;
    int n_unparsable;
} DwList;

typedef struct {
    int horizon;
    int include_done;
    int use_ai;
    char case_in[136];
    char real_case[136];
} DwOpts;

/* ================= 基础工具 ================= */
static void dw_err(char* err, int ecap, const char* msg) {
    if (err && ecap > 0) snprintf(err, (size_t)ecap, "%s", msg ? msg : "");
}

static char* dw_err_json(const char* code, const char* msg, char* err, int ecap) {
    cJSON* r;
    char* out;
    dw_err(err, ecap, msg);
    r = cJSON_CreateObject();
    if (!r) return NULL;
    cJSON_AddBoolToObject(r, "ok", 0);
    cJSON_AddStringToObject(r, "tool", "deadline_watch");
    cJSON_AddStringToObject(r, "code", code ? code : "DB_UNAVAILABLE");
    cJSON_AddStringToObject(r, "message", msg ? msg : "未知错误");
    out = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return out;
}

static cJSON* dw_get(cJSON* o, const char* k) {
    return (o && cJSON_IsObject(o)) ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
}

static const char* dw_jstr(cJSON* o, const char* k) {
    cJSON* v = dw_get(o, k);
    if (v && cJSON_IsString(v) && v->valuestring) return v->valuestring;
    return "";
}

static int dw_bool_of(cJSON* o, const char* k, int def) {
    cJSON* v = dw_get(o, k);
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
    char tmp[4096];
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

static const char* dw_txt_col(sqlite3_stmt* st, int idx) {
    const unsigned char* v = S.column_text(st, idx);
    return v ? (const char*)v : "";
}

/* ================= 时间解析（UTC / 不依赖时区） ================= */
static long long days_from_civil(int y, int m, int d) {
    long long yy = (long long)y - (m <= 2 ? 1 : 0);
    long long era = (yy >= 0 ? yy : yy - 399) / 400;
    unsigned yoe = (unsigned)(yy - era * 400);
    unsigned doy = (unsigned)((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (long long)doe - 719468;
}

static void civil_from_days(long long z, int* yy, int* mm, int* dd) {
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

static int days_in_month(int y, int m) {
    static const int dm[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (m < 1 || m > 12) return 0;
    if (m == 2) {
        int leap = ((y % 4 == 0 && y % 100 != 0) || (y % 400 == 0)) ? 1 : 0;
        return 28 + leap;
    }
    return dm[m - 1];
}

static void format_epoch(long long ep, char norm[24]) {
    long long days = ep / 86400;
    long long rem = ep % 86400;
    int y, m, d, hh, mi, ss;
    if (rem < 0) { rem += 86400; days -= 1; }
    civil_from_days(days, &y, &m, &d);
    hh = (int)(rem / 3600);
    mi = (int)((rem % 3600) / 60);
    ss = (int)(rem % 60);
    snprintf(norm, 24, "%04d-%02d-%02d %02d:%02d:%02d", y, m, d, hh, mi, ss);
}

static int read_digits(const char** p, int min_n, int max_n, int* out) {
    const char* s = *p;
    int n = 0, v = 0;
    while (n < max_n && s[n] >= '0' && s[n] <= '9') { v = v * 10 + (s[n] - '0'); n++; }
    if (n < min_n) return 0;
    *p = s + n;
    *out = v;
    return 1;
}

/* 解析时间字符串：数字时间戳(秒/毫秒/微秒)、
 * YYYY-MM-DD[ T]HH:MM[:SS[.fff]][Z|±HH[:MM]]、YYYY/MM/DD、YYYY年MM月DD日 等。
 * 无时区后缀的日期时间按 UTC 解释（与库内时间为 UTC 存储的约定一致）。
 * 成功返回 1 并写 norm + epoch。 */
static int parse_ts(const char* raw, char norm[24], long long* epoch_out) {
    char buf[128];
    char* p;
    size_t len;
    int i, nd = 0, numeric = 1;
    const char* q;
    int y, m, d, hh = 0, mm = 0, ss = 0;
    long long ep, days;
    int tz_min = 0, has_tz = 0;

    if (!raw || !raw[0]) return 0;
    clip_utf8(buf, sizeof(buf), raw, 110);
    p = buf;
    while (*p == ' ' || *p == '\t') p++;
    len = strlen(p);
    while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t' || p[len - 1] == '\r' || p[len - 1] == '\n')) p[--len] = '\0';
    if (!len) return 0;

    /* 纯数字时间戳（秒/毫秒/微秒） */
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
        format_epoch(v, norm);
        if (epoch_out) *epoch_out = v;
        return 1;
    }

    q = p;
    if (!read_digits(&q, 4, 4, &y)) return 0;
    if (*q == '-' || *q == '/') q++;
    else if ((unsigned char)*q == 0xE5 && (unsigned char)q[1] == 0xB9 && (unsigned char)q[2] == 0xB4) q += 3; /* 年 */
    else return 0;
    if (!read_digits(&q, 1, 2, &m)) return 0;
    if (*q == '-' || *q == '/') q++;
    else if ((unsigned char)*q == 0xE6 && (unsigned char)q[1] == 0x9C && (unsigned char)q[2] == 0x88) q += 3; /* 月 */
    else return 0;
    if (!read_digits(&q, 1, 2, &d)) return 0;
    if ((unsigned char)*q == 0xE6 && (unsigned char)q[1] == 0x97 && (unsigned char)q[2] == 0xA5) q += 3; /* 日 */
    while (*q == ' ' || *q == '\t' || *q == 'T' || *q == 't') q++;
    if (*q >= '0' && *q <= '9') {
        if (!read_digits(&q, 1, 2, &hh)) return 0;
        if (*q != ':') return 0;
        q++;
        if (!read_digits(&q, 1, 2, &mm)) return 0;
        if (*q == ':') {
            q++;
            if (!read_digits(&q, 1, 2, &ss)) return 0;
            if (*q == '.') { /* 跳过小数秒 */
                q++;
                while (*q >= '0' && *q <= '9') q++;
            }
        }
    }
    while (*q == ' ' || *q == '\t') q++;
    if (*q == 'Z' || *q == 'z') { q++; has_tz = 1; }
    else if (*q == '+' || *q == '-') {
        int sign = (*q == '-') ? -1 : 1;
        int th = 0, tm = 0;
        q++;
        if (read_digits(&q, 1, 2, &th)) {
            if (*q == ':') q++;
            if (!read_digits(&q, 0, 2, &tm)) tm = 0;
            if (th > 23 || tm > 59) return 0;
            tz_min = sign * (th * 60 + tm);
            has_tz = 1;
        } else return 0;
    }
    (void)has_tz;
    if (*q != '\0') return 0; /* 尾部残留视为不可解析 */
    if (y < 1000 || y > 9999) return 0;
    if (m < 1 || m > 12) return 0;
    if (d < 1 || d > days_in_month(y, m)) return 0;
    if (hh > 23 || mm > 59 || ss > 59) return 0;
    days = days_from_civil(y, m, d);
    ep = days * 86400 + (long long)hh * 3600 + (long long)mm * 60 + ss - (long long)tz_min * 60;
    format_epoch(ep, norm);
    if (epoch_out) *epoch_out = ep;
    return 1;
}

/* ================= 列表容器 ================= */
static int dw_push(DwList* L, const DwItem* it) {
    if (!L) return 0;
    if (L->n >= L->cap) {
        int nc = L->cap ? L->cap * 2 : 128;
        DwItem* na;
        if (nc > DW_MAX_LOAD) nc = DW_MAX_LOAD;
        if (nc <= L->n) return 0;
        na = (DwItem*)realloc(L->arr, (size_t)nc * sizeof(DwItem));
        if (!na) return 0;
        L->arr = na;
        L->cap = nc;
    }
    L->arr[L->n++] = *it;
    return 1;
}

/* ================= 只读 DB 辅助 ================= */
static int dw_table_exists_locked(const char* name) {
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

static int dw_col_exists_locked(const char* table, const char* col) {
    char sql[128];
    sqlite3_stmt* st = NULL;
    int found = 0;
    if (!g_db || !table || !col) return 0;
    snprintf(sql, sizeof(sql), "PRAGMA table_info(%s)", table);
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        while (S.step(st) == SQLITE_ROW) {
            const char* nm = dw_txt_col(st, 1);
            if (nm && strcmp(nm, col) == 0) { found = 1; break; }
        }
        S.finalize(st);
    }
    return found;
}

static const char* dw_pick_col_locked(const char* table, const char* const* names, int cnt) {
    int i;
    for (i = 0; i < cnt; i++) {
        if (dw_col_exists_locked(table, names[i])) return names[i];
    }
    return NULL;
}

/* 完成态判定：status 大写后属于常见完成态 / 中文完成词 */
static int dw_status_is_done(const char* status) {
    char up[64];
    size_t i;
    if (!status || !status[0]) return 0;
    clip_utf8(up, sizeof(up), status, 40);
    for (i = 0; up[i]; i++) {
        if (up[i] >= 'a' && up[i] <= 'z') up[i] = (char)(up[i] - 'a' + 'A');
    }
    if (!strcmp(up, "DONE") || !strcmp(up, "COMPLETED") || !strcmp(up, "COMPLETE") ||
        !strcmp(up, "FINISHED") || !strcmp(up, "CLOSED") || !strcmp(up, "CANCELLED") ||
        !strcmp(up, "CANCELED") || !strcmp(up, "VOID") || !strcmp(up, "ARCHIVED") ||
        !strcmp(up, "已办结") || !strcmp(up, "已完成") || !strcmp(up, "已取消") ||
        !strcmp(up, "已作废") || !strcmp(up, "办结") || !strcmp(up, "完成")) return 1;
    return 0;
}

/* ================= 读取并计算 =================
 * 返回：1 正常；-1 DB 未就绪/表缺失；-3 case 不存在。 */
static int dw_collect(DwOpts* opt, DwList* L, long long now_ep, char* err, int ecap) {
    static const char* const NAME_COLS[] = { "node_type", "name", "title" };
    static const char* const DUE_COLS[]  = { "due_at", "due", "due_date", "deadline_at" };
    static const char* const NOTE_COLS[] = { "legal_basis", "notes", "description" };
    const char* c_name;
    const char* c_due;
    const char* c_note = NULL;
    int has_case = 0, has_status = 0, has_done = 0, has_completed_at = 0;
    int has_cases = 0, has_case_no = 0, has_case_title = 0;
    char sql[1024];
    sqlite3_stmt* st = NULL;
    int rc;

    if (!g_db) return -1;

    DbLock();

    if (!dw_table_exists_locked("deadlines")) {
        DbUnlock();
        snprintf(err, (size_t)ecap, "数据库缺少 deadlines 表，无法读取期限数据");
        return -1;
    }
    c_name = dw_pick_col_locked("deadlines", NAME_COLS, 3);
    c_due = dw_pick_col_locked("deadlines", DUE_COLS, 4);
    if (!c_due || !dw_col_exists_locked("deadlines", "id")) {
        DbUnlock();
        snprintf(err, (size_t)ecap, "deadlines 表缺少到期时间列或主键列，无法督办");
        return -1;
    }
    c_note = dw_pick_col_locked("deadlines", NOTE_COLS, 3);
    has_case = dw_col_exists_locked("deadlines", "case_id");
    has_status = dw_col_exists_locked("deadlines", "status");
    has_done = dw_col_exists_locked("deadlines", "done");
    has_completed_at = dw_col_exists_locked("deadlines", "completed_at");

    has_cases = dw_table_exists_locked("cases");
    if (has_cases) {
        has_case_no = dw_col_exists_locked("cases", "case_no");
        has_case_title = dw_col_exists_locked("cases", "title");
    }

    /* 指定 case_id 时先解析真实案件（id 或案号）；不存在 -> CASE_NOT_FOUND */
    if (opt->case_in[0]) {
        int found = 0;
        rc = S.prepare_v2(g_db, "SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", -1, &st, NULL);
        if (rc == SQLITE_OK) {
            S.bind_text(st, 1, opt->case_in, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, opt->case_in, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                trim_copy(opt->real_case, sizeof(opt->real_case), dw_txt_col(st, 0), 120);
                found = opt->real_case[0] ? 1 : 0;
            }
            S.finalize(st);
            st = NULL;
        }
        if (!found) {
            DbUnlock();
            snprintf(err, (size_t)ecap, "案件不存在：未在案件库中找到 case_id/案号 %s", opt->case_in);
            return -3;
        }
    }

    /* 组装只读查询（列名均来自 PRAGMA 白名单，非用户输入） */
    {
        char cols[640];
        cols[0] = '\0';
        sappend(cols, sizeof(cols), "SELECT d.id");
        if (has_case) sappend(cols, sizeof(cols), ", COALESCE(d.case_id,'')");
        else sappend(cols, sizeof(cols), ",''");
        if (c_name) { sappend(cols, sizeof(cols), ", COALESCE(d."); sappend(cols, sizeof(cols), c_name); sappend(cols, sizeof(cols), ",'')"); }
        else sappend(cols, sizeof(cols), ",''");
        sappend(cols, sizeof(cols), ", COALESCE(d.");
        sappend(cols, sizeof(cols), c_due);
        sappend(cols, sizeof(cols), ",'')");
        if (has_status) sappend(cols, sizeof(cols), ", COALESCE(d.status,'')");
        else sappend(cols, sizeof(cols), ",''");
        if (c_note) { sappend(cols, sizeof(cols), ", COALESCE(d."); sappend(cols, sizeof(cols), c_note); sappend(cols, sizeof(cols), ",'')"); }
        else sappend(cols, sizeof(cols), ",''");
        sappend(cols, sizeof(cols), ", CASE WHEN ");
        if (has_done) sappend(cols, sizeof(cols), "COALESCE(d.done,0)<>0");
        else sappend(cols, sizeof(cols), "0");
        sappend(cols, sizeof(cols), " OR ");
        if (has_completed_at) sappend(cols, sizeof(cols), "COALESCE(d.completed_at,'')<>''");
        else sappend(cols, sizeof(cols), "0");
        sappend(cols, sizeof(cols), " THEN 1 ELSE 0 END");
        if (has_cases && has_case_no) sappend(cols, sizeof(cols), ", COALESCE(c.case_no,'')");
        else sappend(cols, sizeof(cols), ",''");
        if (has_cases && has_case_title) sappend(cols, sizeof(cols), ", COALESCE(c.title,'')");
        else sappend(cols, sizeof(cols), ",''");
        snprintf(sql, sizeof(sql), "%s FROM deadlines d%s%s ORDER BY d.id LIMIT %d",
                 cols,
                 (has_cases && has_case) ? " LEFT JOIN cases c ON c.id = d.case_id" : "",
                 (opt->real_case[0] && has_case) ? " WHERE d.case_id=?" : "",
                 DW_MAX_LOAD);
    }

    rc = S.prepare_v2(g_db, sql, -1, &st, NULL);
    if (rc != SQLITE_OK) {
        DbUnlock();
        snprintf(err, (size_t)ecap, "读取期限数据失败（SQL 准备错误）");
        return -1;
    }
    if (opt->real_case[0] && has_case) S.bind_text(st, 1, opt->real_case, -1, SQLITE_TRANSIENT);

    while (S.step(st) == SQLITE_ROW) {
        DwItem it;
        const char* status;
        int state_done = 0;
        memset(&it, 0, sizeof(it));
        trim_copy(it.id, sizeof(it.id), dw_txt_col(st, 0), 120);
        if (!it.id[0]) continue;
        trim_copy(it.case_id, sizeof(it.case_id), dw_txt_col(st, 1), 120);
        trim_copy(it.name, sizeof(it.name), dw_txt_col(st, 2), 150);
        clip_utf8(it.due, sizeof(it.due), dw_txt_col(st, 3), 72);
        status = dw_txt_col(st, 4);
        trim_copy(it.notes, sizeof(it.notes), dw_txt_col(st, 5), 240);
        state_done = (int)S.column_int(st, 6);
        trim_copy(it.case_no, sizeof(it.case_no), dw_txt_col(st, 7), 70);
        trim_copy(it.case_title, sizeof(it.case_title), dw_txt_col(st, 8), 160);
        snprintf(it.ref_id, sizeof(it.ref_id), "deadline:%s", it.id);
        if (!it.name[0]) snprintf(it.name, sizeof(it.name), "%s", it.notes[0] ? it.notes : "期限事项");
        it.done = (state_done || dw_status_is_done(status)) ? 1 : 0;
        it.has_due = parse_ts(it.due, it.due_ts, &it.due_epoch);
        if (it.has_due) {
            long long diff = it.due_epoch - now_ep;
            it.remaining_hours = (double)diff / 3600.0;
        }
        if (it.done) {
            if (opt->include_done) {
                it.alert = AL_DONE;
                it.in_items = 1;
                dw_push(L, &it);
            }
            continue; /* 已完成默认不督办 */
        }
        if (!it.has_due) {
            it.is_unknown = 1;
            it.alert = AL_UNKNOWN;
            it.in_items = 1;
            L->n_unparsable++;
            dw_push(L, &it);
            continue;
        }
        /* 逾期：due < now；其余按剩余小时分级 */
        if (it.due_epoch < now_ep) it.alert = AL_OVERDUE;
        else if (it.remaining_hours <= 4.0) it.alert = AL_CRITICAL;
        else if (it.remaining_hours <= 12.0) it.alert = AL_HIGH;
        else if (it.remaining_hours <= 24.0) it.alert = AL_MEDIUM;
        else if (it.remaining_hours <= 72.0) it.alert = AL_LOW;
        else it.alert = AL_NORMAL;
        if (!strcmp(it.alert, AL_OVERDUE) || it.remaining_hours <= (double)opt->horizon) {
            it.in_items = 1;
            dw_push(L, &it);
        } else {
            L->n_outside++;
        }
    }
    S.finalize(st);
    DbUnlock();
    return 1;
}

/* ================= 排序 ================= */
static int dw_group(const DwItem* x) {
    if (x->done) return 2;
    if (!x->has_due) return 1;
    return 0;
}

static int dw_cmp(const void* a, const void* b) {
    const DwItem* x = (const DwItem*)a;
    const DwItem* y = (const DwItem*)b;
    int gx = dw_group(x), gy = dw_group(y);
    if (gx != gy) return gx - gy;
    if (gx == 0) {
        if (x->remaining_hours < y->remaining_hours) return -1;
        if (x->remaining_hours > y->remaining_hours) return 1;
    }
    return strcmp(x->id, y->id);
}

/* ================= 汇总文本 ================= */
static void dw_build_summary(const DwList* L, const DwOpts* opt, int cnt[8], int total,
                             char* out, size_t cap) {
    char b[1024];
    b[0] = '\0';
    if (total <= 0) {
        if (opt->real_case[0]) snprintf(b, sizeof(b), "暂无待督办期限：该案件在督办范围内没有未完成期限记录。");
        else snprintf(b, sizeof(b), "暂无待督办期限：数据库中暂无未完成期限记录。");
        if (L->n_outside > 0) {
            char t[160];
            snprintf(t, sizeof(t), "另有 %d 项未完成期限在当前督办时间范围（%d 小时）之外。", L->n_outside, opt->horizon);
            sappend(b, sizeof(b), t);
        }
        snprintf(out, cap, "%s", b);
        return;
    }
    snprintf(b, sizeof(b), "共 %d 项待督办：逾期 %d、critical %d、high %d、medium %d、low %d、normal %d",
             total, cnt[0], cnt[1], cnt[2], cnt[3], cnt[4], cnt[5]);
    if (cnt[6] > 0) {
        char t[64];
        snprintf(t, sizeof(t), "、unknown %d", cnt[6]);
        sappend(b, sizeof(b), t);
    }
    if (opt->include_done && cnt[7] > 0) {
        char t[64];
        snprintf(t, sizeof(t), "、已完成 %d", cnt[7]);
        sappend(b, sizeof(b), t);
    }
    sappend(b, sizeof(b), "。");
    if (L->n_outside > 0) {
        char t[180];
        snprintf(t, sizeof(t), "另有 %d 项在督办时间范围（%d 小时）之外未列出。", L->n_outside, opt->horizon);
        sappend(b, sizeof(b), t);
    }
    if (cnt[0] > 0) sappend(b, sizeof(b), "存在已逾期期限，请优先核查并依法及时处置。");
    snprintf(out, cap, "%s", b);
}

/* ================= AI 增强 ================= */
static const char* DW_AI_SYS =
    "你是办案期限督办助手。仅依据用户消息中的真实期限清单生成简明督办建议，"
    "严禁编造法条、日期、案号、当事人或案件事实；不得引用清单中不存在的 ref_id。"
    "只输出严格 JSON，不要任何分析文字、不要代码块、不要 Markdown，直接以 { 开头："
    "{\"summary\":\"督办总述（中文，1-3句）\","
    "\"advice\":[{\"ref_id\":\"deadline:<id>\",\"action\":\"建议处置步骤（中文，简短）\",\"priority\":1}]}。"
    "priority 为 1-5 的整数，1 最紧急；advice 最多 30 条；只可引用清单中真实出现的 ref_id。";

static char* dw_build_ai_user(const DwList* L, const DwOpts* opt, long long now_ep, int total) {
    char head[512];
    char now_s[24];
    char* buf;
    size_t cap = DW_AI_MAX_BYTES + 1024;
    size_t used;
    int i, sent = 0;

    format_epoch(now_ep, now_s);
    buf = (char*)malloc(cap);
    if (!buf) return NULL;
    buf[0] = '\0';
    snprintf(head, sizeof(head),
             "当前 UTC 时间：%s；督办时间范围：%d 小时（含全部逾期项）；待督办共 %d 项。\n"
             "期限清单（每行：ref_id|案号|案名|期限名称|到期(原始)|剩余小时(负数为逾期)|预警）：\n",
             now_s, opt->horizon, total);
    sappend(buf, cap, head);
    used = strlen(buf);
    for (i = 0; i < L->n && sent < DW_AI_MAX_ITEMS; i++) {
        const DwItem* it = &L->arr[i];
        char line[900];
        char rem[32];
        char nm[110], ct[110], cn[64], du[64];
        size_t ln;
        if (!it->in_items) continue;
        clip_utf8(nm, sizeof(nm), it->name, 90);
        clip_utf8(ct, sizeof(ct), it->case_title, 90);
        clip_utf8(cn, sizeof(cn), it->case_no, 48);
        clip_utf8(du, sizeof(du), it->due, 56);
        if (it->has_due) snprintf(rem, sizeof(rem), "%.2f", it->remaining_hours);
        else snprintf(rem, sizeof(rem), "null");
        snprintf(line, sizeof(line), "%s|%s|%s|%s|%s|%s|%s\n",
                 it->ref_id, cn, ct, nm, du, rem, it->alert ? it->alert : "");
        ln = strlen(line);
        if (used + ln > DW_AI_MAX_BYTES) break; /* 字节预算：在行边界截断 */
        sappend(buf, cap, line);
        used += ln;
        sent++;
    }
    sappend(buf, cap, "请按系统要求输出 JSON（summary + advice），只引用上面清单中的 ref_id，不要编造法条或日期。");
    return buf;
}

static char* dw_strip_fence(const char* s) {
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
        a = s;
        n = strlen(s);
    }
    out = (char*)malloc(n + 1);
    if (!out) return NULL;
    memcpy(out, a, n);
    out[n] = '\0';
    return out;
}

typedef struct {
    char ref_id[160];
    char action[360];
    int priority;
    int idx;
} DwAdvice;

static int dw_ref_exists(const DwList* L, const char* ref) {
    int i;
    if (!ref || !ref[0]) return 0;
    for (i = 0; i < L->n; i++) {
        if (L->arr[i].in_items && !strcmp(L->arr[i].ref_id, ref)) return 1;
    }
    return 0;
}

static int dw_cmp_advice(const void* a, const void* b) {
    const DwAdvice* x = (const DwAdvice*)a;
    const DwAdvice* y = (const DwAdvice*)b;
    if (x->priority != y->priority) return x->priority - y->priority;
    return x->idx - y->idx;
}

/* 校验模型输出 -> 新建 ai 对象 {summary, advice}；无可信内容返回 NULL（不伪造） */
static cJSON* dw_sanitize_ai(cJSON* model, const DwList* L) {
    DwAdvice adv[DW_AI_MAX_ADVICE];
    int na = 0, i, cnt;
    char summary[1400];
    cJSON* out;
    cJSON* arr;
    cJSON* ja;

    if (!model || !cJSON_IsObject(model)) return NULL;
    clip_utf8(summary, sizeof(summary), dw_jstr(model, "summary"), 1200);

    ja = dw_get(model, "advice");
    cnt = (ja && cJSON_IsArray(ja)) ? cJSON_GetArraySize(ja) : 0;
    for (i = 0; i < cnt && na < DW_AI_MAX_ADVICE * 4 && na < 200; i++) {
        cJSON* it = cJSON_GetArrayItem(ja, i);
        char rid[160], act[360];
        int prio;
        cJSON* jp;
        if (!it || !cJSON_IsObject(it)) continue;
        trim_copy(rid, sizeof(rid), dw_jstr(it, "ref_id"), 150);
        if (!dw_ref_exists(L, rid)) continue; /* 无效/虚构 ref_id 丢弃 */
        clip_utf8(act, sizeof(act), dw_jstr(it, "action"), 300);
        if (!act[0]) continue;
        prio = 3;
        jp = dw_get(it, "priority");
        if (jp && cJSON_IsNumber(jp)) {
            prio = (int)jp->valuedouble;
            if (prio < 1) prio = 1;
            if (prio > 99) prio = 99;
        }
        memset(&adv[na], 0, sizeof(adv[na]));
        snprintf(adv[na].ref_id, sizeof(adv[na].ref_id), "%s", rid);
        snprintf(adv[na].action, sizeof(adv[na].action), "%s", act);
        adv[na].priority = prio;
        adv[na].idx = na;
        na++;
    }
    if (na > DW_AI_MAX_ADVICE) na = DW_AI_MAX_ADVICE;
    if (na > 1) qsort(adv, (size_t)na, sizeof(adv[0]), dw_cmp_advice);

    if (!summary[0] && na <= 0) return NULL;
    out = cJSON_CreateObject();
    if (!out) return NULL;
    cJSON_AddStringToObject(out, "summary", summary);
    arr = cJSON_CreateArray();
    for (i = 0; i < na; i++) {
        cJSON* o = cJSON_CreateObject();
        if (!o) continue;
        cJSON_AddStringToObject(o, "ref_id", adv[i].ref_id);
        cJSON_AddStringToObject(o, "action", adv[i].action);
        cJSON_AddNumberToObject(o, "priority", adv[i].priority);
        cJSON_AddItemToArray(arr, o);
    }
    cJSON_AddItemToObject(out, "advice", arr);
    return out;
}

/* ================= 输出组装辅助 ================= */
static void dw_add_item_json(cJSON* arr, const DwItem* it) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return;
    cJSON_AddStringToObject(o, "id", it->id);
    cJSON_AddStringToObject(o, "ref_id", it->ref_id);
    cJSON_AddStringToObject(o, "case_id", it->case_id);
    if (it->case_no[0]) cJSON_AddStringToObject(o, "case_no", it->case_no);
    if (it->case_title[0]) cJSON_AddStringToObject(o, "case_title", it->case_title);
    cJSON_AddStringToObject(o, "name", it->name);
    cJSON_AddStringToObject(o, "due", it->due);
    if (it->has_due) {
        double r = it->remaining_hours;
        double rounded = (r >= 0 ? (double)((long long)(r * 100.0 + 0.5)) : (double)((long long)(r * 100.0 - 0.5))) / 100.0;
        cJSON_AddStringToObject(o, "due_ts", it->due_ts);
        cJSON_AddNumberToObject(o, "remaining_hours", rounded);
    } else {
        cJSON_AddNullToObject(o, "remaining_hours");
    }
    cJSON_AddBoolToObject(o, "overdue", (!it->done && it->has_due && it->alert && !strcmp(it->alert, AL_OVERDUE)) ? 1 : 0);
    cJSON_AddStringToObject(o, "alert", it->alert ? it->alert : AL_UNKNOWN);
    cJSON_AddBoolToObject(o, "done", it->done ? 1 : 0);
    if (it->notes[0]) cJSON_AddStringToObject(o, "notes", it->notes);
    cJSON_AddItemToArray(arr, o);
}

static const char* const AL_ORDER[8] = {
    AL_OVERDUE, AL_CRITICAL, AL_HIGH, AL_MEDIUM, AL_LOW, AL_NORMAL, AL_UNKNOWN, AL_DONE
};

/* ================= 入口 ================= */
char* XzDeadlineWatch(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* v;
    DwOpts opt;
    DwList L;
    long long now_ep;
    char now_s[24];
    int rc, i;
    int cnt[8];
    int total = 0;
    char msg[DW_MSG_CAP];
    char summary_text[1024];
    int ai_enhanced = 0;
    cJSON* ai_obj = NULL;
    char ai_error[700];
    char* result = NULL;

    if (err && err_cap > 0) err[0] = '\0';
    memset(&opt, 0, sizeof(opt));
    memset(&L, 0, sizeof(L));
    memset(cnt, 0, sizeof(cnt));
    ai_error[0] = '\0';

    /* 1) 解析请求 */
    if (!req_json || !req_json[0]) return dw_err_json("BAD_REQUEST", "请求体为空", err, err_cap);
    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return dw_err_json("BAD_REQUEST", "请求体不是合法 JSON 对象", err, err_cap);
    }
    v = dw_get(root, "case_id");
    if (v && !cJSON_IsNull(v)) {
        if (!cJSON_IsString(v) || !v->valuestring) {
            cJSON_Delete(root);
            return dw_err_json("BAD_REQUEST", "case_id 必须为字符串", err, err_cap);
        }
        trim_copy(opt.case_in, sizeof(opt.case_in), v->valuestring, 128);
    }
    opt.horizon = 168;
    v = dw_get(root, "horizon_hours");
    if (v) {
        double h = -1.0;
        if (cJSON_IsNumber(v)) h = v->valuedouble;
        else if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) h = atof(v->valuestring);
        else if (!cJSON_IsNull(v)) {
            cJSON_Delete(root);
            return dw_err_json("BAD_REQUEST", "horizon_hours 必须为数字", err, err_cap);
        }
        if (h >= 0.0) {
            int hi = (int)(h + 0.5);
            if (hi < 1) hi = 1;
            if (hi > 8760) hi = 8760;
            opt.horizon = hi;
        }
    }
    opt.include_done = dw_bool_of(root, "include_done", 0);
    opt.use_ai = dw_bool_of(root, "use_ai", 1);

    if (!g_db) {
        cJSON_Delete(root);
        return dw_err_json("DB_UNAVAILABLE", "数据库未就绪：无法读取期限数据", err, err_cap);
    }

    /* 2) 只读汇总 + 计算 */
    now_ep = (long long)time(NULL);
    format_epoch(now_ep, now_s);
    msg[0] = '\0';
    rc = dw_collect(&opt, &L, now_ep, msg, (int)sizeof(msg));
    if (rc == -1) {
        free(L.arr);
        cJSON_Delete(root);
        return dw_err_json("DB_UNAVAILABLE", msg[0] ? msg : "数据库读取失败", err, err_cap);
    }
    if (rc == -3) {
        free(L.arr);
        cJSON_Delete(root);
        return dw_err_json("CASE_NOT_FOUND", msg[0] ? msg : "案件不存在", err, err_cap);
    }

    /* 3) 排序（逾期在前且越久越前，其余 remaining 升序；unknown/done 靠后） */
    if (L.n > 1) qsort(L.arr, (size_t)L.n, sizeof(DwItem), dw_cmp);

    for (i = 0; i < L.n; i++) {
        int k;
        if (!L.arr[i].in_items) continue;
        total++;
        for (k = 0; k < 8; k++) {
            if (L.arr[i].alert && strcmp(L.arr[i].alert, AL_ORDER[k]) == 0) { cnt[k]++; break; }
        }
    }
    dw_build_summary(&L, &opt, cnt, total, summary_text, sizeof(summary_text));

    /* 4) 可选大模型增强（失败不伪造） */
    if (!opt.use_ai) {
        ai_error[0] = '\0';
    } else if (!AiHasDeepSeek()) {
        snprintf(ai_error, sizeof(ai_error), "大模型未配置：未配置 DeepSeek API Key（请在设置中配置后重试；已返回确定性督办清单）");
    } else if (total <= 0) {
        snprintf(ai_error, sizeof(ai_error), "无可督办期限条目，跳过大模型增强");
    } else {
        char* user_prompt = dw_build_ai_user(&L, &opt, now_ep, total);
        char* model_out = (char*)malloc(DW_MODEL_OUT_CAP);
        if (!user_prompt || !model_out) {
            snprintf(ai_error, sizeof(ai_error), "内存不足，无法调用大模型（已返回确定性督办清单）");
        } else {
            char merr[600];
            int arc;
            model_out[0] = 0;
            merr[0] = 0;
            arc = AiJsonSimpleRoleMax("chat", opt.real_case, DW_AI_SYS, user_prompt, 3000,
                                      model_out, DW_MODEL_OUT_CAP, merr, (int)sizeof(merr));
            if (!arc) {
                char m[420];
                clip_utf8(m, sizeof(m), merr[0] ? merr : "未知错误", 360);
                snprintf(ai_error, sizeof(ai_error), "调用大模型失败：%s（已返回确定性督办清单；请检查网络与模型配置后重试）", m);
            } else {
                char* cleaned = dw_strip_fence(model_out);
                if (!cleaned || !cleaned[0]) {
                    snprintf(ai_error, sizeof(ai_error), "大模型返回内容为空，已返回确定性督办清单");
                } else {
                    cJSON* parsed = cJSON_Parse(cleaned);
                    if (!parsed || !cJSON_IsObject(parsed)) {
                        char snip[120];
                        clip_utf8(snip, sizeof(snip), cleaned, 90);
                        snprintf(ai_error, sizeof(ai_error),
                                 "大模型返回内容不是合法 JSON 对象（可能被截断或格式不符），已返回确定性督办清单；返回摘要：%s",
                                 snip[0] ? snip : "（空）");
                    } else {
                        cJSON* sane = dw_sanitize_ai(parsed, &L);
                        if (!sane) {
                            snprintf(ai_error, sizeof(ai_error),
                                     "大模型返回 JSON 缺少有效内容（summary 为空且无引用真实 ref_id 的有效建议），已返回确定性督办清单");
                        } else {
                            ai_obj = sane;
                            ai_enhanced = 1;
                        }
                    }
                    if (parsed) cJSON_Delete(parsed);
                }
                free(cleaned);
            }
        }
        free(user_prompt);
        free(model_out);
    }

    /* 5) 组装输出 */
    {
        cJSON* out = cJSON_CreateObject();
        cJSON* items = cJSON_CreateArray();
        cJSON* unparsable = cJSON_CreateArray();
        cJSON* counts = cJSON_CreateObject();
        if (!out || !items || !unparsable || !counts) {
            if (out) cJSON_Delete(out);
            if (items) cJSON_Delete(items);
            if (unparsable) cJSON_Delete(unparsable);
            if (counts) cJSON_Delete(counts);
            if (ai_obj) cJSON_Delete(ai_obj);
            free(L.arr);
            cJSON_Delete(root);
            return dw_err_json("DB_UNAVAILABLE", "内存不足，无法构建督办结果", err, err_cap);
        }
        for (i = 0; i < L.n; i++) {
            int k;
            if (!L.arr[i].in_items) continue;
            dw_add_item_json(items, &L.arr[i]);
            if (L.arr[i].is_unknown) {
                cJSON* u = cJSON_CreateObject();
                if (u) {
                    cJSON_AddStringToObject(u, "id", L.arr[i].id);
                    cJSON_AddStringToObject(u, "ref_id", L.arr[i].ref_id);
                    cJSON_AddStringToObject(u, "case_id", L.arr[i].case_id);
                    if (L.arr[i].case_no[0]) cJSON_AddStringToObject(u, "case_no", L.arr[i].case_no);
                    if (L.arr[i].case_title[0]) cJSON_AddStringToObject(u, "case_title", L.arr[i].case_title);
                    cJSON_AddStringToObject(u, "name", L.arr[i].name);
                    cJSON_AddStringToObject(u, "due", L.arr[i].due);
                    cJSON_AddItemToArray(unparsable, u);
                }
            }
            (void)k;
        }
        for (i = 0; i < 8; i++) {
            if (i == 7 && cnt[7] <= 0) continue; /* done 仅在包含已完成项时出现 */
            cJSON_AddNumberToObject(counts, AL_ORDER[i], cnt[i]);
        }
        cJSON_AddBoolToObject(out, "ok", 1);
        cJSON_AddStringToObject(out, "tool", "deadline_watch");
        cJSON_AddStringToObject(out, "now", now_s);
        cJSON_AddNumberToObject(out, "horizon_hours", opt.horizon);
        if (opt.real_case[0]) cJSON_AddStringToObject(out, "case_id", opt.real_case);
        cJSON_AddNumberToObject(out, "count", total);
        cJSON_AddNumberToObject(out, "overdue_count", cnt[0]);
        cJSON_AddItemToObject(out, "counts_by_alert", counts);
        cJSON_AddNumberToObject(out, "outside_count", L.n_outside);
        cJSON_AddItemToObject(out, "items", items);
        cJSON_AddItemToObject(out, "unparsable", unparsable);
        cJSON_AddStringToObject(out, "summary_text", summary_text);
        cJSON_AddBoolToObject(out, "ai_enhanced", ai_enhanced ? 1 : 0);
        if (ai_obj) { cJSON_AddItemToObject(out, "ai", ai_obj); ai_obj = NULL; }
        else cJSON_AddNullToObject(out, "ai");
        cJSON_AddStringToObject(out, "ai_error", ai_error);
        cJSON_AddBoolToObject(out, "requires_human_review", 1);
        result = cJSON_PrintUnformatted(out);
        cJSON_Delete(out);
    }

    if (ai_obj) cJSON_Delete(ai_obj);
    free(L.arr);
    cJSON_Delete(root);
    if (!result) return dw_err_json("DB_UNAVAILABLE", "督办结果序列化失败（内存不足）", err, err_cap);
    return result;
}
