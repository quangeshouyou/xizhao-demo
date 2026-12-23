/* xz_clues.c - 犀照「多模态询问线索时间线持久化」模块（C99 / 双端同源）
 *
 * 把多模态理解 / 手势 / 表情 / 唇语 / 语音等产生的询问线索按案件落库到 inquiry_clues，
 * 支持 clue_uid 去重（同 case_id + clue_uid 唯一）、哈希链审计（Audit）、按条件列出与精确清理。
 * 表在首次调用时自动 CREATE TABLE IF NOT EXISTS，无需修改 db.c 建表脚本。
 *
 * 建议主线程接入 agent_api.c 的 HTTP 路由（均为 JSON 请求/响应，可复用 HandleJsonComputeHttp 模式）：
 *   POST /clues/add    body -> XzCluesAdd(body, err, ...)    （写库，建议 operator/admin）
 *   POST /clues/list   body -> XzCluesList(body, err, ...)   （只读，可对 viewer 放行）
 *   POST /clues/clear  body -> XzCluesClear(body, err, ...)  （删库，建议 operator/admin）
 * 详细请求/响应契约见 xz_clues.h 顶部注释。
 *
 * 约束：仅依赖 db.h（DbLock/DbRun/DbScalar/DbRunEx/NewId/Audit/g_db/S）与 cJSON；
 *       不修改任何已有表；无多字节字符常量（中文均为 UTF-8 字符串字面量），兼容 OHOS clang。
 */
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h>
#include "db.h"
#include "cJSON.h"
#include "xz_clues.h"

/* ================= 基础常量与工具 ================= */

#define CL_COLS "id,clue_uid,case_id,session_id,ts,modality,kind,label,confidence,source,payload,created_at"

#define CL_LABEL_MAX   256
#define CL_PAYLOAD_MAX 4096
#define CL_KIND_MAX    64
#define CL_SOURCE_MAX  128
#define CL_SESSION_MAX 64
#define CL_CASE_MAX    128
#define CL_UID_MAX     64
#define CL_TS_MAX      40
#define CL_DEFAULT_LIMIT 200
#define CL_MAX_LIMIT     1000

static char* ClPrint(cJSON* o) {
    char* s;
    if (!o) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s ? s : _strdup("{\"ok\":false,\"message\":\"结果序列化失败\"}");
}

/* 失败：写 err 并返回 ok:false JSON（绝不返回 NULL） */
static char* ClFail(char* err, int err_cap, const char* msg) {
    cJSON* o;
    if (err && err_cap > 0) {
        _snprintf(err, (size_t)err_cap, "%s", (msg && msg[0]) ? msg : "操作失败");
        err[err_cap - 1] = 0;
    }
    o = cJSON_CreateObject();
    if (!o) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    cJSON_AddBoolToObject(o, "ok", 0);
    cJSON_AddStringToObject(o, "message", (msg && msg[0]) ? msg : "操作失败");
    return ClPrint(o);
}

static int ClIsSpace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/* 去首尾空白 + 按 UTF-8 字符边界截断到 maxBytes 字节，避免切坏多字节汉字 */
static void ClTrimClip(char* dst, int cap, const char* src, int maxBytes) {
    size_t i = 0, j, slen, maxb, n;
    if (!dst || cap <= 0) return;
    dst[0] = 0;
    if (!src) return;
    while (src[i] && ClIsSpace(src[i])) i++;
    j = strlen(src);
    while (j > i && ClIsSpace(src[j - 1])) j--;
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
static void ClJTextTrim(cJSON* root, const char* key, char* out, int cap, int maxBytes) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(root, key);
    char num[64];
    const char* s = NULL;
    if (out && cap > 0) out[0] = 0;
    if (!v || !out || cap <= 0) return;
    if (cJSON_IsString(v) && v->valuestring) s = v->valuestring;
    else if (cJSON_IsNumber(v)) { _snprintf(num, sizeof(num), "%.10g", v->valuedouble); num[sizeof(num) - 1] = 0; s = num; }
    else if (cJSON_IsBool(v)) s = cJSON_IsTrue(v) ? "true" : "false";
    if (s) ClTrimClip(out, cap, s, maxBytes);
}

static int ClJInt(cJSON* root, const char* key, int def) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(root, key);
    if (!v) return def;
    if (cJSON_IsNumber(v)) return (int)v->valuedouble;
    if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) return atoi(v->valuestring);
    return def;
}

static int ClStrcmpI(const char* a, const char* b) {
    if (!a) a = "";
    if (!b) b = "";
    while (*a && *b) {
        int ca = tolower((unsigned char)*a), cb = tolower((unsigned char)*b);
        if (ca != cb) return ca - cb;
        a++; b++;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

/* 当前 UTC ISO 时间：YYYY-MM-DDTHH:MM:SSZ */
static void ClNowIsoUtc(char* out, int cap) {
    time_t t = time(NULL);
    struct tm tmv;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (gmtime_s(&tmv, &t) == 0) strftime(out, (size_t)cap, "%Y-%m-%dT%H:%M:%SZ", &tmv);
    out[cap - 1] = 0;
}

static int ClModalityValid(const char* m) {
    if (!m || !m[0]) return 0;
    return !strcmp(m, "speech") || !strcmp(m, "sign") || !strcmp(m, "gesture") ||
           !strcmp(m, "lip") || !strcmp(m, "face") || !strcmp(m, "text") || !strcmp(m, "manual");
}

/* 正整数 id 解析（纯数字，避免引入平台相关 _strtoi64/strtoll 差异） */
static int ClParsePositiveId(const char* s, long long* out) {
    long long v = 0;
    int i = 0;
    if (!s || !s[0] || !out) return 0;
    while (s[i]) {
        if (s[i] < '0' || s[i] > '9') return 0;
        if (v > 999999999999999LL) return 0;
        v = v * 10 + (long long)(s[i] - '0');
        i++;
    }
    if (v <= 0) return 0;
    *out = v;
    return 1;
}

static const char* ClActor(cJSON* root) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(root, "actor");
    if (!v || !cJSON_IsString(v) || !v->valuestring || !v->valuestring[0])
        v = cJSON_GetObjectItemCaseSensitive(root, "user");
    if (v && cJSON_IsString(v) && v->valuestring && v->valuestring[0]) {
        static char actor[96];
        ClTrimClip(actor, (int)sizeof(actor), v->valuestring, 64);
        if (actor[0]) return actor;
    }
    return "api";
}

/* ================= 建表 ================= */

static sqlite3* g_clues_ensured_db = NULL;

static void ClEnsureTables(void) {
    if (!g_db) return;
    DbRun("CREATE TABLE IF NOT EXISTS inquiry_clues("
          "id INTEGER PRIMARY KEY AUTOINCREMENT, "
          "clue_uid TEXT NOT NULL DEFAULT '', "
          "case_id TEXT NOT NULL DEFAULT '', "
          "session_id TEXT NOT NULL DEFAULT '', "
          "ts TEXT NOT NULL DEFAULT '', "
          "modality TEXT NOT NULL DEFAULT '', "
          "kind TEXT NOT NULL DEFAULT '', "
          "label TEXT NOT NULL DEFAULT '', "
          "confidence REAL NOT NULL DEFAULT 0, "
          "source TEXT NOT NULL DEFAULT '', "
          "payload TEXT NOT NULL DEFAULT 'null', "
          "created_at TEXT NOT NULL DEFAULT '')", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_inquiry_clues_case_ts ON inquiry_clues(case_id, ts)", NULL, 0);
    DbRun("CREATE UNIQUE INDEX IF NOT EXISTS ux_inquiry_clues_uid ON inquiry_clues(case_id, clue_uid)", NULL, 0);
}

static void ClEnsureOnce(void) {
    if (!g_db) return;
    if (g_clues_ensured_db == g_db) return;
    ClEnsureTables();
    g_clues_ensured_db = g_db;
}

void XzCluesEnsureTables(void) {
    ClEnsureOnce();
}

/* ================= 行读取 / 查询辅助 ================= */

static const char* ClCol(sqlite3_stmt* st, int i) {
    const unsigned char* t = S.column_text(st, i);
    return t ? (const char*)t : "";
}

static cJSON* ClRowFromStmt(sqlite3_stmt* st) {
    cJSON* o = cJSON_CreateObject();
    double conf;
    if (!o) return NULL;
    cJSON_AddNumberToObject(o, "id", (double)S.column_int64(st, 0));
    cJSON_AddStringToObject(o, "clue_uid", ClCol(st, 1));
    cJSON_AddStringToObject(o, "case_id", ClCol(st, 2));
    cJSON_AddStringToObject(o, "session_id", ClCol(st, 3));
    cJSON_AddStringToObject(o, "ts", ClCol(st, 4));
    cJSON_AddStringToObject(o, "modality", ClCol(st, 5));
    cJSON_AddStringToObject(o, "kind", ClCol(st, 6));
    cJSON_AddStringToObject(o, "label", ClCol(st, 7));
    conf = atof(ClCol(st, 8));
    if (!(conf >= 0)) conf = 0;
    if (conf > 1) conf = 1;
    cJSON_AddNumberToObject(o, "confidence", conf);
    cJSON_AddStringToObject(o, "source", ClCol(st, 9));
    cJSON_AddStringToObject(o, "payload", ClCol(st, 10));
    cJSON_AddStringToObject(o, "created_at", ClCol(st, 11));
    return o;
}

static long long ClFindIdByUid(const char* case_id, const char* uid) {
    long long id = 0;
    sqlite3_stmt* st = NULL;
    DbLock();
    if (g_db && S.prepare_v2(g_db, "SELECT id FROM inquiry_clues WHERE case_id=? AND clue_uid=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, case_id, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, uid, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) id = S.column_int64(st, 0);
        S.finalize(st);
    }
    DbUnlock();
    return id;
}

static cJSON* ClGetById(long long id) {
    cJSON* out = NULL;
    sqlite3_stmt* st = NULL;
    DbLock();
    if (g_db && S.prepare_v2(g_db, "SELECT " CL_COLS " FROM inquiry_clues WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_int64(st, 1, id);
        if (S.step(st) == SQLITE_ROW) out = ClRowFromStmt(st);
        S.finalize(st);
    }
    DbUnlock();
    return out;
}

/* payload 归一化为合法 JSON 文本（上限 4096 字节）；成功返回 1 并 *out_alloc（malloc） */
static int ClBuildPayload(cJSON* pv, char** out_alloc, char* errbuf, int errcap) {
    *out_alloc = NULL;
    if (!pv || cJSON_IsNull(pv)) {
        *out_alloc = _strdup("null");
        return *out_alloc != NULL;
    }
    if (cJSON_IsString(pv)) {
        const char* s = pv->valuestring ? pv->valuestring : "";
        size_t len = strlen(s);
        cJSON* probe;
        if (len > (size_t)CL_PAYLOAD_MAX) {
            _snprintf(errbuf, (size_t)errcap, "payload 超过 4KB 上限（%u 字节）", (unsigned)len);
            return 0;
        }
        /* 字符串本身是合法 JSON 则原样保存；否则包装为 JSON 字符串，保证列内始终合法 */
        probe = cJSON_Parse(s);
        if (probe) {
            cJSON_Delete(probe);
            *out_alloc = _strdup(s);
            return *out_alloc != NULL;
        }
        {
            cJSON* wrap = cJSON_CreateString(s);
            char* t = wrap ? cJSON_PrintUnformatted(wrap) : NULL;
            size_t tl;
            if (wrap) cJSON_Delete(wrap);
            if (!t) {
                _snprintf(errbuf, (size_t)errcap, "payload 序列化失败");
                return 0;
            }
            tl = strlen(t);
            if (tl > (size_t)CL_PAYLOAD_MAX) {
                free(t);
                _snprintf(errbuf, (size_t)errcap, "payload 超过 4KB 上限（序列化后 %u 字节）", (unsigned)tl);
                return 0;
            }
            *out_alloc = t;
            return 1;
        }
    }
    /* 对象/数组/数字/布尔：紧凑序列化 */
    {
        char* t = cJSON_PrintUnformatted(pv);
        size_t tl;
        if (!t) {
            _snprintf(errbuf, (size_t)errcap, "payload 序列化失败");
            return 0;
        }
        tl = strlen(t);
        if (tl > (size_t)CL_PAYLOAD_MAX) {
            free(t);
            _snprintf(errbuf, (size_t)errcap, "payload 超过 4KB 上限（序列化后 %u 字节）", (unsigned)tl);
            return 0;
        }
        *out_alloc = t;
        return 1;
    }
}

/* ================= API: Add ================= */

char* XzCluesAdd(const char* req_json, char* err, int err_cap) {
    char msg[512] = "";
    cJSON* root = NULL;
    cJSON* out = NULL;
    cJSON* clue = NULL;
    cJSON* pv = NULL;
    char case_id[160] = "";
    char session_id[80] = "";
    char ts[48] = "";
    char modality[32] = "";
    char kind[80] = "";
    char label[300] = "";
    char source[144] = "";
    char uid[80] = "";
    char created_at[48] = "";
    char confstr[64] = "";
    char* payload = NULL;
    int uid_given = 0, attempt = 0, inserted = 0, dedup = 0, audited = 0;
    double conf = 0.5;
    long long id = 0;

    if (err && err_cap > 0) err[0] = 0;
    if (!g_db) return ClFail(err, err_cap, "数据库未就绪");
    if (!req_json || !req_json[0]) return ClFail(err, err_cap, "请求为空");
    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return ClFail(err, err_cap, "请求 JSON 解析失败或不是对象");
    }
    ClEnsureOnce();

    /* case_id：必填非空 */
    ClJTextTrim(root, "case_id", case_id, (int)sizeof(case_id), CL_CASE_MAX);
    if (!case_id[0]) { _snprintf(msg, sizeof(msg), "case_id 不能为空"); goto fail; }

    /* modality：合法集精确匹配（小写归一化） */
    ClJTextTrim(root, "modality", modality, (int)sizeof(modality), 31);
    {
        char* p;
        for (p = modality; *p; p++) *p = (char)tolower((unsigned char)*p);
    }
    if (!modality[0]) {
        _snprintf(msg, sizeof(msg), "modality 不能为空（允许：speech|sign|gesture|lip|face|text|manual）");
        goto fail;
    }
    if (!ClModalityValid(modality)) {
        _snprintf(msg, sizeof(msg), "非法 modality：%s（允许：speech|sign|gesture|lip|face|text|manual）", modality);
        goto fail;
    }

    /* kind：任意短字符串，缺省 note */
    ClJTextTrim(root, "kind", kind, (int)sizeof(kind), CL_KIND_MAX);
    if (!kind[0]) _snprintf(kind, sizeof(kind), "%s", "note");

    /* label：必填，最长 256 字节按 UTF-8 边界截断 */
    ClJTextTrim(root, "label", label, (int)sizeof(label), CL_LABEL_MAX);
    if (!label[0]) { _snprintf(msg, sizeof(msg), "label 不能为空"); goto fail; }

    /* session_id / source */
    ClJTextTrim(root, "session_id", session_id, (int)sizeof(session_id), CL_SESSION_MAX);
    ClJTextTrim(root, "source", source, (int)sizeof(source), CL_SOURCE_MAX);

    /* confidence：缺省 0.5，clamp 到 [0,1] */
    {
        cJSON* v = cJSON_GetObjectItemCaseSensitive(root, "confidence");
        if (v && !cJSON_IsNull(v)) {
            int okc = 0;
            double d = 0.5;
            if (cJSON_IsNumber(v)) { d = v->valuedouble; okc = 1; }
            else if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) {
                char* endp = NULL;
                d = strtod(v->valuestring, &endp);
                if (endp && endp != v->valuestring) {
                    while (*endp && ClIsSpace(*endp)) endp++;
                    if (!*endp) okc = 1;
                }
            }
            if (!okc) { _snprintf(msg, sizeof(msg), "confidence 必须为 0-1 的数字"); goto fail; }
            if (!(d >= 0)) d = 0;   /* 含 NaN -> 0 */
            if (d > 1) d = 1;
            conf = d;
        }
    }

    /* payload：存为合法 JSON 文本，上限 4KB */
    pv = cJSON_GetObjectItemCaseSensitive(root, "payload");
    if (!ClBuildPayload(pv, &payload, msg, (int)sizeof(msg))) goto fail;

    /* ts：缺省当前 UTC ISO */
    ClJTextTrim(root, "ts", ts, (int)sizeof(ts), CL_TS_MAX);
    if (!ts[0]) ClNowIsoUtc(ts, (int)sizeof(ts));
    ClNowIsoUtc(created_at, (int)sizeof(created_at));

    /* clue_uid：可选；给定则用于去重，未给定自动生成 */
    ClJTextTrim(root, "clue_uid", uid, (int)sizeof(uid), CL_UID_MAX);
    uid_given = uid[0] ? 1 : 0;

    for (attempt = 0; attempt < 4; attempt++) {
        if (!uid[0]) NewId("clue", uid, (int)sizeof(uid));
        id = ClFindIdByUid(case_id, uid);
        if (id > 0) {
            if (uid_given) { dedup = 1; break; }   /* 去重命中已有记录 */
            uid[0] = 0;                             /* 自动 uid 撞车：重新生成 */
            continue;
        }
        _snprintf(confstr, sizeof(confstr), "%.6f", conf);
        {
            const char* ps[11];
            ps[0] = uid; ps[1] = case_id; ps[2] = session_id; ps[3] = ts; ps[4] = modality;
            ps[5] = kind; ps[6] = label; ps[7] = confstr; ps[8] = source; ps[9] = payload; ps[10] = created_at;
            inserted = DbRun("INSERT INTO inquiry_clues(clue_uid,case_id,session_id,ts,modality,kind,label,confidence,source,payload,created_at)"
                             " VALUES(?,?,?,?,?,?,?,?,?,?,?)", ps, 11);
        }
        if (inserted) { id = ClFindIdByUid(case_id, uid); break; }
        if (uid_given) {
            /* 并发场景下同 uid 已被写入：再查一次，命中按去重处理 */
            id = ClFindIdByUid(case_id, uid);
            if (id > 0) { dedup = 1; break; }
            break;
        }
        uid[0] = 0;
    }
    if (id <= 0) { _snprintf(msg, sizeof(msg), "线索写入失败"); goto fail; }

    clue = ClGetById(id);
    if (!clue) { _snprintf(msg, sizeof(msg), "写入后读取线索失败"); goto fail; }

    /* 审计：真实写入 db.c 的 Audit() 哈希链（去重命中不重复审计） */
    if (!dedup) {
        char label_short[120] = "";
        char detail[384] = "";
        ClTrimClip(label_short, (int)sizeof(label_short), label, 80);
        _snprintf(detail, sizeof(detail), "case=%s modality=%s kind=%s uid=%s label=%s",
                  case_id, modality, kind, uid, label_short);
        detail[sizeof(detail) - 1] = 0;
        audited = Audit(ClActor(root), "CLUE_ADD", "inquiry_clue", uid, detail);
    }

    out = cJSON_CreateObject();
    if (!out) { _snprintf(msg, sizeof(msg), "内存不足"); goto fail; }
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddItemToObject(out, "clue", clue);
    clue = NULL;
    cJSON_AddBoolToObject(out, "dedup", dedup ? 1 : 0);
    cJSON_AddBoolToObject(out, "audited", audited ? 1 : 0);
    cJSON_AddStringToObject(out, "message", dedup ? "重复 clue_uid，已返回已有线索" : "线索已保存");
    free(payload);
    cJSON_Delete(root);
    return ClPrint(out);

fail:
    free(payload);
    if (clue) cJSON_Delete(clue);
    if (out) cJSON_Delete(out);
    if (root) cJSON_Delete(root);
    return ClFail(err, err_cap, msg[0] ? msg : "新增线索失败");
}

/* ================= API: List ================= */

char* XzCluesList(const char* req_json, char* err, int err_cap) {
    char msg[512] = "";
    cJSON* root = NULL;
    cJSON* out = NULL;
    cJSON* arr = NULL;
    char case_id[160] = "";
    char modality[32] = "";
    char kind[80] = "";
    char session_id[80] = "";
    char since[64] = "";
    char until[64] = "";
    char q[256] = "";
    char sql[1400];
    char like[800];
    const char* binds[8];
    int nb = 0, nq = 0;
    int limit = CL_DEFAULT_LIMIT, offset = 0, desc = 0, count = 0, qok = 1;

    if (err && err_cap > 0) err[0] = 0;
    if (!g_db) return ClFail(err, err_cap, "数据库未就绪");
    if (!req_json || !req_json[0]) return ClFail(err, err_cap, "请求为空");
    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return ClFail(err, err_cap, "请求 JSON 解析失败或不是对象");
    }
    ClEnsureOnce();

    ClJTextTrim(root, "case_id", case_id, (int)sizeof(case_id), CL_CASE_MAX);
    if (!case_id[0]) { _snprintf(msg, sizeof(msg), "case_id 不能为空"); goto fail; }

    ClJTextTrim(root, "modality", modality, (int)sizeof(modality), 31);
    {
        char* p;
        for (p = modality; *p; p++) *p = (char)tolower((unsigned char)*p);
    }
    if (modality[0] && !ClModalityValid(modality)) {
        _snprintf(msg, sizeof(msg), "非法 modality：%s（允许：speech|sign|gesture|lip|face|text|manual）", modality);
        goto fail;
    }
    ClJTextTrim(root, "kind", kind, (int)sizeof(kind), CL_KIND_MAX);
    ClJTextTrim(root, "session_id", session_id, (int)sizeof(session_id), CL_SESSION_MAX);
    ClJTextTrim(root, "since", since, (int)sizeof(since), CL_TS_MAX);
    ClJTextTrim(root, "until", until, (int)sizeof(until), CL_TS_MAX);
    ClJTextTrim(root, "q", q, (int)sizeof(q), 200);

    limit = ClJInt(root, "limit", CL_DEFAULT_LIMIT);
    if (limit <= 0) limit = CL_DEFAULT_LIMIT;
    if (limit > CL_MAX_LIMIT) limit = CL_MAX_LIMIT;
    offset = ClJInt(root, "offset", 0);
    if (offset < 0) offset = 0;
    {
        cJSON* ov = cJSON_GetObjectItemCaseSensitive(root, "order");
        if (ov && cJSON_IsString(ov) && ov->valuestring && ClStrcmpI(ov->valuestring, "desc") == 0) desc = 1;
    }

    strcpy(sql, "SELECT " CL_COLS " FROM inquiry_clues WHERE case_id=?");
    binds[nb++] = case_id;
    if (modality[0]) { strcat(sql, " AND modality=?"); binds[nb++] = modality; }
    if (kind[0]) { strcat(sql, " AND kind=?"); binds[nb++] = kind; }
    if (session_id[0]) { strcat(sql, " AND session_id=?"); binds[nb++] = session_id; }
    if (since[0]) { strcat(sql, " AND ts>=?"); binds[nb++] = since; }
    if (until[0]) { strcat(sql, " AND ts<=?"); binds[nb++] = until; }
    if (q[0]) {
        int li = 0;
        size_t qi;
        like[li++] = '%';
        for (qi = 0; q[qi] && li < (int)sizeof(like) - 8; qi++) {
            char c = q[qi];
            if (c == '%' || c == '_' || c == '\\') like[li++] = '\\';
            like[li++] = c;
        }
        like[li++] = '%';
        like[li] = 0;
        strcat(sql, " AND (label LIKE ? ESCAPE '\\' OR kind LIKE ? ESCAPE '\\' OR source LIKE ? ESCAPE '\\' OR payload LIKE ? ESCAPE '\\')");
        binds[nb++] = like;
        nq = 4;
    }
    strcat(sql, desc ? " ORDER BY ts DESC, id DESC LIMIT ? OFFSET ?" : " ORDER BY ts ASC, id ASC LIMIT ? OFFSET ?");

    arr = cJSON_CreateArray();
    if (!arr) { _snprintf(msg, sizeof(msg), "内存不足"); goto fail; }
    DbLock();
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) {
            qok = 0;
        } else {
            int bi, extra;
            int nxt;
            for (bi = 0; bi < nb; bi++) S.bind_text(st, bi + 1, binds[bi], -1, SQLITE_TRANSIENT);
            for (extra = 1; extra < nq; extra++) S.bind_text(st, nb + extra, like, -1, SQLITE_TRANSIENT);
            /* 已绑定参数：binds[0..nb-1] 占 1..nb（其中含首个 LIKE），额外 LIKE 占 nb+1..nb+nq-1；
               故下一个可用位置为 nb+4（有 q）或 nb+1（无 q） */
            nxt = nb + (nq > 0 ? nq : 1);
            S.bind_int64(st, nxt, (long long)limit);
            S.bind_int64(st, nxt + 1, (long long)offset);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = ClRowFromStmt(st);
                if (!o) continue;
                cJSON_AddItemToArray(arr, o);
                count++;
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    if (!qok) { _snprintf(msg, sizeof(msg), "查询线索失败"); goto fail; }

    out = cJSON_CreateObject();
    if (!out) { _snprintf(msg, sizeof(msg), "内存不足"); goto fail; }
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "case_id", case_id);
    cJSON_AddNumberToObject(out, "count", (double)count);
    cJSON_AddItemToObject(out, "clues", arr);
    arr = NULL;
    cJSON_Delete(root);
    return ClPrint(out);

fail:
    if (arr) cJSON_Delete(arr);
    if (out) cJSON_Delete(out);
    if (root) cJSON_Delete(root);
    return ClFail(err, err_cap, msg[0] ? msg : "查询线索失败");
}

/* ================= API: Clear ================= */

char* XzCluesClear(const char* req_json, char* err, int err_cap) {
    char msg[512] = "";
    cJSON* root = NULL;
    cJSON* out = NULL;
    char case_id[160] = "";
    char session_id[80] = "";
    char modality[32] = "";
    char kind[80] = "";
    char clue_uid[80] = "";
    char idstr[32] = "";
    char sql[512];
    const char* ps[8];
    int n = 0, deleted = 0, ok = 0, has_id = 0, audited = 0;
    long long id = 0;

    if (err && err_cap > 0) err[0] = 0;
    if (!g_db) return ClFail(err, err_cap, "数据库未就绪");
    if (!req_json || !req_json[0]) return ClFail(err, err_cap, "请求为空");
    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return ClFail(err, err_cap, "请求 JSON 解析失败或不是对象");
    }
    ClEnsureOnce();

    ClJTextTrim(root, "case_id", case_id, (int)sizeof(case_id), CL_CASE_MAX);
    if (!case_id[0]) { _snprintf(msg, sizeof(msg), "case_id 不能为空"); goto fail; }

    /* id（rowid，正整数）：数值或数字字符串 */
    {
        cJSON* v = cJSON_GetObjectItemCaseSensitive(root, "id");
        if (v && !cJSON_IsNull(v)) {
            if (cJSON_IsNumber(v)) {
                double d = v->valuedouble;
                long long x = (long long)d;
                if (d >= 1 && (double)x == d) { id = x; has_id = 1; }
            } else if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) {
                if (ClParsePositiveId(v->valuestring, &id)) has_id = 1;
            }
            if (!has_id) { _snprintf(msg, sizeof(msg), "id 无效（需为正整数）"); goto fail; }
        }
    }
    ClJTextTrim(root, "clue_uid", clue_uid, (int)sizeof(clue_uid), CL_UID_MAX);
    ClJTextTrim(root, "session_id", session_id, (int)sizeof(session_id), CL_SESSION_MAX);
    ClJTextTrim(root, "modality", modality, (int)sizeof(modality), 31);
    ClJTextTrim(root, "kind", kind, (int)sizeof(kind), CL_KIND_MAX);
    {
        char* p;
        for (p = modality; *p; p++) *p = (char)tolower((unsigned char)*p);
    }
    if (modality[0] && !ClModalityValid(modality)) {
        _snprintf(msg, sizeof(msg), "非法 modality：%s（允许：speech|sign|gesture|lip|face|text|manual）", modality);
        goto fail;
    }

    /* 防误删：必须至少有一个精确过滤条件；无过滤拒绝整案清空 */
    if (!has_id && !clue_uid[0] && !session_id[0] && !modality[0] && !kind[0]) {
        _snprintf(msg, sizeof(msg), "拒绝清空：必须指定 id、clue_uid、session_id、modality 或 kind 中至少一项（防止误删）");
        goto fail;
    }

    strcpy(sql, "DELETE FROM inquiry_clues WHERE case_id=?");
    ps[n++] = case_id;
    if (has_id) {
        _snprintf(idstr, sizeof(idstr), "%lld", id);
        idstr[sizeof(idstr) - 1] = 0;
        strcat(sql, " AND id=?");
        ps[n++] = idstr;
    } else if (clue_uid[0]) {
        strcat(sql, " AND clue_uid=?");
        ps[n++] = clue_uid;
    } else {
        if (session_id[0]) { strcat(sql, " AND session_id=?"); ps[n++] = session_id; }
        if (modality[0]) { strcat(sql, " AND modality=?"); ps[n++] = modality; }
        if (kind[0]) { strcat(sql, " AND kind=?"); ps[n++] = kind; }
    }
    ok = DbRunEx(sql, ps, n, &deleted);
    if (!ok) { _snprintf(msg, sizeof(msg), "清理线索失败"); goto fail; }

    /* 审计：实际删除 >0 时写入哈希链 */
    if (deleted > 0) {
        char fil[320] = "";
        char detail[420] = "";
        if (has_id) {
            _snprintf(fil, sizeof(fil), "id=%lld", id);
        } else if (clue_uid[0]) {
            _snprintf(fil, sizeof(fil), "clue_uid=%s", clue_uid);
        } else {
            if (session_id[0]) { strncat(fil, "session_id=", sizeof(fil) - strlen(fil) - 1); strncat(fil, session_id, sizeof(fil) - strlen(fil) - 1); }
            if (modality[0]) { if (fil[0]) strncat(fil, ";", sizeof(fil) - strlen(fil) - 1); strncat(fil, "modality=", sizeof(fil) - strlen(fil) - 1); strncat(fil, modality, sizeof(fil) - strlen(fil) - 1); }
            if (kind[0]) { if (fil[0]) strncat(fil, ";", sizeof(fil) - strlen(fil) - 1); strncat(fil, "kind=", sizeof(fil) - strlen(fil) - 1); strncat(fil, kind, sizeof(fil) - strlen(fil) - 1); }
        }
        fil[sizeof(fil) - 1] = 0;
        _snprintf(detail, sizeof(detail), "case=%s deleted=%d filter=%s", case_id, deleted, fil);
        detail[sizeof(detail) - 1] = 0;
        audited = Audit(ClActor(root), "CLUE_CLEAR", "inquiry_clue", case_id, detail);
    }

    out = cJSON_CreateObject();
    if (!out) { _snprintf(msg, sizeof(msg), "内存不足"); goto fail; }
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "case_id", case_id);
    cJSON_AddNumberToObject(out, "deleted", (double)deleted);
    {
        cJSON* f = cJSON_CreateObject();
        if (f) {
            if (has_id) cJSON_AddNumberToObject(f, "id", (double)id);
            else if (clue_uid[0]) cJSON_AddStringToObject(f, "clue_uid", clue_uid);
            else {
                if (session_id[0]) cJSON_AddStringToObject(f, "session_id", session_id);
                if (modality[0]) cJSON_AddStringToObject(f, "modality", modality);
                if (kind[0]) cJSON_AddStringToObject(f, "kind", kind);
            }
            cJSON_AddItemToObject(out, "filter", f);
        }
    }
    cJSON_AddBoolToObject(out, "audited", audited ? 1 : 0);
    cJSON_AddStringToObject(out, "message", deleted > 0 ? "线索已清理" : "未匹配到可删除的线索");
    cJSON_Delete(root);
    return ClPrint(out);

fail:
    if (out) cJSON_Delete(out);
    if (root) cJSON_Delete(root);
    return ClFail(err, err_cap, msg[0] ? msg : "清理线索失败");
}
