/* xz_eventingest.c - 犀照「监控/多模态事件 → 案件事件时间线入库桥接」模块（C99 / 双端同源）
 *
 * 把监控分析 / 多模态等外部事件 JSON 校验、归一化后写入真实表 case_events（哈希链续接），
 * 按 dedup_key 或 (ts+title) 去重，并对真实插入的每条事件写 db.c Audit() 哈希链审计。
 * 写入后即可被 xz_timeline.c 的 XzTimelineBuild 读取 case_events(at) 自动汇总。
 * 详细契约见 xz_eventingest.h 顶部注释。
 *
 * 约束：仅依赖 db.h 与 cJSON；不建新表、不改已有表；不访问文件/网络；
 *       无多字节字符常量（中文均为 UTF-8 字符串字面量），兼容 OHOS clang。
 */
#define _CRT_SECURE_NO_WARNINGS
#ifdef _WIN32
#include <windows.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <time.h>
#include "db.h"
#include "cJSON.h"
#include "xz_eventingest.h"

/* ================= 基础常量 ================= */

#define EI_MAX_EVENTS   50
#define EI_TITLE_MAX    240
#define EI_DESC_MAX     1600
#define EI_PLACE_MAX    240
#define EI_SOURCE_MAX   64
#define EI_KEY_MAX      80
#define EI_CASE_MAX     128
#define EI_ACTOR_MAX    64
#define EI_TS_MAX       40
#define EI_UID_MAX      64
#define EI_DETAIL_MAX   2200
#define EI_CANON_MAX    4096
#define EI_STR_EVENT_TYPE "surveil|monitor|manual|scene|clue|other"

/* ================= 基础工具 ================= */

static char* EiPrint(cJSON* o) {
    char* s;
    if (!o) return _strdup("{\"ok\":false,\"tool\":\"event_ingest\",\"code\":\"DB_ERROR\",\"message\":\"内存不足\",\"error\":\"内存不足\"}");
    s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s ? s : _strdup("{\"ok\":false,\"tool\":\"event_ingest\",\"code\":\"DB_ERROR\",\"message\":\"结果序列化失败\",\"error\":\"结果序列化失败\"}");
}

/* 失败契约 JSON：{"ok":false,"tool":"event_ingest","code":...,"message":...,"error":...} */
static char* EiFail(const char* code, const char* msg, char* err, int err_cap) {
    cJSON* o;
    char* out;
    const char* c = (code && code[0]) ? code : "DB_ERROR";
    const char* m = (msg && msg[0]) ? msg : "事件归集失败";
    if (err && err_cap > 0) {
        _snprintf(err, (size_t)err_cap, "%s: %s", c, m);
        err[err_cap - 1] = 0;
    }
    o = cJSON_CreateObject();
    if (!o) return _strdup("{\"ok\":false,\"tool\":\"event_ingest\",\"code\":\"DB_ERROR\",\"message\":\"内存不足\",\"error\":\"内存不足\"}");
    cJSON_AddBoolToObject(o, "ok", 0);
    cJSON_AddStringToObject(o, "tool", "event_ingest");
    cJSON_AddStringToObject(o, "code", c);
    cJSON_AddStringToObject(o, "message", m);
    cJSON_AddStringToObject(o, "error", m);
    out = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return out ? out : _strdup("{\"ok\":false,\"tool\":\"event_ingest\",\"code\":\"DB_ERROR\",\"message\":\"内存不足\",\"error\":\"内存不足\"}");
}

static int EiIsSpace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/* 去首尾空白 + 按 UTF-8 字符边界截断到 maxBytes 字节，避免切坏多字节汉字 */
static void EiTrimClip(char* dst, int cap, const char* src, int maxBytes) {
    size_t i = 0, j, slen, maxb, n;
    if (!dst || cap <= 0) return;
    dst[0] = 0;
    if (!src) return;
    while (src[i] && EiIsSpace(src[i])) i++;
    j = strlen(src);
    while (j > i && EiIsSpace(src[j - 1])) j--;
    slen = j - i;
    maxb = (size_t)(maxBytes > 0 ? maxBytes : 0);
    n = slen < maxb ? slen : maxb;
    if (n >= (size_t)cap) n = (size_t)cap - 1;
    if (n < slen) {
        while (n > 0 && ((unsigned char)src[i + n] & 0xC0) == 0x80) n--;
    }
    if (n > 0) memcpy(dst, src + i, n);
    dst[n] = 0;
}

/* 读取 JSON 字段（字符串/数字/布尔）为文本，再做去空白 + UTF-8 截断 */
static void EiJText(cJSON* root, const char* key, char* out, int cap, int maxBytes) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(root, key);
    char num[64];
    const char* s = NULL;
    if (out && cap > 0) out[0] = 0;
    if (!v || !out || cap <= 0) return;
    if (cJSON_IsString(v) && v->valuestring) s = v->valuestring;
    else if (cJSON_IsNumber(v)) { _snprintf(num, sizeof(num), "%.10g", v->valuedouble); num[sizeof(num) - 1] = 0; s = num; }
    else if (cJSON_IsBool(v)) s = cJSON_IsTrue(v) ? "true" : "false";
    if (s) EiTrimClip(out, cap, s, maxBytes);
}

/* 读取数值字段（数字或数值字符串），成功返回 1；缺省/非法返回 0 */
static int EiJNum(cJSON* root, const char* key, double* out) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(root, key);
    if (!v || cJSON_IsNull(v)) return 0;
    if (cJSON_IsNumber(v)) { *out = v->valuedouble; return 1; }
    if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) {
        char* endp = NULL;
        double d = strtod(v->valuestring, &endp);
        if (endp && endp != v->valuestring) {
            while (*endp && EiIsSpace(*endp)) endp++;
            if (!*endp) { *out = d; return 1; }
        }
    }
    return 0;
}

static int EiStrcmpI(const char* a, const char* b) {
    if (!a) a = "";
    if (!b) b = "";
    while (*a && *b) {
        int ca = tolower((unsigned char)*a), cb = tolower((unsigned char)*b);
        if (ca != cb) return ca - cb;
        a++; b++;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

/* ================= 时间解析与归一化 ================= */

#ifdef _WIN32
static time_t EiTimeUtc(struct tm* t) { return _mkgmtime(t); }
static int EiLocalTm(time_t t, struct tm* out) { return localtime_s(out, &t) == 0; }
#else
static time_t EiTimeUtc(struct tm* t) { return timegm(t); }
static int EiLocalTm(time_t t, struct tm* out) { localtime_r(&t, out); return 1; }
#endif

static int EiDaysInMonth(int y, int m) {
    static const int dm[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (m < 1 || m > 12) return 0;
    if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) return 29;
    return dm[m - 1];
}

static int EiIsDigit(char c) { return c >= '0' && c <= '9'; }

static int EiDig(const char* s, int n, int* out) {
    int i, v = 0;
    for (i = 0; i < n; i++) {
        if (!EiIsDigit(s[i])) return 0;
        v = v * 10 + (s[i] - '0');
    }
    *out = v;
    return 1;
}

/* 解析 Unix 时间戳（秒 / 毫秒），输出本地时间字符串 "YYYY-MM-DD HH:MM:SS" */
static int EiEpochToLocal(double d, char* out, int cap) {
    time_t tt;
    struct tm lt;
    if (!(d >= 946684800.0 && d <= 4102444800.0)) return 0; /* 2000-01-01 .. 2100-01-01 */
    tt = (time_t)d;
    if (!EiLocalTm(tt, &lt)) return 0;
    strftime(out, (size_t)cap, "%Y-%m-%d %H:%M:%S", &lt);
    return 1;
}

/* 归一化时间到 "YYYY-MM-DD HH:MM:SS"（本地时间，与库内既有 at 格式一致）。
 * 支持：YYYY-MM-DD HH:MM[:SS]、YYYY-MM-DDTHH:MM[:SS][Z|+HH:MM|-HH:MM]、
 *       Unix 时间戳（10 位秒 / 13 位毫秒，数字或纯数字字符串）。
 * 输入为空 -> 取当前时刻。成功返回 1，失败返回 0。 */
static int EiNormalizeTs(const char* raw, char* out, int cap) {
    char buf[128];
    size_t len, p;
    int y, mo, d, hh, mi, ss;
    if (!out || cap <= 0) return 0;
    out[0] = 0;
    EiTrimClip(buf, (int)sizeof(buf), raw ? raw : "", 120);
    if (!buf[0]) {
        /* 缺省：当前时刻（本地时间格式化，与库内既有 at 一致） */
        char tmp[32];
        NowStr(tmp, (int)sizeof(tmp));
        _snprintf(out, (size_t)cap, "%s", tmp);
        out[cap - 1] = 0;
        return 1;
    }
    len = strlen(buf);
    /* Unix 时间戳：纯数字（可选小数部分） */
    {
        int alldig = 1; size_t k = 0; int intlen = 0;
        while (k < len && EiIsDigit(buf[k])) { intlen++; k++; }
        if (intlen == 0) alldig = 0;
        if (alldig && k < len && buf[k] == '.') { k++; while (k < len && EiIsDigit(buf[k])) k++; }
        if (k != len) alldig = 0;
        if (alldig && intlen >= 9 && intlen <= 13) {
            double dval = atof(buf);
            if (intlen >= 12) dval /= 1000.0; /* 毫秒 */
            if (EiEpochToLocal(dval, out, cap)) return 1;
            return 0;
        }
    }
    /* 日期时间格式 */
    if (len < 16) return 0;
    if (!EiDig(buf, 4, &y)) return 0;
    if (buf[4] != '-' && buf[4] != '/') return 0;
    if (!EiDig(buf + 5, 2, &mo)) return 0;
    if (buf[7] != '-' && buf[7] != '/') return 0;
    if (!EiDig(buf + 8, 2, &d)) return 0;
    if (buf[10] != 'T' && buf[10] != 't' && buf[10] != ' ') return 0;
    if (!EiDig(buf + 11, 2, &hh)) return 0;
    if (buf[13] != ':') return 0;
    if (!EiDig(buf + 14, 2, &mi)) return 0;
    p = 16;
    ss = 0;
    if (p < len && buf[p] == ':') {
        if (p + 3 > len || !EiDig(buf + p + 1, 2, &ss)) return 0;
        p += 3;
        if (p < len && buf[p] == '.') { /* 忽略小数秒 */
            p++;
            while (p < len && EiIsDigit(buf[p])) p++;
        }
    }
    if (y < 1970 || y > 2100) return 0;
    if (mo < 1 || mo > 12) return 0;
    if (d < 1 || d > EiDaysInMonth(y, mo)) return 0;
    if (hh < 0 || hh > 23 || mi < 0 || mi > 59 || ss < 0 || ss > 59) return 0;
    {
        int have_tz = 0, tzsign = 0, tzh = 0, tzm = 0;
        while (p < len && buf[p] == ' ') p++;
        if (p < len) {
            if (buf[p] == 'Z' || buf[p] == 'z') { have_tz = 1; tzsign = 0; p++; }
            else if (buf[p] == '+' || buf[p] == '-') {
                tzsign = (buf[p] == '+') ? 1 : -1;
                p++;
                if (p + 2 > len || !EiDig(buf + p, 2, &tzh)) return 0;
                p += 2;
                if (p < len && buf[p] == ':') p++;
                if (p + 2 > len || !EiDig(buf + p, 2, &tzm)) return 0;
                p += 2;
                if (tzh < 0 || tzh > 14 || tzm < 0 || tzm > 59) return 0;
                have_tz = 1;
            }
            if (p != len) return 0;
        }
        if (have_tz) {
            struct tm utc;
            time_t tt;
            double ep;
            memset(&utc, 0, sizeof(utc));
            utc.tm_year = y - 1900;
            utc.tm_mon = mo - 1;
            utc.tm_mday = d;
            utc.tm_hour = hh;
            utc.tm_min = mi;
            utc.tm_sec = ss;
            utc.tm_isdst = 0;
            tt = EiTimeUtc(&utc);
            /* +HH:MM 表示本地时间超前 UTC，换算 UTC 需减去偏移 */
            ep = (double)tt - (double)(tzsign * (tzh * 3600 + tzm * 60));
            if (!EiEpochToLocal(ep, out, cap)) return 0;
            return 1;
        }
        _snprintf(out, (size_t)cap, "%04d-%02d-%02d %02d:%02d:%02d", y, mo, d, hh, mi, ss);
        out[cap - 1] = 0;
        return 1;
    }
}

/* ================= 类型 / 去重键 / 详情组装 ================= */

static void EiTypeNorm(const char* in, char* out, int cap, int* changed) {
    char low[24];
    size_t i = 0;
    if (changed) *changed = 0;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (in) {
        for (i = 0; in[i] && i + 1 < sizeof(low); i++) low[i] = (char)tolower((unsigned char)in[i]);
        low[i] = 0;
    } else low[0] = 0;
    if (low[0] && (strcmp(low, "surveil") == 0 || strcmp(low, "monitor") == 0 ||
                   strcmp(low, "manual") == 0 || strcmp(low, "scene") == 0 ||
                   strcmp(low, "clue") == 0 || strcmp(low, "other") == 0)) {
        _snprintf(out, (size_t)cap, "%s", low);
        out[cap - 1] = 0;
        return;
    }
    _snprintf(out, (size_t)cap, "%s", "other");
    out[cap - 1] = 0;
    if (changed && low[0]) *changed = 1;
}

/* FNV-1a 32 位（与前端 innov_eventingest.js 的 auto 去重键算法一致） */
static unsigned int EiFnv1a(const char* s) {
    unsigned int h = 2166136261u;
    const unsigned char* p = (const unsigned char*)(s ? s : "");
    while (*p) { h ^= (unsigned int)(*p); h *= 16777619u; p++; }
    return h;
}

/* 组装 detail：描述 + 归集元信息标记（标记固定在末尾，供去重时提取“标识=”）
 * 格式：地点：xxx；描述（事件归集 编号=evt_xxx 类型=surveil 来源=xxx 置信度=0.85 标识=key） */
static void EiBuildDetail(const char* uid, const char* type, const char* source, double conf,
                          const char* key, const char* place, const char* desc,
                          char* out, int cap) {
    char meta[400];
    char prefix[320];
    char body[EI_DESC_MAX + 32];
    int budget;
    if (!out || cap <= 0) return;
    out[0] = 0;
    _snprintf(meta, sizeof(meta), "（事件归集 编号=%s 类型=%s 来源=%s 置信度=%.2f 标识=%s）",
              uid, type, source, conf, key);
    meta[sizeof(meta) - 1] = 0;
    prefix[0] = 0;
    if (place && place[0]) {
        _snprintf(prefix, sizeof(prefix), "地点：%s；", place);
        prefix[sizeof(prefix) - 1] = 0;
    }
    budget = cap - 1 - (int)strlen(meta) - (int)strlen(prefix);
    if (budget < 0) budget = 0;
    EiTrimClip(body, (int)sizeof(body), desc ? desc : "", budget);
    _snprintf(out, (size_t)cap, "%s%s%s", prefix, body, meta);
    out[cap - 1] = 0;
}

/* 从 detail 末尾的元信息标记中提取“标识=去重键” */
static void EiExtractKey(const char* detail, char* out, int cap) {
    const char* p = detail;
    const char* last = NULL;
    const char* start;
    const char* close;
    size_t n;
    if (out && cap > 0) out[0] = 0;
    if (!detail || !out || cap <= 0) return;
    while ((p = strstr(p, " 标识=")) != NULL) { last = p; p++; }
    if (!last) return;
    start = last + strlen(" 标识=");
    close = strstr(start, "）");
    if (!close) return;
    n = (size_t)(close - start);
    if (n >= (size_t)cap) n = (size_t)cap - 1;
    if (n > 0) memcpy(out, start, n);
    out[n] = 0;
}

/* ================= 数据库读写（调用方需已持 DbLock 的辅助函数标注 Locked） ================= */

/* 去重检查（已持锁）：同 case_id 下 相同 dedup_key 或 (相同 at + kind) 已存在则返回已有 seq */
static long long EiFindDupLocked(const char* case_id, const char* ts, const char* title, const char* key) {
    long long found = 0;
    sqlite3_stmt* st = NULL;
    if (!g_db) return 0;
    if (S.prepare_v2(g_db, "SELECT seq,COALESCE(at,''),COALESCE(kind,''),COALESCE(detail,'') "
                           "FROM case_events WHERE case_id=? ORDER BY seq DESC", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, case_id, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            const char* at = (const char*)S.column_text(st, 1);
            const char* kd = (const char*)S.column_text(st, 2);
            const char* dt = (const char*)S.column_text(st, 3);
            if (!at) at = "";
            if (!kd) kd = "";
            if (!dt) dt = "";
            if (strcmp(at, ts) == 0 && strcmp(kd, title) == 0) {
                found = (long long)S.column_int64(st, 0);
                break;
            }
            if (key && key[0]) {
                char ek[96];
                EiExtractKey(dt, ek, (int)sizeof(ek));
                if (ek[0] && strcmp(ek, key) == 0) {
                    found = (long long)S.column_int64(st, 0);
                    break;
                }
            }
        }
        S.finalize(st);
    }
    return found;
}

/* 续接案件哈希链并插入（已持锁）：成功返回 1 并输出新 seq；失败返回 0 */
static int EiInsertLocked(const char* case_id, const char* actor, const char* kind,
                          const char* detail, const char* at, long long* seq_out) {
    const char* pps[1];
    char* prev;
    char canon[EI_CANON_MAX];
    char hash[65];
    int ok;
    if (seq_out) *seq_out = 0;
    if (!g_db) return 0;
    pps[0] = case_id;
    prev = DbScalar("SELECT hash FROM case_events WHERE case_id=? ORDER BY seq DESC LIMIT 1", pps, 1);
    if (!prev || !prev[0]) { free(prev); prev = _strdup("GENESIS"); }
    if (!prev) return 0;
    _snprintf(canon, sizeof(canon), "%s|%s|%s|%s|%s", prev, case_id, kind, detail, at);
    canon[sizeof(canon) - 1] = 0;
    Sha256Hex(canon, hash);
    {
        const char* ps[7];
        ps[0] = case_id;
        ps[1] = actor;
        ps[2] = kind;
        ps[3] = detail;
        ps[4] = at;
        ps[5] = prev;
        ps[6] = hash;
        ok = DbRun("INSERT INTO case_events(case_id,actor,kind,detail,at,prev_hash,hash) VALUES(?,?,?,?,?,?,?)", ps, 7);
    }
    free(prev);
    if (!ok) return 0;
    if (seq_out) {
        char* s = DbScalar("SELECT last_insert_rowid()", NULL, 0);
        if (s) { *seq_out = atoll(s); free(s); }
    }
    return 1;
}

/* ================= 单条事件处理 ================= */

static void EiAddWarning(cJSON* warnings, const char* fmt, ...) {
    char buf[512];
    va_list ap;
    if (!warnings) return;
    va_start(ap, fmt);
    _vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    buf[sizeof(buf) - 1] = 0;
    cJSON_AddItemToArray(warnings, cJSON_CreateString(buf));
}

/* 生成 skipped 结果项 */
static cJSON* EiSkipItem(const char* ts, const char* type, const char* title, const char* reason, int* skipped) {
    cJSON* o = cJSON_CreateObject();
    if (skipped) (*skipped)++;
    if (!o) return NULL;
    cJSON_AddStringToObject(o, "id", "");
    cJSON_AddStringToObject(o, "ts", ts ? ts : "");
    cJSON_AddStringToObject(o, "type", type ? type : "");
    cJSON_AddStringToObject(o, "title", title ? title : "");
    cJSON_AddStringToObject(o, "status", "skipped");
    cJSON_AddStringToObject(o, "reason", reason ? reason : "已跳过");
    return o;
}

static cJSON* EiProcessItem(cJSON* it, const char* case_id, const char* source,
                            const char* audit_actor, cJSON* warnings, int idx,
                            int* inserted, int* deduped, int* skipped,
                            int* audit_count, int* audit_fail) {
    char title[EI_TITLE_MAX + 8];
    char ts_raw[128];
    char ts_out[EI_TS_MAX];
    char type_raw[24];
    char type[24];
    char desc[EI_DESC_MAX + 8];
    char place[EI_PLACE_MAX + 8];
    char dedup_key[EI_KEY_MAX + 8];
    char key[EI_KEY_MAX + 16];
    char uid[EI_UID_MAX];
    char detail[EI_DETAIL_MAX];
    char num[64];
    cJSON* item;
    double conf = 0.5;
    int type_changed = 0;
    long long dup = 0, new_seq = 0;

    if (!cJSON_IsObject(it)) {
        return EiSkipItem("", "", "", "事件项不是 JSON 对象", skipped);
    }

    /* 1) title：必填，空则跳过；超长按 UTF-8 边界截断 */
    EiJText(it, "title", title, (int)sizeof(title), EI_TITLE_MAX);
    if (!title[0]) {
        /* ts/type 仅用于回显，尽量读取 */
        EiJText(it, "ts", ts_raw, (int)sizeof(ts_raw), 80);
        EiJText(it, "type", type_raw, (int)sizeof(type_raw), 16);
        return EiSkipItem(ts_raw, type_raw, "", "title 不能为空", skipped);
    }

    /* 2) ts：缺省当前时刻；无法解析则跳过并记录原因 */
    ts_raw[0] = 0;
    {
        cJSON* tv = cJSON_GetObjectItemCaseSensitive(it, "ts");
        if (tv && cJSON_IsNumber(tv)) {
            _snprintf(ts_raw, sizeof(ts_raw), "%.0f", tv->valuedouble);
            ts_raw[sizeof(ts_raw) - 1] = 0;
        } else {
            EiJText(it, "ts", ts_raw, (int)sizeof(ts_raw), 120);
        }
    }
    if (!EiNormalizeTs(ts_raw, ts_out, (int)sizeof(ts_out))) {
        char reason[220];
        char tshort[80];
        EiJText(it, "type", type_raw, (int)sizeof(type_raw), 16);
        EiTypeNorm(type_raw, type, (int)sizeof(type), NULL);
        EiTrimClip(tshort, (int)sizeof(tshort), ts_raw, 60);
        _snprintf(reason, sizeof(reason), "时间格式无法解析：%s", tshort);
        reason[sizeof(reason) - 1] = 0;
        return EiSkipItem(ts_raw, type, title, reason, skipped);
    }

    /* 3) type：白名单归一，非白名单 -> other */
    EiJText(it, "type", type_raw, (int)sizeof(type_raw), 20);
    EiTypeNorm(type_raw, type, (int)sizeof(type), &type_changed);
    if (type_changed) {
        char tshort[32];
        EiTrimClip(tshort, (int)sizeof(tshort), type_raw, 24);
        EiAddWarning(warnings, "第 %d 项 type「%s」不在白名单（%s），已归一为 other", idx, tshort, EI_STR_EVENT_TYPE);
    }

    /* 4) description / place：截断 */
    EiJText(it, "description", desc, (int)sizeof(desc), EI_DESC_MAX);
    EiJText(it, "place", place, (int)sizeof(place), EI_PLACE_MAX);

    /* 5) confidence：clamp 到 [0,1]，缺省 0.5 */
    {
        double d = 0;
        if (EiJNum(it, "confidence", &d)) {
            if (!(d >= 0)) d = 0; /* 含 NaN */
            if (d > 1) d = 1;
            conf = d;
        }
    }

    /* 6) dedup_key：缺省用 auto-<fnv1a(ts|title)>，与前端预览算法一致 */
    EiJText(it, "dedup_key", dedup_key, (int)sizeof(dedup_key), EI_KEY_MAX);
    if (dedup_key[0]) {
        _snprintf(key, sizeof(key), "%s", dedup_key);
        key[sizeof(key) - 1] = 0;
    } else {
        char kb[EI_KEY_MAX + EI_TITLE_MAX + 8];
        _snprintf(kb, sizeof(kb), "%s|%s", ts_out, title);
        kb[sizeof(kb) - 1] = 0;
        _snprintf(key, sizeof(key), "auto-%08x", EiFnv1a(kb));
        key[sizeof(key) - 1] = 0;
    }

    /* 7) 生成事件编号与 detail */
    NewId("evt", uid, (int)sizeof(uid));
    EiBuildDetail(uid, type, source, conf, key, place, desc, detail, (int)sizeof(detail));

    /* 8) 去重 + 插入（同一把锁内，避免与并发写入竞争） */
    DbLock();
    if (!g_db) {
        DbUnlock();
        return EiSkipItem(ts_out, type, title, "数据库连接不可用", skipped);
    }
    dup = EiFindDupLocked(case_id, ts_out, title, key);
    if (dup > 0) {
        DbUnlock();
        item = cJSON_CreateObject();
        if (!item) return NULL;
        if (deduped) (*deduped)++;
        _snprintf(num, sizeof(num), "%lld", dup);
        num[sizeof(num) - 1] = 0;
        cJSON_AddStringToObject(item, "id", num);
        cJSON_AddStringToObject(item, "ts", ts_out);
        cJSON_AddStringToObject(item, "type", type);
        cJSON_AddStringToObject(item, "title", title);
        cJSON_AddStringToObject(item, "status", "deduped");
        return item;
    }
    {
        int ok = EiInsertLocked(case_id, source, title, detail, ts_out, &new_seq);
        DbUnlock();
        if (!ok) {
            EiAddWarning(warnings, "第 %d 项写入 case_events 失败，已计入 skipped", idx);
            return EiSkipItem(ts_out, type, title, "写入 case_events 失败（数据库错误）", skipped);
        }
    }
    if (inserted) (*inserted)++;

    /* 9) 审计：真实写入 db.c Audit() 哈希链（每条插入事件一条） */
    {
        char adetail[600];
        char seqs[32];
        int aok;
        _snprintf(seqs, sizeof(seqs), "%lld", new_seq);
        seqs[sizeof(seqs) - 1] = 0;
        _snprintf(adetail, sizeof(adetail), "case=%s seq=%s 标题=%s 时间=%s 类型=%s 来源=%s 标识=%s",
                  case_id, seqs, title, ts_out, type, source, key);
        adetail[sizeof(adetail) - 1] = 0;
        aok = Audit(audit_actor, "CASE_EVENT_INGEST", "case_events", seqs, adetail);
        if (audit_count) (*audit_count)++;
        if (!aok) {
            if (audit_fail) *audit_fail = 1;
            EiAddWarning(warnings, "第 %d 项审计写入失败（seq=%s）", idx, seqs);
        }
    }

    item = cJSON_CreateObject();
    if (!item) return NULL;
    _snprintf(num, sizeof(num), "%lld", new_seq);
    num[sizeof(num) - 1] = 0;
    cJSON_AddStringToObject(item, "id", num);
    cJSON_AddStringToObject(item, "ts", ts_out);
    cJSON_AddStringToObject(item, "type", type);
    cJSON_AddStringToObject(item, "title", title);
    cJSON_AddStringToObject(item, "status", "inserted");
    return item;
}

/* ================= 入口：XzEventIngest ================= */

char* XzEventIngest(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* events = NULL;
    cJSON* out = NULL;
    cJSON* items = NULL;
    cJSON* warnings = NULL;
    char case_id[EI_CASE_MAX + 8];
    char source[EI_SOURCE_MAX + 8];
    char audit_actor[EI_ACTOR_MAX + 8];
    int total = 0, n_use, i;
    int received = 0, inserted = 0, deduped = 0, skipped = 0, audit_count = 0, audit_fail = 0;
    char msg[512];

    if (err && err_cap > 0) err[0] = 0;

    /* 1) 请求基础校验 */
    if (!req_json || !req_json[0]) return EiFail("NO_INPUT", "请求为空", err, err_cap);
    root = cJSON_Parse(req_json);
    if (!root) return EiFail("BAD_REQUEST", "请求 JSON 解析失败", err, err_cap);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return EiFail("BAD_REQUEST", "请求 JSON 不是对象", err, err_cap);
    }
    EiJText(root, "case_id", case_id, (int)sizeof(case_id), EI_CASE_MAX);
    if (!case_id[0]) {
        cJSON_Delete(root);
        return EiFail("BAD_REQUEST", "case_id 不能为空", err, err_cap);
    }
    events = cJSON_GetObjectItemCaseSensitive(root, "events");
    if (!events || !cJSON_IsArray(events)) {
        cJSON_Delete(root);
        return EiFail("NO_INPUT", "events 缺失或不是数组", err, err_cap);
    }
    total = cJSON_GetArraySize(events);
    if (total <= 0) {
        cJSON_Delete(root);
        return EiFail("NO_INPUT", "events 为空，没有可归集的事件", err, err_cap);
    }

    /* 2) 数据库与案件存在性校验 */
    if (!g_db) {
        cJSON_Delete(root);
        return EiFail("DB_UNAVAILABLE", "数据库未就绪", err, err_cap);
    }
    {
        const char* cps[1];
        char* got;
        cps[0] = case_id;
        got = DbScalar("SELECT id FROM cases WHERE id=?", cps, 1);
        if (!got || !got[0]) {
            free(got);
            cJSON_Delete(root);
            return EiFail("CASE_NOT_FOUND", "案件不存在（cases 表无此 case_id）", err, err_cap);
        }
        free(got);
    }
    {
        sqlite3_stmt* st = NULL;
        int okc = 0;
        DbLock();
        if (g_db && S.prepare_v2(g_db, "SELECT seq,case_id,actor,kind,detail,at,prev_hash,hash FROM case_events LIMIT 0", -1, &st, NULL) == SQLITE_OK) {
            okc = 1;
            S.finalize(st);
        }
        DbUnlock();
        if (!okc) {
            cJSON_Delete(root);
            return EiFail("DB_ERROR", "case_events 表不可用或结构不符", err, err_cap);
        }
    }

    /* 3) 可选字段 */
    EiJText(root, "source", source, (int)sizeof(source), EI_SOURCE_MAX);
    if (!source[0]) _snprintf(source, sizeof(source), "%s", "手动/外部事件");
    {
        cJSON* av;
        audit_actor[0] = 0;
        av = cJSON_GetObjectItemCaseSensitive(root, "actor");
        if (!av || !cJSON_IsString(av) || !av->valuestring || !av->valuestring[0])
            av = cJSON_GetObjectItemCaseSensitive(root, "user");
        if (av && cJSON_IsString(av) && av->valuestring && av->valuestring[0]) {
            EiTrimClip(audit_actor, (int)sizeof(audit_actor), av->valuestring, 48);
        }
        if (!audit_actor[0]) _snprintf(audit_actor, sizeof(audit_actor), "%s", "system");
    }

    /* 4) 逐项处理（最多 50 条） */
    out = cJSON_CreateObject();
    if (!out) { cJSON_Delete(root); return EiFail("DB_ERROR", "内存不足", err, err_cap); }
    items = cJSON_CreateArray();
    warnings = cJSON_CreateArray();
    if (!items || !warnings) {
        if (items) cJSON_Delete(items);
        if (warnings) cJSON_Delete(warnings);
        cJSON_Delete(out);
        cJSON_Delete(root);
        return EiFail("DB_ERROR", "内存不足", err, err_cap);
    }
    n_use = total > EI_MAX_EVENTS ? EI_MAX_EVENTS : total;
    if (total > EI_MAX_EVENTS)
        EiAddWarning(warnings, "events 共 %d 条，超过单次上限 %d 条，仅处理前 %d 条", total, EI_MAX_EVENTS, EI_MAX_EVENTS);

    for (i = 0; i < n_use; i++) {
        cJSON* it = cJSON_GetArrayItem(events, i);
        cJSON* item;
        received++;
        item = EiProcessItem(it, case_id, source, audit_actor, warnings, i + 1,
                             &inserted, &deduped, &skipped, &audit_count, &audit_fail);
        if (item) cJSON_AddItemToArray(items, item);
    }

    /* 5) 组装响应 */
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "tool", "event_ingest");
    cJSON_AddStringToObject(out, "case_id", case_id);
    cJSON_AddNumberToObject(out, "received", (double)received);
    cJSON_AddNumberToObject(out, "inserted", (double)inserted);
    cJSON_AddNumberToObject(out, "deduped", (double)deduped);
    cJSON_AddNumberToObject(out, "skipped", (double)skipped);
    cJSON_AddItemToObject(out, "items", items);
    cJSON_AddBoolToObject(out, "audited", audit_fail ? 0 : 1);
    cJSON_AddItemToObject(out, "warnings", warnings);
    cJSON_AddBoolToObject(out, "requires_human_review", 1);
    if (inserted > 0) {
        _snprintf(msg, sizeof(msg),
                  "事件归集完成：收到 %d 条，写入 %d 条，去重 %d 条，跳过 %d 条；写入的事件可被案件时间线（xz_timeline）自动汇总",
                  received, inserted, deduped, skipped);
    } else if (deduped > 0 && skipped == 0) {
        _snprintf(msg, sizeof(msg), "未写入新事件：收到 %d 条，全部命中已存在事件（去重 %d 条）", received, deduped);
    } else {
        _snprintf(msg, sizeof(msg), "未写入新事件：收到 %d 条，去重 %d 条，跳过 %d 条（详见 items.reason）",
                  received, deduped, skipped);
    }
    msg[sizeof(msg) - 1] = 0;
    cJSON_AddStringToObject(out, "message", msg);

    cJSON_Delete(root);
    return EiPrint(out);
}
