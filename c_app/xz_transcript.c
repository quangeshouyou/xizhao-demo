/* xz_transcript.c - 犀照「询问实时同传记录终端」模块（C99 / 双端同源）
 *
 * 询问/讯问会话的实时转写字幕：会话与分段持久化（inquiry_sessions / inquiry_segments），
 * 支持语音识别（ASR）或手动输入分段追加、会话查询/列表/删除，以及基于真实分段调用大模型
 * 生成会话摘要与待核实问题（不伪造、强制人工复核）。
 *
 * 建议主线程接入 agent_api.c 的 HTTP 路由：
 *   POST /transcript/action  body -> XzTranscriptAction(body, err, ...)
 * 详细请求/响应契约见 xz_transcript.h 顶部注释。
 *
 * 约束：仅依赖 db.h / ai.h / cJSON；不修改任何已有表；无多字节字符常量（中文均为 UTF-8 字符串字面量），
 *       兼容 OHOS clang；使用 SQLite 参数绑定与 DbLock/DbUnlock/DbRun/DbRunEx/Audit/NewId 等既有设施。
 */
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <ctype.h>
#include <time.h>
#include "db.h"
#include "cJSON.h"
#include "ai.h"
#include "xz_transcript.h"

/* ================= 常量 ================= */

#define TR_CASE_MAX           128
#define TR_TITLE_MAX          200
#define TR_SPEAKER_MAX        64
#define TR_SOURCE_MAX         32
#define TR_SID_MAX            63
#define TR_SEG_TEXT_MAX       4000
#define TR_PROMPT_TEXT_MAX    8000
#define TR_GET_LIMIT          2000
#define TR_LIST_DEFAULT       50
#define TR_LIST_MAX           200
#define TR_MODEL_OUT_CAP      (64 * 1024)
#define TR_MODEL_MAX_TOKENS   3000
#define TR_MODEL_ITEMS_MAX    12
#define TR_MODEL_ITEM_BYTES   500
#define TR_PROMPT_CAP         20000

static const char* const TR_SYS_PROMPT =
    "你是公安询问笔录整理助手。请只依据用户提供的“询问会话转写分段”生成摘要，"
    "严禁编造分段中不存在的事实、人名、时间、地点、金额或结论。"
    "只输出一个 JSON 对象（不要 Markdown 代码围栏、不要任何解释文字），字段齐全且严格如下："
    "{\"summary\":\"摘要\",\"key_points\":[\"要点\"],\"questions_to_verify\":[\"待核实问题\"],"
    "\"speaker_stats\":[{\"speaker\":\"...\",\"segments\":0,\"chars\":0}]}"
    "。要求："
    "1) summary 为对本次询问内容的客观中文摘要（200 字以内）；若分段为空或无法概括，如实说明，不得编造。"
    "2) key_points 列出 3-8 条关键要点，每条尽量以 [#序号] 开头引用对应分段（例如 \"[#3] 被询问人称……\"），"
    "只能引用给定分段中真实存在的序号。"
    "3) questions_to_verify 列出依据分段内容需要进一步核实的问题（如时间、地点、人物、金额、前后矛盾点），"
    "只能由给定分段引出，不得虚构案件事实。"
    "4) speaker_stats 仅供参考统计，后端会按真实分段重新计算。"
    "5) 内容较少时如实少列；没有任何分段内容时，summary 说明“未提供任何分段内容”，数组为空。"
    "6) 全部使用简洁中文，绝不输出 JSON 之外的任何内容。";

/* ================= 基础工具 ================= */

static char* TrPrint(cJSON* o) {
    char* s;
    if (!o) return _strdup("{\"ok\":false,\"code\":\"DB_UNAVAILABLE\",\"message\":\"内存不足\"}");
    s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s ? s : _strdup("{\"ok\":false,\"code\":\"DB_UNAVAILABLE\",\"message\":\"结果序列化失败\"}");
}

/* 失败：写 err 并返回 ok:false JSON（含 code + 中文 message，绝不返回 NULL） */
static char* TrErr(const char* code, const char* msg, char* err, int err_cap) {
    cJSON* o;
    const char* m = (msg && msg[0]) ? msg : "操作失败";
    if (err && err_cap > 0) {
        _snprintf(err, (size_t)err_cap, "%s", m);
        err[err_cap - 1] = 0;
    }
    o = cJSON_CreateObject();
    if (!o) return _strdup("{\"ok\":false,\"code\":\"DB_UNAVAILABLE\",\"message\":\"内存不足\"}");
    cJSON_AddBoolToObject(o, "ok", 0);
    cJSON_AddStringToObject(o, "code", code ? code : "BAD_REQUEST");
    cJSON_AddStringToObject(o, "message", m);
    return TrPrint(o);
}

static int TrIsSpace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static int TrHasNonSpace(const char* s) {
    if (!s) return 0;
    while (*s) { if (!TrIsSpace(*s)) return 1; s++; }
    return 0;
}

/* 去首尾空白 + 按 UTF-8 字符边界截断到 maxBytes 字节，避免切坏多字节汉字 */
static void TrTrimClip(char* dst, int cap, const char* src, int maxBytes) {
    size_t i = 0, j, slen, maxb, n;
    if (!dst || cap <= 0) return;
    dst[0] = 0;
    if (!src) return;
    while (src[i] && TrIsSpace(src[i])) i++;
    j = strlen(src);
    while (j > i && TrIsSpace(src[j - 1])) j--;
    slen = j - i;
    maxb = (size_t)(maxBytes > 0 ? maxBytes : 0);
    n = slen < maxb ? slen : maxb;
    if (n >= (size_t)cap) n = (size_t)cap - 1;
    if (n < slen) {
        /* 截断点落在多字节字符中间则回退到字符起始字节 */
        while (n > 0 && ((unsigned char)src[i + n] & 0xC0) == 0x80) n--;
    }
    if (n > 0) memcpy(dst, src + i, n);
    dst[n] = 0;
}

/* 严格去首尾空白：超过 maxBytes 返回 0 并置 *over=1（不截断，整条拒绝） */
static int TrTrimStrict(char* dst, int cap, const char* src, int maxBytes, int* over) {
    size_t i = 0, j, slen;
    if (over) *over = 0;
    if (dst && cap > 0) dst[0] = 0;
    if (!src) return 0;
    while (src[i] && TrIsSpace(src[i])) i++;
    j = strlen(src);
    while (j > i && TrIsSpace(src[j - 1])) j--;
    slen = j - i;
    if (slen > (size_t)(maxBytes > 0 ? maxBytes : 0)) { if (over) *over = 1; return 0; }
    if ((size_t)cap <= slen) { if (over) *over = 1; return 0; }
    if (slen > 0) memcpy(dst, src + i, slen);
    dst[slen] = 0;
    return slen > 0 ? 1 : 0;
}

/* 读取 JSON 字段（字符串/数字/布尔）为文本，再做去空白 + UTF-8 截断 */
static void TrJTextTrim(cJSON* root, const char* key, char* out, int cap, int maxBytes) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(root, key);
    char num[64];
    const char* s = NULL;
    if (out && cap > 0) out[0] = 0;
    if (!v || !out || cap <= 0) return;
    if (cJSON_IsString(v) && v->valuestring) s = v->valuestring;
    else if (cJSON_IsNumber(v)) {
        _snprintf(num, sizeof(num), "%.10g", v->valuedouble);
        num[sizeof(num) - 1] = 0;
        s = num;
    } else if (cJSON_IsBool(v)) s = cJSON_IsTrue(v) ? "true" : "false";
    if (s) TrTrimClip(out, cap, s, maxBytes);
}

static int TrJInt(cJSON* root, const char* key, int def) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(root, key);
    if (!v) return def;
    if (cJSON_IsNumber(v)) return (int)v->valuedouble;
    if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) return atoi(v->valuestring);
    return def;
}

static const char* TrActor(cJSON* root) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(root, "actor");
    if (!v || !cJSON_IsString(v) || !v->valuestring || !v->valuestring[0])
        v = cJSON_GetObjectItemCaseSensitive(root, "user");
    if (v && cJSON_IsString(v) && v->valuestring && v->valuestring[0]) {
        static char actor[96];
        TrTrimClip(actor, (int)sizeof(actor), v->valuestring, 64);
        if (actor[0]) return actor;
    }
    return "api";
}

/* 当前 UTC ISO 时间：YYYY-MM-DDTHH:MM:SSZ */
static void TrNowIsoUtc(char* out, int cap) {
    time_t t = time(NULL);
    struct tm tmv;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (gmtime_s(&tmv, &t) == 0) strftime(out, (size_t)cap, "%Y-%m-%dT%H:%M:%SZ", &tmv);
    out[cap - 1] = 0;
}

/* UTF-8 码点计数（用于 speaker_stats.chars） */
static int TrUtf8Chars(const char* s) {
    int n = 0;
    if (!s) return 0;
    while (*s) {
        if (((unsigned char)*s & 0xC0) != 0x80) n++;
        s++;
    }
    return n;
}

/* 空串兜底（单引号内均为 ASCII 字符，无多字节字符常量） */
static const char* TrStr(const char* v) {
    return (v && v[0]) ? v : "";
}

/* 追加格式化文本到缓冲（处理 _vsnprintf 截断返回 -1 的情况），返回新的写入位置 */
static size_t TrAddFmt(char* buf, size_t cap, size_t pos, const char* fmt, ...) {
    va_list ap;
    int n;
    if (!buf || pos >= cap) return pos;
    va_start(ap, fmt);
    n = _vsnprintf(buf + pos, cap - pos, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= cap - pos) { buf[cap - 1] = 0; return cap - 1; }
    return pos + (size_t)n;
}

/* ================= 建表 ================= */

static sqlite3* g_tr_ensured_db = NULL;

static void TrEnsureTables(void) {
    if (!g_db) return;
    DbRun("CREATE TABLE IF NOT EXISTS inquiry_sessions("
          "id TEXT PRIMARY KEY, "
          "case_id TEXT NOT NULL DEFAULT '', "
          "title TEXT NOT NULL DEFAULT '', "
          "status TEXT NOT NULL DEFAULT 'open', "
          "started_at TEXT NOT NULL DEFAULT '', "
          "ended_at TEXT NOT NULL DEFAULT '', "
          "created_at TEXT NOT NULL DEFAULT '')", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS inquiry_segments("
          "id INTEGER PRIMARY KEY AUTOINCREMENT, "
          "session_id TEXT NOT NULL DEFAULT '', "
          "case_id TEXT NOT NULL DEFAULT '', "
          "seq INTEGER NOT NULL DEFAULT 0, "
          "speaker TEXT NOT NULL DEFAULT '', "
          "text TEXT NOT NULL DEFAULT '', "
          "ts TEXT NOT NULL DEFAULT '', "
          "source TEXT NOT NULL DEFAULT '', "
          "created_at TEXT NOT NULL DEFAULT '')", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_inquiry_segments_session_seq ON inquiry_segments(session_id, seq)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_inquiry_segments_case_created ON inquiry_segments(case_id, created_at)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_inquiry_sessions_case ON inquiry_sessions(case_id)", NULL, 0);
}

static void TrEnsureOnce(void) {
    if (!g_db) return;
    if (g_tr_ensured_db == g_db) return;
    TrEnsureTables();
    g_tr_ensured_db = g_db;
}

void XzTranscriptEnsureTables(void) {
    TrEnsureOnce();
}

/* ================= 查询辅助 ================= */

static const char* TrCol(sqlite3_stmt* st, int i) {
    const unsigned char* t = S.column_text(st, i);
    return t ? (const char*)t : "";
}

/* 会话行 → JSON（列顺序与 TR_SESS_SELECT 一致，第 8 列为 segment_count 子查询计数） */
static cJSON* TrSessionFromStmt(sqlite3_stmt* st, int with_count) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddStringToObject(o, "id", TrCol(st, 0));
    cJSON_AddStringToObject(o, "case_id", TrCol(st, 1));
    cJSON_AddStringToObject(o, "title", TrCol(st, 2));
    cJSON_AddStringToObject(o, "status", TrCol(st, 3));
    cJSON_AddStringToObject(o, "started_at", TrCol(st, 4));
    cJSON_AddStringToObject(o, "ended_at", TrCol(st, 5));
    cJSON_AddStringToObject(o, "created_at", TrCol(st, 6));
    if (with_count) cJSON_AddNumberToObject(o, "segment_count", (double)S.column_int64(st, 7));
    return o;
}

#define TR_SESS_COLS "s.id,s.case_id,s.title,s.status,s.started_at,s.ended_at,s.created_at," \
                     "(SELECT COUNT(*) FROM inquiry_segments g WHERE g.session_id=s.id)"

/* 读取单个会话（返回 malloc 的 cJSON 对象；不存在返回 NULL） */
static cJSON* TrLoadSession(const char* session_id) {
    cJSON* o = NULL;
    sqlite3_stmt* st = NULL;
    if (!session_id || !session_id[0]) return NULL;
    DbLock();
    if (g_db && S.prepare_v2(g_db, "SELECT " TR_SESS_COLS " FROM inquiry_sessions s WHERE s.id=?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, session_id, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) o = TrSessionFromStmt(st, 1);
        S.finalize(st);
    }
    DbUnlock();
    return o;
}

/* 分段行 → JSON（列顺序：id,seq,speaker,text,ts,source） */
static cJSON* TrSegmentFromStmt(sqlite3_stmt* st) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddNumberToObject(o, "id", (double)S.column_int64(st, 0));
    cJSON_AddNumberToObject(o, "seq", (double)S.column_int64(st, 1));
    cJSON_AddStringToObject(o, "speaker", TrCol(st, 2));
    cJSON_AddStringToObject(o, "text", TrCol(st, 3));
    cJSON_AddStringToObject(o, "ts", TrCol(st, 4));
    cJSON_AddStringToObject(o, "source", TrCol(st, 5));
    return o;
}

/* ================= API: session.create ================= */

static char* TrCreate(cJSON* root, char* err, int err_cap) {
    char msg[512] = "";
    char case_id[160] = "";
    char title[300] = "";
    char id[80] = "";
    char started[48] = "";
    char created[48] = "";
    const char* ps[7];
    int audited = 0, ok;
    cJSON* out;
    cJSON* sess;
    char detail[384] = "";

    TrJTextTrim(root, "case_id", case_id, (int)sizeof(case_id), TR_CASE_MAX);
    if (!case_id[0]) return TrErr("BAD_REQUEST", "缺少 case_id 字段或内容为空", err, err_cap);

    TrJTextTrim(root, "title", title, (int)sizeof(title), TR_TITLE_MAX);
    if (!title[0]) _snprintf(title, sizeof(title), "%s", "未命名会话");

    NewId("ses", id, (int)sizeof(id));
    TrNowIsoUtc(started, (int)sizeof(started));
    _snprintf(created, sizeof(created), "%s", started);

    ps[0] = id; ps[1] = case_id; ps[2] = title; ps[3] = "open"; ps[4] = started; ps[5] = ""; ps[6] = created;
    ok = DbRun("INSERT INTO inquiry_sessions(id,case_id,title,status,started_at,ended_at,created_at)"
               " VALUES(?,?,?,?,?,?,?)", ps, 7);
    if (!ok) {
        _snprintf(msg, sizeof(msg), "创建询问会话失败（id=%s）", id);
        return TrErr("DB_UNAVAILABLE", msg, err, err_cap);
    }

    _snprintf(detail, sizeof(detail), "case=%s title=%s", case_id, title);
    detail[sizeof(detail) - 1] = 0;
    audited = Audit(TrActor(root), "TRANSCRIPT_CREATE", "inquiry_session", id, detail);

    out = cJSON_CreateObject();
    if (!out) return TrErr("DB_UNAVAILABLE", "内存不足", err, err_cap);
    sess = cJSON_AddObjectToObject(out, "session");
    if (!sess) { cJSON_Delete(out); return TrErr("DB_UNAVAILABLE", "内存不足", err, err_cap); }
    cJSON_AddStringToObject(sess, "id", id);
    cJSON_AddStringToObject(sess, "case_id", case_id);
    cJSON_AddStringToObject(sess, "title", title);
    cJSON_AddStringToObject(sess, "status", "open");
    cJSON_AddStringToObject(sess, "started_at", started);
    cJSON_AddStringToObject(sess, "ended_at", "");
    cJSON_AddStringToObject(sess, "created_at", created);
    cJSON_AddNumberToObject(sess, "segment_count", 0);
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddBoolToObject(out, "audited", audited ? 1 : 0);
    return TrPrint(out);
}

/* ================= API: segment.append ================= */

static char* TrAppend(cJSON* root, char* err, int err_cap) {
    char msg[512] = "";
    char session_id[96] = "";
    char speaker[160] = "";
    char source[64] = "";
    char text[TR_SEG_TEXT_MAX + 16];
    char ts[48] = "";
    char created[48] = "";
    char seqs[32] = "";
    char actor[96] = "";
    int over = 0;
    int found = 0, inserted = 0, seq = 0, seg_count = 0, audited = 0, k;
    char sess_case[160] = "";
    char seg_id[32] = "";
    long long seg_rowid = 0;
    sqlite3_stmt* st = NULL;
    cJSON* out;
    cJSON* segj;
    cJSON* sessj;
    char detail[512] = "";

    TrJTextTrim(root, "session_id", session_id, (int)sizeof(session_id), TR_SID_MAX);
    if (!session_id[0]) return TrErr("BAD_REQUEST", "缺少 session_id 字段或内容为空", err, err_cap);

    /* text：必填；去首尾空白后为空拒绝；超过 4000 字节整条拒绝（UTF-8 安全） */
    {
        cJSON* tv = cJSON_GetObjectItemCaseSensitive(root, "text");
        const char* raw = NULL;
        if (tv && cJSON_IsString(tv) && tv->valuestring) raw = tv->valuestring;
        if (!raw) return TrErr("BAD_REQUEST", "缺少 text 字段或不是字符串", err, err_cap);
        if (!TrTrimStrict(text, (int)sizeof(text), raw, TR_SEG_TEXT_MAX, &over)) {
            if (over) {
                _snprintf(msg, sizeof(msg), "text 超过 %d 字节上限（%u 字节），已拒绝写入",
                          TR_SEG_TEXT_MAX, (unsigned)strlen(raw));
                return TrErr("BAD_REQUEST", msg, err, err_cap);
            }
            return TrErr("BAD_REQUEST", "text 不能为空", err, err_cap);
        }
    }

    TrJTextTrim(root, "speaker", speaker, (int)sizeof(speaker), TR_SPEAKER_MAX);
    if (!speaker[0]) _snprintf(speaker, sizeof(speaker), "%s", "未知");

    TrJTextTrim(root, "source", source, (int)sizeof(source), TR_SOURCE_MAX);
    {
        char* p;
        for (p = source; *p; p++) *p = (char)tolower((unsigned char)*p);
    }
    if (!source[0]) _snprintf(source, sizeof(source), "%s", "manual");

    TrNowIsoUtc(ts, (int)sizeof(ts));
    _snprintf(created, sizeof(created), "%s", ts);

    /* 锁内原子完成：校验会话存在 → 计算 seq=max+1 → 插入 → 回读 id 与总数 */
    DbLock();
    if (g_db && S.prepare_v2(g_db, "SELECT case_id FROM inquiry_sessions WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, session_id, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            found = 1;
            TrTrimClip(sess_case, (int)sizeof(sess_case), TrCol(st, 0), TR_CASE_MAX);
        }
        S.finalize(st);
        st = NULL;
    }
    if (found) {
        if (S.prepare_v2(g_db, "SELECT COALESCE(MAX(seq),0) FROM inquiry_segments WHERE session_id=?", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, session_id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) seq = (int)S.column_int64(st, 0);
            S.finalize(st);
            st = NULL;
        }
        seq += 1;
        _snprintf(seqs, sizeof(seqs), "%d", seq);
        {
            const char* ps[8];
            ps[0] = session_id; ps[1] = sess_case; ps[2] = seqs; ps[3] = speaker;
            ps[4] = text; ps[5] = ts; ps[6] = source; ps[7] = created;
            inserted = DbRun("INSERT INTO inquiry_segments(session_id,case_id,seq,speaker,text,ts,source,created_at)"
                             " VALUES(?,?,?,?,?,?,?,?)", ps, 8);
        }
        if (inserted) {
            if (S.prepare_v2(g_db, "SELECT id FROM inquiry_segments WHERE rowid=last_insert_rowid()", -1, &st, NULL) == SQLITE_OK) {
                if (S.step(st) == SQLITE_ROW) seg_rowid = S.column_int64(st, 0);
                S.finalize(st);
                st = NULL;
            }
            if (S.prepare_v2(g_db, "SELECT COUNT(*) FROM inquiry_segments WHERE session_id=?", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, session_id, -1, SQLITE_TRANSIENT);
                if (S.step(st) == SQLITE_ROW) seg_count = (int)S.column_int64(st, 0);
                S.finalize(st);
                st = NULL;
            }
        }
    }
    DbUnlock();

    if (!found) {
        _snprintf(msg, sizeof(msg), "会话不存在：%s", session_id);
        return TrErr("SESSION_NOT_FOUND", msg, err, err_cap);
    }
    if (!inserted || seg_rowid <= 0) {
        _snprintf(msg, sizeof(msg), "分段写入失败（session=%s）", session_id);
        return TrErr("DB_UNAVAILABLE", msg, err, err_cap);
    }

    _snprintf(seg_id, sizeof(seg_id), "%lld", seg_rowid);
    {
        char spk_short[120] = "";
        TrTrimClip(spk_short, (int)sizeof(spk_short), speaker, 80);
        k = (int)strlen(text);
        _snprintf(detail, sizeof(detail), "session=%s seq=%d speaker=%s source=%s bytes=%d",
                  session_id, seq, spk_short, source, k);
        detail[sizeof(detail) - 1] = 0;
    }
    _snprintf(actor, sizeof(actor), "%s", TrActor(root));
    audited = Audit(actor, "TRANSCRIPT_APPEND", "inquiry_segment", seg_id, detail);

    out = cJSON_CreateObject();
    if (!out) return TrErr("DB_UNAVAILABLE", "内存不足", err, err_cap);
    cJSON_AddBoolToObject(out, "ok", 1);
    segj = cJSON_AddObjectToObject(out, "segment");
    sessj = cJSON_AddObjectToObject(out, "session");
    if (!segj || !sessj) { cJSON_Delete(out); return TrErr("DB_UNAVAILABLE", "内存不足", err, err_cap); }
    cJSON_AddNumberToObject(segj, "id", (double)seg_rowid);
    cJSON_AddNumberToObject(segj, "seq", (double)seq);
    cJSON_AddStringToObject(segj, "speaker", speaker);
    cJSON_AddStringToObject(segj, "text", text);
    cJSON_AddStringToObject(segj, "ts", ts);
    cJSON_AddStringToObject(segj, "source", source);
    cJSON_AddStringToObject(sessj, "id", session_id);
    cJSON_AddNumberToObject(sessj, "segment_count", (double)seg_count);
    cJSON_AddBoolToObject(out, "audited", audited ? 1 : 0);
    cJSON_AddStringToObject(out, "message", "分段已保存");
    return TrPrint(out);
}

/* ================= API: session.get ================= */

static char* TrGet(cJSON* root, char* err, int err_cap) {
    char msg[512] = "";
    char session_id[96] = "";
    cJSON* sess;
    cJSON* arr;
    cJSON* out;
    sqlite3_stmt* st = NULL;
    int count = 0, qok = 1, total = 0;

    TrJTextTrim(root, "session_id", session_id, (int)sizeof(session_id), TR_SID_MAX);
    if (!session_id[0]) return TrErr("BAD_REQUEST", "缺少 session_id 字段或内容为空", err, err_cap);

    sess = TrLoadSession(session_id);
    if (!sess) {
        _snprintf(msg, sizeof(msg), "会话不存在：%s", session_id);
        return TrErr("SESSION_NOT_FOUND", msg, err, err_cap);
    }
    total = (int)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(sess, "segment_count"));

    arr = cJSON_CreateArray();
    if (!arr) { cJSON_Delete(sess); return TrErr("DB_UNAVAILABLE", "内存不足", err, err_cap); }
    DbLock();
    if (g_db && S.prepare_v2(g_db, "SELECT id,seq,speaker,text,ts,source FROM inquiry_segments"
                                   " WHERE session_id=? ORDER BY seq ASC, id ASC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, session_id, -1, SQLITE_TRANSIENT);
        S.bind_int64(st, 2, (long long)TR_GET_LIMIT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = TrSegmentFromStmt(st);
            if (!o) continue;
            cJSON_AddItemToArray(arr, o);
            count++;
        }
        S.finalize(st);
    } else qok = 0;
    DbUnlock();
    if (!qok) {
        cJSON_Delete(arr); cJSON_Delete(sess);
        return TrErr("DB_UNAVAILABLE", "读取会话分段失败", err, err_cap);
    }

    out = cJSON_CreateObject();
    if (!out) { cJSON_Delete(arr); cJSON_Delete(sess); return TrErr("DB_UNAVAILABLE", "内存不足", err, err_cap); }
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddItemToObject(out, "session", sess);
    cJSON_AddItemToObject(out, "segments", arr);
    cJSON_AddBoolToObject(out, "truncated", (total > count) ? 1 : 0);
    return TrPrint(out);
}

/* ================= API: session.list ================= */

static char* TrList(cJSON* root, char* err, int err_cap) {
    char msg[512] = "";
    char case_id[160] = "";
    cJSON* arr;
    cJSON* out;
    sqlite3_stmt* st = NULL;
    int limit, count = 0, qok = 1;

    TrJTextTrim(root, "case_id", case_id, (int)sizeof(case_id), TR_CASE_MAX);
    if (!case_id[0]) return TrErr("BAD_REQUEST", "缺少 case_id 字段或内容为空", err, err_cap);

    limit = TrJInt(root, "limit", TR_LIST_DEFAULT);
    if (limit <= 0) limit = TR_LIST_DEFAULT;
    if (limit > TR_LIST_MAX) limit = TR_LIST_MAX;

    arr = cJSON_CreateArray();
    if (!arr) return TrErr("DB_UNAVAILABLE", "内存不足", err, err_cap);
    DbLock();
    if (g_db && S.prepare_v2(g_db,
            "SELECT s.id,s.case_id,s.title,s.status,s.started_at,s.ended_at,s.created_at,"
            "(SELECT COUNT(*) FROM inquiry_segments g WHERE g.session_id=s.id) AS seg_count,"
            "(SELECT MAX(g.ts) FROM inquiry_segments g WHERE g.session_id=s.id) AS last_ts"
            " FROM inquiry_sessions s WHERE s.case_id=?"
            " ORDER BY s.created_at DESC, s.id DESC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, case_id, -1, SQLITE_TRANSIENT);
        S.bind_int64(st, 2, (long long)limit);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = TrSessionFromStmt(st, 1);
            if (!o) continue;
            {
                const char* lt = TrCol(st, 8);   /* NULL 列 column_text 返回 NULL → TrCol 返回 "" */
                if (lt[0]) cJSON_AddStringToObject(o, "last_ts", lt);
            }
            cJSON_AddItemToArray(arr, o);
            count++;
        }
        S.finalize(st);
    } else qok = 0;
    DbUnlock();
    if (!qok) { cJSON_Delete(arr); return TrErr("DB_UNAVAILABLE", "查询会话列表失败", err, err_cap); }

    out = cJSON_CreateObject();
    if (!out) { cJSON_Delete(arr); return TrErr("DB_UNAVAILABLE", "内存不足", err, err_cap); }
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "case_id", case_id);
    cJSON_AddNumberToObject(out, "count", (double)count);
    cJSON_AddItemToObject(out, "sessions", arr);
    return TrPrint(out);
}

/* ================= API: session.delete ================= */

static char* TrDelete(cJSON* root, char* err, int err_cap) {
    char msg[512] = "";
    char session_id[96] = "";
    cJSON* sess;
    char sess_case[160] = "";
    int del_seg = 0, del_sess = 0, ok_seg = 0, ok_sess = 0, audited = 0;
    int deleted = 0;
    cJSON* out;
    char detail[512] = "";

    TrJTextTrim(root, "session_id", session_id, (int)sizeof(session_id), TR_SID_MAX);
    if (!session_id[0]) return TrErr("BAD_REQUEST", "缺少 session_id 字段或内容为空", err, err_cap);

    sess = TrLoadSession(session_id);
    if (!sess) {
        _snprintf(msg, sizeof(msg), "会话不存在：%s", session_id);
        return TrErr("SESSION_NOT_FOUND", msg, err, err_cap);
    }
    TrTrimClip(sess_case, (int)sizeof(sess_case), cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(sess, "case_id")), TR_CASE_MAX);
    cJSON_Delete(sess);

    {
        const char* ps[1];
        ps[0] = session_id;
        DbLock();
        ok_seg = DbRunEx("DELETE FROM inquiry_segments WHERE session_id=?", ps, 1, &del_seg);
        ok_sess = DbRunEx("DELETE FROM inquiry_sessions WHERE id=?", ps, 1, &del_sess);
        DbUnlock();
    }
    if (!ok_seg || !ok_sess) {
        _snprintf(msg, sizeof(msg), "删除会话失败（session=%s）", session_id);
        return TrErr("DB_UNAVAILABLE", msg, err, err_cap);
    }
    deleted = del_seg + del_sess;

    if (deleted > 0) {
        _snprintf(detail, sizeof(detail), "session=%s case=%s deleted_segments=%d deleted_session=%d",
                  session_id, sess_case, del_seg, del_sess);
        detail[sizeof(detail) - 1] = 0;
        audited = Audit(TrActor(root), "TRANSCRIPT_DELETE", "inquiry_session", session_id, detail);
    }

    out = cJSON_CreateObject();
    if (!out) return TrErr("DB_UNAVAILABLE", "内存不足", err, err_cap);
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "session_id", session_id);
    cJSON_AddNumberToObject(out, "deleted", (double)deleted);
    cJSON_AddNumberToObject(out, "deleted_segments", (double)del_seg);
    cJSON_AddNumberToObject(out, "deleted_session", (double)del_sess);
    cJSON_AddBoolToObject(out, "audited", audited ? 1 : 0);
    cJSON_AddStringToObject(out, "message", "会话已删除");
    return TrPrint(out);
}

/* ================= 模型输出清洗 / speaker_stats 统计 ================= */

static char* TrTrimWs(char* s) {
    size_t n;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) s[--n] = '\0';
    return s;
}

/* 剥离 ``` / ```json 代码块围栏与首尾空白 */
static char* TrStripFence(char* s) {
    char* p = TrTrimWs(s);
    if (strncmp(p, "```", 3) == 0) {
        char* nl = strchr(p, '\n');
        if (nl) p = nl + 1;
        else p = p + 3;
        p = TrTrimWs(p);
        {
            size_t n = strlen(p);
            if (n >= 3 && strcmp(p + n - 3, "```") == 0) {
                p[n - 3] = '\0';
                p = TrTrimWs(p);
            } else {
                char* last = NULL;
                char* q = p;
                while ((q = strstr(q, "```")) != NULL) { last = q; q += 3; }
                if (last) { *last = '\0'; p = TrTrimWs(p); }
            }
        }
    }
    return p;
}

/* 容错解析：先直接解析，失败则提取首 { 到末 } 的子串再解析 */
static cJSON* TrParseModelJson(char* cleaned) {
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

/* speaker 统计项：由 C 按数据库真实分段累加，不信任模型返回的计数 */
typedef struct {
    char speaker[128];
    int segments;
    long long chars;
} TrSpkStat;

static int TrStatAdd(TrSpkStat** arr, int* n, int* cap, const char* speaker, int chars) {
    int i;
    const char* spk = (speaker && speaker[0]) ? speaker : "未知";
    for (i = 0; i < *n; i++) {
        if (strcmp((*arr)[i].speaker, spk) == 0) {
            (*arr)[i].segments += 1;
            (*arr)[i].chars += (long long)(chars > 0 ? chars : 0);
            return 1;
        }
    }
    if (*n >= *cap) {
        int ncap = (*cap > 0) ? (*cap * 2) : 16;
        TrSpkStat* na = (TrSpkStat*)realloc(*arr, (size_t)ncap * sizeof(TrSpkStat));
        if (!na) return 0;
        *arr = na;
        *cap = ncap;
    }
    memset(&(*arr)[*n], 0, sizeof(TrSpkStat));
    _snprintf((*arr)[*n].speaker, sizeof((*arr)[*n].speaker), "%s", spk);
    (*arr)[*n].speaker[sizeof((*arr)[*n].speaker) - 1] = 0;
    (*arr)[*n].segments = 1;
    (*arr)[*n].chars = (long long)(chars > 0 ? chars : 0);
    (*n)++;
    return 1;
}

static int TrStatCmp(const void* a, const void* b) {
    const TrSpkStat* x = (const TrSpkStat*)a;
    const TrSpkStat* y = (const TrSpkStat*)b;
    if (x->segments != y->segments) return y->segments - x->segments;
    if (x->chars != y->chars) return (y->chars > x->chars) ? 1 : -1;
    return strcmp(x->speaker, y->speaker);
}

static cJSON* TrStatsArray(TrSpkStat* stats, int n) {
    cJSON* arr = cJSON_CreateArray();
    int i;
    if (!arr) return NULL;
    if (n > 1) qsort(stats, (size_t)n, sizeof(TrSpkStat), TrStatCmp);
    for (i = 0; i < n; i++) {
        cJSON* o = cJSON_CreateObject();
        if (!o) continue;
        cJSON_AddStringToObject(o, "speaker", stats[i].speaker);
        cJSON_AddNumberToObject(o, "segments", (double)stats[i].segments);
        cJSON_AddNumberToObject(o, "chars", (double)stats[i].chars);
        cJSON_AddItemToArray(arr, o);
    }
    return arr;
}

/* 把模型返回的字符串数组规范化为 ≤maxItems 条、每条 ≤maxBytes 字节（UTF-8 安全）的字符串数组 */
static cJSON* TrModelStringArray(cJSON* model, const char* key, int maxItems, int maxBytes) {
    cJSON* arr = cJSON_CreateArray();
    cJSON* src = cJSON_GetObjectItemCaseSensitive(model, key);
    int cnt, i, added = 0;
    char buf[1024];
    if (!arr) return NULL;
    if (!src || !cJSON_IsArray(src)) return arr;
    cnt = cJSON_GetArraySize(src);
    for (i = 0; i < cnt && added < maxItems; i++) {
        cJSON* it = cJSON_GetArrayItem(src, i);
        const char* s = NULL;
        if (!it) continue;
        if (cJSON_IsString(it) && it->valuestring) {
            s = it->valuestring;
        } else if (cJSON_IsObject(it)) {
            cJSON* pv = cJSON_GetObjectItemCaseSensitive(it, "point");
            if (!pv || !cJSON_IsString(pv)) pv = cJSON_GetObjectItemCaseSensitive(it, "text");
            if (!pv || !cJSON_IsString(pv)) pv = cJSON_GetObjectItemCaseSensitive(it, "content");
            if (!pv || !cJSON_IsString(pv)) pv = cJSON_GetObjectItemCaseSensitive(it, "question");
            if (pv && cJSON_IsString(pv) && pv->valuestring) s = pv->valuestring;
        }
        if (!s || !TrHasNonSpace(s)) continue;
        TrTrimClip(buf, (int)sizeof(buf), s, maxBytes);
        if (!buf[0]) continue;
        cJSON_AddItemToArray(arr, cJSON_CreateString(buf));
        added++;
    }
    return arr;
}

/* ================= API: session.summarize ================= */

static char* TrSummarize(cJSON* root, char* err, int err_cap) {
    char msg[1024] = "";
    char session_id[96] = "";
    char case_in[160] = "";
    char sess_case[160] = "";
    char sess_title[300] = "";
    char sess_started[48] = "";
    char route_case[160] = "";
    int found = 0, qok = 1;
    sqlite3_stmt* st = NULL;
    char* body = NULL;
    char* prompt = NULL;
    char* model_out = NULL;
    char merr[512] = "";
    int rc = 0;
    int total = 0, included = 0, truncated = 0, budget = TR_PROMPT_TEXT_MAX;
    size_t blen = 0;
    const size_t bcap = TR_PROMPT_TEXT_MAX + 1024;
    TrSpkStat* stats = NULL;
    int nstats = 0, capstats = 0;
    cJSON* out = NULL;

    TrJTextTrim(root, "session_id", session_id, (int)sizeof(session_id), TR_SID_MAX);
    if (!session_id[0]) return TrErr("BAD_REQUEST", "缺少 session_id 字段或内容为空", err, err_cap);
    TrJTextTrim(root, "case_id", case_in, (int)sizeof(case_in), TR_CASE_MAX);

    /* 1) 读取会话元信息 */
    DbLock();
    if (g_db && S.prepare_v2(g_db, "SELECT case_id,title,started_at FROM inquiry_sessions WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, session_id, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            found = 1;
            TrTrimClip(sess_case, (int)sizeof(sess_case), TrCol(st, 0), TR_CASE_MAX);
            TrTrimClip(sess_title, (int)sizeof(sess_title), TrCol(st, 1), TR_TITLE_MAX);
            TrTrimClip(sess_started, (int)sizeof(sess_started), TrCol(st, 2), 40);
        }
        S.finalize(st);
        st = NULL;
    }
    DbUnlock();
    if (!found) {
        _snprintf(msg, sizeof(msg), "会话不存在：%s", session_id);
        return TrErr("SESSION_NOT_FOUND", msg, err, err_cap);
    }
    _snprintf(route_case, sizeof(route_case), "%s", case_in[0] ? case_in : sess_case);

    /* 2) 读取该会话全部分段：计算真实 speaker 统计 + 拼接 ≤8000 字节的提示词正文 */
    body = (char*)malloc(bcap);
    if (!body) return TrErr("DB_UNAVAILABLE", "内存不足", err, err_cap);
    body[0] = 0;

    DbLock();
    if (g_db && S.prepare_v2(g_db, "SELECT seq,speaker,text,ts,source FROM inquiry_segments"
                                   " WHERE session_id=? ORDER BY seq ASC, id ASC", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, session_id, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            int seq = (int)S.column_int64(st, 0);
            const char* speaker = TrCol(st, 1);
            const char* text = TrCol(st, 2);
            const char* ts = TrCol(st, 3);
            const char* source = TrCol(st, 4);
            const char* spk = speaker[0] ? speaker : "未知";
            size_t li = 0, tl;
            char line[TR_SEG_TEXT_MAX + 512];
            int ti;

            total++;
            if (!TrStatAdd(&stats, &nstats, &capstats, spk, TrUtf8Chars(text))) { qok = 0; break; }

            li = (size_t)_snprintf(line, sizeof(line), "[#%d] %s(source=%s, ts=%s): ", seq, spk, source, ts);
            if (li >= sizeof(line) - 8) li = sizeof(line) - 8;
            /* 分段文本中的换行/制表替换为空格，保持提示词逐行可读 */
            for (ti = 0; text[ti] && li < sizeof(line) - 8; ti++) {
                char c = text[ti];
                if (c == '\r' || c == '\n' || c == '\t') c = ' ';
                line[li++] = c;
            }
            line[li++] = '\n';
            line[li] = 0;
            tl = strlen(line);

            if ((int)tl <= budget) {
                if (blen + tl + 8 < bcap) { memcpy(body + blen, line, tl); blen += tl; body[blen] = 0; }
                else truncated = 1;
                budget -= (int)tl;
                included++;
            } else if (included == 0) {
                /* 第一条就超出预算：按 UTF-8 字符边界截断后纳入 */
                size_t n = (size_t)budget;
                while (n > 0 && ((unsigned char)line[n] & 0xC0) == 0x80) n--;
                if (blen + n + 8 < bcap) { memcpy(body + blen, line, n); blen += n; body[blen] = 0; }
                included++;
                truncated = 1;
                budget = 0;
            } else {
                truncated = 1;   /* 预算已用尽：后续分段不再纳入提示词（统计仍计入） */
            }
        }
        S.finalize(st);
        st = NULL;
    } else qok = 0;
    DbUnlock();
    if (!qok) {
        free(body); free(stats);
        return TrErr("DB_UNAVAILABLE", "读取会话分段失败或内存不足", err, err_cap);
    }

    /* 3) 无任何分段：不调用大模型，如实说明 */
    if (total == 0) {
        out = cJSON_CreateObject();
        if (!out) { free(body); free(stats); return TrErr("DB_UNAVAILABLE", "内存不足", err, err_cap); }
        cJSON_AddBoolToObject(out, "ok", 1);
        cJSON_AddStringToObject(out, "tool", "transcript_summarize");
        cJSON_AddStringToObject(out, "session_id", session_id);
        cJSON_AddStringToObject(out, "summary", "该会话暂无任何转写分段（0 条），无法生成摘要；请先录音转写或手动追加分段后再试。");
        cJSON_AddItemToObject(out, "key_points", cJSON_CreateArray());
        cJSON_AddItemToObject(out, "questions_to_verify", cJSON_CreateArray());
        cJSON_AddItemToObject(out, "speaker_stats", cJSON_CreateArray());
        cJSON_AddNumberToObject(out, "segment_count", 0);
        cJSON_AddBoolToObject(out, "truncated", 0);
        cJSON_AddBoolToObject(out, "llm_called", 0);
        cJSON_AddBoolToObject(out, "requires_human_review", 1);
        free(body); free(stats);
        return TrPrint(out);
    }

    /* 4) 组装 user prompt */
    prompt = (char*)malloc(TR_PROMPT_CAP);
    if (!prompt) { free(body); free(stats); return TrErr("DB_UNAVAILABLE", "内存不足", err, err_cap); }
    {
        size_t plen = 0;
        plen = TrAddFmt(prompt, TR_PROMPT_CAP, plen,
            "案件编号：%s\n会话标题：%s\n会话开始：%s\n分段总数：%d；本次纳入提示词的分段数：%d（分段文本上限 %d 字节）\n[分段开始]\n",
            TrStr(route_case[0] ? route_case : "未提供"), TrStr(sess_title[0] ? sess_title : "未命名会话"),
            TrStr(sess_started[0] ? sess_started : "未知"), total, included, TR_PROMPT_TEXT_MAX);
        if (plen > TR_PROMPT_CAP - 512) plen = TR_PROMPT_CAP - 512;
        {
            size_t n = blen;
            if (plen + n + 400 >= TR_PROMPT_CAP) n = TR_PROMPT_CAP - plen - 400;
            memcpy(prompt + plen, body, n);
            plen += n;
        }
        if (truncated) {
            plen = TrAddFmt(prompt, TR_PROMPT_CAP, plen,
                "[注意：会话分段总长度超过 %d 字节，以上仅纳入前 %d 条（共 %d 条），其余分段未纳入本次摘要。]\n",
                TR_PROMPT_TEXT_MAX, included, total);
        }
        plen = TrAddFmt(prompt, TR_PROMPT_CAP, plen,
            "[分段结束]\n请严格按 system 要求只输出 JSON 对象。\n");
        prompt[TR_PROMPT_CAP - 1] = 0;
    }
    free(body);
    body = NULL;

    /* 5) 同步调用大模型（JSON 模式，role=chat，按案件记用量，max_tokens=3000，输出 64KB） */
    if (!AiHasDeepSeek()) {
        free(prompt); free(stats);
        _snprintf(msg, sizeof(msg),
            "大模型未配置：未配置 DeepSeek API Key（案件 %s），请在设置中配置大模型/DeepSeek 后重试。",
            TrStr(route_case[0] ? route_case : session_id));
        return TrErr("LLM_UNAVAILABLE", msg, err, err_cap);
    }
    model_out = (char*)malloc(TR_MODEL_OUT_CAP);
    if (!model_out) { free(prompt); free(stats); return TrErr("DB_UNAVAILABLE", "内存不足", err, err_cap); }
    model_out[0] = '\0';
    rc = AiJsonSimpleRoleMax("chat", route_case, TR_SYS_PROMPT, prompt, TR_MODEL_MAX_TOKENS,
                             model_out, TR_MODEL_OUT_CAP, merr, (int)sizeof(merr));
    free(prompt);
    prompt = NULL;
    if (rc != 1) {
        free(model_out); free(stats);
        if (!AiHasDeepSeek() || strstr(merr, "未配置")) {
            _snprintf(msg, sizeof(msg), "大模型未配置：%s（请在设置中配置大模型/DeepSeek 后重试）",
                      merr[0] ? merr : "未配置 DeepSeek API Key");
            return TrErr("LLM_UNAVAILABLE", msg, err, err_cap);
        }
        _snprintf(msg, sizeof(msg), "调用大模型失败：%s（请检查网络连接，并在设置中配置大模型/DeepSeek 后重试）",
                  merr[0] ? merr : "未知错误");
        return TrErr("LLM_ERROR", msg, err, err_cap);
    }

    /* 6) 解析模型返回（剥离代码围栏；容错提取首尾花括号） */
    {
        char* cleaned = TrStripFence(model_out);
        cJSON* parsed = NULL;
        cJSON* jsum = NULL;
        cJSON* kp = NULL;
        cJSON* qs = NULL;
        cJSON* ss = NULL;
        char snip[240] = "";

        if (!cleaned[0]) {
            free(model_out); free(stats);
            return TrErr("LLM_INVALID_JSON",
                         "大模型返回内容为空，无法解析为会话摘要；请确认大模型/DeepSeek 可用后重试。",
                         err, err_cap);
        }
        parsed = TrParseModelJson(cleaned);
        if (!parsed) {
            TrTrimClip(snip, (int)sizeof(snip), cleaned, 160);
            _snprintf(msg, sizeof(msg),
                      "大模型返回内容不是合法 JSON 对象（片段：%s）；请重试或检查模型输出。", snip);
            free(model_out); free(stats);
            return TrErr("LLM_INVALID_JSON", msg, err, err_cap);
        }
        jsum = cJSON_GetObjectItemCaseSensitive(parsed, "summary");
        if (!jsum || !cJSON_IsString(jsum) || !jsum->valuestring || !TrHasNonSpace(jsum->valuestring)) {
            cJSON_Delete(parsed);
            free(model_out); free(stats);
            return TrErr("LLM_INVALID_JSON",
                         "大模型返回缺少 summary 字段或内容为空，无法作为会话摘要；请重试。",
                         err, err_cap);
        }

        kp = TrModelStringArray(parsed, "key_points", TR_MODEL_ITEMS_MAX, TR_MODEL_ITEM_BYTES);
        qs = TrModelStringArray(parsed, "questions_to_verify", TR_MODEL_ITEMS_MAX, TR_MODEL_ITEM_BYTES);
        ss = TrStatsArray(stats, nstats);   /* 忽略模型自报计数，一律用 C 按真实分段统计 */
        out = cJSON_CreateObject();
        if (!out || !kp || !qs || !ss) {
            if (out) cJSON_Delete(out);
            if (kp) cJSON_Delete(kp);
            if (qs) cJSON_Delete(qs);
            if (ss) cJSON_Delete(ss);
            cJSON_Delete(parsed);
            free(model_out); free(stats);
            return TrErr("DB_UNAVAILABLE", "内存不足，无法组装摘要结果", err, err_cap);
        }
        cJSON_AddBoolToObject(out, "ok", 1);
        cJSON_AddStringToObject(out, "tool", "transcript_summarize");
        cJSON_AddStringToObject(out, "session_id", session_id);
        {
            char sbuf[4100];
            TrTrimClip(sbuf, (int)sizeof(sbuf), jsum->valuestring, 4000);
            cJSON_AddStringToObject(out, "summary", sbuf);
        }
        cJSON_AddItemToObject(out, "key_points", kp);
        cJSON_AddItemToObject(out, "questions_to_verify", qs);
        cJSON_AddItemToObject(out, "speaker_stats", ss);
        cJSON_AddNumberToObject(out, "segment_count", (double)total);
        cJSON_AddNumberToObject(out, "included_segments", (double)included);
        cJSON_AddBoolToObject(out, "truncated", truncated ? 1 : 0);
        cJSON_AddBoolToObject(out, "llm_called", 1);
        cJSON_AddBoolToObject(out, "requires_human_review", 1);
        cJSON_Delete(parsed);
    }

    free(model_out);
    free(stats);
    return TrPrint(out);
}

/* ================= 统一入口：POST /transcript/action ================= */

char* XzTranscriptAction(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* av = NULL;
    const char* action = NULL;
    char* out = NULL;
    char msg[512] = "";

    if (err && err_cap > 0) err[0] = 0;
    if (!g_db) return TrErr("DB_UNAVAILABLE", "数据库未就绪", err, err_cap);
    if (!req_json || !req_json[0]) return TrErr("NO_INPUT", "请求为空", err, err_cap);
    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return TrErr("BAD_REQUEST", "请求 JSON 解析失败或不是对象", err, err_cap);
    }
    TrEnsureOnce();

    av = cJSON_GetObjectItemCaseSensitive(root, "action");
    if (!av || !cJSON_IsString(av) || !av->valuestring || !av->valuestring[0]) {
        cJSON_Delete(root);
        return TrErr("BAD_REQUEST",
                     "缺少 action 字段（支持 session.create|segment.append|session.get|session.list|session.delete|session.summarize）",
                     err, err_cap);
    }
    action = av->valuestring;

    if (strcmp(action, "session.create") == 0) out = TrCreate(root, err, err_cap);
    else if (strcmp(action, "segment.append") == 0) out = TrAppend(root, err, err_cap);
    else if (strcmp(action, "session.get") == 0) out = TrGet(root, err, err_cap);
    else if (strcmp(action, "session.list") == 0) out = TrList(root, err, err_cap);
    else if (strcmp(action, "session.delete") == 0) out = TrDelete(root, err, err_cap);
    else if (strcmp(action, "session.summarize") == 0) out = TrSummarize(root, err, err_cap);
    else {
        _snprintf(msg, sizeof(msg),
                  "未知 action：%s（支持 session.create|segment.append|session.get|session.list|session.delete|session.summarize）",
                  action);
        out = TrErr("BAD_REQUEST", msg, err, err_cap);
    }
    cJSON_Delete(root);
    return out;
}
