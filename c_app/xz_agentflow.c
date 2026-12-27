/* xz_agentflow.c - 犀照「智能体执行流」：上下文记忆 + 多步工具计划 + 确认/撤销 + 主动建议 + 语音指令
 *
 * 动作（由 data_cmds.inc 的 XzDataAction 末尾调用 XzAgentflowAction，未命中返回 NULL）：
 *   assist.ctx.report / assist.ctx.get / assist.context.get   前端界面状态上报与上下文查询
 *   assist.turn           文字/语音统一的上下文理解 + 工具计划 + 执行（支持"确认/取消/撤销/重试"追问）
 *   assist.plan.confirm / assist.plan.update / assist.plan.cancel / assist.plan.retry / assist.plan.undo
 *   assist.plan.get / assist.plan.list / assist.actions / assist.sessions / assist.session.new
 *   assist.suggest / assist.suggest.dismiss / assist.suggest.accept / assist.suggest.stats
 *   assist.voice.turn     WAV(base64) -> ASR -> 同一计划执行 -> TTS，落库可追溯
 * 存储：assist_sessions / assist_context / assist_actions / assist_plans / assist_steps / assist_suggestions
 * 约定：所有返回值均为 malloc 的 UTF-8 JSON；网络/AI 调用不持 DbLock；写操作统一需确认并审计。 */
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h>
#include <stdarg.h>
#include "cJSON.h"
#include "db.h"
#include "ai.h"
#include "legal_rules.h"
#include "care_guard.h"
#include "xz_portrait.h"

#define AF_MAX_STEPS 6

extern char* XzDataAction(const char* name, cJSON* args);

/* 前向声明（供上下文/记忆辅助函数提前调用） */
static cJSON* AfStepsOf(cJSON* plan);
static int AfApplyStepUndo(cJSON* s, const char* actor, char* msg, int mcap);
static int AfLooksLikeClarify(const char* r);

/* ================================================================== */
/* 基础工具                                                            */
/* ================================================================== */

static const char* AfTxt(sqlite3_stmt* st, int i) {
    const unsigned char* u = S.column_text(st, i);
    return u ? (const char*)u : "";
}
static const char* AfJStr(cJSON* o, const char* k) {
    if (!o) return "";
    cJSON* v = cJSON_GetObjectItemCaseSensitive(o, k);
    return (v && cJSON_IsString(v) && v->valuestring) ? v->valuestring : "";
}
static int AfJBool(cJSON* o, const char* k, int def) {
    if (!o) return def;
    cJSON* v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (!v) return def;
    if (cJSON_IsBool(v)) return cJSON_IsTrue(v) ? 1 : 0;
    if (cJSON_IsNumber(v)) return v->valueint != 0;
    if (cJSON_IsString(v) && v->valuestring) return (!strcmp(v->valuestring, "1") || !strcmp(v->valuestring, "true") || !strcmp(v->valuestring, "yes"));
    return def;
}
static int AfJNum(cJSON* o, const char* k, int def) {
    if (!o) return def;
    cJSON* v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (!v) return def;
    if (cJSON_IsNumber(v)) return v->valueint;
    if (cJSON_IsString(v) && v->valuestring) return atoi(v->valuestring);
    return def;
}

static void AfCopy(char* dst, int cap, const char* src) {
    if (!dst || cap <= 0) return;
    if (!src) src = "";
    _snprintf(dst, (size_t)cap, "%s", src);
    dst[cap - 1] = 0;
}
/* 按字节上限截断 UTF-8，不切断多字节字符 */
static void AfClip(char* dst, int cap, const char* src, int maxBytes) {
    int n;
    if (!dst || cap <= 0) return;
    dst[0] = 0;
    if (!src) return;
    n = (int)strlen(src);
    if (n > maxBytes) n = maxBytes;
    if (n >= cap) n = cap - 1;
    if (n < 0) n = 0;
    if (n < (int)strlen(src)) {
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    memcpy(dst, src, (size_t)n);
    dst[n] = 0;
}
/* 取前 n 个 UTF-8 码点 */
static void AfUtf8Prefix(const char* s, int nchars, char* out, int cap) {
    int i = 0, cnt = 0;
    out[0] = 0;
    if (!s) return;
    while (s[i] && cnt < nchars) {
        unsigned char c = (unsigned char)s[i];
        int len = 1;
        if ((c & 0x80) == 0) len = 1;
        else if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        if (i + len > (int)strlen(s)) break;
        i += len;
        cnt++;
    }
    AfClip(out, cap, s, i);
}
static void AfAppend(char* buf, int cap, const char* fmt, ...) {
    size_t len;
    va_list ap;
    if (!buf || cap <= 0) return;
    len = strlen(buf);
    if (len >= (size_t)cap - 1) return;
    va_start(ap, fmt);
    _vsnprintf(buf + len, (size_t)cap - len, fmt, ap);
    va_end(ap);
    buf[cap - 1] = 0;
}
static char* AfS1(const char* sql, const char* a) {
    const char* ps[1] = { a ? a : "" };
    return DbScalar(sql, ps, 1);
}
static int AfI1(const char* sql, const char* a) {
    const char* ps[1] = { a ? a : "" };
    return DbInt(sql, ps, 1);
}
static int AfHasAny(const char* text, const char* const* kws, int n) {
    int i;
    if (!text) return 0;
    for (i = 0; i < n; i++) if (kws[i] && kws[i][0] && strstr(text, kws[i])) return 1;
    return 0;
}
static int AfContainsI(const char* hay, const char* needle) {
    size_t nl;
    if (!hay || !needle) return 0;
    nl = strlen(needle);
    if (!nl) return 1;
    return strstr(hay, needle) != NULL;
}
static void AfLowerAscii(const char* in, char* out, int cap) {
    int i = 0;
    if (!out || cap <= 0) return;
    if (!in) in = "";
    for (; in[i] && i < cap - 1; i++) {
        char c = in[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        out[i] = c;
    }
    out[i] = 0;
}
static char* AfPrint(cJSON* o) { return o ? cJSON_PrintUnformatted(o) : NULL; }
/* 清除非法/被截断的 UTF-8 字节，避免 JSON 响应无法解码 */
static void AfSanitizeUtf8(char* s) {
    unsigned char* p = (unsigned char*)s;
    int i = 0, j = 0;
    if (!s) return;
    while (p[i]) {
        unsigned char c = p[i];
        int need = 0, k;
        if (c < 0x80) { p[j++] = c; i++; continue; }
        else if ((c & 0xE0) == 0xC0) need = 1;
        else if ((c & 0xF0) == 0xE0) need = 2;
        else if ((c & 0xF8) == 0xF0) need = 3;
        else { p[j++] = '?'; i++; continue; }
        for (k = 1; k <= need; k++) {
            if ((p[i + k] & 0xC0) != 0x80) { need = -1; break; }
        }
        if (need < 0) { p[j++] = '?'; i++; continue; }
        for (k = 0; k <= need; k++) p[j++] = p[i + k];
        i += need + 1;
    }
    p[j] = 0;
}

/* ================================================================== */
/* 持久化表                                                            */
/* ================================================================== */

static volatile LONG g_af_ddl = 0;
static void AfEnsureTables(void) {
    LONG st;
    if (!g_db) return;
    st = InterlockedCompareExchange(&g_af_ddl, 1, 0);
    if (st == 2) return;
    if (st == 1) { /* 其它线程正在建表，等待完成 */
        while (InterlockedCompareExchange(&g_af_ddl, 2, 2) != 2) Sleep(0);
        return;
    }
    DbRun("CREATE TABLE IF NOT EXISTS assist_sessions("
          "id TEXT PRIMARY KEY, title TEXT, case_id TEXT, source TEXT, created_at TEXT, updated_at TEXT, "
          "last_intent TEXT, last_plan_id TEXT, context_json TEXT, turn_count INTEGER DEFAULT 0, actor TEXT)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS assist_context(k TEXT PRIMARY KEY, value_json TEXT, updated_at TEXT)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS assist_actions("
          "id TEXT PRIMARY KEY, session_id TEXT, case_id TEXT, source TEXT, raw_text TEXT, transcript TEXT, "
          "intent TEXT, plan_id TEXT, action TEXT, status TEXT, result_text TEXT, meta_json TEXT, "
          "actor TEXT, created_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_assist_actions_sess ON assist_actions(session_id)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_assist_actions_case ON assist_actions(case_id)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS assist_plans("
          "id TEXT PRIMARY KEY, session_id TEXT, case_id TEXT, source TEXT, raw_text TEXT, transcript TEXT, "
          "intent TEXT, status TEXT, mode TEXT, role TEXT, reply TEXT, undo_state TEXT DEFAULT '', "
          "confirmed_by TEXT DEFAULT '', confirmed_at TEXT DEFAULT '', retry_count INTEGER DEFAULT 0, "
          "created_at TEXT, updated_at TEXT, finished_at TEXT, actor TEXT, plan_json TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_assist_plans_sess ON assist_plans(session_id)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_assist_plans_case ON assist_plans(case_id)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS assist_steps("
          "plan_id TEXT, idx INTEGER, tool TEXT, title TEXT, risk TEXT, status TEXT, "
          "args_json TEXT, result_json TEXT, result_text TEXT, undo_json TEXT, error TEXT, "
          "undone INTEGER DEFAULT 0, started_at TEXT, finished_at TEXT, PRIMARY KEY(plan_id, idx))", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS assist_suggestions("
          "id TEXT PRIMARY KEY, session_id TEXT, case_id TEXT, key TEXT, level TEXT, title TEXT, text TEXT, "
          "action_json TEXT, status TEXT, shown_count INTEGER DEFAULT 0, last_shown_at TEXT, "
          "created_at TEXT, updated_at TEXT, dismissed_until TEXT, adopted_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_assist_suggestions_case ON assist_suggestions(case_id)", NULL, 0);
    InterlockedExchange(&g_af_ddl, 2);
}

/* ================================================================== */
/* 上下文与案件解析                                                    */
/* ================================================================== */

typedef struct {
    char session_id[80];
    char case_id[160];
    char case_title[300];
    char case_no[64];
    char page[64];
    char object_type[48];
    char object_id[96];
    char object_label[200];
    char last_plan_id[80];
    char last_job_id[80];
    char role[24];
    char user[64];
    char source[16];
    char clarify[2400];      /* 待补充槽位（澄清追问）JSON：{slot,tool,args,missing,question,raw_text,at} */
    cJSON* cur;              /* 当前上下文字典（owned） */
} AfCtx;

static void AfCtxFree(AfCtx* c) {
    if (c && c->cur) { cJSON_Delete(c->cur); c->cur = NULL; }
}
static void AfCtxLoad(AfCtx* c, const char* user) {
    memset(c, 0, sizeof(*c));
    c->cur = NULL;
    {
        char* js = AfS1("SELECT value_json FROM assist_context WHERE k='current'", "current");
        if (js && js[0]) c->cur = cJSON_Parse(js);
        free(js);
    }
    if (c->cur && !cJSON_IsObject(c->cur)) { cJSON_Delete(c->cur); c->cur = NULL; }
    if (!c->cur) c->cur = cJSON_CreateObject();
    AfCopy(c->case_id, sizeof(c->case_id), AfJStr(c->cur, "case_id"));
    AfCopy(c->case_title, sizeof(c->case_title), AfJStr(c->cur, "case_title"));
    AfCopy(c->case_no, sizeof(c->case_no), AfJStr(c->cur, "case_no"));
    AfCopy(c->page, sizeof(c->page), AfJStr(c->cur, "page"));
    AfCopy(c->object_type, sizeof(c->object_type), AfJStr(c->cur, "object_type"));
    AfCopy(c->object_id, sizeof(c->object_id), AfJStr(c->cur, "object_id"));
    AfCopy(c->object_label, sizeof(c->object_label), AfJStr(c->cur, "object_label"));
    AfCopy(c->last_plan_id, sizeof(c->last_plan_id), AfJStr(c->cur, "last_plan_id"));
    AfCopy(c->last_job_id, sizeof(c->last_job_id), AfJStr(c->cur, "last_job_id"));
    AfCopy(c->session_id, sizeof(c->session_id), AfJStr(c->cur, "session_id"));
    AfCopy(c->role, sizeof(c->role), AfJStr(c->cur, "role"));
    AfCopy(c->clarify, sizeof(c->clarify), AfJStr(c->cur, "clarify"));
    if (!c->role[0]) AfCopy(c->role, sizeof(c->role), "admin");
    AfCopy(c->user, sizeof(c->user), (user && user[0]) ? user : "admin");
    AfCopy(c->source, sizeof(c->source), "text");
}
static void AfCtxSetStr(cJSON* o, const char* k, const char* v) {
    if (!o) return;
    cJSON_DeleteItemFromObjectCaseSensitive(o, k);
    cJSON_AddStringToObject(o, k, v ? v : "");
}
static void AfCtxSave(AfCtx* c) {
    char at[32];
    char* js;
    if (!c) return;
    NowStr(at, sizeof(at));
    if (!c->cur) c->cur = cJSON_CreateObject();
    AfCtxSetStr(c->cur, "case_id", c->case_id);
    AfCtxSetStr(c->cur, "case_title", c->case_title);
    AfCtxSetStr(c->cur, "case_no", c->case_no);
    AfCtxSetStr(c->cur, "page", c->page);
    AfCtxSetStr(c->cur, "object_type", c->object_type);
    AfCtxSetStr(c->cur, "object_id", c->object_id);
    AfCtxSetStr(c->cur, "object_label", c->object_label);
    AfCtxSetStr(c->cur, "last_plan_id", c->last_plan_id);
    AfCtxSetStr(c->cur, "last_job_id", c->last_job_id);
    AfCtxSetStr(c->cur, "session_id", c->session_id);
    AfCtxSetStr(c->cur, "role", c->role);
    AfCtxSetStr(c->cur, "clarify", c->clarify);
    AfCtxSetStr(c->cur, "updated_at", at);
    js = AfPrint(c->cur);
    if (!js) return;
    {
        const char* ps[3] = { "current", js, at };
        DbRun("INSERT INTO assist_context(k,value_json,updated_at) VALUES(?,?,?) "
              "ON CONFLICT(k) DO UPDATE SET value_json=excluded.value_json, updated_at=excluded.updated_at", ps, 3);
    }
    free(js);
}
static void AfCtxFillCase(AfCtx* c) {
    char* t, *no;
    if (!c || !c->case_id[0]) return;
    t = AfS1("SELECT COALESCE(title,'') FROM cases WHERE id=?", c->case_id);
    no = AfS1("SELECT COALESCE(case_no,'') FROM cases WHERE id=?", c->case_id);
    if (t) { AfCopy(c->case_title, sizeof(c->case_title), t); free(t); }
    if (no) { AfCopy(c->case_no, sizeof(c->case_no), no); free(no); }
}
static int AfSessionExists(const char* sid) {
    return sid && sid[0] && AfI1("SELECT COUNT(*) FROM assist_sessions WHERE id=?", sid) > 0;
}
static void AfEnsureSession(AfCtx* c, const char* source, const char* first_text, const char* actor) {
    char at[32], title[120];
    NowStr(at, sizeof(at));
    if (!c->session_id[0] || !AfSessionExists(c->session_id)) {
        char nid[64];
        NewId("asess", nid, sizeof(nid));
        AfCopy(c->session_id, sizeof(c->session_id), nid);
        AfClip(title, sizeof(title), first_text && first_text[0] ? first_text : "新会话", 80);
        {
            const char* ps[11] = { c->session_id, title, c->case_id, source ? source : "text", at, at,
                                   "", "", "{}", "0", actor ? actor : "admin" };
            DbRun("INSERT INTO assist_sessions(id,title,case_id,source,created_at,updated_at,last_intent,last_plan_id,context_json,turn_count,actor) "
                  "VALUES(?,?,?,?,?,?,?,?,?,?,?)", ps, 11);
        }
    } else {
        if (c->case_id[0]) {
            const char* p2[2] = { c->case_id, c->session_id };
            DbRun("UPDATE assist_sessions SET case_id=? WHERE id=?", p2, 2);
        }
        {
            const char* p3[2] = { at, c->session_id };
            DbRun("UPDATE assist_sessions SET updated_at=? WHERE id=?", p3, 2);
        }
    }
}
static void AfSessionTouch(AfCtx* c, const char* intent, const char* plan_id) {
    char at[32];
    NowStr(at, sizeof(at));
    if (!c->session_id[0]) return;
    {
        const char* p[3] = { intent ? intent : "", plan_id ? plan_id : "", c->session_id };
        DbRun("UPDATE assist_sessions SET last_intent=?, last_plan_id=?, updated_at=datetime('now','localtime'), turn_count=COALESCE(turn_count,0)+1 WHERE id=?", p, 3);
    }
    if (c->case_id[0]) {
        const char* p2[2] = { c->case_id, c->session_id };
        DbRun("UPDATE assist_sessions SET case_id=? WHERE id=?", p2, 2);
    }
    (void)at;
}

/* 会话工作记忆：压缩摘要（关键事实 + 计划引用 id），避免长会话提示词膨胀且保留返回地址 */
static void AfSessionDigestUpdate(const char* session_id, const char* case_id, cJSON* plan, const char* event) {
    char* oldjs = NULL;
    cJSON* dig = NULL;
    cJSON* plans = NULL;
    cJSON* facts = NULL;
    char at[32];
    if (!session_id || !session_id[0] || !plan) return;
    NowStr(at, sizeof(at));
    oldjs = AfS1("SELECT COALESCE(context_json,'') FROM assist_sessions WHERE id=?", session_id);
    if (oldjs && oldjs[0] && strcmp(oldjs, "{}") != 0) dig = cJSON_Parse(oldjs);
    free(oldjs);
    if (!dig || !cJSON_IsObject(dig)) { if (dig) cJSON_Delete(dig); dig = cJSON_CreateObject(); }
    plans = cJSON_GetObjectItemCaseSensitive(dig, "plans");
    if (!plans || !cJSON_IsArray(plans)) {
        plans = cJSON_CreateArray();
        cJSON_DeleteItemFromObjectCaseSensitive(dig, "plans");
        cJSON_AddItemToObject(dig, "plans", plans);
    }
    facts = cJSON_GetObjectItemCaseSensitive(dig, "facts");
    if (!facts || !cJSON_IsArray(facts)) {
        facts = cJSON_CreateArray();
        cJSON_DeleteItemFromObjectCaseSensitive(dig, "facts");
        cJSON_AddItemToObject(dig, "facts", facts);
    }
    {
        cJSON* it = cJSON_CreateObject();
        cJSON* steps = AfStepsOf(plan);
        char sum[400] = "";
        int i, n = steps ? cJSON_GetArraySize(steps) : 0;
        for (i = 0; i < n; i++) {
            cJSON* s = cJSON_GetArrayItem(steps, i);
            if (!s) continue;
            if (!strcmp(AfJStr(s, "status"), "done")) {
                AfAppend(sum, sizeof(sum), "%s=%.90s; ", AfJStr(s, "tool"), AfJStr(s, "result_text"));
            } else if (strlen(sum) < 300) {
                AfAppend(sum, sizeof(sum), "%s:%s; ", AfJStr(s, "tool"), AfJStr(s, "status"));
            }
            if (strlen(sum) > 330) break;
        }
        cJSON_AddStringToObject(it, "plan_id", AfJStr(plan, "id"));
        cJSON_AddStringToObject(it, "intent", AfJStr(plan, "intent"));
        cJSON_AddStringToObject(it, "status", AfJStr(plan, "status"));
        cJSON_AddStringToObject(it, "raw", AfJStr(plan, "raw_text"));
        cJSON_AddStringToObject(it, "summary", sum);
        cJSON_AddStringToObject(it, "reply", AfJStr(plan, "reply"));
        cJSON_AddStringToObject(it, "event", event ? event : "turn");
        cJSON_AddStringToObject(it, "at", at);
        cJSON_AddItemToArray(plans, it);
        while (cJSON_GetArraySize(plans) > 8) cJSON_DeleteItemFromArray(plans, 0);
        {
            char fact[420];
            _snprintf(fact, sizeof(fact), "[%s] %s → %s（%s）%.120s", at, AfJStr(plan, "raw_text"),
                      AfJStr(plan, "intent"), AfJStr(plan, "status"), AfJStr(plan, "reply"));
            fact[sizeof(fact) - 1] = 0;
            AfSanitizeUtf8(fact);
            cJSON_AddItemToArray(facts, cJSON_CreateString(fact));
            while (cJSON_GetArraySize(facts) > 10) cJSON_DeleteItemFromArray(facts, 0);
        }
    }
    if (case_id && case_id[0]) cJSON_AddStringToObject(dig, "case_id", case_id);
    cJSON_AddStringToObject(dig, "case_title", AfJStr(plan, "case_title"));
    cJSON_AddStringToObject(dig, "last_plan_id", AfJStr(plan, "id"));
    cJSON_AddStringToObject(dig, "updated_at", at);
    {
        char* js = AfPrint(dig);
        if (js) {
            const char* ps[2] = { js, session_id };
            DbRun("UPDATE assist_sessions SET context_json=? WHERE id=?", ps, 2);
            free(js);
        }
    }
    cJSON_Delete(dig);
}

/* 精确解析案件（id / 案号 / 标题） */
static int AfResolveCaseArg(const char* in, char* out, int cap) {
    char* r = NULL;
    out[0] = 0;
    if (!in || !in[0]) return 0;
    r = AfS1("SELECT id FROM cases WHERE id=? LIMIT 1", in);
    if (!r || !r[0]) { free(r); r = AfS1("SELECT id FROM cases WHERE case_no=? ORDER BY created_at DESC LIMIT 1", in); }
    if (!r || !r[0]) {
        char like[400];
        free(r);
        _snprintf(like, sizeof(like), "%%%s%%", in);
        like[sizeof(like) - 1] = 0;
        {
            const char* ps[1] = { like };
            r = DbScalar("SELECT id FROM cases WHERE title LIKE ? ORDER BY created_at DESC LIMIT 1", ps, 1);
        }
    }
    if (r && r[0]) { AfCopy(out, cap, r); free(r); return 1; }
    free(r);
    return 0;
}
/* 从自然语言中解析提到的案件（标题前缀/案号/全名），匹配不到返回 0 */
static int AfResolveCaseFromText(const char* text, char* out, int cap) {
    sqlite3_stmt* st = NULL;
    int best = 0;
    char bestId[160] = "";
    if (!text || !text[0]) return 0;
    DbLock();
    if (g_db && S.prepare_v2(g_db, "SELECT id,COALESCE(case_no,''),COALESCE(title,'') FROM cases ORDER BY created_at DESC LIMIT 200", -1, &st, NULL) == SQLITE_OK) {
        while (S.step(st) == SQLITE_ROW) {
            const char* id = AfTxt(st, 0);
            const char* no = AfTxt(st, 1);
            const char* title = AfTxt(st, 2);
            int score = 0;
            if (no[0] && strstr(text, no)) score = 6;
            if (title[0] && strstr(text, title)) score = score > 6 ? score : 6;
            if (!score && title[0]) {
                char pre[64];
                int plen = 0;
                const char* p;
                AfUtf8Prefix(title, 2, pre, sizeof(pre));
                plen = (int)strlen(pre);
                /* 仅对至少2字的中文标题做前缀匹配，避免单字误命中 */
                if (plen >= 4 && strstr(text, pre)) score = 3;
                /* "威海案" 这类：标题前缀+案 */
                if (!score) {
                    char pre2[64];
                    AfUtf8Prefix(title, 2, pre2, sizeof(pre2));
                    if (strlen(pre2) >= 4) {
                        for (p = text; *p; ) {
                            if (!strncmp(p, pre2, strlen(pre2))) { score = 3; break; }
                            p++;
                        }
                    }
                }
            }
            if (score > best) {
                best = score;
                AfCopy(bestId, sizeof(bestId), id);
                if (best >= 6) break;
            }
        }
        S.finalize(st);
    }
    DbUnlock();
    if (best > 0 && bestId[0]) { AfCopy(out, cap, bestId); return 1; }
    return 0;
}
/* 默认案件：优先"有真实业务数据"的最近案件，其次最近案件 */
static int AfDefaultCase(char* out, int cap) {
    char* r = DbScalar(
        "SELECT c.id FROM cases c ORDER BY "
        "((SELECT COUNT(*) FROM evidence e WHERE e.case_id=c.id) + "
        " (SELECT COUNT(*) FROM documents d WHERE d.case_id=c.id) + "
        " (SELECT COUNT(*) FROM scene_annotations a WHERE a.case_id=c.id) + "
        " (SELECT COUNT(*) FROM ingested_files f WHERE f.case_id=c.id)) > 0 DESC, c.created_at DESC LIMIT 1",
        NULL, 0);
    if (r && r[0]) { AfCopy(out, cap, r); free(r); return 1; }
    free(r);
    r = DbScalar("SELECT id FROM cases ORDER BY created_at DESC LIMIT 1", NULL, 0);
    if (r && r[0]) { AfCopy(out, cap, r); free(r); return 1; }
    free(r);
    return 0;
}
/* 把前端上报的 ui_context（JSON 字符串）合并进上下文 */
static void AfApplyUiContext(AfCtx* c, const char* ui_ctx) {
    cJSON* u;
    if (!ui_ctx || !ui_ctx[0]) return;
    u = cJSON_Parse(ui_ctx);
    if (!u || !cJSON_IsObject(u)) { if (u) cJSON_Delete(u); return; }
    {
        const char* page = AfJStr(u, "page");
        const char* panel = AfJStr(u, "panel");
        const char* mod = AfJStr(u, "module");
        const char* cid = AfJStr(u, "case_id");
        const char* ctitle = AfJStr(u, "case_title");
        const char* otype = AfJStr(u, "object_type");
        const char* oid = AfJStr(u, "object_id");
        const char* olabel = AfJStr(u, "object_label");
        char resolved[160] = "";
        if (!page[0]) page = panel;
        if (!page[0]) page = mod;
        if (page[0]) AfCopy(c->page, sizeof(c->page), page);
        if (otype[0]) AfCopy(c->object_type, sizeof(c->object_type), otype);
        if (oid[0]) AfCopy(c->object_id, sizeof(c->object_id), oid);
        if (olabel[0]) AfCopy(c->object_label, sizeof(c->object_label), olabel);
        if (cid[0] && AfResolveCaseArg(cid, resolved, sizeof(resolved))) {
            AfCopy(c->case_id, sizeof(c->case_id), resolved);
            AfCtxFillCase(c);
        } else if (ctitle[0]) {
            if (AfResolveCaseArg(ctitle, resolved, sizeof(resolved))) {
                AfCopy(c->case_id, sizeof(c->case_id), resolved);
                AfCtxFillCase(c);
            }
        }
    }
    cJSON_Delete(u);
}

/* ================================================================== */
/* 工具目录                                                            */
/* ================================================================== */

typedef struct {
    const char* name;   /* 工具名 */
    const char* risk;   /* read / write / ui */
    int uses_case;
    const char* desc;   /* 给大模型看的中文说明（含参数） */
} AfTool;

static const AfTool g_tools[] = {
    { "case.summary", "read", 1, "总结案件：汇总真实进展、缺口/风险、下一步建议。args: {case_id?}" },
    { "case.list", "read", 0, "列出/搜索案件。args: {q?, limit?}" },
    { "evidence.list", "read", 1, "列出案件证据（编号/状态/是否缺哈希/类型）。args: {case_id?, limit?}" },
    { "document.list", "read", 1, "列出案件文书（标题/类型/状态/版本）。args: {case_id?, limit?}" },
    { "deadline.list", "read", 1, "列出案件未结期限（节点/到期/是否超期）。args: {case_id?, overdue_only?, limit?}" },
    { "property.list", "read", 1, "列出案件涉案财物。args: {case_id?, limit?}" },
    { "person.list", "read", 1, "列出案件涉案人员。args: {case_id?, limit?}" },
    { "annotation.list", "read", 1, "列出案件现场标注。args: {case_id?, limit?}" },
    { "todo.list", "read", 1, "列出案件待办任务。args: {case_id?, status?, limit?}" },
    { "timeline.list", "read", 1, "查看案件时间线（hash 链事件）。args: {case_id?, limit?}" },
    { "photo3d.list", "read", 1, "列出案件照片3D重建任务。args: {case_id?, limit?}" },
    { "photo3d.status", "read", 1, "查询照片3D重建任务状态/结果；job_id 为空时取该案最近任务。args: {case_id?, job_id?}" },
    { "world.list", "read", 1, "列出案件实景世界。args: {case_id?}" },
    { "open_page", "ui", 1, "打开前端模块页面并可高亮对象（不修改数据）。args: {page: cases|persons|evidence|documents|deadlines|properties|agents|meetings|audit|assistant|equip, case_id?, highlight_id?, highlight_label?, highlight_latest?:true}；page=equip 打开「警用装备智能中枢」（21 类警用装备管理/语义调度/蜂群任务/健康巡检，无需案件）" },
    { "todo.create", "write", 1, "新建案件待办（写操作，需确认）。args: {title(必填), case_id?, priority?(0-9), status?}" },
    { "todo.delete", "write", 1, "删除待办（写操作，需确认）。args: {id(必填), case_id?}" },
    { "deadline.create", "write", 1, "按法定规则登记强制措施期限（写操作，需确认）。args: {type(必填,如 传唤/拘传/刑事拘留/拘留/逮捕/取保候审/监视居住/行政拘留), case_id?, start_at?}" },
    { "document.draft", "write", 1, "按案件数据起草文书草稿（写操作，需确认）。args: {type(必填,如 立案决定书/受案登记表/传唤证/拘留证/起诉意见书/询问笔录/文书), case_id?}" },
    { "document.update", "write", 1, "修改文书标题/正文等（写操作，需确认；草稿/已退回才可改正文）。args: {id(必填), title?, content?, case_id?}" },
    { "annotation.create", "write", 1, "新增现场标注（写操作，需确认）。args: {kind(证物/痕迹/足迹/摄像头/照片/文书/其他或英文), label(必填), note?, x?, y?, z?, case_id?}" },
    { "timeline.add", "write", 1, "向案件时间线（哈希链）追加一条记录（写操作，需确认，不可撤销）。args: {detail(必填)或text, kind?, case_id?}" },
    { "photo3d.reconstruct", "write", 1, "把现场照片发起照片3D重建任务（写操作，需确认）。photos 为空时自动取该案件最新现场照片资产。args: {case_id?, photos?:[\"asset:<id>\"], mode?:local|remote, title?}" },
    { "photo3d.cancel", "write", 1, "取消正在运行的照片3D重建任务（写操作，需确认）。args: {job_id(必填)或case_id取最近}" },
    { "world.generate", "write", 1, "根据案件数据与照片生成本地3D实景世界（写操作，需确认，耗时较长）。args: {case_id?, title?, prompt?}" },
    { "run_agent", "read", 1, "运行蜂群业务 Agent 做分析（真实写入 agent_tasks/blackboard）。args: {agent(必填,中文名或code), case_id?, input?}" },
    { "search", "read", 0, "跨实体关键词搜索（案件/证据/文书/人员/财物/标注/待办），返回带来源表与记录 id 的命中结果。args: {q(必填), scope?(all|cases|evidence|documents|persons|properties|annotations|todos), case_id?, limit?}" },
    { "todo.update", "write", 1, "更新待办状态/标题/优先级（写操作，需确认，可撤销）。args: {id?或keyword?, status?(pending|doing|done|blocked，默认done), title?, priority?, case_id?}" },
    { "deadline.done", "write", 1, "把案件期限标记为已完成（写操作，需确认，可撤销）。args: {id?或type?, case_id?}" },
    { "kg.facts", "read", 1, "查询案件知识图谱事实（主体/谓词/客体/置信度/来源）。args: {status?, case_id?}" },
    { "audit.recent", "read", 0, "查看最近审计事件（谁在何时对哪个对象做了什么），用于可追溯说明。args: {limit?, actor?, case_only?}" },
    { "portrait.list", "read", 1, "列出案件已保存的模拟画像/现场还原图（嫌疑人/车辆/物证/现场还原；不含图片 base64）。args: {target_type?(suspect|vehicle|evidence|scene), limit?}" },
    { "portrait.get", "read", 1, "读取单张模拟画像详情（类型/名称/特征 JSON/备注/SHA-256/证据关联，不含图片 base64）。args: {id(必填)}" },
    { "portrait.ai_features", "read", 1, "按口述/描述抽取模拟画像结构化特征（不写库，仅调用已配置大模型）。args: {text(必填), target_type?(suspect|vehicle|evidence|scene)}" },
    { "portrait.ai_image", "write", 1, "生成 AI 写实模拟画像（写操作，需确认；需配置图像 Key 或本地写实引擎，未配置时如实失败）。args: {target_type?, name?, description?, features?}" },
    { "portrait.ai_refine", "write", 1, "以已保存拼图画像（id）为参考图做 AI 写实精修（写操作，需确认）。args: {id(已保存画像 id), target_type?, name?, description?, features?}" },
    { "portrait.scene_recon", "write", 1, "生成现场瞬间还原图（多人/多物/多车/环境；写操作，需确认）。args: {title?, description?, features?, entities?, sketch_id?}" },
    { "portrait.save", "write", 1, "保存/更新模拟画像或现场还原图到案件（按 id 更新可沿用已存图片；可同时存入证据链；写操作，需确认）。args: {id?(更新必填), target_type?, name(必填), features?, note?, ai_generated?, as_evidence?}" },
    { "portrait.delete", "write", 1, "删除一张已保存的模拟画像（写操作，需确认；已入证据链的证据记录不删除）。args: {id(必填)}" },
    { "portrait.config", "write", 1, "查看或更新模拟画像图像生成模型配置（model/base/edit_model；不得写入密钥）。args: {model?, base?, edit_model?}" }
};
#define AF_TOOL_COUNT ((int)(sizeof(g_tools) / sizeof(g_tools[0])))

static const AfTool* AfFindTool(const char* name) {
    int i;
    if (!name) return NULL;
    for (i = 0; i < AF_TOOL_COUNT; i++)
        if (!strcmp(g_tools[i].name, name)) return &g_tools[i];
    return NULL;
}
static const char* AfRiskOf(const char* tool) {
    const AfTool* t = AfFindTool(tool);
    return t ? t->risk : "write";
}
static void AfToolDocs(char* out, int cap) {
    int i;
    out[0] = 0;
    for (i = 0; i < AF_TOOL_COUNT; i++) {
        AfAppend(out, cap, "- %s [%s]：%s\n", g_tools[i].name, g_tools[i].risk, g_tools[i].desc);
    }
}

/* ================================================================== */
/* 案件真实数据快照（供计划上下文与总结）                              */
/* ================================================================== */

static int AfCountPhotos(const char* cid) {
    return AfI1("SELECT COUNT(*) FROM scene_world_assets WHERE case_id=? AND COALESCE(mime,'') LIKE 'image/%' "
                "AND COALESCE(name,'') NOT LIKE 'roomtex%' AND COALESCE(name,'') NOT LIKE 'roommodel%' "
                "AND COALESCE(name,'') NOT LIKE 'tex_%'", cid);
}
static int AfLatestP3(const char* cid, char* id, int idcap, char* status, int scap,
                      char* stage, int stgcap, double* prog, char* msg, int mcap, char* title, int tcap) {
    sqlite3_stmt* st = NULL;
    int found = 0;
    if (id && idcap) id[0] = 0;
    if (status && scap) status[0] = 0;
    if (stage && stgcap) stage[0] = 0;
    if (prog) *prog = 0;
    if (msg && mcap) msg[0] = 0;
    if (title && tcap) title[0] = 0;
    DbLock();
    if (g_db && cid && cid[0] &&
        S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(status,''),COALESCE(stage,''),COALESCE(progress,0),"
                           "COALESCE(message,''),COALESCE(title,'') FROM photo3d_jobs WHERE case_id=? "
                           "ORDER BY created_at DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            found = 1;
            if (id) AfCopy(id, idcap, AfTxt(st, 0));
            if (status) AfCopy(status, scap, AfTxt(st, 1));
            if (stage) AfCopy(stage, stgcap, AfTxt(st, 2));
            if (prog) *prog = (double)S.column_int(st, 3) / 100.0;
            /* progress 为 REAL 列，直接按文本转浮点更稳妥 */
            if (prog) *prog = atof(AfTxt(st, 3));
            if (msg) AfCopy(msg, mcap, AfTxt(st, 4));
            if (title) AfCopy(title, tcap, AfTxt(st, 5));
        }
        S.finalize(st);
    }
    DbUnlock();
    return found;
}
static void AfBuildCaseSnapshot(const char* cid, char* out, int cap) {
    int ev_total, ev_nohash, ev_unapp, doc_total, doc_draft, doc_review, doc_sealed;
    int dl_open, dl_over, dl_soon, persons, props, anns, todos_open, ingested, photos, models, worlds;
    char* sum;
    char p3id[64] = "", p3st[32] = "", p3stage[48] = "", p3msg[300] = "", p3title[200] = "";
    double p3prog = 0;
    char* title;
    char* no;
    char* status;
    const char* ps[1];
    if (!cid || !cid[0]) { AfCopy(out, cap, "（未选择案件）"); return; }
    ps[0] = cid;
    ev_total = DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=?", ps, 1);
    ev_nohash = DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=? AND (hash IS NULL OR hash='')", ps, 1);
    ev_unapp = DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=? AND COALESCE(status,'') NOT IN ('TESTED','NOTIFIED','TRANSFERRED','ARCHIVED')", ps, 1);
    doc_total = DbInt("SELECT COUNT(*) FROM documents WHERE case_id=?", ps, 1);
    doc_draft = DbInt("SELECT COUNT(*) FROM documents WHERE case_id=? AND status='DRAFT'", ps, 1);
    doc_review = DbInt("SELECT COUNT(*) FROM documents WHERE case_id=? AND status='REVIEW'", ps, 1);
    doc_sealed = DbInt("SELECT COUNT(*) FROM documents WHERE case_id=? AND status IN ('SEALED','SERVED','ARCHIVED')", ps, 1);
    dl_open = DbInt("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE'", ps, 1);
    dl_over = DbInt("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE' AND due_at < datetime('now','localtime')", ps, 1);
    dl_soon = DbInt("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE' AND due_at >= datetime('now','localtime') AND due_at < datetime('now','localtime','+72 hours')", ps, 1);
    persons = DbInt("SELECT COUNT(*) FROM case_persons WHERE case_id=?", ps, 1);
    props = DbInt("SELECT COUNT(*) FROM properties WHERE case_id=?", ps, 1);
    anns = DbInt("SELECT COUNT(*) FROM scene_annotations WHERE case_id=?", ps, 1);
    todos_open = DbInt("SELECT COUNT(*) FROM agent_todos WHERE case_id=? AND status IN ('pending','doing','blocked')", ps, 1);
    ingested = DbInt("SELECT COUNT(*) FROM ingested_files WHERE case_id=?", ps, 1);
    photos = AfCountPhotos(cid);
    models = DbInt("SELECT COUNT(*) FROM scene_models WHERE case_id=?", ps, 1);
    worlds = DbInt("SELECT COUNT(*) FROM scene_worlds WHERE case_id=?", ps, 1);
    sum = AfS1("SELECT COALESCE(SUM(CAST(value AS REAL)),0) FROM properties WHERE case_id=?", cid);
    title = AfS1("SELECT COALESCE(title,'') FROM cases WHERE id=?", cid);
    no = AfS1("SELECT COALESCE(case_no,'') FROM cases WHERE id=?", cid);
    status = AfS1("SELECT COALESCE(status,'') FROM cases WHERE id=?", cid);
    AfLatestP3(cid, p3id, sizeof(p3id), p3st, sizeof(p3st), p3stage, sizeof(p3stage), &p3prog, p3msg, sizeof(p3msg), p3title, sizeof(p3title));
    out[0] = 0;
    AfAppend(out, cap, "案件：%s %s（%s，ID:%s）\n", no ? no : "", title ? title : "", status ? status : "", cid);
    AfAppend(out, cap, "证据 %d 项（缺哈希 %d，未鉴定/未完结 %d）；文书 %d 份（草稿 %d，审核中 %d，已签章/送达/归档 %d）；"
             "未结期限 %d（超期 %d，72小时内到期 %d）；人员 %d；财物 %d 件（价值 %s 元）；现场标注 %d；待办未完成 %d；"
             "入库文件 %d；现场照片 %d 张；3D模型 %d 个；实景世界 %d 个。\n",
             ev_total, ev_nohash, ev_unapp, doc_total, doc_draft, doc_review, doc_sealed,
             dl_open, dl_over, dl_soon, persons, props, sum ? sum : "0", anns, todos_open,
             ingested, photos, models, worlds);
    if (p3id[0]) {
        AfAppend(out, cap, "最近照片3D重建任务：%s（%s）状态 %s，阶段 %s，进度 %.0f%%，说明：%.120s\n",
                 p3id, p3title, p3st, p3stage, p3prog <= 1.0 ? p3prog * 100.0 : p3prog, p3msg);
    } else {
        AfAppend(out, cap, "最近照片3D重建任务：无\n");
    }
    /* 本案模拟画像/现场还原图摘要（不含 png_b64；表未建时 prepare 失败静默跳过） */
    {
        sqlite3_stmt* pst = NULL;
        int pcnt = 0, pscene = 0;
        char pline[360]; int plen = 0;
        pline[0] = 0;
        DbLock();
        if (g_db && S.prepare_v2(g_db, "SELECT COUNT(*), SUM(CASE WHEN COALESCE(target_type,'')='scene' THEN 1 ELSE 0 END) "
                                       "FROM portrait_sketches WHERE case_id=?", -1, &pst, NULL) == SQLITE_OK) {
            S.bind_text(pst, 1, cid, -1, SQLITE_TRANSIENT);
            if (S.step(pst) == SQLITE_ROW) { pcnt = S.column_int(pst, 0); pscene = S.column_int(pst, 1); }
            S.finalize(pst);
            pst = NULL;
        }
        if (pcnt > 0 && S.prepare_v2(g_db, "SELECT id,COALESCE(target_type,''),COALESCE(name,''),COALESCE(note,''),"
                                             "COALESCE(substr(features,1,120),'') FROM portrait_sketches WHERE case_id=? "
                                             "ORDER BY COALESCE(updated_at,created_at,'') DESC, rowid DESC LIMIT 6", -1, &pst, NULL) == SQLITE_OK) {
            S.bind_text(pst, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(pst) == SQLITE_ROW) {
                if (plen > 0 && plen < (int)sizeof(pline) - 4) { pline[plen++] = ';'; pline[plen++] = ' '; pline[plen] = 0; }
                AfAppend(pline + plen, (int)sizeof(pline) - plen, "%s[%s]%s%s%.60s%s%.80s", AfTxt(pst, 0), AfTxt(pst, 1), AfTxt(pst, 2),
                         AfTxt(pst, 4)[0] ? " 特征:" : "", AfTxt(pst, 4), AfTxt(pst, 3)[0] ? " 备注:" : "", AfTxt(pst, 3));
                plen = (int)strlen(pline);
            }
            S.finalize(pst);
        }
        DbUnlock();
        if (pcnt > 0) {
            AfAppend(out, cap, "模拟画像/还原图 %d 张（其中现场还原 %d 张）：%.320s\n", pcnt, pscene, pline);
        } else {
            AfAppend(out, cap, "模拟画像/还原图：无\n");
        }
    }
    free(sum); free(title); free(no); free(status);
}

/* ================================================================== */
/* 计划持久化                                                          */
/* ================================================================== */

static void AfSavePlan(cJSON* plan);
static cJSON* AfLoadPlan(const char* plan_id);

static void AfSavePlan(cJSON* plan) {
    char at[32];
    char rb[16];
    char* pj;
    cJSON* steps;
    cJSON* stItem;
    const char* ps[20];
    int i, n;
    if (!plan) return;
    NowStr(at, sizeof(at));
    if (!AfJStr(plan, "updated_at")[0]) AfCtxSetStr(plan, "updated_at", at);
    else AfCtxSetStr(plan, "updated_at", at);
    pj = AfPrint(plan);
    if (!pj) return;
    ps[0] = AfJStr(plan, "id");
    ps[1] = AfJStr(plan, "session_id");
    ps[2] = AfJStr(plan, "case_id");
    ps[3] = AfJStr(plan, "source");
    ps[4] = AfJStr(plan, "raw_text");
    ps[5] = AfJStr(plan, "transcript");
    ps[6] = AfJStr(plan, "intent");
    ps[7] = AfJStr(plan, "status");
    ps[8] = AfJStr(plan, "mode");
    ps[9] = AfJStr(plan, "role");
    ps[10] = AfJStr(plan, "reply");
    ps[11] = AfJStr(plan, "undo_state");
    ps[12] = AfJStr(plan, "confirmed_by");
    ps[13] = AfJStr(plan, "confirmed_at");
    {
        _snprintf(rb, sizeof(rb), "%d", AfJNum(plan, "retry_count", 0));
        rb[sizeof(rb) - 1] = 0;
        ps[14] = rb;
    }
    ps[15] = AfJStr(plan, "created_at");
    ps[16] = AfJStr(plan, "updated_at");
    ps[17] = AfJStr(plan, "finished_at");
    ps[18] = AfJStr(plan, "actor");
    ps[19] = pj;
    DbRun("INSERT INTO assist_plans(id,session_id,case_id,source,raw_text,transcript,intent,status,mode,role,reply,"
          "undo_state,confirmed_by,confirmed_at,retry_count,created_at,updated_at,finished_at,actor,plan_json) "
          "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?) "
          "ON CONFLICT(id) DO UPDATE SET status=excluded.status,reply=excluded.reply,undo_state=excluded.undo_state,"
          "confirmed_by=excluded.confirmed_by,confirmed_at=excluded.confirmed_at,retry_count=excluded.retry_count,"
          "updated_at=excluded.updated_at,finished_at=excluded.finished_at,plan_json=excluded.plan_json,"
          "intent=excluded.intent,case_id=excluded.case_id", ps, 20);
    free(pj);
    /* 重写步骤明细表 */
    {
        const char* dp[1] = { ps[0] };
        DbRun("DELETE FROM assist_steps WHERE plan_id=?", dp, 1);
    }
    steps = cJSON_GetObjectItemCaseSensitive(plan, "steps");
    n = (steps && cJSON_IsArray(steps)) ? cJSON_GetArraySize(steps) : 0;
    for (i = 0; i < n; i++) {
        cJSON* s = cJSON_GetArrayItem(steps, i);
        char* argsjs, *resjs, *undoDummy = NULL;
        cJSON* u;
        if (!s) continue;
        argsjs = AfPrint(cJSON_GetObjectItemCaseSensitive(s, "args"));
        resjs = AfPrint(cJSON_GetObjectItemCaseSensitive(s, "result"));
        u = cJSON_GetObjectItemCaseSensitive(s, "undo");
        undoDummy = u ? AfPrint(u) : NULL;
        {
            char idxb[16], undb[8];
            _snprintf(idxb, sizeof(idxb), "%d", AfJNum(s, "idx", i));
            _snprintf(undb, sizeof(undb), "%d", AfJNum(s, "undone", 0));
            {
                const char* sp[14] = { ps[0], idxb, AfJStr(s, "tool"), AfJStr(s, "title"), AfJStr(s, "risk"),
                    AfJStr(s, "status"), argsjs ? argsjs : "{}", resjs ? resjs : "{}",
                    AfJStr(s, "result_text"), undoDummy ? undoDummy : "", AfJStr(s, "error"), undb,
                    AfJStr(s, "started_at"), AfJStr(s, "finished_at") };
                DbRun("INSERT OR REPLACE INTO assist_steps(plan_id,idx,tool,title,risk,status,args_json,result_json,"
                      "result_text,undo_json,error,undone,started_at,finished_at) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?)", sp, 14);
            }
        }
        free(argsjs); free(resjs); free(undoDummy);
    }
    (void)stItem;
}
static cJSON* AfLoadPlan(const char* plan_id) {
    char* js;
    cJSON* p = NULL;
    if (!plan_id || !plan_id[0]) return NULL;
    js = AfS1("SELECT plan_json FROM assist_plans WHERE id=? LIMIT 1", plan_id);
    if (js && js[0]) p = cJSON_Parse(js);
    free(js);
    if (p && !cJSON_IsObject(p)) { cJSON_Delete(p); p = NULL; }
    return p;
}
static int AfPlanRecent(const char* plan_id, int minutes) {
    char sql[256];
    char mbuf[16];
    if (!plan_id || !plan_id[0]) return 0;
    _snprintf(mbuf, sizeof(mbuf), "-%d minutes", minutes);
    {
        char* v;
        _snprintf(sql, sizeof(sql), "SELECT (updated_at >= datetime('now','localtime','%s')) FROM assist_plans WHERE id=? LIMIT 1", mbuf);
        v = AfS1(sql, plan_id);
        if (v && v[0] == '1') { free(v); return 1; }
        free(v);
    }
    return 0;
}

/* 前向声明 */
static cJSON* AfStepsOf(cJSON* plan);
static int AfApplyStepUndo(cJSON* s, const char* actor, char* msg, int mcap);
static void AfComposeReply(cJSON* plan, AfCtx* ctx, int include_suggestions);
static cJSON* AfBuildSuggestions(const char* cid, const char* session_id, int record, int* http_ok);
static void AfUpdateCtxAfterPlan(AfCtx* ctx, cJSON* plan);
static int AfExecutePlan(cJSON* plan, AfCtx* ctx, int allow_writes);

/* ================================================================== */
/* 工具执行                                                            */
/* ================================================================== */

static void AfStepSetStatus(cJSON* step, const char* st) {
    if (!step) return;
    AfCtxSetStr(step, "status", st);
}
static void AfStepResult(cJSON* step, const char* text, cJSON* result) {
    if (!step) return;
    if (text) AfCtxSetStr(step, "result_text", text);
    if (result) {
        cJSON_DeleteItemFromObjectCaseSensitive(step, "result");
        cJSON_AddItemToObject(step, "result", result);
    }
}
static void AfStepUndo(cJSON* step, cJSON* undo) {
    if (!step) return;
    cJSON_DeleteItemFromObjectCaseSensitive(step, "undo");
    if (undo) cJSON_AddItemToObject(step, "undo", undo);
}

/* 追加案件时间线（哈希链，与 data_cmds/xz_deictic 同算法） */
static int AfAppendCaseEvent(const char* case_id, const char* actor, const char* kind, const char* detail, const char* at) {
    char* prev;
    char canon[2048], h[65];
    const char* ps[7];
    int ok;
    if (!case_id || !case_id[0] || !g_db) return 0;
    {
        const char* p0[1] = { case_id };
        prev = DbScalar("SELECT hash FROM case_events WHERE case_id=? ORDER BY seq DESC LIMIT 1", p0, 1);
    }
    if (!prev || !prev[0]) { free(prev); prev = _strdup("GENESIS"); }
    _snprintf(canon, sizeof(canon), "%s|%s|%s|%s|%s", prev, case_id, kind ? kind : "", detail ? detail : "", at ? at : "");
    canon[sizeof(canon) - 1] = 0;
    Sha256Hex(canon, h);
    ps[0] = case_id; ps[1] = (actor && actor[0]) ? actor : "admin";
    ps[2] = kind ? kind : ""; ps[3] = detail ? detail : ""; ps[4] = at ? at : ""; ps[5] = prev; ps[6] = h;
    ok = DbRun("INSERT INTO case_events(case_id,actor,kind,detail,at,prev_hash,hash) VALUES(?,?,?,?,?,?,?)", ps, 7);
    free(prev);
    return ok;
}

static const char* AfMapKind(const char* in, char* out, int cap) {
    static const char* pairs[][2] = {
        { "证物", "evidence" }, { "证据", "evidence" }, { "物证", "evidence" },
        { "足迹", "footprint" }, { "脚印", "footprint" },
        { "血迹", "trace" }, { "痕迹", "trace" }, { "指印", "trace" }, { "指纹", "trace" },
        { "监控", "camera" }, { "摄像头", "camera" },
        { "照片", "photo" }, { "文书", "document" }, { "现金", "money" }, { "钱", "money" },
        { "重建", "reconstruction" }, { "其他", "other" }
    };
    int i;
    if (!in || !in[0]) { AfCopy(out, cap, "other"); return out; }
    for (i = 0; i < (int)(sizeof(pairs) / sizeof(pairs[0])); i++) {
        if (strstr(in, pairs[i][0])) { AfCopy(out, cap, pairs[i][1]); return out; }
    }
    {
        char low[32];
        AfLowerAscii(in, low, sizeof(low));
        if (!strcmp(low, "evidence") || !strcmp(low, "footprint") || !strcmp(low, "trace") ||
            !strcmp(low, "camera") || !strcmp(low, "photo") || !strcmp(low, "document") ||
            !strcmp(low, "money") || !strcmp(low, "reconstruction") || !strcmp(low, "other") ||
            !strcmp(low, "tool") || !strcmp(low, "weapon") || !strcmp(low, "body") || !strcmp(low, "vehicle")) {
            AfCopy(out, cap, low);
            return out;
        }
    }
    AfCopy(out, cap, "other");
    return out;
}
static const char* AfKindZh(const char* k) {
    if (!strcmp(k, "evidence")) return "证物";
    if (!strcmp(k, "footprint")) return "足迹";
    if (!strcmp(k, "trace")) return "痕迹";
    if (!strcmp(k, "camera")) return "摄像头";
    if (!strcmp(k, "photo")) return "照片";
    if (!strcmp(k, "document")) return "文书";
    if (!strcmp(k, "money")) return "现金";
    if (!strcmp(k, "reconstruction")) return "重建";
    return "其他";
}
static const char* AfPageCanon(const char* p, const char** labelOut) {
    static const char* labels[] = { "案件", "人员", "证据", "文书", "期限", "财物", "编排", "会议", "审计", "助手", "警用装备" };
    static const char* keys[] = { "cases", "persons", "evidence", "documents", "deadlines", "properties", "agents", "meetings", "audit", "assistant", "equip" };
    int i;
    if (p) {
        if (strstr(p, "装备") || !strcmp(p, "equip") || !strcmp(p, "equipment") || strstr(p, "设备") || strstr(p, "无人机") || strstr(p, "布控球")) { if (labelOut) *labelOut = "警用装备"; return "equip"; }
        for (i = 0; i < 10; i++) {
            if (!strcmp(p, keys[i]) || strstr(p, labels[i])) { if (labelOut) *labelOut = labels[i]; return keys[i]; }
        }
    }
    if (labelOut) *labelOut = "案件";
    return "cases";
}

/* 搜索结果追加（供 search 工具复用，带来源表与记录 id 以便核对） */
static void AfSearchPush(cJSON* arr, char* text, int tcap, int* n, int limit,
                         const char* type, const char* id, const char* title, const char* extra,
                         const char* status, const char* case_id, const char* source) {
    cJSON* o;
    char snip[220];
    if (*n >= limit) return;
    AfClip(snip, sizeof(snip), extra ? extra : "", 160);
    o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "type", type ? type : "");
    cJSON_AddStringToObject(o, "id", id ? id : "");
    cJSON_AddStringToObject(o, "title", title ? title : "");
    cJSON_AddStringToObject(o, "snippet", snip);
    cJSON_AddStringToObject(o, "status", status ? status : "");
    cJSON_AddStringToObject(o, "case_id", case_id ? case_id : "");
    cJSON_AddStringToObject(o, "source", source ? source : "");
    cJSON_AddItemToArray(arr, o);
    AfAppend(text, tcap, "%s[%s] %s（%s）%s%s 来源=%s:%s", *n ? "\n" : "", type ? type : "", title ? title : "",
             status ? status : "-", snip[0] ? " · " : "", snip, source ? source : "", id ? id : "");
    (*n)++;
}

/* 执行单个工具；返回 1 成功/0 失败；result 通过 *out_result 输出（owned） */
static int AfExecTool(const char* tool, cJSON* args, const char* def_case, const char* actor,
                      cJSON** out_result, char* text, int tcap, cJSON** out_undo, char* err, int ecap) {
    char cid[160] = "";
    const char* a_case;
    if (out_result) *out_result = NULL;
    if (out_undo) *out_undo = NULL;
    if (text && tcap) text[0] = 0;
    if (err && ecap) err[0] = 0;
    if (!tool || !args) { AfCopy(err, ecap, "缺少工具或参数"); return 0; }
    a_case = AfJStr(args, "case_id");
    if (a_case[0]) {
        if (!AfResolveCaseArg(a_case, cid, sizeof(cid))) {
            if (def_case && AfResolveCaseArg(def_case, cid, sizeof(cid))) { /* 回退默认案件 */ }
            else { AfCopy(err, ecap, "案件不存在"); return 0; }
        }
    } else if (def_case && def_case[0]) {
        AfResolveCaseArg(def_case, cid, sizeof(cid));
    }

    if (!strcmp(tool, "case.list")) {
        const char* q = AfJStr(args, "q");
        int limit = AfJNum(args, "limit", 10);
        char like[300]; sqlite3_stmt* st = NULL; int n = 0;
        cJSON* res = cJSON_CreateObject(); cJSON* arr = cJSON_CreateArray();
        if (limit < 1) limit = 1; if (limit > 30) limit = 30;
        _snprintf(like, sizeof(like), "%%%s%%", q); like[sizeof(like) - 1] = 0;
        DbLock();
        if (g_db && S.prepare_v2(g_db, "SELECT id,COALESCE(case_no,''),COALESCE(title,''),COALESCE(status,''),COALESCE(type,'') FROM cases "
                                   "WHERE (?='' OR title LIKE ? OR case_no LIKE ?) ORDER BY created_at DESC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, q, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, like, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 3, like, -1, SQLITE_TRANSIENT);
            S.bind_int64(st, 4, limit);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                cJSON_AddStringToObject(o, "id", AfTxt(st, 0));
                cJSON_AddStringToObject(o, "case_no", AfTxt(st, 1));
                cJSON_AddStringToObject(o, "title", AfTxt(st, 2));
                cJSON_AddStringToObject(o, "status", AfTxt(st, 3));
                cJSON_AddStringToObject(o, "type", AfTxt(st, 4));
                cJSON_AddItemToArray(arr, o);
                AfAppend(text, tcap, "%s%s %s（%s）", n ? "\n" : "", AfTxt(st, 1), AfTxt(st, 2), AfTxt(st, 3));
                n++;
            }
            S.finalize(st);
        }
        DbUnlock();
        if (!n) AfAppend(text, tcap, "没有找到匹配的案件");
        cJSON_AddBoolToObject(res, "ok", 1);
        cJSON_AddNumberToObject(res, "count", n);
        cJSON_AddItemToObject(res, "items", arr);
        if (out_result) *out_result = res; else cJSON_Delete(res);
        return 1;
    }
    if (!strcmp(tool, "case.summary")) {
        int ev_total, ev_nohash, ev_unapp, doc_total, doc_draft, doc_review, doc_sealed;
        int dl_open, dl_over, dl_soon, persons, props, anns, todos_open, photos, models, worlds;
        char* sum; char* title; char* no; char* status;
        char p3id[64] = "", p3st[32] = "", p3stage[48] = "", p3msg[300] = "", p3title[200] = "";
        double p3prog = 0;
        const char* ps[1]; cJSON* res; cJSON* missing; cJSON* next; char mtext[512] = "";
        if (!cid[0]) { AfCopy(err, ecap, "缺少 case_id 且没有可用案件"); return 0; }
        ps[0] = cid;
        ev_total = DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=?", ps, 1);
        ev_nohash = DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=? AND (hash IS NULL OR hash='')", ps, 1);
        ev_unapp = DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=? AND COALESCE(status,'') NOT IN ('TESTED','NOTIFIED','TRANSFERRED','ARCHIVED')", ps, 1);
        doc_total = DbInt("SELECT COUNT(*) FROM documents WHERE case_id=?", ps, 1);
        doc_draft = DbInt("SELECT COUNT(*) FROM documents WHERE case_id=? AND status='DRAFT'", ps, 1);
        doc_review = DbInt("SELECT COUNT(*) FROM documents WHERE case_id=? AND status='REVIEW'", ps, 1);
        doc_sealed = DbInt("SELECT COUNT(*) FROM documents WHERE case_id=? AND status IN ('SEALED','SERVED','ARCHIVED')", ps, 1);
        dl_open = DbInt("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE'", ps, 1);
        dl_over = DbInt("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE' AND due_at < datetime('now','localtime')", ps, 1);
        dl_soon = DbInt("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE' AND due_at >= datetime('now','localtime') AND due_at < datetime('now','localtime','+72 hours')", ps, 1);
        persons = DbInt("SELECT COUNT(*) FROM case_persons WHERE case_id=?", ps, 1);
        props = DbInt("SELECT COUNT(*) FROM properties WHERE case_id=?", ps, 1);
        anns = DbInt("SELECT COUNT(*) FROM scene_annotations WHERE case_id=?", ps, 1);
        todos_open = DbInt("SELECT COUNT(*) FROM agent_todos WHERE case_id=? AND status IN ('pending','doing','blocked')", ps, 1);
        photos = AfCountPhotos(cid);
        models = DbInt("SELECT COUNT(*) FROM scene_models WHERE case_id=?", ps, 1);
        worlds = DbInt("SELECT COUNT(*) FROM scene_worlds WHERE case_id=?", ps, 1);
        sum = AfS1("SELECT COALESCE(SUM(CAST(value AS REAL)),0) FROM properties WHERE case_id=?", cid);
        title = AfS1("SELECT COALESCE(title,'') FROM cases WHERE id=?", cid);
        no = AfS1("SELECT COALESCE(case_no,'') FROM cases WHERE id=?", cid);
        status = AfS1("SELECT COALESCE(status,'') FROM cases WHERE id=?", cid);
        AfLatestP3(cid, p3id, sizeof(p3id), p3st, sizeof(p3st), p3stage, sizeof(p3stage), &p3prog, p3msg, sizeof(p3msg), p3title, sizeof(p3title));
        res = cJSON_CreateObject(); missing = cJSON_CreateArray(); next = cJSON_CreateArray();
        cJSON_AddBoolToObject(res, "ok", 1);
        cJSON_AddStringToObject(res, "case_id", cid);
        cJSON_AddStringToObject(res, "case_no", no ? no : "");
        cJSON_AddStringToObject(res, "case_title", title ? title : "");
        cJSON_AddStringToObject(res, "case_status", status ? status : "");
        cJSON_AddNumberToObject(res, "evidence", ev_total);
        cJSON_AddNumberToObject(res, "evidence_missing_hash", ev_nohash);
        cJSON_AddNumberToObject(res, "evidence_unappraised", ev_unapp);
        cJSON_AddNumberToObject(res, "documents", doc_total);
        cJSON_AddNumberToObject(res, "documents_draft", doc_draft);
        cJSON_AddNumberToObject(res, "documents_review", doc_review);
        cJSON_AddNumberToObject(res, "documents_sealed", doc_sealed);
        cJSON_AddNumberToObject(res, "deadlines_open", dl_open);
        cJSON_AddNumberToObject(res, "deadlines_overdue", dl_over);
        cJSON_AddNumberToObject(res, "deadlines_soon", dl_soon);
        cJSON_AddNumberToObject(res, "persons", persons);
        cJSON_AddNumberToObject(res, "properties", props);
        cJSON_AddNumberToObject(res, "annotations", anns);
        cJSON_AddNumberToObject(res, "todos_open", todos_open);
        cJSON_AddNumberToObject(res, "photos", photos);
        cJSON_AddNumberToObject(res, "models", models);
        cJSON_AddNumberToObject(res, "worlds", worlds);
        {
            int portraits = DbInt("SELECT COUNT(*) FROM portrait_sketches WHERE case_id=?", ps, 1);
            int portrait_scene = DbInt("SELECT COUNT(*) FROM portrait_sketches WHERE case_id=? AND COALESCE(target_type,'')='scene'", ps, 1);
            if (portraits > 0) {
                cJSON_AddNumberToObject(res, "portraits", portraits);
                cJSON_AddNumberToObject(res, "portrait_scene", portrait_scene);
                AfAppend(text, tcap, "模拟画像/还原图 %d 张（现场还原 %d 张）；", portraits, portrait_scene);
                if (portrait_scene == 0)
                    cJSON_AddItemToArray(next, cJSON_CreateString("已有模拟画像，可生成现场还原图/开展言景核验/动态重演/推演沙盘"));
            }
        }
        if (p3id[0]) {
            cJSON_AddStringToObject(res, "photo3d_job", p3id);
            cJSON_AddStringToObject(res, "photo3d_status", p3st);
            cJSON_AddStringToObject(res, "photo3d_stage", p3stage);
            cJSON_AddNumberToObject(res, "photo3d_progress", p3prog);
            cJSON_AddStringToObject(res, "photo3d_message", p3msg);
        }
        /* 真实缺口判断 */
        if (ev_nohash > 0) {
            cJSON_AddItemToArray(missing, cJSON_CreateString("证据缺少哈希"));
            AfAppend(mtext, sizeof(mtext), "%d 项证据缺少哈希；", ev_nohash);
            cJSON_AddItemToArray(next, cJSON_CreateString("补齐证据哈希并核验保管链完整"));
        }
        if (ev_unapp > 0) {
            cJSON_AddItemToArray(missing, cJSON_CreateString("证据尚未鉴定/测试"));
            AfAppend(mtext, sizeof(mtext), "%d 项证据尚未鉴定或未完成流转；", ev_unapp);
            cJSON_AddItemToArray(next, cJSON_CreateString("推进证据送检鉴定并更新证据状态"));
        }
        if (dl_over > 0) {
            cJSON_AddItemToArray(missing, cJSON_CreateString("存在已超期期限"));
            AfAppend(mtext, sizeof(mtext), "%d 个期限已超期；", dl_over);
            cJSON_AddItemToArray(next, cJSON_CreateString("立即处理超期期限并评估是否办理延期"));
        } else if (dl_soon > 0) {
            cJSON_AddItemToArray(missing, cJSON_CreateString("存在即将到期期限"));
            AfAppend(mtext, sizeof(mtext), "%d 个期限将在72小时内到期；", dl_soon);
            cJSON_AddItemToArray(next, cJSON_CreateString("优先办结72小时内到期的期限节点"));
        }
        if (doc_draft > 0) {
            cJSON_AddItemToArray(missing, cJSON_CreateString("文书草稿未审核签章"));
            AfAppend(mtext, sizeof(mtext), "%d 份文书仍为草稿；", doc_draft);
            cJSON_AddItemToArray(next, cJSON_CreateString("审核文书草稿并按流程签章送达"));
        }
        if (doc_review > 0) {
            cJSON_AddItemToArray(missing, cJSON_CreateString("文书待审核"));
            AfAppend(mtext, sizeof(mtext), "%d 份文书处于审核中；", doc_review);
        }
        if (photos > 0 && (!p3st[0] || !strcmp(p3st, "failed") || !strcmp(p3st, "cancelled"))) {
            cJSON_AddItemToArray(missing, cJSON_CreateString("现场照片未成功完成3D重建"));
            AfAppend(mtext, sizeof(mtext), "现场有 %d 张照片尚未成功完成3D重建；", photos);
            cJSON_AddItemToArray(next, cJSON_CreateString("对现场照片发起照片3D重建（可说：把最新现场照片发起3D重建）"));
        } else if (photos > 0 && !strcmp(p3st, "running")) {
            AfAppend(mtext, sizeof(mtext), "照片3D重建任务 %s 正在运行（%s，进度 %.0f%%）；", p3id, p3stage, p3prog <= 1.0 ? p3prog * 100.0 : p3prog);
        }
        if (todos_open > 0) {
            AfAppend(mtext, sizeof(mtext), "%d 项待办未完成；", todos_open);
            cJSON_AddItemToArray(next, cJSON_CreateString("清理/推进未完成的待办任务"));
        }
        if (cJSON_GetArraySize(missing) == 0) cJSON_AddItemToArray(missing, cJSON_CreateString("未发现明显数据缺口"));
        cJSON_AddItemToObject(res, "missing", missing);
        cJSON_AddItemToObject(res, "next", next);
        AfAppend(text, tcap, "案件：%s %s（%s）\n", no ? no : "", title ? title : "", status ? status : "");
        AfAppend(text, tcap, "进展：证据 %d 项（缺哈希 %d，未完结 %d）；文书 %d 份（草稿 %d，审核 %d，已签章 %d）；期限未结 %d（超期 %d，72h内 %d）；人员 %d；财物 %d（%s 元）；标注 %d；待办未完成 %d；照片 %d 张；模型 %d 个；世界 %d 个。\n",
                 ev_total, ev_nohash, ev_unapp, doc_total, doc_draft, doc_review, doc_sealed,
                 dl_open, dl_over, dl_soon, persons, props, sum ? sum : "0", anns, todos_open, photos, models, worlds);
        if (mtext[0]) AfAppend(text, tcap, "缺口/风险：%s\n", mtext);
        if (cJSON_GetArraySize(next) > 0) {
            int i;
            AfAppend(text, tcap, "下一步建议：");
            for (i = 0; i < cJSON_GetArraySize(next); i++) {
                cJSON* s = cJSON_GetArrayItem(next, i);
                const char* sv = (s && cJSON_IsString(s)) ? s->valuestring : "";
                AfAppend(text, tcap, "%s%d) %s ", i ? "；" : "", i + 1, sv);
            }
        }
        free(sum); free(title); free(no); free(status);
        if (out_result) *out_result = res; else cJSON_Delete(res);
        return 1;
    }
    if (!strcmp(tool, "evidence.list") || !strcmp(tool, "document.list") || !strcmp(tool, "deadline.list") ||
        !strcmp(tool, "property.list") || !strcmp(tool, "person.list") || !strcmp(tool, "annotation.list") ||
        !strcmp(tool, "todo.list") || !strcmp(tool, "timeline.list") || !strcmp(tool, "photo3d.list") ||
        !strcmp(tool, "world.list")) {
        int limit = AfJNum(args, "limit", 15);
        sqlite3_stmt* st = NULL; int n = 0;
        cJSON* res = cJSON_CreateObject(); cJSON* arr = cJSON_CreateArray();
        if (!cid[0]) { cJSON_Delete(res); cJSON_Delete(arr); AfCopy(err, ecap, "缺少 case_id 且没有可用案件"); return 0; }
        if (limit < 1) limit = 1; if (limit > 60) limit = 60;
        cJSON_AddBoolToObject(res, "ok", 1);
        cJSON_AddStringToObject(res, "case_id", cid);
        DbLock();
        if (!strcmp(tool, "evidence.list")) {
            if (S.prepare_v2(g_db, "SELECT id,COALESCE(code,''),COALESCE(type,''),COALESCE(status,''),COALESCE(source,''),"
                                   "CASE WHEN hash IS NULL OR hash='' THEN 0 ELSE 1 END,COALESCE(description,'') FROM evidence "
                                   "WHERE case_id=? ORDER BY COALESCE(collected_at,'') DESC, rowid DESC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT); S.bind_int64(st, 2, limit);
                while (S.step(st) == SQLITE_ROW) {
                    cJSON* o = cJSON_CreateObject();
                    cJSON_AddStringToObject(o, "id", AfTxt(st, 0));
                    cJSON_AddStringToObject(o, "code", AfTxt(st, 1));
                    cJSON_AddStringToObject(o, "type", AfTxt(st, 2));
                    cJSON_AddStringToObject(o, "status", AfTxt(st, 3));
                    cJSON_AddStringToObject(o, "source", AfTxt(st, 4));
                    cJSON_AddBoolToObject(o, "has_hash", S.column_int(st, 5));
                    cJSON_AddStringToObject(o, "description", AfTxt(st, 6));
                    cJSON_AddItemToArray(arr, o);
                    AfAppend(text, tcap, "%s%s [%s] %s%s", n ? "\n" : "", AfTxt(st, 1), AfTxt(st, 3), AfTxt(st, 2),
                             S.column_int(st, 5) ? "" : "（缺哈希）");
                    n++;
                }
                S.finalize(st);
            }
        } else if (!strcmp(tool, "document.list")) {
            if (S.prepare_v2(g_db, "SELECT id,COALESCE(title,''),COALESCE(type,''),COALESCE(status,''),COALESCE(version,1),COALESCE(created_at,'') "
                                   "FROM documents WHERE case_id=? ORDER BY rowid DESC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT); S.bind_int64(st, 2, limit);
                while (S.step(st) == SQLITE_ROW) {
                    cJSON* o = cJSON_CreateObject();
                    cJSON_AddStringToObject(o, "id", AfTxt(st, 0));
                    cJSON_AddStringToObject(o, "title", AfTxt(st, 1));
                    cJSON_AddStringToObject(o, "type", AfTxt(st, 2));
                    cJSON_AddStringToObject(o, "status", AfTxt(st, 3));
                    cJSON_AddNumberToObject(o, "version", S.column_int(st, 4));
                    cJSON_AddStringToObject(o, "created_at", AfTxt(st, 5));
                    cJSON_AddItemToArray(arr, o);
                    AfAppend(text, tcap, "%s%s（%s，%s，v%d）", n ? "\n" : "", AfTxt(st, 1), AfTxt(st, 2), AfTxt(st, 3), S.column_int(st, 4));
                    n++;
                }
                S.finalize(st);
            }
        } else if (!strcmp(tool, "deadline.list")) {
            int overdue_only = AfJBool(args, "overdue_only", 0);
            if (S.prepare_v2(g_db, "SELECT id,COALESCE(node_type,''),COALESCE(due_at,''),COALESCE(status,''),"
                                   "CASE WHEN status<>'DONE' AND due_at < datetime('now','localtime') THEN 1 ELSE 0 END "
                                   "FROM deadlines WHERE case_id=? AND (?=0 OR (status<>'DONE' AND due_at < datetime('now','localtime'))) "
                                   "ORDER BY due_at LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                S.bind_int64(st, 2, overdue_only);
                S.bind_int64(st, 3, limit);
                while (S.step(st) == SQLITE_ROW) {
                    cJSON* o = cJSON_CreateObject();
                    cJSON_AddStringToObject(o, "id", AfTxt(st, 0));
                    cJSON_AddStringToObject(o, "node_type", AfTxt(st, 1));
                    cJSON_AddStringToObject(o, "due_at", AfTxt(st, 2));
                    cJSON_AddStringToObject(o, "status", AfTxt(st, 3));
                    cJSON_AddBoolToObject(o, "overdue", S.column_int(st, 4));
                    cJSON_AddItemToArray(arr, o);
                    AfAppend(text, tcap, "%s%s | %s | %s%s", n ? "\n" : "", AfTxt(st, 1), AfTxt(st, 3), AfTxt(st, 2),
                             S.column_int(st, 4) ? "（已超期）" : "");
                    n++;
                }
                S.finalize(st);
            }
        } else if (!strcmp(tool, "property.list")) {
            if (S.prepare_v2(g_db, "SELECT id,COALESCE(code,''),COALESCE(name,''),COALESCE(status,''),COALESCE(CAST(value AS TEXT),'') "
                                   "FROM properties WHERE case_id=? ORDER BY rowid DESC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT); S.bind_int64(st, 2, limit);
                while (S.step(st) == SQLITE_ROW) {
                    cJSON* o = cJSON_CreateObject();
                    cJSON_AddStringToObject(o, "id", AfTxt(st, 0));
                    cJSON_AddStringToObject(o, "code", AfTxt(st, 1));
                    cJSON_AddStringToObject(o, "name", AfTxt(st, 2));
                    cJSON_AddStringToObject(o, "status", AfTxt(st, 3));
                    cJSON_AddStringToObject(o, "value", AfTxt(st, 4));
                    cJSON_AddItemToArray(arr, o);
                    AfAppend(text, tcap, "%s%s %s（%s，%s 元）", n ? "\n" : "", AfTxt(st, 1), AfTxt(st, 2), AfTxt(st, 3), AfTxt(st, 4));
                    n++;
                }
                S.finalize(st);
            }
        } else if (!strcmp(tool, "person.list")) {
            if (S.prepare_v2(g_db, "SELECT COALESCE(p.id,''),COALESCE(p.name,''),COALESCE(cp.role,''),COALESCE(p.tags,'') "
                                   "FROM case_persons cp LEFT JOIN persons p ON p.id=cp.person_id WHERE cp.case_id=? LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT); S.bind_int64(st, 2, limit);
                while (S.step(st) == SQLITE_ROW) {
                    cJSON* o = cJSON_CreateObject();
                    cJSON_AddStringToObject(o, "id", AfTxt(st, 0));
                    cJSON_AddStringToObject(o, "name", AfTxt(st, 1));
                    cJSON_AddStringToObject(o, "role", AfTxt(st, 2));
                    cJSON_AddStringToObject(o, "tags", AfTxt(st, 3));
                    cJSON_AddItemToArray(arr, o);
                    AfAppend(text, tcap, "%s%s（%s）%s", n ? "\n" : "", AfTxt(st, 1), AfTxt(st, 2), AfTxt(st, 3));
                    n++;
                }
                S.finalize(st);
            }
        } else if (!strcmp(tool, "annotation.list")) {
            if (S.prepare_v2(g_db, "SELECT id,COALESCE(kind,''),COALESCE(label,''),COALESCE(note,''),COALESCE(observed_at,''),COALESCE(source,'') "
                                   "FROM scene_annotations WHERE case_id=? ORDER BY rowid DESC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT); S.bind_int64(st, 2, limit);
                while (S.step(st) == SQLITE_ROW) {
                    cJSON* o = cJSON_CreateObject();
                    cJSON_AddStringToObject(o, "id", AfTxt(st, 0));
                    cJSON_AddStringToObject(o, "kind", AfTxt(st, 1));
                    cJSON_AddStringToObject(o, "label", AfTxt(st, 2));
                    cJSON_AddStringToObject(o, "note", AfTxt(st, 3));
                    cJSON_AddStringToObject(o, "observed_at", AfTxt(st, 4));
                    cJSON_AddStringToObject(o, "source", AfTxt(st, 5));
                    cJSON_AddItemToArray(arr, o);
                    AfAppend(text, tcap, "%s%s（%s）%s", n ? "\n" : "", AfTxt(st, 2), AfTxt(st, 1), AfTxt(st, 3));
                    n++;
                }
                S.finalize(st);
            }
        } else if (!strcmp(tool, "todo.list")) {
            const char* stf = AfJStr(args, "status");
            if (S.prepare_v2(g_db, "SELECT id,COALESCE(title,''),COALESCE(status,''),COALESCE(priority,2),COALESCE(updated_at,'') "
                                   "FROM agent_todos WHERE case_id=? AND (?='' OR status=?) ORDER BY rowid DESC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                S.bind_text(st, 2, stf, -1, SQLITE_TRANSIENT);
                S.bind_text(st, 3, stf, -1, SQLITE_TRANSIENT);
                S.bind_int64(st, 4, limit);
                while (S.step(st) == SQLITE_ROW) {
                    cJSON* o = cJSON_CreateObject();
                    cJSON_AddStringToObject(o, "id", AfTxt(st, 0));
                    cJSON_AddStringToObject(o, "title", AfTxt(st, 1));
                    cJSON_AddStringToObject(o, "status", AfTxt(st, 2));
                    cJSON_AddNumberToObject(o, "priority", S.column_int(st, 3));
                    cJSON_AddStringToObject(o, "updated_at", AfTxt(st, 4));
                    cJSON_AddItemToArray(arr, o);
                    AfAppend(text, tcap, "%s[%s] %s", n ? "\n" : "", AfTxt(st, 2), AfTxt(st, 1));
                    n++;
                }
                S.finalize(st);
            }
        } else if (!strcmp(tool, "timeline.list")) {
            if (S.prepare_v2(g_db, "SELECT COALESCE(at,''),COALESCE(kind,''),COALESCE(detail,''),COALESCE(actor,'') "
                                   "FROM case_events WHERE case_id=? ORDER BY seq DESC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT); S.bind_int64(st, 2, limit);
                while (S.step(st) == SQLITE_ROW) {
                    cJSON* o = cJSON_CreateObject();
                    cJSON_AddStringToObject(o, "at", AfTxt(st, 0));
                    cJSON_AddStringToObject(o, "kind", AfTxt(st, 1));
                    cJSON_AddStringToObject(o, "detail", AfTxt(st, 2));
                    cJSON_AddStringToObject(o, "actor", AfTxt(st, 3));
                    cJSON_AddItemToArray(arr, o);
                    AfAppend(text, tcap, "%s%s %s：%.120s", n ? "\n" : "", AfTxt(st, 0), AfTxt(st, 1), AfTxt(st, 2));
                    n++;
                }
                S.finalize(st);
            }
        } else if (!strcmp(tool, "photo3d.list")) {
            if (S.prepare_v2(g_db, "SELECT id,COALESCE(title,''),COALESCE(status,''),COALESCE(stage,''),COALESCE(progress,0),COALESCE(message,'') "
                                   "FROM photo3d_jobs WHERE case_id=? ORDER BY created_at DESC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT); S.bind_int64(st, 2, limit);
                while (S.step(st) == SQLITE_ROW) {
                    cJSON* o = cJSON_CreateObject();
                    cJSON_AddStringToObject(o, "id", AfTxt(st, 0));
                    cJSON_AddStringToObject(o, "title", AfTxt(st, 1));
                    cJSON_AddStringToObject(o, "status", AfTxt(st, 2));
                    cJSON_AddStringToObject(o, "stage", AfTxt(st, 3));
                    cJSON_AddNumberToObject(o, "progress", atof(AfTxt(st, 4)));
                    cJSON_AddStringToObject(o, "message", AfTxt(st, 5));
                    cJSON_AddItemToArray(arr, o);
                    AfAppend(text, tcap, "%s%s %s（%s，%s，%.0f%%）", n ? "\n" : "", AfTxt(st, 0), AfTxt(st, 1), AfTxt(st, 2), AfTxt(st, 3), atof(AfTxt(st, 4)));
                    n++;
                }
                S.finalize(st);
            }
        } else if (!strcmp(tool, "world.list")) {
            if (S.prepare_v2(g_db, "SELECT id,COALESCE(title,''),COALESCE(source,''),COALESCE(updated_at,created_at) FROM scene_worlds "
                                   "WHERE case_id=? ORDER BY updated_at DESC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT); S.bind_int64(st, 2, limit);
                while (S.step(st) == SQLITE_ROW) {
                    cJSON* o = cJSON_CreateObject();
                    cJSON_AddStringToObject(o, "id", AfTxt(st, 0));
                    cJSON_AddStringToObject(o, "title", AfTxt(st, 1));
                    cJSON_AddStringToObject(o, "source", AfTxt(st, 2));
                    cJSON_AddStringToObject(o, "updated_at", AfTxt(st, 3));
                    cJSON_AddItemToArray(arr, o);
                    AfAppend(text, tcap, "%s%s（%s，%s）", n ? "\n" : "", AfTxt(st, 1), AfTxt(st, 0), AfTxt(st, 3));
                    n++;
                }
                S.finalize(st);
            }
        }
        DbUnlock();
        if (!n) AfAppend(text, tcap, "暂无相关记录");
        cJSON_AddNumberToObject(res, "count", n);
        cJSON_AddItemToObject(res, "items", arr);
        if (out_result) *out_result = res; else cJSON_Delete(res);
        return 1;
    }
    if (!strcmp(tool, "photo3d.status")) {
        char job_id[80];
        const char* jarg = AfJStr(args, "job_id");
        sqlite3_stmt* st = NULL; cJSON* res; char* rjs = NULL;
        AfCopy(job_id, sizeof(job_id), jarg);
        if (!job_id[0]) {
            char lid[64] = "";
            if (cid[0]) AfLatestP3(cid, lid, sizeof(lid), NULL, 0, NULL, 0, NULL, NULL, 0, NULL, 0);
            if (!lid[0]) { AfCopy(err, ecap, "该案件没有照片3D重建任务"); return 0; }
            AfCopy(job_id, sizeof(job_id), lid);
        }
        res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "ok", 1);
        cJSON_AddStringToObject(res, "job_id", job_id);
        DbLock();
        if (g_db && S.prepare_v2(g_db, "SELECT COALESCE(status,''),COALESCE(stage,''),COALESCE(progress,0),COALESCE(message,''),"
                                   "COALESCE(title,''),COALESCE(error,''),COALESCE(updated_at,''),COALESCE(result_json,'') "
                                   "FROM photo3d_jobs WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, job_id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                double prog = atof(AfTxt(st, 2));
                cJSON_AddStringToObject(res, "status", AfTxt(st, 0));
                cJSON_AddStringToObject(res, "stage", AfTxt(st, 1));
                cJSON_AddNumberToObject(res, "progress", prog);
                cJSON_AddStringToObject(res, "message", AfTxt(st, 3));
                cJSON_AddStringToObject(res, "title", AfTxt(st, 4));
                cJSON_AddStringToObject(res, "error", AfTxt(st, 5));
                cJSON_AddStringToObject(res, "updated_at", AfTxt(st, 6));
                rjs = _strdup(AfTxt(st, 7));
                AfAppend(text, tcap, "重建任务 %s（%s）：状态 %s，阶段 %s，进度 %.0f%%。\n说明：%.400s",
                         job_id, AfTxt(st, 4), AfTxt(st, 0), AfTxt(st, 1), prog, AfTxt(st, 3));
                if (AfTxt(st, 5)[0]) AfAppend(text, tcap, "\n错误：%.300s", AfTxt(st, 5));
                S.finalize(st);
                DbUnlock();
                if (rjs && rjs[0]) {
                    cJSON* rj = cJSON_Parse(rjs);
                    if (rj && cJSON_IsObject(rj)) {
                        const char* model = AfJStr(rj, "model_id");
                        cJSON* modelObj = cJSON_GetObjectItemCaseSensitive(rj, "model");
                        const char* mmid = (modelObj && cJSON_IsObject(modelObj)) ? AfJStr(modelObj, "id") : "";
                        if (model[0] || mmid[0]) {
                            cJSON_AddStringToObject(res, "model_id", model[0] ? model : mmid);
                            AfAppend(text, tcap, "\n产出模型：%s", model[0] ? model : mmid);
                        }
                        {
                            cJSON* okj = cJSON_GetObjectItemCaseSensitive(rj, "ok");
                            if (okj && cJSON_IsBool(okj)) cJSON_AddBoolToObject(res, "result_ok", cJSON_IsTrue(okj));
                        }
                        {
                            const char* msg = AfJStr(rj, "message");
                            if (msg[0]) { cJSON_AddStringToObject(res, "result_message", msg); AfAppend(text, tcap, "\n结果：%.200s", msg); }
                        }
                    }
                    if (rj) cJSON_Delete(rj);
                }
                free(rjs);
                if (out_result) *out_result = res; else cJSON_Delete(res);
                return 1;
            }
            S.finalize(st);
        }
        DbUnlock();
        free(rjs);
        cJSON_Delete(res);
        AfCopy(err, ecap, "重建任务不存在");
        return 0;
    }
    if (!strcmp(tool, "open_page")) {
        const char* label = NULL;
        const char* page = AfPageCanon(AfJStr(args, "page"), &label);
        cJSON* res = cJSON_CreateObject();
        char hid[96] = "", hlabel[200] = "";
        int hl_latest = AfJBool(args, "highlight_latest", 0);
        AfCopy(hid, sizeof(hid), AfJStr(args, "highlight_id"));
        AfCopy(hlabel, sizeof(hlabel), AfJStr(args, "highlight_label"));
        if (!hid[0] && hl_latest && cid[0]) {
            DbLock();
            {
                sqlite3_stmt* st = NULL;
                const char* sql = NULL;
                if (!strcmp(page, "evidence")) sql = "SELECT id,COALESCE(code,'') FROM evidence WHERE case_id=? ORDER BY COALESCE(collected_at,'') DESC, rowid DESC LIMIT 1";
                else if (!strcmp(page, "documents")) sql = "SELECT id,COALESCE(title,'') FROM documents WHERE case_id=? ORDER BY rowid DESC LIMIT 1";
                else if (!strcmp(page, "deadlines")) sql = "SELECT id,COALESCE(node_type,'') FROM deadlines WHERE case_id=? AND status<>'DONE' ORDER BY due_at LIMIT 1";
                else if (!strcmp(page, "properties")) sql = "SELECT id,COALESCE(name,'') FROM properties WHERE case_id=? ORDER BY rowid DESC LIMIT 1";
                else if (!strcmp(page, "persons")) sql = "SELECT COALESCE(p.id,''),COALESCE(p.name,'') FROM case_persons cp LEFT JOIN persons p ON p.id=cp.person_id WHERE cp.case_id=? ORDER BY cp.rowid DESC LIMIT 1";
                else if (!strcmp(page, "cases")) { AfCopy(hid, sizeof(hid), cid); AfCopy(hlabel, sizeof(hlabel), AfJStr(args, "case_title")); }
                if (sql && S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
                    S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                    if (S.step(st) == SQLITE_ROW) { AfCopy(hid, sizeof(hid), AfTxt(st, 0)); if (!hlabel[0]) AfCopy(hlabel, sizeof(hlabel), AfTxt(st, 1)); }
                    S.finalize(st);
                }
            }
            DbUnlock();
        }
        cJSON_AddBoolToObject(res, "ok", 1);
        cJSON_AddStringToObject(res, "page", page);
        cJSON_AddStringToObject(res, "page_label", label ? label : "案件");
        if (cid[0]) {
            char* cttl = AfS1("SELECT COALESCE(title,'') FROM cases WHERE id=?", cid);
            const char* cttl2 = (AfJStr(args, "case_title")[0]) ? AfJStr(args, "case_title") : (cttl ? cttl : "");
            cJSON_AddStringToObject(res, "case_id", cid);
            if (cttl2[0]) cJSON_AddStringToObject(res, "case_title", cttl2);
            {
                char* cno = AfS1("SELECT COALESCE(case_no,'') FROM cases WHERE id=?", cid);
                if (cno && cno[0]) cJSON_AddStringToObject(res, "case_no", cno);
                free(cno);
            }
            free(cttl);
        }
        if (hid[0]) cJSON_AddStringToObject(res, "highlight_id", hid);
        if (hlabel[0]) cJSON_AddStringToObject(res, "highlight_label", hlabel);
        {
            char* cttl3 = cid[0] ? AfS1("SELECT COALESCE(title,'') FROM cases WHERE id=?", cid) : NULL;
            AfAppend(text, tcap, "已定位到「%s」页面%s%s%s", label ? label : page,
                     (cid[0] && (AfJStr(args, "case_title")[0] || (cttl3 && cttl3[0]))) ? "（案件：" : "",
                     cid[0] ? (AfJStr(args, "case_title")[0] ? AfJStr(args, "case_title") : (cttl3 ? cttl3 : "")) : "",
                     (cid[0] && (AfJStr(args, "case_title")[0] || (cttl3 && cttl3[0]))) ? "）" : "");
            free(cttl3);
        }
        if (hid[0]) AfAppend(text, tcap, "，并高亮对象 %s", hlabel[0] ? hlabel : hid);
        if (out_result) *out_result = res; else cJSON_Delete(res);
        return 1;
    }
    if (!strcmp(tool, "todo.create")) {
        const char* title = AfJStr(args, "title");
        cJSON* callArgs, *respObj = NULL; char* rjs; int ok = 0;
        char rid[96] = "";
        if (!title[0]) { AfCopy(err, ecap, "缺少待办标题 title"); return 0; }
        callArgs = cJSON_CreateObject();
        cJSON_AddStringToObject(callArgs, "title", title);
        if (cid[0]) cJSON_AddStringToObject(callArgs, "case_id", cid);
        if (cJSON_GetObjectItemCaseSensitive(args, "priority")) cJSON_AddNumberToObject(callArgs, "priority", AfJNum(args, "priority", 2));
        if (AfJStr(args, "status")[0]) cJSON_AddStringToObject(callArgs, "status", AfJStr(args, "status"));
        rjs = XzDataAction("agent.todos.save", callArgs);
        cJSON_Delete(callArgs);
        if (rjs) respObj = cJSON_Parse(rjs);
        free(rjs);
        if (respObj) {
            cJSON* okj = cJSON_GetObjectItemCaseSensitive(respObj, "ok");
            cJSON* tj = cJSON_GetObjectItemCaseSensitive(respObj, "todo");
            ok = okj && cJSON_IsTrue(okj);
            if (ok && tj) AfCopy(rid, sizeof(rid), AfJStr(tj, "id"));
            if (!ok) AfCopy(err, ecap, AfJStr(respObj, "message")[0] ? AfJStr(respObj, "message") : "待办创建失败");
            cJSON_Delete(respObj);
        } else AfCopy(err, ecap, "待办创建失败");
        if (!ok) return 0;
        {
            cJSON* res = cJSON_CreateObject();
            cJSON_AddBoolToObject(res, "ok", 1);
            cJSON_AddStringToObject(res, "id", rid);
            cJSON_AddStringToObject(res, "title", title);
            cJSON_AddStringToObject(res, "case_id", cid);
            AfAppend(text, tcap, "已创建待办：%s（%s）", title, rid);
            Audit(actor, "ASSIST_STEP_EXEC", "agent_todo", rid, "todo.create");
            if (out_undo) { cJSON* u = cJSON_CreateObject(); cJSON_AddStringToObject(u, "type", "todo_delete"); cJSON_AddStringToObject(u, "id", rid); *out_undo = u; }
            if (out_result) *out_result = res; else cJSON_Delete(res);
        }
        return 1;
    }
    if (!strcmp(tool, "todo.delete")) {
        const char* id = AfJStr(args, "id");
        cJSON* callArgs; char* rjs; cJSON* respObj; int ok = 0;
        if (!id[0]) { AfCopy(err, ecap, "缺少待办 id"); return 0; }
        callArgs = cJSON_CreateObject();
        cJSON_AddStringToObject(callArgs, "id", id);
        rjs = XzDataAction("agent.todos.delete", callArgs);
        cJSON_Delete(callArgs);
        respObj = rjs ? cJSON_Parse(rjs) : NULL;
        if (respObj) {
            cJSON* okj = cJSON_GetObjectItemCaseSensitive(respObj, "ok");
            ok = okj && cJSON_IsTrue(okj);
            if (!ok) AfCopy(err, ecap, AfJStr(respObj, "message")[0] ? AfJStr(respObj, "message") : "删除失败");
            cJSON_Delete(respObj);
        } else AfCopy(err, ecap, "删除失败");
        free(rjs);
        if (!ok) return 0;
        {
            cJSON* res = cJSON_CreateObject();
            cJSON_AddBoolToObject(res, "ok", 1);
            cJSON_AddStringToObject(res, "id", id);
            AfAppend(text, tcap, "已删除待办 %s", id);
            Audit(actor, "ASSIST_STEP_EXEC", "agent_todo", id, "todo.delete");
            if (out_result) *out_result = res; else cJSON_Delete(res);
        }
        return 1;
    }
    if (!strcmp(tool, "deadline.create")) {
        const char* type = AfJStr(args, "type");
        char start[64], due[64], basis[300], id[64], at[32];
        const char* ps[7];
        if (!type[0]) { AfCopy(err, ecap, "缺少期限类型 type（如 传唤/拘传/拘留/逮捕/取保候审）"); return 0; }
        if (!cid[0]) { AfCopy(err, ecap, "缺少案件"); return 0; }
        if (AfJStr(args, "start_at")[0]) AfCopy(start, sizeof(start), AfJStr(args, "start_at"));
        else NowStr(start, sizeof(start));
        if (!LegalMeasureDeadline(type, start, due, sizeof(due), basis, sizeof(basis))) {
            char m[200];
            _snprintf(m, sizeof(m), "期限计算失败：不支持的强制措施类型 %s", type);
            AfCopy(err, ecap, m);
            return 0;
        }
        NewId("dl", id, sizeof(id));
        NowStr(at, sizeof(at));
        ps[0] = id; ps[1] = cid; ps[2] = ""; ps[3] = type; ps[4] = due; ps[5] = "PENDING"; ps[6] = basis;
        if (!DbRun("INSERT INTO deadlines(id,case_id,measure_id,node_type,due_at,status,legal_basis) VALUES(?,?,?,?,?,?,?)", ps, 7)) {
            AfCopy(err, ecap, "写入期限失败");
            return 0;
        }
        {
            char det[320];
            _snprintf(det, sizeof(det), "助手创建期限：%s，到期 %s", type, due);
            AfAppendCaseEvent(cid, actor, "期限创建", det, at);
        }
        Audit(actor, "DEADLINE_CREATE", "deadline", id, type);
        {
            cJSON* res = cJSON_CreateObject();
            cJSON_AddBoolToObject(res, "ok", 1);
            cJSON_AddStringToObject(res, "id", id);
            cJSON_AddStringToObject(res, "type", type);
            cJSON_AddStringToObject(res, "due_at", due);
            cJSON_AddStringToObject(res, "basis", basis);
            cJSON_AddStringToObject(res, "status", "PENDING");
            AfAppend(text, tcap, "已创建期限：%s，到期 %s（依据：%s）", type, due, basis);
            if (out_undo) { cJSON* u = cJSON_CreateObject(); cJSON_AddStringToObject(u, "type", "deadline_delete"); cJSON_AddStringToObject(u, "id", id); *out_undo = u; }
            if (out_result) *out_result = res; else cJSON_Delete(res);
        }
        return 1;
    }
    if (!strcmp(tool, "document.draft")) {
        const char* type = AfJStr(args, "type");
        cJSON* callArgs; char* rjs; cJSON* respObj; int ok = 0;
        char msg[300] = "", did[96] = "";
        if (!type[0]) type = "文书";
        if (!cid[0]) { AfCopy(err, ecap, "缺少 case_id"); return 0; }
        callArgs = cJSON_CreateObject();
        cJSON_AddStringToObject(callArgs, "case_id", cid);
        cJSON_AddStringToObject(callArgs, "type", type);
        rjs = XzDataAction("document.draft", callArgs);
        cJSON_Delete(callArgs);
        respObj = rjs ? cJSON_Parse(rjs) : NULL;
        if (respObj) {
            cJSON* okj = cJSON_GetObjectItemCaseSensitive(respObj, "ok");
            ok = okj && cJSON_IsTrue(okj);
            if (AfJStr(respObj, "message")[0]) AfCopy(msg, sizeof(msg), AfJStr(respObj, "message"));
            cJSON_Delete(respObj);
        }
        free(rjs);
        if (!ok) { AfCopy(err, ecap, msg[0] ? msg : "文书起草失败"); return 0; }
        /* 取最新生成的文书 id 以便撤销 */
        {
            sqlite3_stmt* st = NULL;
            DbLock();
            if (g_db && S.prepare_v2(g_db, "SELECT id FROM documents WHERE case_id=? ORDER BY rowid DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                if (S.step(st) == SQLITE_ROW) AfCopy(did, sizeof(did), AfTxt(st, 0));
                S.finalize(st);
            }
            DbUnlock();
        }
        {
            cJSON* res = cJSON_CreateObject();
            cJSON_AddBoolToObject(res, "ok", 1);
            cJSON_AddStringToObject(res, "id", did);
            cJSON_AddStringToObject(res, "type", type);
            cJSON_AddStringToObject(res, "status", "DRAFT");
            cJSON_AddStringToObject(res, "message", msg);
            AfAppend(text, tcap, "%s%s%s", msg[0] ? msg : "文书已起草（草稿）", did[0] ? "，文书 " : "", did);
            if (out_undo && did[0]) { cJSON* u = cJSON_CreateObject(); cJSON_AddStringToObject(u, "type", "doc_delete"); cJSON_AddStringToObject(u, "id", did); *out_undo = u; }
            if (out_result) *out_result = res; else cJSON_Delete(res);
        }
        return 1;
    }
    if (!strcmp(tool, "document.update")) {
        const char* id = AfJStr(args, "id");
        char oldTitle[300] = "", oldContent[60000] = "", oldStatus[32] = "";
        int oldTrunc = 0; /* 原正文超出撤销缓冲上限时不再生成残缺撤销数据，避免恢复时丢失内容 */
        char* v; cJSON* callArgs; char* rjs; cJSON* respObj; int ok = 0; char msg[300] = "";
        if (!id[0]) { AfCopy(err, ecap, "缺少文书 id"); return 0; }
        v = AfS1("SELECT COALESCE(title,'') FROM documents WHERE id=?", id); if (v) { AfCopy(oldTitle, sizeof(oldTitle), v); free(v); }
        v = AfS1("SELECT COALESCE(content,'') FROM documents WHERE id=?", id);
        if (v) {
            if (strlen(v) >= sizeof(oldContent)) oldTrunc = 1;
            AfClip(oldContent, sizeof(oldContent), v, 60000);
            free(v);
        }
        v = AfS1("SELECT COALESCE(status,'') FROM documents WHERE id=?", id); if (v) { AfCopy(oldStatus, sizeof(oldStatus), v); free(v); }
        if (!oldStatus[0]) { AfCopy(err, ecap, "文书不存在"); return 0; }
        callArgs = cJSON_Duplicate(args, 1);
        cJSON_DeleteItemFromObjectCaseSensitive(callArgs, "case_id");
        rjs = XzDataAction("document.update", callArgs);
        cJSON_Delete(callArgs);
        respObj = rjs ? cJSON_Parse(rjs) : NULL;
        if (respObj) {
            cJSON* okj = cJSON_GetObjectItemCaseSensitive(respObj, "ok");
            ok = okj && cJSON_IsTrue(okj);
            if (AfJStr(respObj, "message")[0]) AfCopy(msg, sizeof(msg), AfJStr(respObj, "message"));
            cJSON_Delete(respObj);
        }
        free(rjs);
        if (!ok) { AfCopy(err, ecap, msg[0] ? msg : "文书修改失败"); return 0; }
        {
            cJSON* res = cJSON_CreateObject();
            cJSON_AddBoolToObject(res, "ok", 1);
            cJSON_AddStringToObject(res, "id", id);
            cJSON_AddStringToObject(res, "message", msg);
            AfAppend(text, tcap, "%s", msg[0] ? msg : "文书已更新");
            if (out_undo && !oldTrunc) {
                cJSON* u = cJSON_CreateObject();
                cJSON_AddStringToObject(u, "type", "doc_restore");
                cJSON_AddStringToObject(u, "id", id);
                cJSON_AddStringToObject(u, "title", oldTitle);
                cJSON_AddStringToObject(u, "content", oldContent);
                *out_undo = u;
            }
            if (out_result) *out_result = res; else cJSON_Delete(res);
        }
        return 1;
    }
    if (!strcmp(tool, "annotation.create")) {
        const char* label = AfJStr(args, "label");
        char kind[32], id[64], at[32], observed[32];
        double x = 0.5, y = 0.5, z = 0.5;
        cJSON* xj = cJSON_GetObjectItemCaseSensitive(args, "x");
        cJSON* yj = cJSON_GetObjectItemCaseSensitive(args, "y");
        cJSON* zj = cJSON_GetObjectItemCaseSensitive(args, "z");
        if (xj && cJSON_IsNumber(xj)) x = xj->valuedouble;
        if (yj && cJSON_IsNumber(yj)) y = yj->valuedouble;
        if (zj && cJSON_IsNumber(zj)) z = zj->valuedouble;
        if (!cid[0]) { AfCopy(err, ecap, "缺少 case_id"); return 0; }
        if (!label[0]) { AfCopy(err, ecap, "缺少标注名称 label"); return 0; }
        AfMapKind(AfJStr(args, "kind"), kind, sizeof(kind));
        NewId("ann", id, sizeof(id));
        NowStr(at, sizeof(at));
        AfCopy(observed, sizeof(observed), at);
        {
            char xb[32], yb[32], zb[32];
            _snprintf(xb, sizeof(xb), "%.3f", x); _snprintf(yb, sizeof(yb), "%.3f", y); _snprintf(zb, sizeof(zb), "%.3f", z);
            {
                const char* ps[15] = { id, cid, "", kind, label, xb, yb, zb, AfJStr(args, "note"), at,
                                       "", "assistant", "confirmed", observed, "{}" };
                DbRun("INSERT OR REPLACE INTO scene_annotations(id,case_id,evidence_id,kind,label,x,y,z,note,created_at,"
                      "media_url,source,status,observed_at,metadata) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", ps, 15);
            }
        }
        {
            char det[360];
            _snprintf(det, sizeof(det), "助手添加现场标注：%s（%s）", label, kind);
            AfAppendCaseEvent(cid, actor, "现场标注", det, at);
        }
        Audit(actor, "ASSIST_STEP_EXEC", "scene_annotation", id, kind);
        {
            cJSON* res = cJSON_CreateObject();
            cJSON_AddBoolToObject(res, "ok", 1);
            cJSON_AddStringToObject(res, "id", id);
            cJSON_AddStringToObject(res, "kind", kind);
            cJSON_AddStringToObject(res, "kind_label", AfKindZh(kind));
            cJSON_AddStringToObject(res, "label", label);
            cJSON_AddNumberToObject(res, "x", x);
            cJSON_AddNumberToObject(res, "y", y);
            cJSON_AddNumberToObject(res, "z", z);
            AfAppend(text, tcap, "已添加现场标注：%s（%s）", label, AfKindZh(kind));
            if (out_undo) { cJSON* u = cJSON_CreateObject(); cJSON_AddStringToObject(u, "type", "ann_delete"); cJSON_AddStringToObject(u, "id", id); *out_undo = u; }
            if (out_result) *out_result = res; else cJSON_Delete(res);
        }
        return 1;
    }
    if (!strcmp(tool, "timeline.add")) {
        const char* detail = AfJStr(args, "detail");
        const char* kind = AfJStr(args, "kind");
        char at[32], det[600];
        if (!detail[0]) detail = AfJStr(args, "text");
        if (!detail[0]) { AfCopy(err, ecap, "缺少时间线内容 detail"); return 0; }
        if (!cid[0]) { AfCopy(err, ecap, "缺少 case_id"); return 0; }
        AfClip(det, sizeof(det), detail, 500);
        NowStr(at, sizeof(at));
        if (!AfAppendCaseEvent(cid, actor, kind[0] ? kind : "助手记录", det, at)) {
            AfCopy(err, ecap, "写入时间线失败");
            return 0;
        }
        Audit(actor, "ASSIST_STEP_EXEC", "case_timeline", cid, "timeline.add");
        {
            cJSON* res = cJSON_CreateObject();
            cJSON_AddBoolToObject(res, "ok", 1);
            cJSON_AddStringToObject(res, "detail", det);
            cJSON_AddStringToObject(res, "at", at);
            AfAppend(text, tcap, "已记录到案件时间线：%.200s", det);
            if (out_result) *out_result = res; else cJSON_Delete(res);
        }
        return 1;
    }
    if (!strcmp(tool, "photo3d.reconstruct")) {
        cJSON* callArgs; cJSON* ph; cJSON* respObj = NULL; char* rjs; int ok = 0, nph = 0;
        char job_id[80] = "", msg[300] = "", status[32] = "";
        if (!cid[0]) { AfCopy(err, ecap, "缺少 case_id"); return 0; }
        callArgs = cJSON_Duplicate(args, 1);
        cJSON_DeleteItemFromObjectCaseSensitive(callArgs, "case_id");
        cJSON_AddStringToObject(callArgs, "case_id", cid);
        ph = cJSON_GetObjectItemCaseSensitive(callArgs, "photos");
        if (!ph || !cJSON_IsArray(ph) || cJSON_GetArraySize(ph) == 0) {
            sqlite3_stmt* st = NULL;
            cJSON* arr = cJSON_CreateArray();
            DbLock();
            if (g_db && S.prepare_v2(g_db, "SELECT id FROM scene_world_assets WHERE case_id=? AND COALESCE(mime,'') LIKE 'image/%' "
                                       "AND COALESCE(name,'') NOT LIKE 'roomtex%' AND COALESCE(name,'') NOT LIKE 'roommodel%' "
                                       "AND COALESCE(name,'') NOT LIKE 'tex_%' ORDER BY created_at DESC LIMIT 12", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                while (S.step(st) == SQLITE_ROW) {
                    char a[128];
                    _snprintf(a, sizeof(a), "asset:%s", AfTxt(st, 0)); a[sizeof(a) - 1] = 0;
                    cJSON_AddItemToArray(arr, cJSON_CreateString(a));
                }
                S.finalize(st);
            }
            DbUnlock();
            nph = cJSON_GetArraySize(arr);
            if (nph == 0) {
                cJSON_Delete(arr);
                cJSON_Delete(callArgs);
                AfCopy(err, ecap, "该案件没有可用于重建的现场照片（scene_world_assets 无现场照片）");
                return 0;
            }
            cJSON_DeleteItemFromObjectCaseSensitive(callArgs, "photos");
            cJSON_AddItemToObject(callArgs, "photos", arr);
        } else nph = cJSON_GetArraySize(ph);
        rjs = XzDataAction("scene.photo3d.reconstruct", callArgs);
        cJSON_Delete(callArgs);
        if (rjs) respObj = cJSON_Parse(rjs);
        free(rjs);
        if (respObj) {
            cJSON* okj = cJSON_GetObjectItemCaseSensitive(respObj, "ok");
            ok = okj && cJSON_IsTrue(okj);
            AfCopy(job_id, sizeof(job_id), AfJStr(respObj, "job_id"));
            AfCopy(msg, sizeof(msg), AfJStr(respObj, "message"));
            AfCopy(status, sizeof(status), AfJStr(respObj, "status"));
            if (!ok && AfJStr(respObj, "message")[0]) AfCopy(msg, sizeof(msg), AfJStr(respObj, "message"));
            cJSON_Delete(respObj);
        } else AfCopy(msg, sizeof(msg), "照片3D重建发起失败");
        if (!ok || !job_id[0]) { AfCopy(err, ecap, msg[0] ? msg : "照片3D重建发起失败"); return 0; }
        {
            cJSON* res = cJSON_CreateObject();
            cJSON_AddBoolToObject(res, "ok", 1);
            cJSON_AddStringToObject(res, "job_id", job_id);
            cJSON_AddStringToObject(res, "status", status[0] ? status : "running");
            cJSON_AddNumberToObject(res, "photos", nph);
            cJSON_AddStringToObject(res, "message", msg);
            AfAppend(text, tcap, "已发起照片3D重建：任务 %s，使用 %d 张现场照片，状态 %s。%.160s",
                     job_id, nph, status[0] ? status : "running", msg);
            Audit(actor, "ASSIST_STEP_EXEC", "photo3d_job", job_id, "photo3d.reconstruct");
            if (out_undo) { cJSON* u = cJSON_CreateObject(); cJSON_AddStringToObject(u, "type", "photo3d_cancel"); cJSON_AddStringToObject(u, "id", job_id); *out_undo = u; }
            if (out_result) *out_result = res; else cJSON_Delete(res);
        }
        return 1;
    }
    if (!strcmp(tool, "photo3d.cancel")) {
        char job_id[80];
        cJSON* callArgs; cJSON* respObj; char* rjs; int ok = 0; char status[32] = "", msg[200] = "";
        AfCopy(job_id, sizeof(job_id), AfJStr(args, "job_id"));
        if (!job_id[0] && cid[0]) {
            char lid[64] = ""; AfLatestP3(cid, lid, sizeof(lid), NULL, 0, NULL, 0, NULL, NULL, 0, NULL, 0);
            AfCopy(job_id, sizeof(job_id), lid);
        }
        if (!job_id[0]) { AfCopy(err, ecap, "缺少 job_id"); return 0; }
        callArgs = cJSON_CreateObject();
        cJSON_AddStringToObject(callArgs, "job_id", job_id);
        rjs = XzDataAction("scene.photo3d.cancel", callArgs);
        cJSON_Delete(callArgs);
        respObj = rjs ? cJSON_Parse(rjs) : NULL;
        if (respObj) {
            cJSON* okj = cJSON_GetObjectItemCaseSensitive(respObj, "ok");
            ok = okj && cJSON_IsTrue(okj);
            AfCopy(status, sizeof(status), AfJStr(respObj, "status"));
            AfCopy(msg, sizeof(msg), AfJStr(respObj, "message"));
            if (!ok && AfJStr(respObj, "message")[0]) AfCopy(msg, sizeof(msg), AfJStr(respObj, "message"));
            cJSON_Delete(respObj);
        }
        free(rjs);
        if (!ok) { AfCopy(err, ecap, msg[0] ? msg : "取消失败"); return 0; }
        {
            cJSON* res = cJSON_CreateObject();
            cJSON_AddBoolToObject(res, "ok", 1);
            cJSON_AddStringToObject(res, "job_id", job_id);
            cJSON_AddStringToObject(res, "status", status);
            AfAppend(text, tcap, "已取消照片3D重建任务 %s（状态 %s）", job_id, status);
            if (out_result) *out_result = res; else cJSON_Delete(res);
        }
        return 1;
    }
    if (!strcmp(tool, "world.generate")) {
        cJSON* callArgs; cJSON* respObj = NULL; char* rjs; int ok = 0; char msg[400] = "", wid[96] = "";
        if (!cid[0]) { AfCopy(err, ecap, "缺少 case_id"); return 0; }
        callArgs = cJSON_Duplicate(args, 1);
        cJSON_DeleteItemFromObjectCaseSensitive(callArgs, "case_id");
        cJSON_AddStringToObject(callArgs, "case_id", cid);
        rjs = XzDataAction("scene.world.generate", callArgs);
        cJSON_Delete(callArgs);
        if (rjs) respObj = cJSON_Parse(rjs);
        free(rjs);
        if (respObj) {
            cJSON* okj = cJSON_GetObjectItemCaseSensitive(respObj, "ok");
            ok = okj && cJSON_IsTrue(okj);
            AfCopy(msg, sizeof(msg), AfJStr(respObj, "message"));
            AfCopy(wid, sizeof(wid), AfJStr(respObj, "world_id"));
            if (!wid[0]) AfCopy(wid, sizeof(wid), AfJStr(respObj, "id"));
            if (!ok && !msg[0]) AfCopy(msg, sizeof(msg), "实景世界生成失败");
            cJSON_Delete(respObj);
        } else AfCopy(msg, sizeof(msg), "实景世界生成失败");
        if (!ok) { AfCopy(err, ecap, msg[0] ? msg : "实景世界生成失败"); return 0; }
        {
            cJSON* res = cJSON_CreateObject();
            cJSON_AddBoolToObject(res, "ok", 1);
            cJSON_AddStringToObject(res, "world_id", wid);
            cJSON_AddStringToObject(res, "message", msg);
            AfAppend(text, tcap, "已生成实景世界%s%.200s", wid[0] ? "：" : "", wid[0] ? wid : msg);
            if (out_result) *out_result = res; else cJSON_Delete(res);
        }
        return 1;
    }
    if (!strcmp(tool, "run_agent")) {
        const char* ag = AfJStr(args, "agent");
        if (!ag[0]) ag = AfJStr(args, "code");
        if (!ag[0]) ag = AfJStr(args, "name");
        char code[64] = "";
        {
            sqlite3_stmt* st = NULL;
            char like[200];
            _snprintf(like, sizeof(like), "%%%s%%", ag); like[sizeof(like) - 1] = 0;
            DbLock();
            if (g_db && S.prepare_v2(g_db, "SELECT code FROM agents WHERE code=? COLLATE NOCASE OR name=? OR name LIKE ? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, ag, -1, SQLITE_TRANSIENT);
                S.bind_text(st, 2, ag, -1, SQLITE_TRANSIENT);
                S.bind_text(st, 3, like, -1, SQLITE_TRANSIENT);
                if (S.step(st) == SQLITE_ROW) AfCopy(code, sizeof(code), AfTxt(st, 0));
                S.finalize(st);
            }
            DbUnlock();
        }
        if (!code[0]) { AfCopy(err, ecap, "未找到对应 Agent（可用：受立案/证据/期限/文书/情报/审讯等）"); return 0; }
        {
            cJSON* callArgs = cJSON_CreateObject();
            char* rjs; cJSON* respObj = NULL; int ok = 0; char msg[1000] = "";
            cJSON_AddStringToObject(callArgs, "id", code);
            if (cid[0]) cJSON_AddStringToObject(callArgs, "case_id", cid);
            cJSON_AddStringToObject(callArgs, "input", AfJStr(args, "input"));
            rjs = XzDataAction("agent.run", callArgs);
            cJSON_Delete(callArgs);
            if (rjs) respObj = cJSON_Parse(rjs);
            free(rjs);
            if (respObj) {
                cJSON* okj = cJSON_GetObjectItemCaseSensitive(respObj, "ok");
                ok = okj && cJSON_IsTrue(okj);
                AfCopy(msg, sizeof(msg), AfJStr(respObj, "message"));
                if (!msg[0]) AfCopy(msg, sizeof(msg), AfJStr(respObj, "result"));
                if (!ok && !msg[0]) AfCopy(msg, sizeof(msg), "Agent 运行失败");
                cJSON_Delete(respObj);
            } else AfCopy(msg, sizeof(msg), "Agent 运行失败");
            if (!ok) { AfCopy(err, ecap, msg[0] ? msg : "Agent 运行失败"); return 0; }
            {
                cJSON* res = cJSON_CreateObject();
                cJSON_AddBoolToObject(res, "ok", 1);
                cJSON_AddStringToObject(res, "agent", code);
                cJSON_AddStringToObject(res, "message", msg);
                AfAppend(text, tcap, "已运行 %s：%.300s", code, msg);
                if (out_result) *out_result = res; else cJSON_Delete(res);
            }
        }
        return 1;
    }
    if (!strcmp(tool, "search")) {
        const char* q = AfJStr(args, "q");
        const char* scope = AfJStr(args, "scope");
        int limit = AfJNum(args, "limit", 12);
        char like[400];
        sqlite3_stmt* st = NULL;
        cJSON* res = cJSON_CreateObject(); cJSON* arr = cJSON_CreateArray();
        int n = 0, do_all;
        if (!q[0]) q = AfJStr(args, "keyword");
        if (!q[0]) { cJSON_Delete(res); cJSON_Delete(arr); AfCopy(err, ecap, "缺少搜索关键词 q"); return 0; }
        if (limit < 1) limit = 1; if (limit > 30) limit = 30;
        do_all = !scope[0] || !strcmp(scope, "all");
        _snprintf(like, sizeof(like), "%%%s%%", q); like[sizeof(like) - 1] = 0;
        cJSON_AddBoolToObject(res, "ok", 1);
        cJSON_AddStringToObject(res, "q", q);
        cJSON_AddStringToObject(res, "scope", do_all ? "all" : scope);
        DbLock();
        if (g_db && n < limit && (do_all || !strcmp(scope, "cases")) &&
            S.prepare_v2(g_db, "SELECT id,COALESCE(case_no,''),COALESCE(title,''),COALESCE(status,''),COALESCE(summary,'') FROM cases "
                               "WHERE title LIKE ? OR case_no LIKE ? OR COALESCE(summary,'') LIKE ? ORDER BY created_at DESC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, like, -1, SQLITE_TRANSIENT); S.bind_text(st, 2, like, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 3, like, -1, SQLITE_TRANSIENT); S.bind_int64(st, 4, limit);
            while (S.step(st) == SQLITE_ROW && n < limit) {
                char tbuf[300];
                _snprintf(tbuf, sizeof(tbuf), "%s %s", AfTxt(st, 1), AfTxt(st, 2)); tbuf[sizeof(tbuf) - 1] = 0;
                AfSearchPush(arr, text, tcap, &n, limit, "case", AfTxt(st, 0), tbuf, AfTxt(st, 4), AfTxt(st, 3), AfTxt(st, 0), "cases");
            }
            S.finalize(st);
        }
        if (g_db && n < limit && cid[0] && (do_all || !strcmp(scope, "evidence")) &&
            S.prepare_v2(g_db, "SELECT id,COALESCE(code,''),COALESCE(type,''),COALESCE(description,''),COALESCE(status,'') FROM evidence "
                               "WHERE case_id=? AND (code LIKE ? OR COALESCE(description,'') LIKE ? OR type LIKE ?) ORDER BY rowid DESC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, like, -1, SQLITE_TRANSIENT); S.bind_text(st, 3, like, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 4, like, -1, SQLITE_TRANSIENT); S.bind_int64(st, 5, limit);
            while (S.step(st) == SQLITE_ROW && n < limit) {
                char tbuf[300];
                _snprintf(tbuf, sizeof(tbuf), "%s %s", AfTxt(st, 1), AfTxt(st, 2)); tbuf[sizeof(tbuf) - 1] = 0;
                AfSearchPush(arr, text, tcap, &n, limit, "evidence", AfTxt(st, 0), tbuf, AfTxt(st, 3), AfTxt(st, 4), cid, "evidence");
            }
            S.finalize(st);
        }
        if (g_db && n < limit && cid[0] && (do_all || !strcmp(scope, "documents")) &&
            S.prepare_v2(g_db, "SELECT id,COALESCE(title,''),COALESCE(type,''),COALESCE(status,''),COALESCE(content,'') FROM documents "
                               "WHERE case_id=? AND (title LIKE ? OR COALESCE(content,'') LIKE ? OR type LIKE ?) ORDER BY rowid DESC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, like, -1, SQLITE_TRANSIENT); S.bind_text(st, 3, like, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 4, like, -1, SQLITE_TRANSIENT); S.bind_int64(st, 5, limit);
            while (S.step(st) == SQLITE_ROW && n < limit)
                AfSearchPush(arr, text, tcap, &n, limit, "document", AfTxt(st, 0), AfTxt(st, 1),
                             AfTxt(st, 2), AfTxt(st, 3), cid, "documents");
            S.finalize(st);
        }
        if (g_db && n < limit && cid[0] && (do_all || !strcmp(scope, "persons")) &&
            S.prepare_v2(g_db, "SELECT COALESCE(p.id,''),COALESCE(p.name,''),COALESCE(cp.role,''),COALESCE(p.tags,''),COALESCE(p.id,'') "
                               "FROM case_persons cp LEFT JOIN persons p ON p.id=cp.person_id WHERE cp.case_id=? "
                               "AND (p.name LIKE ? OR COALESCE(p.tags,'') LIKE ? OR COALESCE(cp.role,'') LIKE ?) LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, like, -1, SQLITE_TRANSIENT); S.bind_text(st, 3, like, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 4, like, -1, SQLITE_TRANSIENT); S.bind_int64(st, 5, limit);
            while (S.step(st) == SQLITE_ROW && n < limit)
                AfSearchPush(arr, text, tcap, &n, limit, "person", AfTxt(st, 0), AfTxt(st, 1),
                             AfTxt(st, 3), AfTxt(st, 2), cid, "persons");
            S.finalize(st);
        }
        if (g_db && n < limit && cid[0] && (do_all || !strcmp(scope, "properties")) &&
            S.prepare_v2(g_db, "SELECT id,COALESCE(code,''),COALESCE(name,''),COALESCE(status,''),COALESCE(CAST(value AS TEXT),'') FROM properties "
                               "WHERE case_id=? AND (name LIKE ? OR code LIKE ?) ORDER BY rowid DESC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, like, -1, SQLITE_TRANSIENT); S.bind_text(st, 3, like, -1, SQLITE_TRANSIENT);
            S.bind_int64(st, 4, limit);
            while (S.step(st) == SQLITE_ROW && n < limit) {
                char sbuf[128];
                _snprintf(sbuf, sizeof(sbuf), "%s %s 元", AfTxt(st, 1), AfTxt(st, 4)); sbuf[sizeof(sbuf) - 1] = 0;
                AfSearchPush(arr, text, tcap, &n, limit, "property", AfTxt(st, 0), AfTxt(st, 2),
                             sbuf, AfTxt(st, 3), cid, "properties");
            }
            S.finalize(st);
        }
        if (g_db && n < limit && cid[0] && (do_all || !strcmp(scope, "annotations")) &&
            S.prepare_v2(g_db, "SELECT id,COALESCE(label,''),COALESCE(kind,''),COALESCE(note,''),COALESCE(status,'') FROM scene_annotations "
                               "WHERE case_id=? AND (label LIKE ? OR COALESCE(note,'') LIKE ?) ORDER BY rowid DESC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, like, -1, SQLITE_TRANSIENT); S.bind_text(st, 3, like, -1, SQLITE_TRANSIENT);
            S.bind_int64(st, 4, limit);
            while (S.step(st) == SQLITE_ROW && n < limit)
                AfSearchPush(arr, text, tcap, &n, limit, "annotation", AfTxt(st, 0), AfTxt(st, 1),
                             AfTxt(st, 3), AfTxt(st, 2), cid, "scene_annotations");
            S.finalize(st);
        }
        if (g_db && n < limit && cid[0] && (do_all || !strcmp(scope, "todos")) &&
            S.prepare_v2(g_db, "SELECT id,COALESCE(title,''),COALESCE(status,''),COALESCE(priority,2),'' FROM agent_todos "
                               "WHERE case_id=? AND title LIKE ? ORDER BY rowid DESC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, like, -1, SQLITE_TRANSIENT);
            S.bind_int64(st, 3, limit);
            while (S.step(st) == SQLITE_ROW && n < limit) {
                char pbuf[64];
                _snprintf(pbuf, sizeof(pbuf), "优先级 %d", S.column_int(st, 3)); pbuf[sizeof(pbuf) - 1] = 0;
                AfSearchPush(arr, text, tcap, &n, limit, "todo", AfTxt(st, 0), AfTxt(st, 1),
                             pbuf, AfTxt(st, 2), cid, "agent_todos");
            }
            S.finalize(st);
        }
        DbUnlock();
        if (!n) AfAppend(text, tcap, "未搜索到与「%.80s」相关的记录", q);
        cJSON_AddNumberToObject(res, "count", n);
        cJSON_AddItemToObject(res, "items", arr);
        if (out_result) *out_result = res; else cJSON_Delete(res);
        return 1;
    }
    if (!strcmp(tool, "todo.update")) {
        char id[96] = "", oldStatus[24] = "", oldTitle[300] = "", newStatus[24] = "", kw[160] = "", title[300] = "";
        const char* idArg = AfJStr(args, "id");
        if (!cid[0]) { AfCopy(err, ecap, "缺少案件"); return 0; }
        AfCopy(newStatus, sizeof(newStatus), AfJStr(args, "status"));
        if (!newStatus[0]) AfCopy(newStatus, sizeof(newStatus), "done");
        if (idArg[0]) {
            AfCopy(id, sizeof(id), idArg);
            {
                char* s = AfS1("SELECT COALESCE(status,'') FROM agent_todos WHERE id=?", id);
                if (s) { AfCopy(oldStatus, sizeof(oldStatus), s); free(s); }
                s = AfS1("SELECT COALESCE(title,'') FROM agent_todos WHERE id=?", id);
                if (s) { AfCopy(oldTitle, sizeof(oldTitle), s); free(s); }
            }
            if (!oldStatus[0]) { AfCopy(err, ecap, "待办不存在"); return 0; }
        } else {
            sqlite3_stmt* st = NULL;
            AfCopy(kw, sizeof(kw), AfJStr(args, "keyword"));
            if (!kw[0]) AfCopy(kw, sizeof(kw), AfJStr(args, "title"));
            {
                char like[220];
                _snprintf(like, sizeof(like), "%%%s%%", kw); like[sizeof(like) - 1] = 0;
                DbLock();
                if (g_db && S.prepare_v2(g_db, "SELECT id,COALESCE(status,''),COALESCE(title,'') FROM agent_todos "
                                           "WHERE case_id=? AND status<>'done' AND (?='%%' OR title LIKE ?) ORDER BY rowid DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                    S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                    S.bind_text(st, 2, kw[0] ? like : "%%", -1, SQLITE_TRANSIENT);
                    S.bind_text(st, 3, like, -1, SQLITE_TRANSIENT);
                    if (S.step(st) == SQLITE_ROW) {
                        AfCopy(id, sizeof(id), AfTxt(st, 0));
                        AfCopy(oldStatus, sizeof(oldStatus), AfTxt(st, 1));
                        AfCopy(oldTitle, sizeof(oldTitle), AfTxt(st, 2));
                    }
                    S.finalize(st);
                }
                DbUnlock();
            }
            if (!id[0]) { AfCopy(err, ecap, kw[0] ? "未找到匹配的未完成待办" : "该案件没有未完成待办"); return 0; }
        }
        {
            cJSON* ca = cJSON_CreateObject(); char* rj; cJSON* ro = NULL; int ok = 0; char msg[200] = "";
            cJSON_AddStringToObject(ca, "id", id);
            cJSON_AddStringToObject(ca, "status", newStatus);
            if (AfJStr(args, "title")[0]) cJSON_AddStringToObject(ca, "title", AfJStr(args, "title"));
            if (cJSON_GetObjectItemCaseSensitive(args, "priority")) cJSON_AddNumberToObject(ca, "priority", AfJNum(args, "priority", 2));
            rj = XzDataAction("agent.todos.update", ca);
            cJSON_Delete(ca);
            ro = rj ? cJSON_Parse(rj) : NULL;
            if (ro) {
                cJSON* okj = cJSON_GetObjectItemCaseSensitive(ro, "ok");
                ok = okj && cJSON_IsTrue(okj);
                if (!ok) AfCopy(msg, sizeof(msg), AfJStr(ro, "message"));
                cJSON_Delete(ro);
            }
            free(rj);
            if (!ok) { AfCopy(err, ecap, msg[0] ? msg : "待办更新失败"); return 0; }
            AfCopy(title, sizeof(title), AfJStr(args, "title")[0] ? AfJStr(args, "title") : oldTitle);
            {
                cJSON* res = cJSON_CreateObject();
                cJSON_AddBoolToObject(res, "ok", 1);
                cJSON_AddStringToObject(res, "id", id);
                cJSON_AddStringToObject(res, "title", title);
                cJSON_AddStringToObject(res, "status", newStatus);
                cJSON_AddStringToObject(res, "old_status", oldStatus);
                AfAppend(text, tcap, "已将待办「%.100s」状态由 %s 改为 %s", title, oldStatus, newStatus);
                Audit(actor, "ASSIST_STEP_EXEC", "agent_todo", id, "todo.update");
                if (out_undo) {
                    cJSON* u = cJSON_CreateObject();
                    cJSON_AddStringToObject(u, "type", "todo_status_restore");
                    cJSON_AddStringToObject(u, "id", id);
                    cJSON_AddStringToObject(u, "status", oldStatus);
                    *out_undo = u;
                }
                if (out_result) *out_result = res; else cJSON_Delete(res);
            }
        }
        return 1;
    }
    if (!strcmp(tool, "deadline.done")) {
        char id[96] = "", oldStatus[32] = "", node[64] = "", due[64] = "";
        const char* idArg = AfJStr(args, "id");
        if (!cid[0]) { AfCopy(err, ecap, "缺少案件"); return 0; }
        if (idArg[0]) AfCopy(id, sizeof(id), idArg);
        else {
            const char* tkw = AfJStr(args, "type");
            if (!tkw[0]) tkw = AfJStr(args, "node_type");
            char like[220]; sqlite3_stmt* st = NULL;
            _snprintf(like, sizeof(like), "%%%s%%", tkw); like[sizeof(like) - 1] = 0;
            DbLock();
            if (g_db && S.prepare_v2(g_db, "SELECT id,COALESCE(status,''),COALESCE(node_type,''),COALESCE(due_at,'') FROM deadlines "
                                       "WHERE case_id=? AND status<>'DONE' AND (?='' OR node_type LIKE ?) ORDER BY due_at DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                S.bind_text(st, 2, tkw, -1, SQLITE_TRANSIENT);
                S.bind_text(st, 3, like, -1, SQLITE_TRANSIENT);
                if (S.step(st) == SQLITE_ROW) {
                    AfCopy(id, sizeof(id), AfTxt(st, 0));
                    AfCopy(oldStatus, sizeof(oldStatus), AfTxt(st, 1));
                    AfCopy(node, sizeof(node), AfTxt(st, 2));
                    AfCopy(due, sizeof(due), AfTxt(st, 3));
                }
                S.finalize(st);
            }
            DbUnlock();
            if (!id[0]) { AfCopy(err, ecap, tkw[0] ? "未找到匹配的未完成期限" : "该案件没有未完成期限"); return 0; }
        }
        if (!oldStatus[0]) {
            char* s = AfS1("SELECT COALESCE(status,'') FROM deadlines WHERE id=?", id);
            if (s) { AfCopy(oldStatus, sizeof(oldStatus), s); free(s); }
            s = AfS1("SELECT COALESCE(node_type,'') FROM deadlines WHERE id=?", id);
            if (s) { AfCopy(node, sizeof(node), s); free(s); }
            s = AfS1("SELECT COALESCE(due_at,'') FROM deadlines WHERE id=?", id);
            if (s) { AfCopy(due, sizeof(due), s); free(s); }
        }
        if (!oldStatus[0]) { AfCopy(err, ecap, "期限不存在"); return 0; }
        if (!strcmp(oldStatus, "DONE")) { AfCopy(err, ecap, "期限已完成，无需重复标记"); return 0; }
        {
            cJSON* ca = cJSON_CreateObject(); char* rj; cJSON* ro = NULL; int ok = 0; char msg[200] = "";
            cJSON_AddStringToObject(ca, "id", id);
            rj = XzDataAction("deadline.done", ca);
            cJSON_Delete(ca);
            ro = rj ? cJSON_Parse(rj) : NULL;
            if (ro) {
                cJSON* okj = cJSON_GetObjectItemCaseSensitive(ro, "ok");
                ok = okj && cJSON_IsTrue(okj);
                if (!ok) AfCopy(msg, sizeof(msg), AfJStr(ro, "message"));
                cJSON_Delete(ro);
            }
            free(rj);
            if (!ok) { AfCopy(err, ecap, msg[0] ? msg : "期限标记完成失败"); return 0; }
            {
                cJSON* res = cJSON_CreateObject();
                cJSON_AddBoolToObject(res, "ok", 1);
                cJSON_AddStringToObject(res, "id", id);
                cJSON_AddStringToObject(res, "node_type", node);
                cJSON_AddStringToObject(res, "due_at", due);
                cJSON_AddStringToObject(res, "status", "DONE");
                cJSON_AddStringToObject(res, "old_status", oldStatus);
                AfAppend(text, tcap, "已将期限「%s」标记为已完成（原到期 %s）", node[0] ? node : id, due[0] ? due : "-");
                if (out_undo) {
                    cJSON* u = cJSON_CreateObject();
                    cJSON_AddStringToObject(u, "type", "deadline_status_restore");
                    cJSON_AddStringToObject(u, "id", id);
                    cJSON_AddStringToObject(u, "status", oldStatus);
                    *out_undo = u;
                }
                if (out_result) *out_result = res; else cJSON_Delete(res);
            }
        }
        return 1;
    }
    if (!strcmp(tool, "kg.facts")) {
        cJSON* ca = cJSON_CreateObject(); char* rj; cJSON* ro = NULL;
        if (!cid[0]) { AfCopy(err, ecap, "缺少案件"); return 0; }
        cJSON_AddStringToObject(ca, "case_id", cid);
        if (AfJStr(args, "status")[0]) cJSON_AddStringToObject(ca, "status", AfJStr(args, "status"));
        rj = XzDataAction("kg.facts", ca);
        cJSON_Delete(ca);
        ro = rj ? cJSON_Parse(rj) : NULL;
        free(rj);
        if (!ro) { AfCopy(err, ecap, "读取知识事实失败"); return 0; }
        {
            cJSON* okj = cJSON_GetObjectItemCaseSensitive(ro, "ok");
            cJSON* facts = cJSON_GetObjectItemCaseSensitive(ro, "facts");
            int i, n = (facts && cJSON_IsArray(facts)) ? cJSON_GetArraySize(facts) : 0;
            cJSON* res = cJSON_Duplicate(ro, 1);
            if (!okj || !cJSON_IsTrue(okj)) {
                AfCopy(err, ecap, AfJStr(ro, "message")[0] ? AfJStr(ro, "message") : "读取知识事实失败");
                cJSON_Delete(ro); cJSON_Delete(res);
                return 0;
            }
            for (i = 0; i < n && i < 12; i++) {
                cJSON* f = cJSON_GetArrayItem(facts, i);
                cJSON* fc;
                double conf = 0;
                if (!f) continue;
                fc = cJSON_GetObjectItemCaseSensitive(f, "confidence");
                if (fc && cJSON_IsNumber(fc)) conf = fc->valuedouble;
                AfAppend(text, tcap, "%s%s %s %s（置信 %.2f，来源 %s，状态 %s）", i ? "\n" : "",
                         AfJStr(f, "subject"), AfJStr(f, "predicate"), AfJStr(f, "object"),
                         conf, AfJStr(f, "source"), AfJStr(f, "status"));
            }
            if (!n) AfAppend(text, tcap, "该案件知识图谱暂无事实记录");
            if (out_result) *out_result = res; else cJSON_Delete(res);
            cJSON_Delete(ro);
        }
        return 1;
    }
    if (!strncmp(tool, "portrait.", 9)) {
        /* 模拟画像室工具：统一转发 XzPortraitAction（真实执行/真实报错），
         * 不把图片 base64（png_b64/photos/image_b64）经计划参数透传或在结果中回传，避免计划/步骤落库膨胀。 */
        const char* act = tool + 9;
        cJSON* pa = cJSON_CreateObject();
        char* paj = NULL;
        char perr[320] = "";
        char* pr = NULL;
        cJSON* ro = NULL;
        cJSON* okj = NULL;
        int okflag = 0;
        if (!pa) { AfCopy(err, ecap, "内存不足"); return 0; }
        if (args && cJSON_IsObject(args)) {
            cJSON* ch;
            for (ch = args->child; ch; ch = ch->next) {
                if (!ch->string || !ch->string[0]) continue;
                if (!strcmp(ch->string, "case_id")) continue;
                if (!strcmp(ch->string, "png_b64") || !strcmp(ch->string, "photos")) continue;
                if (!strcmp(act, "config") && !strcmp(ch->string, "key")) continue; /* 密钥不得经工具写入 */
                cJSON_AddItemToObject(pa, ch->string, cJSON_Duplicate(ch, 1));
            }
        }
        if (cid[0]) cJSON_AddStringToObject(pa, "case_id", cid);
        paj = cJSON_PrintUnformatted(pa);
        cJSON_Delete(pa);
        if (!paj) { AfCopy(err, ecap, "内存不足"); return 0; }
        pr = XzPortraitAction(act, paj, perr, (int)sizeof(perr));
        free(paj);
        if (!pr) { AfCopy(err, ecap, perr[0] ? perr : "画像操作失败"); return 0; }
        ro = cJSON_Parse(pr);
        free(pr);
        if (!ro || !cJSON_IsObject(ro)) { if (ro) cJSON_Delete(ro); AfCopy(err, ecap, "画像模块返回无法解析"); return 0; }
        okj = cJSON_GetObjectItemCaseSensitive(ro, "ok");
        okflag = okj && ((cJSON_IsBool(okj) && cJSON_IsTrue(okj)) || (cJSON_IsNumber(okj) && okj->valueint != 0));
        if (!okflag) {
            const char* m = AfJStr(ro, "message");
            if (!m[0]) m = AfJStr(ro, "error");
            if (!m[0]) m = "画像操作失败";
            if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(ro, "need_key")))
                AfAppend(err, ecap, "尚未配置图像生成 Key 且本地写实引擎不可用，未生成图片：%.200s", m);
            else AfCopy(err, ecap, m);
            cJSON_Delete(ro);
            return 0;
        }
        /* 结果中剥离大图片 base64（不入计划/步骤记录） */
        if (!strcmp(act, "get")) {
            cJSON* po = cJSON_GetObjectItemCaseSensitive(ro, "portrait");
            if (po && cJSON_IsObject(po)) {
                int had = cJSON_GetObjectItemCaseSensitive(po, "png_b64") != NULL;
                cJSON_DeleteItemFromObjectCaseSensitive(po, "png_b64");
                cJSON_AddBoolToObject(po, "png_stripped", had);
            }
        }
        {
            cJSON* ib = cJSON_GetObjectItemCaseSensitive(ro, "image_b64");
            if (ib) {
                cJSON_DeleteItemFromObjectCaseSensitive(ro, "image_b64");
                cJSON_AddBoolToObject(ro, "image_b64_stripped", 1);
            }
        }
        if (!strcmp(act, "list")) {
            cJSON* arr = cJSON_GetObjectItemCaseSensitive(ro, "portraits");
            int i, n = (arr && cJSON_IsArray(arr)) ? cJSON_GetArraySize(arr) : 0;
            for (i = 0; i < n && i < 20; i++) {
                cJSON* it = cJSON_GetArrayItem(arr, i);
                if (!it || !cJSON_IsObject(it)) continue;
                AfAppend(text, tcap, "%s%s [%s] %s%s%s", i ? "\n" : "", AfJStr(it, "id"), AfJStr(it, "target_type"),
                         AfJStr(it, "name"), AfJStr(it, "note")[0] ? " · " : "", AfJStr(it, "note"));
            }
            if (!n) AfAppend(text, tcap, "该案件暂无已保存的模拟画像/还原图");
        } else if (!strcmp(act, "get")) {
            cJSON* po = cJSON_GetObjectItemCaseSensitive(ro, "portrait");
            if (po && cJSON_IsObject(po))
                AfAppend(text, tcap, "%s [%s] %s（%s）", AfJStr(po, "id"), AfJStr(po, "target_type"), AfJStr(po, "name"), AfJStr(po, "note"));
        } else if (!strcmp(act, "save")) {
            AfAppend(text, tcap, "已保存模拟画像 %s（%s，%s）%s", AfJStr(ro, "id"), AfJStr(ro, "target_type"), AfJStr(ro, "name"),
                     AfJStr(ro, "evidence_code")[0] ? "，并已存入证据链" : "");
        } else if (!strcmp(act, "ai_features")) {
            AfAppend(text, tcap, "已从口述抽取画像结构化特征（目标类型 %s）", AfJStr(ro, "target_type")[0] ? AfJStr(ro, "target_type") : "suspect");
        } else if (!strcmp(act, "ai_image") || !strcmp(act, "ai_refine") || !strcmp(act, "scene_recon")) {
            AfAppend(text, tcap, "画像生成完成（%s，风格/模式 %s）", act,
                     AfJStr(ro, "refine_mode")[0] ? AfJStr(ro, "refine_mode") : (AfJStr(ro, "generation_mode")[0] ? AfJStr(ro, "generation_mode") : (AfJStr(ro, "recon_mode")[0] ? AfJStr(ro, "recon_mode") : "default")));
        } else if (!strcmp(act, "delete")) {
            AfAppend(text, tcap, "已删除模拟画像 %s", AfJStr(ro, "id"));
        } else if (!strcmp(act, "config")) {
            AfAppend(text, tcap, "画像图像配置：has_key=%d model=%s edit_model=%s",
                     cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(ro, "has_key")) ? 1 : 0,
                     AfJStr(ro, "model"), AfJStr(ro, "edit_model"));
        } else {
            AfAppend(text, tcap, "画像操作 %s 完成", act);
        }
        if (out_result) *out_result = ro; else cJSON_Delete(ro);
        return 1;
    }
    if (!strcmp(tool, "audit.recent")) {
        int limit = AfJNum(args, "limit", 10);
        const char* actorF = AfJStr(args, "actor");
        sqlite3_stmt* st = NULL; int n = 0;
        cJSON* res = cJSON_CreateObject(); cJSON* arr = cJSON_CreateArray();
        if (limit < 1) limit = 1; if (limit > 50) limit = 50;
        DbLock();
        if (g_db && S.prepare_v2(g_db, "SELECT COALESCE(actor,''),COALESCE(action,''),COALESCE(resource,''),COALESCE(resource_id,''),"
                                   "COALESCE(at,''),COALESCE(detail,'') FROM audit_events WHERE (?='' OR actor=?) ORDER BY seq DESC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, actorF, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, actorF, -1, SQLITE_TRANSIENT);
            S.bind_int64(st, 3, limit);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                cJSON_AddStringToObject(o, "actor", AfTxt(st, 0));
                cJSON_AddStringToObject(o, "action", AfTxt(st, 1));
                cJSON_AddStringToObject(o, "resource", AfTxt(st, 2));
                cJSON_AddStringToObject(o, "resource_id", AfTxt(st, 3));
                cJSON_AddStringToObject(o, "at", AfTxt(st, 4));
                cJSON_AddStringToObject(o, "detail", AfTxt(st, 5));
                cJSON_AddItemToArray(arr, o);
                AfAppend(text, tcap, "%s%s %s %s:%s", n ? "\n" : "", AfTxt(st, 4), AfTxt(st, 0), AfTxt(st, 1),
                         AfTxt(st, 2), AfTxt(st, 3));
                n++;
            }
            S.finalize(st);
        }
        DbUnlock();
        if (!n) AfAppend(text, tcap, "暂无审计记录");
        cJSON_AddBoolToObject(res, "ok", 1);
        cJSON_AddNumberToObject(res, "count", n);
        cJSON_AddItemToObject(res, "items", arr);
        if (out_result) *out_result = res; else cJSON_Delete(res);
        return 1;
    }
    AfCopy(err, ecap, "未实现的工具");
    return 0;
}

/* ================================================================== */
/* 计划执行 / 计划生命周期                                           */
/* ================================================================== */

static const char* AfNormalizeRole(const char* r, char* out, int cap) {
    char low[32];
    if (!r || !r[0]) { AfCopy(out, cap, "admin"); return out; }
    AfLowerAscii(r, low, sizeof(low));
    if (!strcmp(low, "viewer") || !strcmp(low, "只读") || !strcmp(low, "只读员")) AfCopy(out, cap, "viewer");
    else if (!strcmp(low, "operator") || !strcmp(low, "办案员")) AfCopy(out, cap, "operator");
    else AfCopy(out, cap, "admin");
    return out;
}
static cJSON* AfStepsOf(cJSON* plan) {
    cJSON* s = plan ? cJSON_GetObjectItemCaseSensitive(plan, "steps") : NULL;
    return (s && cJSON_IsArray(s)) ? s : NULL;
}
static int AfHasDoneWriteUndo(cJSON* plan) {
    cJSON* steps = AfStepsOf(plan);
    int i, n = steps ? cJSON_GetArraySize(steps) : 0;
    for (i = 0; i < n; i++) {
        cJSON* s = cJSON_GetArrayItem(steps, i);
        if (!s) continue;
        if (!strcmp(AfJStr(s, "risk"), "write") && !strcmp(AfJStr(s, "status"), "done") &&
            !AfJNum(s, "undone", 0) && cJSON_GetObjectItemCaseSensitive(s, "undo")) return 1;
    }
    return 0;
}
static void AfLogAction(const char* session_id, const char* case_id, const char* source,
                        const char* raw_text, const char* transcript, const char* intent,
                        const char* plan_id, const char* action, const char* status,
                        const char* result_text, const char* meta_json, const char* actor) {
    char id[64], at[32], rs[900];
    cJSON* m = cJSON_CreateObject();
    char* mj = NULL;
    const char* ps[14];
    NewId("aact", id, sizeof(id));
    NowStr(at, sizeof(at));
    AfClip(rs, sizeof(rs), result_text ? result_text : "", 800);
    if (meta_json && meta_json[0]) {
        cJSON* pm = cJSON_Parse(meta_json);
        if (pm && cJSON_IsObject(pm)) { cJSON_Delete(m); m = pm; }
        else if (pm) cJSON_Delete(pm);
    }
    if (m) {
        cJSON_AddStringToObject(m, "action", action ? action : "");
        if (session_id) cJSON_AddStringToObject(m, "session_id", session_id);
        mj = AfPrint(m);
        cJSON_Delete(m);
    }
    ps[0] = id; ps[1] = session_id ? session_id : ""; ps[2] = case_id ? case_id : "";
    ps[3] = source ? source : "text"; ps[4] = raw_text ? raw_text : "";
    ps[5] = transcript ? transcript : ""; ps[6] = intent ? intent : "";
    ps[7] = plan_id ? plan_id : ""; ps[8] = action ? action : "";
    ps[9] = status ? status : ""; ps[10] = rs;
    ps[11] = mj ? mj : "{}"; ps[12] = actor ? actor : "admin"; ps[13] = at;
    DbRun("INSERT INTO assist_actions(id,session_id,case_id,source,raw_text,transcript,intent,plan_id,action,status,"
          "result_text,meta_json,actor,created_at) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?)", ps, 14);
    free(mj);
}
static void AfComposeReply(cJSON* plan, AfCtx* ctx, int include_suggestions) {
    char buf[8192];
    char up[500];
    const char* status;
    cJSON* steps;
    int i, n;
    int guardAct = 0;
    if (!plan) return;
    steps = AfStepsOf(plan);
    n = steps ? cJSON_GetArraySize(steps) : 0;
    status = AfJStr(plan, "status");
    AfClip(up, sizeof(up), AfJStr(plan, "understanding"), 300);
    buf[0] = 0;
    if (!strcmp(status, "clarifying")) {
        cJSON* cl = cJSON_GetObjectItemCaseSensitive(plan, "clarify");
        const char* q = (cl && cJSON_IsObject(cl)) ? AfJStr(cl, "question") : "";
        if (up[0]) AfAppend(buf, sizeof(buf), "【理解】%s\n", up);
        AfAppend(buf, sizeof(buf), "【需要补充】%s\n", q[0] ? q : "请补充必要信息");
        if (cl && cJSON_IsObject(cl)) {
            cJSON* opts = cJSON_GetObjectItemCaseSensitive(cl, "options");
            if (opts && cJSON_IsArray(opts) && cJSON_GetArraySize(opts) > 0) {
                int k;
                AfAppend(buf, sizeof(buf), "可选：");
                for (k = 0; k < cJSON_GetArraySize(opts); k++) {
                    cJSON* it = cJSON_GetArrayItem(opts, k);
                    if (it && cJSON_IsString(it) && it->valuestring)
                        AfAppend(buf, sizeof(buf), "%s%s", k ? "、" : "", it->valuestring);
                }
                AfAppend(buf, sizeof(buf), "\n");
            }
        }
        AfAppend(buf, sizeof(buf), "直接回复补充内容即可在原计划上继续（或回复「取消」放弃）。");
    } else if (!strcmp(status, "awaiting_confirm")) {
        if (up[0]) AfAppend(buf, sizeof(buf), "【理解】%s\n", up);
        for (i = 0; i < n; i++) {
            cJSON* s = cJSON_GetArrayItem(steps, i);
            if (!s) continue;
            if (!strcmp(AfJStr(s, "status"), "done")) {
                const char* rt = AfJStr(s, "result_text");
                AfAppend(buf, sizeof(buf), "· 已查询 %s：%.180s\n", AfJStr(s, "title"), rt);
            }
        }
        AfAppend(buf, sizeof(buf), "【待确认计划】以下写操作需要你确认后才会执行：\n");
        {
            int k = 0;
            for (i = 0; i < n; i++) {
                cJSON* s = cJSON_GetArrayItem(steps, i);
                const char* imp;
                cJSON* ev;
                if (!s) continue;
                if (!strcmp(AfJStr(s, "status"), "done")) continue;
                k++;
                ev = cJSON_GetObjectItemCaseSensitive(s, "evidence");
                imp = (ev && cJSON_IsObject(ev)) ? AfJStr(ev, "impact") : "";
                AfAppend(buf, sizeof(buf), "%d. %s（%s）%s%s\n", k, AfJStr(s, "title"), AfJStr(s, "tool"),
                         imp[0] ? " — " : "", imp[0] ? imp : "");
            }
        }
        {
            cJSON* rs = cJSON_GetObjectItemCaseSensitive(plan, "risk_summary");
            if (rs && cJSON_IsObject(rs) && AfJStr(rs, "summary")[0])
                AfAppend(buf, sizeof(buf), "风险摘要：%s\n", AfJStr(rs, "summary"));
        }
        AfAppend(buf, sizeof(buf), "请点击卡片上的「确认执行」或回复「确认」；可先「编辑计划」修改参数，回复「取消」放弃。");
    } else if (!strcmp(status, "denied")) {
        AfAppend(buf, sizeof(buf), "权限不足，计划未执行。");
        for (i = 0; i < n; i++) {
            cJSON* s = cJSON_GetArrayItem(steps, i);
            if (s && AfJStr(s, "error")[0] && !strcmp(AfJStr(s, "status"), "denied"))
                AfAppend(buf, sizeof(buf), "\n· %s：%s", AfJStr(s, "title"), AfJStr(s, "error"));
        }
    } else if (!strcmp(status, "failed")) {
        if (up[0]) AfAppend(buf, sizeof(buf), "【理解】%s\n", up);
        for (i = 0; i < n; i++) {
            cJSON* s = cJSON_GetArrayItem(steps, i);
            const char* st;
            if (!s) continue;
            st = AfJStr(s, "status");
            if (!strcmp(st, "failed")) {
                AfAppend(buf, sizeof(buf), "· %s：失败（%s）\n", AfJStr(s, "title"), AfJStr(s, "error"));
            } else if (!strcmp(st, "done")) {
                AfAppend(buf, sizeof(buf), "· %s：%.200s\n", AfJStr(s, "title"), AfJStr(s, "result_text"));
            }
        }
        if (AfJStr(plan, "auto_rollback_notes")[0])
            AfAppend(buf, sizeof(buf), "已自动回滚本次已完成的写操作：\n%s", AfJStr(plan, "auto_rollback_notes"));
        AfAppend(buf, sizeof(buf), "执行失败已停止，没有伪造结果。可重试（回复「重试」或点击重试），也可先编辑计划或撤销已执行的写操作。");
    } else if (!strcmp(status, "done")) {
        int any = 0;
        for (i = 0; i < n; i++) {
            cJSON* s = cJSON_GetArrayItem(steps, i);
            const char* st;
            const char* rt;
            if (!s) continue;
            st = AfJStr(s, "status");
            if (!strcmp(st, "done") || !strcmp(st, "undone")) {
                rt = AfJStr(s, "result_text");
                if (AfJNum(s, "undone", 0)) {
                    AfAppend(buf, sizeof(buf), "· %s：已撤销\n", AfJStr(s, "title"));
                    any = 1;
                    continue;
                }
                if (strlen(rt) > 320) {
                    char rt2[340];
                    AfClip(rt2, sizeof(rt2), rt, 300);
                    AfAppend(buf, sizeof(buf), "· %s：%s…\n", AfJStr(s, "title"), rt2);
                } else {
                    AfAppend(buf, sizeof(buf), "· %s：%s\n", AfJStr(s, "title"), rt[0] ? rt : "完成");
                }
                any = 1;
            }
        }
        if (n == 0) {
            const char* pr = AfJStr(plan, "planner_reply");
            if (!pr[0]) pr = AfJStr(plan, "understanding");
            AfAppend(buf, sizeof(buf), "%s", pr[0] ? pr : "已处理。");
        } else if (!any) {
            AfAppend(buf, sizeof(buf), "已处理。");
        }
        if (include_suggestions) {
            cJSON* sug = cJSON_GetObjectItemCaseSensitive(plan, "suggestions");
            if (sug && cJSON_IsArray(sug) && cJSON_GetArraySize(sug) > 0) {
                int k = 0;
                AfAppend(buf, sizeof(buf), "下一步建议：");
                for (i = 0; i < cJSON_GetArraySize(sug) && k < 2; i++) {
                    cJSON* sv = cJSON_GetArrayItem(sug, i);
                    if (sv && cJSON_IsString(sv) && sv->valuestring && sv->valuestring[0]) {
                        AfAppend(buf, sizeof(buf), "%s%s", k ? "；" : "", sv->valuestring);
                        k++;
                    }
                }
            }
        }
    } else if (!strcmp(status, "cancelled")) {
        AfAppend(buf, sizeof(buf), "已取消该计划，未执行任何写操作。");
    } else {
        const char* pr = AfJStr(plan, "planner_reply");
        AfAppend(buf, sizeof(buf), "%s", pr[0] ? pr : "已处理。");
    }
    {
        char* gj = CareGuardEvaluateJson(buf, "output", 0, &guardAct);
        if (gj && guardAct >= 2) {
            Audit(AfJStr(plan, "actor"), "GUARD_BLOCK", "assist_reply", AfJStr(plan, "id"), "care_guard");
            _snprintf(buf, sizeof(buf), "（回复已被办案安全护栏拦截，请人工复核证据与表述后重试）");
        }
        if (gj) free(gj);
    }
    AfSanitizeUtf8(buf);
    AiSanitizeMeta(buf);
    AfCtxSetStr(plan, "reply", buf);
    (void)ctx;
}
static void AfUpdateCtxAfterPlan(AfCtx* ctx, cJSON* plan) {
    cJSON* steps;
    int i, n;
    if (!ctx || !plan) return;
    AfCopy(ctx->last_plan_id, sizeof(ctx->last_plan_id), AfJStr(plan, "id"));
    steps = AfStepsOf(plan);
    n = steps ? cJSON_GetArraySize(steps) : 0;
    for (i = 0; i < n; i++) {
        cJSON* s = cJSON_GetArrayItem(steps, i);
        cJSON* res;
        if (!s || strcmp(AfJStr(s, "status"), "done") != 0) continue;
        res = cJSON_GetObjectItemCaseSensitive(s, "result");
        if (!res || !cJSON_IsObject(res)) continue;
        if (!strcmp(AfJStr(s, "tool"), "open_page")) {
            const char* pl = AfJStr(res, "page_label");
            const char* pg = AfJStr(res, "page");
            if (pl[0] || pg[0]) AfCopy(ctx->page, sizeof(ctx->page), pl[0] ? pl : pg);
            AfCopy(ctx->object_type, sizeof(ctx->object_type), pg);
            AfCopy(ctx->object_id, sizeof(ctx->object_id), AfJStr(res, "highlight_id"));
            AfCopy(ctx->object_label, sizeof(ctx->object_label), AfJStr(res, "highlight_label"));
        }
        {
            const char* jid = AfJStr(res, "job_id");
            if (jid[0] && (!strcmp(AfJStr(s, "tool"), "photo3d.reconstruct") || !strcmp(AfJStr(s, "tool"), "photo3d.status")))
                AfCopy(ctx->last_job_id, sizeof(ctx->last_job_id), jid);
        }
    }
    AfCtxSave(ctx);
}
/* 工具预期结果说明（用于步骤卡"预计结果"与确认知情度） */
static const char* AfToolExpected(const char* tool) {
    static const struct { const char* t; const char* e; } m[] = {
        { "case.summary", "汇总案件进展、缺口/风险与下一步建议" },
        { "case.list", "返回匹配的案件列表" },
        { "evidence.list", "列出案件证据及哈希/状态" },
        { "document.list", "列出案件文书" },
        { "deadline.list", "列出案件期限（含是否超期）" },
        { "property.list", "列出涉案财物" },
        { "person.list", "列出涉案人员" },
        { "annotation.list", "列出案件现场标注" },
        { "todo.list", "列出案件待办任务" },
        { "timeline.list", "查看案件时间线事件" },
        { "photo3d.list", "列出照片3D重建任务" },
        { "photo3d.status", "返回重建任务状态/进度/产出模型" },
        { "world.list", "列出案件实景世界" },
        { "open_page", "打开指定模块页面并高亮目标对象" },
        { "todo.create", "在案件下新建一条待办（可撤销）" },
        { "todo.update", "更新待办状态/标题（可撤销）" },
        { "todo.delete", "删除指定待办" },
        { "deadline.create", "按法定规则登记期限并计算到期时间（可撤销）" },
        { "deadline.done", "把指定期限标记为已完成（可撤销）" },
        { "document.draft", "生成文书草稿（可撤销）" },
        { "document.update", "更新文书标题/正文（可撤销）" },
        { "annotation.create", "新增现场标注（可撤销）" },
        { "timeline.add", "向哈希链时间线追加一条记录（不可撤销）" },
        { "photo3d.reconstruct", "发起照片3D重建任务（可取消）" },
        { "photo3d.cancel", "取消照片3D重建任务" },
        { "world.generate", "根据案件数据与照片生成3D实景世界" },
        { "run_agent", "运行指定业务 Agent 并写入分析结果" },
        { "search", "跨实体返回带来源表与记录 id 的命中结果" },
        { "kg.facts", "返回知识图谱事实（含置信度与来源）" },
        { "audit.recent", "返回最近审计事件" },
        { "portrait.list", "列出案件已保存的模拟画像/还原图（不含图片）" },
        { "portrait.get", "返回单张画像的类型/名称/特征/备注/证据关联" },
        { "portrait.ai_features", "从口述抽取模拟画像结构化特征（不写库）" },
        { "portrait.ai_image", "生成 AI 写实模拟画像（需图像 Key/本地引擎，可如实失败）" },
        { "portrait.ai_refine", "以已保存拼图画像为参考做 AI 写实精修" },
        { "portrait.scene_recon", "生成现场瞬间还原图" },
        { "portrait.save", "保存/更新画像到案件（可存入证据链）" },
        { "portrait.delete", "删除一张已保存画像（不影响已入证据链证据）" },
        { "portrait.config", "查看/更新画像图像生成模型配置（不含密钥）" }
    };
    int i;
    for (i = 0; i < (int)(sizeof(m) / sizeof(m[0])); i++)
        if (!strcmp(m[i].t, tool ? tool : "")) return m[i].e;
    return "执行该工具并返回真实结果";
}
static const char* AfToolTable(const char* tool) {
    if (!strcmp(tool, "case.summary") || !strcmp(tool, "case.list") || !strcmp(tool, "search")) return "cases/evidence/documents/deadlines 等实时表";
    if (!strncmp(tool, "evidence", 8)) return "evidence 表";
    if (!strncmp(tool, "document", 8)) return "documents 表";
    if (!strncmp(tool, "deadline", 8)) return "deadlines 表 + legal_rules 法定规则";
    if (!strncmp(tool, "property", 8)) return "properties 表";
    if (!strncmp(tool, "person", 6)) return "persons / case_persons 表";
    if (!strncmp(tool, "annotation", 10)) return "scene_annotations 表";
    if (!strncmp(tool, "todo", 4)) return "agent_todos 表";
    if (!strncmp(tool, "timeline", 8)) return "case_events 哈希链表";
    if (!strncmp(tool, "photo3d", 7)) return "scene_world_assets / photo3d_jobs 表";
    if (!strncmp(tool, "world", 5)) return "scene_worlds 表";
    if (!strcmp(tool, "open_page")) return "前端界面路由（open_page）";
    if (!strcmp(tool, "run_agent")) return "agents 表 + agent_tasks/blackboard";
    if (!strcmp(tool, "kg.facts")) return "kg_facts 知识图谱事实表";
    if (!strcmp(tool, "audit.recent")) return "audit_events 审计链表";
    if (!strncmp(tool, "portrait.", 9)) return "portrait_sketches 模拟画像表";
    return "案件数据库";
}
/* 为计划内每个步骤补充：依据(basis)、影响对象(impact)、预计结果(expected)、置信度(confidence) */
static void AfDecorateSteps(cJSON* plan, AfCtx* ctx, const char* mode) {
    cJSON* steps = AfStepsOf(plan);
    int i, n = steps ? cJSON_GetArraySize(steps) : 0;
    const char* clevel;
    const char* creason;
    if (!plan) return;
    if (!strcmp(mode ? mode : "", "fallback")) { clevel = "high"; creason = "离线规则确定性匹配（无大模型时本地降级），参数由系统预检校验"; }
    else if (!strcmp(mode ? mode : "", "correction")) { clevel = "high"; creason = "继承上一轮计划并按用户纠正修改参数，已重新解析案件"; }
    else if (!strcmp(mode ? mode : "", "clarify")) { clevel = "high"; creason = "由上一轮澄清槽位补全生成，已合并原指令参数"; }
    else if (!strcmp(mode ? mode : "", "reuse")) { clevel = "high"; creason = "复用历史已执行计划的参数，已重新解析案件与权限"; }
    else if (!strcmp(mode ? mode : "", "suggestion")) { clevel = "high"; creason = "来自真实案件数据缺口规则的主动建议"; }
    else { clevel = "medium"; creason = "大模型规划，参数经工具白名单与执行前预检校验；结果以真实执行数据为准"; }
    for (i = 0; i < n; i++) {
        cJSON* s = cJSON_GetArrayItem(steps, i);
        const char* tool, *risk, *ttl;
        cJSON* ev, *basis;
        cJSON* args;
        char b[420];
        if (!s) continue;
        tool = AfJStr(s, "tool");
        risk = AfJStr(s, "risk");
        if (!risk[0]) risk = AfRiskOf(tool);
        args = cJSON_GetObjectItemCaseSensitive(s, "args");
        ev = cJSON_CreateObject();
        basis = cJSON_CreateArray();
        if (ctx && ctx->case_id[0]) {
            _snprintf(b, sizeof(b), "当前案件：%s %s（cases.id=%s）", ctx->case_no, ctx->case_title, ctx->case_id); b[sizeof(b) - 1] = 0;
            cJSON_AddItemToArray(basis, cJSON_CreateString(b));
        }
        _snprintf(b, sizeof(b), "数据来源：%s", AfToolTable(tool)); b[sizeof(b) - 1] = 0;
        cJSON_AddItemToArray(basis, cJSON_CreateString(b));
        if (args && cJSON_IsObject(args)) {
            const char* idv = AfJStr(args, "id");
            if (idv[0]) { _snprintf(b, sizeof(b), "目标记录 id=%s（来自用户指令/上下文解析）", idv); b[sizeof(b) - 1] = 0; cJSON_AddItemToArray(basis, cJSON_CreateString(b)); }
        }
        if (ctx && ctx->page[0]) {
            _snprintf(b, sizeof(b), "当前界面上下文：页面=%s%s%s", ctx->page,
                      ctx->object_label[0] ? "，对象=" : "", ctx->object_label[0] ? ctx->object_label : "");
            b[sizeof(b) - 1] = 0; cJSON_AddItemToArray(basis, cJSON_CreateString(b));
        }
        cJSON_AddItemToObject(ev, "basis", basis);
        cJSON_AddStringToObject(ev, "expected", AfToolExpected(tool));
        if (!strcmp(risk, "read")) cJSON_AddStringToObject(ev, "impact", "仅读取查询，不修改任何数据");
        else if (!strcmp(risk, "ui")) cJSON_AddStringToObject(ev, "impact", "仅切换界面并高亮对象，不修改数据");
        else {
            char ib[300];
            ttl = AfJStr(s, "title");
            _snprintf(ib, sizeof(ib), "将在案件 %s 中写入/修改：%s（写入 %s；需确认后执行，可撤销/可回溯）",
                      ctx && ctx->case_title[0] ? ctx->case_title : (ctx && ctx->case_id[0] ? ctx->case_id : "当前案件"),
                      ttl[0] ? ttl : tool, AfToolTable(tool));
            ib[sizeof(ib) - 1] = 0;
            cJSON_AddStringToObject(ev, "impact", ib);
        }
        cJSON_AddStringToObject(ev, "confidence", clevel);
        cJSON_AddStringToObject(ev, "confidence_reason", creason);
        cJSON_DeleteItemFromObjectCaseSensitive(s, "evidence");
        cJSON_AddItemToObject(s, "evidence", ev);
    }
}

/* 预检：找出缺失必填参数并生成澄清槽位；返回 1 表示需要用户补充 */
static int AfStepMissingSlot(cJSON* s, AfCtx* ctx, char* slot, int scap, char* question, int qcap, cJSON** opts) {
    const char* tool = AfJStr(s, "tool");
    cJSON* args = cJSON_GetObjectItemCaseSensitive(s, "args");
    cJSON* opt = NULL;
    slot[0] = 0; question[0] = 0;
    if (opts) *opts = NULL;
    if (!args || !cJSON_IsObject(args)) args = NULL;
    if (!strcmp(tool, "deadline.create")) {
        if (!args || !AfJStr(args, "type")[0]) {
            AfCopy(slot, scap, "type");
            AfCopy(question, qcap, "需要登记哪种强制措施期限？请选择或回复类型");
            opt = cJSON_CreateArray();
            cJSON_AddItemToArray(opt, cJSON_CreateString("传唤"));
            cJSON_AddItemToArray(opt, cJSON_CreateString("拘传"));
            cJSON_AddItemToArray(opt, cJSON_CreateString("刑事拘留"));
            cJSON_AddItemToArray(opt, cJSON_CreateString("逮捕"));
            cJSON_AddItemToArray(opt, cJSON_CreateString("取保候审"));
            cJSON_AddItemToArray(opt, cJSON_CreateString("监视居住"));
        }
    } else if (!strcmp(tool, "todo.create")) {
        if (!args || !AfJStr(args, "title")[0]) {
            AfCopy(slot, scap, "title");
            AfCopy(question, qcap, "要新建什么内容的待办？请直接回复待办标题");
        }
    } else if (!strcmp(tool, "deadline.done")) {
        if (!args || (!AfJStr(args, "id")[0] && !AfJStr(args, "type")[0])) {
            sqlite3_stmt* st = NULL;
            AfCopy(slot, scap, "type");
            AfCopy(question, qcap, "要完成哪一个期限？可回复期限类型或直接选择");
            opt = cJSON_CreateArray();
            if (ctx && ctx->case_id[0]) {
                DbLock();
                if (g_db && S.prepare_v2(g_db, "SELECT DISTINCT COALESCE(node_type,'') FROM deadlines WHERE case_id=? AND status<>'DONE' AND COALESCE(node_type,'')<>'' LIMIT 6", -1, &st, NULL) == SQLITE_OK) {
                    S.bind_text(st, 1, ctx->case_id, -1, SQLITE_TRANSIENT);
                    while (S.step(st) == SQLITE_ROW) cJSON_AddItemToArray(opt, cJSON_CreateString(AfTxt(st, 0)));
                    S.finalize(st);
                }
                DbUnlock();
            }
            if (cJSON_GetArraySize(opt) == 0) { cJSON_Delete(opt); opt = NULL; }
        }
    } else if (!strcmp(tool, "annotation.create")) {
        if (!args || !AfJStr(args, "label")[0]) {
            AfCopy(slot, scap, "label");
            AfCopy(question, qcap, "要给这个现场标注起什么名称？请直接回复");
        }
    } else if (!strcmp(tool, "timeline.add")) {
        if (!args || (!AfJStr(args, "detail")[0] && !AfJStr(args, "text")[0])) {
            AfCopy(slot, scap, "detail");
            AfCopy(question, qcap, "要记录到时间线的具体内容是什么？");
        }
    } else if (!strcmp(tool, "document.update")) {
        if (!args || !AfJStr(args, "id")[0]) {
            AfCopy(slot, scap, "id");
            AfCopy(question, qcap, "要修改哪一份文书？请提供文书标题或 id");
        }
    } else if (!strcmp(tool, "search")) {
        if (!args || !AfJStr(args, "q")[0]) {
            AfCopy(slot, scap, "q");
            AfCopy(question, qcap, "想搜索什么关键词？");
        }
    } else if (!strcmp(tool, "run_agent")) {
        if (!args || (!AfJStr(args, "agent")[0] && !AfJStr(args, "code")[0])) {
            AfCopy(slot, scap, "agent");
            AfCopy(question, qcap, "要运行哪个业务 Agent？例如：受立案、证据、期限、文书、情报、审讯");
        }
    }
    if (opts) *opts = opt; else if (opt) cJSON_Delete(opt);
    return slot[0] ? 1 : 0;
}
/* 执行前预检与风险摘要；返回 1 表示需澄清（已写入 plan 的 clarify/status） */
static int AfPreflightPlan(cJSON* plan, AfCtx* ctx) {
    cJSON* steps = AfStepsOf(plan);
    int i, n = steps ? cJSON_GetArraySize(steps) : 0;
    int reads = 0, writes = 0, ui = 0, irreversible = 0;
    cJSON* riskObj = cJSON_CreateObject();
    cJSON* writeList = cJSON_CreateArray();
    char slot[32] = "", question[400] = "", argsjs[2000] = "";
    cJSON* opts = NULL;
    cJSON* clarify = NULL;
    if (!plan || !steps) { cJSON_Delete(riskObj); cJSON_Delete(writeList); return 0; }
    for (i = 0; i < n; i++) {
        cJSON* s = cJSON_GetArrayItem(steps, i);
        const char* risk;
        cJSON* mslot = NULL;
        if (!s) continue;
        risk = AfJStr(s, "risk");
        if (!risk[0]) risk = AfRiskOf(AfJStr(s, "tool"));
        if (!strcmp(risk, "write")) {
            char wb[240];
            writes++;
            if (!strcmp(AfJStr(s, "tool"), "timeline.add") || !strcmp(AfJStr(s, "tool"), "world.generate")) irreversible = 1;
            _snprintf(wb, sizeof(wb), "%s（%s）", AfJStr(s, "title"), AfJStr(s, "tool")); wb[sizeof(wb) - 1] = 0;
            cJSON_AddItemToArray(writeList, cJSON_CreateString(wb));
        } else if (!strcmp(risk, "ui")) ui++;
        else reads++;
        if (!slot[0] && !strcmp(AfJStr(s, "status"), "pending")) {
            cJSON* args = cJSON_GetObjectItemCaseSensitive(s, "args");
            if (AfStepMissingSlot(s, ctx, slot, sizeof(slot), question, sizeof(question), &opts)) {
                mslot = args ? cJSON_Duplicate(args, 1) : cJSON_CreateObject();
                clarify = cJSON_CreateObject();
                cJSON_AddStringToObject(clarify, "slot", slot);
                cJSON_AddStringToObject(clarify, "tool", AfJStr(s, "tool"));
                cJSON_AddItemToObject(clarify, "args", mslot);
                cJSON_AddStringToObject(clarify, "question", question);
                cJSON_AddStringToObject(clarify, "raw_text", AfJStr(plan, "raw_text"));
                cJSON_AddNumberToObject(clarify, "step_idx", AfJNum(s, "idx", i));
                if (opts) cJSON_AddItemToObject(clarify, "options", opts);
                opts = NULL;
            }
        } else if (slot[0] && !strcmp(AfJStr(s, "tool"), "deadline.create")) {
            /* 后续步骤同类型补充提示 */
        }
    }
    if (opts) { cJSON_Delete(opts); opts = NULL; }
    cJSON_AddNumberToObject(riskObj, "reads", reads);
    cJSON_AddNumberToObject(riskObj, "writes", writes);
    cJSON_AddNumberToObject(riskObj, "ui", ui);
    cJSON_AddBoolToObject(riskObj, "irreversible", irreversible);
    cJSON_AddItemToObject(riskObj, "write_steps", writeList);
    {
        char sum[500];
        if (!writes) _snprintf(sum, sizeof(sum), "只读计划：%d 个查询/界面步骤，不修改任何数据", reads + ui);
        else _snprintf(sum, sizeof(sum), "含 %d 个写操作（需确认后执行；%s），%d 个查询步骤", writes, irreversible ? "存在不可撤销步骤" : "可撤销", reads + ui);
        sum[sizeof(sum) - 1] = 0;
        cJSON_AddStringToObject(riskObj, "summary", sum);
    }
    cJSON_DeleteItemFromObjectCaseSensitive(plan, "risk_summary");
    cJSON_AddItemToObject(plan, "risk_summary", riskObj);
    if (!clarify) { cJSON_DeleteItemFromObjectCaseSensitive(plan, "clarify"); return 0; }
    AfCtxSetStr(plan, "status", "clarifying");
    {
        char rb[700];
        _snprintf(rb, sizeof(rb), "执行前自检发现缺少必要信息：%s。\n请直接回复补充内容（也可点击下方选项），我会在原计划上继续。", question);
        rb[sizeof(rb) - 1] = 0;
        AfCtxSetStr(plan, "reply", rb);
        AfCtxSetStr(plan, "understanding", AfJStr(plan, "understanding"));
        AfCtxSetStr(plan, "intent", "clarify");
    }
    cJSON_DeleteItemFromObjectCaseSensitive(plan, "clarify");
    cJSON_AddItemToObject(plan, "clarify", clarify);
    (void)argsjs;
    return 1;
}
/* 执行后校验：对直接写库的工具核对记录是否存在/状态是否符合；-1=不适用 */
static int AfVerifyStep(cJSON* s, const char* tool, cJSON* res) {
    const char* id = AfJStr(res, "id");
    if (!res || !id[0]) return -1;
    if (!strcmp(tool, "todo.create") || !strcmp(tool, "document.draft") || !strcmp(tool, "annotation.create")) {
        const char* tbl = !strcmp(tool, "todo.create") ? "agent_todos" : (!strcmp(tool, "document.draft") ? "documents" : "scene_annotations");
        char sql[128];
        _snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM %s WHERE id=?", tbl);
        return AfI1(sql, id) > 0 ? 1 : 0;
    }
    if (!strcmp(tool, "todo.delete")) {
        return AfI1("SELECT COUNT(*) FROM agent_todos WHERE id=?", id) == 0 ? 1 : 0;
    }
    if (!strcmp(tool, "todo.update")) {
        char* st = AfS1("SELECT COALESCE(status,'') FROM agent_todos WHERE id=?", id);
        int okv = st && !strcmp(st, AfJStr(res, "status"));
        free(st);
        return okv ? 1 : 0;
    }
    if (!strcmp(tool, "deadline.create")) {
        return AfI1("SELECT COUNT(*) FROM deadlines WHERE id=?", id) > 0 ? 1 : 0;
    }
    if (!strcmp(tool, "deadline.done")) {
        char* st = AfS1("SELECT COALESCE(status,'') FROM deadlines WHERE id=?", id);
        int okv = st && !strcmp(st, "DONE");
        free(st);
        return okv ? 1 : 0;
    }
    if (!strcmp(tool, "document.update")) {
        return AfI1("SELECT COUNT(*) FROM documents WHERE id=?", id) > 0 ? 1 : 0;
    }
    (void)s;
    return -1;
}
/* 失败确定性修复：只做参数级修补与定位策略替换，不编造数据；返回 1 表示参数已被修改 */
static int AfTryRepairArgs(const char* tool, cJSON* args, const char* err, const char* def_case, char* note, int ncap) {
    int changed = 0;
    const char* e = err ? err : "";
    note[0] = 0;
    if (!args) return 0;
    if (def_case && def_case[0] && !strcmp(AfJStr(args, "case_id"), "") && AfFindTool(tool) && AfFindTool(tool)->uses_case) {
        cJSON_DeleteItemFromObjectCaseSensitive(args, "case_id");
        cJSON_AddStringToObject(args, "case_id", def_case);
        changed = 1; AfAppend(note, ncap, "补全默认案件参数；");
    }
    if (!strcmp(tool, "deadline.create")) {
        const char* ty = AfJStr(args, "type");
        if (strstr(ty, "取保") && strcmp(ty, "取保候审")) { cJSON_DeleteItemFromObjectCaseSensitive(args, "type"); cJSON_AddStringToObject(args, "type", "取保候审"); changed = 1; AfAppend(note, ncap, "期限类型规范为取保候审；"); }
        else if (strstr(ty, "居住") && strcmp(ty, "监视居住")) { cJSON_DeleteItemFromObjectCaseSensitive(args, "type"); cJSON_AddStringToObject(args, "type", "监视居住"); changed = 1; AfAppend(note, ncap, "期限类型规范为监视居住；"); }
    }
    if (!strcmp(tool, "deadline.done") && strstr(e, "期限不存在") && AfJStr(args, "id")[0]) {
        cJSON_DeleteItemFromObjectCaseSensitive(args, "id");
        changed = 1; AfAppend(note, ncap, "改为按类型/最近未完成期限重新定位；");
    }
    if (!strcmp(tool, "todo.update") && strstr(e, "待办不存在") && AfJStr(args, "id")[0]) {
        cJSON_DeleteItemFromObjectCaseSensitive(args, "id");
        changed = 1; AfAppend(note, ncap, "改为按关键词/最近未完成待办重新定位；");
    }
    if (!strcmp(tool, "deadline.create") && (strstr(e, "不支持的强制措施类型") || strstr(e, "期限计算失败"))) {
        const char* ty = AfJStr(args, "type");
        if (strstr(ty, "拘留")) { cJSON_DeleteItemFromObjectCaseSensitive(args, "type"); cJSON_AddStringToObject(args, "type", "刑事拘留"); changed = 1; AfAppend(note, ncap, "期限类型规范为刑事拘留；"); }
    }
    if (changed && !strcmp(e, "案件不存在") && def_case && def_case[0]) {
        cJSON_DeleteItemFromObjectCaseSensitive(args, "case_id");
        cJSON_AddStringToObject(args, "case_id", def_case);
    }
    return changed;
}

/* 执行计划：allow_writes=1 时执行写步骤；0 时遇到写步骤转 pending_confirm 并停止。返回 1 表示全部完成 */
static int AfExecutePlan(cJSON* plan, AfCtx* ctx, int allow_writes) {
    cJSON* steps = AfStepsOf(plan);
    int i, n = steps ? cJSON_GetArraySize(steps) : 0;
    int pending_write = 0, failed = 0, denied = 0, auto_rolled = 0;
    int viewer = ctx && !strcmp(ctx->role, "viewer");
    char at[32];
    if (!plan) return 0;
    if (!strcmp(AfJStr(plan, "status"), "clarifying")) return 0;
    if (!steps || n == 0) {
        AfCtxSetStr(plan, "status", "done");
        NowStr(at, sizeof(at));
        AfCtxSetStr(plan, "finished_at", at);
        return 1;
    }
    for (i = 0; i < n; i++) {
        cJSON* s = cJSON_GetArrayItem(steps, i);
        const char* tool, *risk, *st;
        cJSON* args, *res = NULL, *undo = NULL;
        char text[4096], err[400];
        int ok, attempt = 0, verified = -1;
        if (!s) continue;
        st = AfJStr(s, "status");
        if (!strcmp(st, "done") || !strcmp(st, "undone")) continue;
        if (!strcmp(st, "denied")) { denied = 1; break; }
        tool = AfJStr(s, "tool");
        risk = AfJStr(s, "risk");
        if (!risk[0]) { risk = AfRiskOf(tool); AfCtxSetStr(s, "risk", risk); }
        if (!strcmp(risk, "write")) {
            if (viewer) {
                AfCtxSetStr(s, "status", "denied");
                AfCtxSetStr(s, "error", "权限不足：只读账号（viewer）不允许写操作");
                Audit(ctx->user, "RBAC_DENIED", "assist_plan", AfJStr(plan, "id"), tool);
                denied = 1;
                break;
            }
            if (!allow_writes) {
                AfCtxSetStr(s, "status", "pending_confirm");
                pending_write = 1;
                break;
            }
        }
        NowStr(at, sizeof(at));
        AfCtxSetStr(s, "started_at", at);
        AfCtxSetStr(s, "status", "running");
        args = cJSON_GetObjectItemCaseSensitive(s, "args");
        if (!args) args = cJSON_CreateObject();
        text[0] = 0; err[0] = 0;
        ok = AfExecTool(tool, args, ctx ? ctx->case_id : "", ctx ? ctx->user : "admin", &res, text, sizeof(text), &undo, err, sizeof(err));
        if (!ok && attempt == 0) {
            char note[300] = "";
            char errcopy[400];
            AfCopy(errcopy, sizeof(errcopy), err);
            if (undo) { cJSON_Delete(undo); undo = NULL; }
            if (res) { cJSON_Delete(res); res = NULL; }
            if (AfTryRepairArgs(tool, args, errcopy, ctx ? ctx->case_id : "", note, sizeof(note))) {
                attempt = 1;
                text[0] = 0; err[0] = 0;
                ok = AfExecTool(tool, args, ctx ? ctx->case_id : "", ctx ? ctx->user : "admin", &res, text, sizeof(text), &undo, err, sizeof(err));
                AfCtxSetStr(s, "auto_fixed", "1");
                AfCtxSetStr(s, "auto_fix_note", note);
                AfAppendCaseEvent(ctx ? ctx->case_id : "", ctx ? ctx->user : "admin", "助手自动修复",
                                  note[0] ? note : "参数修复后重试", at);
                Audit(ctx ? ctx->user : "admin", "ASSIST_AUTO_FIX", "assist_plan", AfJStr(plan, "id"), tool);
                {
                    cJSON* ev = cJSON_GetObjectItemCaseSensitive(s, "evidence");
                    if (ev && cJSON_IsObject(ev)) {
                        cJSON* basis = cJSON_GetObjectItemCaseSensitive(ev, "basis");
                        if (basis && cJSON_IsArray(basis)) {
                            char fb[300];
                            _snprintf(fb, sizeof(fb), "自动修复：%s（重试 %s）", note, ok ? "成功" : "仍失败"); fb[sizeof(fb) - 1] = 0;
                            cJSON_AddItemToArray(basis, cJSON_CreateString(fb));
                        }
                    }
                }
            }
        }
        {
            char fin[32];
            NowStr(fin, sizeof(fin));
            AfCtxSetStr(s, "finished_at", fin);
        }
        if (ok) {
            verified = AfVerifyStep(s, tool, res);
            if (verified == 0) {
                ok = 0;
                AfCopy(err, sizeof(err), "执行后校验失败：数据库未找到预期记录/状态未变更");
                verified = -1;
            }
        }
        if (ok) {
            AfCtxSetStr(s, "status", "done");
            AfCtxSetStr(s, "error", "");
            AfCtxSetStr(s, "result_text", text);
            if (verified == 1) {
                cJSON_DeleteItemFromObjectCaseSensitive(s, "verified");
                cJSON_AddBoolToObject(s, "verified", 1);
            }
            if (res) {
                cJSON_DeleteItemFromObjectCaseSensitive(s, "result");
                cJSON_AddItemToObject(s, "result", res);
            }
            if (undo) {
                cJSON_DeleteItemFromObjectCaseSensitive(s, "undo");
                cJSON_AddItemToObject(s, "undo", undo);
            }
            if (!strcmp(tool, "open_page")) {
                Audit(ctx ? ctx->user : "admin", "ASSIST_UI_OPEN", "assist_plan", AfJStr(plan, "id"),
                      AfJStr(res, "page"));
                if (ctx && res) {
                    const char* pl = AfJStr(res, "page_label");
                    const char* pg = AfJStr(res, "page");
                    if (pl[0]) AfCopy(ctx->page, sizeof(ctx->page), pl);
                    AfCopy(ctx->object_type, sizeof(ctx->object_type), pg);
                    AfCopy(ctx->object_id, sizeof(ctx->object_id), AfJStr(res, "highlight_id"));
                    AfCopy(ctx->object_label, sizeof(ctx->object_label), AfJStr(res, "highlight_label"));
                }
            }
            if (!strcmp(tool, "photo3d.reconstruct") && res && ctx) {
                const char* jid = AfJStr(res, "job_id");
                if (jid[0]) AfCopy(ctx->last_job_id, sizeof(ctx->last_job_id), jid);
            }
        } else {
            AfCtxSetStr(s, "status", "failed");
            AfCtxSetStr(s, "error", err[0] ? err : "工具执行失败");
            {
                cJSON* ev = cJSON_GetObjectItemCaseSensitive(s, "evidence");
                if (ev && cJSON_IsObject(ev)) {
                    cJSON* basis = cJSON_GetObjectItemCaseSensitive(ev, "basis");
                    if (basis && cJSON_IsArray(basis)) {
                        char fb[420];
                        _snprintf(fb, sizeof(fb), "执行失败原因：%.200s（未编造结果，已停止后续步骤）", AfJStr(s, "error"));
                        fb[sizeof(fb) - 1] = 0;
                        cJSON_AddItemToArray(basis, cJSON_CreateString(fb));
                    }
                }
            }
            failed = 1;
            break;
        }
    }
    /* 部分写成功但后续失败：自动补偿回滚本次已完成的写操作，避免留下半成品状态 */
    if (failed && allow_writes && !denied) {
        char notes[1600] = "";
        int j;
        for (j = n - 1; j >= 0; j--) {
            cJSON* s = cJSON_GetArrayItem(steps, j);
            cJSON* u;
            char msg[300] = "";
            if (!s) continue;
            if (strcmp(AfJStr(s, "status"), "done") != 0) continue;
            if (AfJNum(s, "undone", 0)) continue;
            if (strcmp(AfJStr(s, "risk"), "write") != 0) continue;
            u = cJSON_GetObjectItemCaseSensitive(s, "undo");
            if (!u || !cJSON_IsObject(u)) continue;
            if (AfApplyStepUndo(s, ctx ? ctx->user : "admin", msg, sizeof(msg))) {
                auto_rolled++;
                AfAppend(notes, sizeof(notes), "· 已回滚「%s」：%s\n", AfJStr(s, "title"), msg);
            } else {
                AfAppend(notes, sizeof(notes), "· 回滚「%s」未成功：%s\n", AfJStr(s, "title"), msg);
            }
        }
        if (auto_rolled > 0) {
            cJSON_DeleteItemFromObjectCaseSensitive(plan, "auto_rolled_back");
            cJSON_AddBoolToObject(plan, "auto_rolled_back", 1);
            AfCtxSetStr(plan, "auto_rollback_notes", notes);
            Audit(ctx ? ctx->user : "admin", "ASSIST_AUTO_ROLLBACK", "assist_plan", AfJStr(plan, "id"), notes);
        }
    }
    NowStr(at, sizeof(at));
    if (denied) AfCtxSetStr(plan, "status", "denied");
    else if (failed) AfCtxSetStr(plan, "status", "failed");
    else if (pending_write) AfCtxSetStr(plan, "status", "awaiting_confirm");
    else {
        AfCtxSetStr(plan, "status", "done");
        AfCtxSetStr(plan, "finished_at", at);
    }
    return (!denied && !failed && !pending_write);
}
static cJSON* AfNewPlan(const char* session_id, const char* case_id, const char* source, const char* raw_text,
                        const char* transcript, const char* actor, const char* role) {
    cJSON* p = cJSON_CreateObject();
    char id[64], at[32];
    NewId("plan", id, sizeof(id));
    NowStr(at, sizeof(at));
    cJSON_AddStringToObject(p, "id", id);
    cJSON_AddStringToObject(p, "session_id", session_id ? session_id : "");
    cJSON_AddStringToObject(p, "case_id", case_id ? case_id : "");
    cJSON_AddStringToObject(p, "source", source ? source : "text");
    cJSON_AddStringToObject(p, "raw_text", raw_text ? raw_text : "");
    cJSON_AddStringToObject(p, "transcript", transcript ? transcript : "");
    cJSON_AddStringToObject(p, "actor", actor ? actor : "admin");
    cJSON_AddStringToObject(p, "role", role ? role : "admin");
    cJSON_AddStringToObject(p, "status", "pending");
    cJSON_AddStringToObject(p, "mode", "fallback");
    cJSON_AddStringToObject(p, "intent", "task");
    cJSON_AddStringToObject(p, "understanding", "");
    cJSON_AddStringToObject(p, "reply", "");
    cJSON_AddStringToObject(p, "planner_reply", "");
    cJSON_AddStringToObject(p, "undo_state", "");
    cJSON_AddStringToObject(p, "confirmed_by", "");
    cJSON_AddStringToObject(p, "confirmed_at", "");
    cJSON_AddNumberToObject(p, "retry_count", 0);
    cJSON_AddStringToObject(p, "created_at", at);
    cJSON_AddStringToObject(p, "updated_at", at);
    cJSON_AddStringToObject(p, "finished_at", "");
    return p;
}
static cJSON* AfPlanRespJson(cJSON* plan, AfCtx* ctx, int with_suggestions) {
    cJSON* r = cJSON_CreateObject();
    cJSON* steps = AfStepsOf(plan);
    cJSON* outSteps = cJSON_CreateArray();
    cJSON* ui = cJSON_CreateArray();
    int i, n = steps ? cJSON_GetArraySize(steps) : 0;
    int confirmable = 0, undoable = 0;
    if (!r) return NULL;
    cJSON_AddBoolToObject(r, "ok", 1);
    cJSON_AddStringToObject(r, "plan_id", AfJStr(plan, "id"));
    cJSON_AddStringToObject(r, "session_id", AfJStr(plan, "session_id"));
    cJSON_AddStringToObject(r, "case_id", AfJStr(plan, "case_id"));
    if (ctx) cJSON_AddStringToObject(r, "case_title", ctx->case_title);
    cJSON_AddStringToObject(r, "status", AfJStr(plan, "status"));
    cJSON_AddStringToObject(r, "mode", AfJStr(plan, "mode"));
    cJSON_AddStringToObject(r, "source", AfJStr(plan, "source"));
    cJSON_AddStringToObject(r, "intent", AfJStr(plan, "intent"));
    cJSON_AddStringToObject(r, "understanding", AfJStr(plan, "understanding"));
    cJSON_AddStringToObject(r, "reply", AfJStr(plan, "reply"));
    cJSON_AddStringToObject(r, "undo_state", AfJStr(plan, "undo_state"));
    cJSON_AddStringToObject(r, "created_at", AfJStr(plan, "created_at"));
    cJSON_AddStringToObject(r, "updated_at", AfJStr(plan, "updated_at"));
    {
        cJSON* conf = cJSON_GetObjectItemCaseSensitive(plan, "confidence");
        cJSON* pre = cJSON_GetObjectItemCaseSensitive(plan, "risk_summary");
        cJSON* cl = cJSON_GetObjectItemCaseSensitive(plan, "clarify");
        if (conf && cJSON_IsObject(conf)) cJSON_AddItemToObject(r, "confidence", cJSON_Duplicate(conf, 1));
        if (pre && cJSON_IsObject(pre)) cJSON_AddItemToObject(r, "risk_summary", cJSON_Duplicate(pre, 1));
        if (cl && cJSON_IsObject(cl)) cJSON_AddItemToObject(r, "clarify", cJSON_Duplicate(cl, 1));
        if (AfJStr(plan, "auto_rollback_notes")[0]) cJSON_AddStringToObject(r, "auto_rollback_notes", AfJStr(plan, "auto_rollback_notes"));
        if (cJSON_GetObjectItemCaseSensitive(plan, "auto_rolled_back")) cJSON_AddBoolToObject(r, "auto_rolled_back", 1);
        if (AfJStr(plan, "corrected_from")[0]) cJSON_AddStringToObject(r, "corrected_from", AfJStr(plan, "corrected_from"));
        if (AfJStr(plan, "reused_from")[0]) cJSON_AddStringToObject(r, "reused_from", AfJStr(plan, "reused_from"));
    }
    for (i = 0; i < n; i++) {
        cJSON* s = cJSON_GetArrayItem(steps, i);
        cJSON* o;
        cJSON* args, *res;
        cJSON* ev;
        const char* st;
        if (!s) continue;
        st = AfJStr(s, "status");
        o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "idx", AfJNum(s, "idx", i));
        cJSON_AddStringToObject(o, "tool", AfJStr(s, "tool"));
        cJSON_AddStringToObject(o, "title", AfJStr(s, "title"));
        cJSON_AddStringToObject(o, "risk", AfJStr(s, "risk"));
        cJSON_AddStringToObject(o, "status", st);
        args = cJSON_GetObjectItemCaseSensitive(s, "args");
        cJSON_AddItemToObject(o, "args", args ? cJSON_Duplicate(args, 1) : cJSON_CreateObject());
        cJSON_AddStringToObject(o, "result_text", AfJStr(s, "result_text"));
        cJSON_AddStringToObject(o, "error", AfJStr(s, "error"));
        cJSON_AddNumberToObject(o, "undone", AfJNum(s, "undone", 0));
        cJSON_AddBoolToObject(o, "undoable", cJSON_GetObjectItemCaseSensitive(s, "undo") != NULL && !AfJNum(s, "undone", 0) && !strcmp(st, "done"));
        cJSON_AddStringToObject(o, "started_at", AfJStr(s, "started_at"));
        cJSON_AddStringToObject(o, "finished_at", AfJStr(s, "finished_at"));
        if (cJSON_GetObjectItemCaseSensitive(s, "auto_fixed")) {
            cJSON_AddBoolToObject(o, "auto_fixed", 1);
            cJSON_AddStringToObject(o, "auto_fix_note", AfJStr(s, "auto_fix_note"));
        }
        {
            cJSON* vf = cJSON_GetObjectItemCaseSensitive(s, "verified");
            if (vf) {
                int vv = cJSON_IsBool(vf) ? (cJSON_IsTrue(vf) ? 1 : 0) : (AfJNum(s, "verified", 0) ? 1 : 0);
                cJSON_AddBoolToObject(o, "verified", vv);
            }
        }
        ev = cJSON_GetObjectItemCaseSensitive(s, "evidence");
        if (ev && cJSON_IsObject(ev)) cJSON_AddItemToObject(o, "evidence", cJSON_Duplicate(ev, 1));
        res = cJSON_GetObjectItemCaseSensitive(s, "result");
        if (res && cJSON_IsObject(res)) {
            char* rj = AfPrint(res);
            if (rj && strlen(rj) < 8000) {
                cJSON_AddItemToObject(o, "result", cJSON_Duplicate(res, 1));
            }
            free(rj);
        }
        if (!strcmp(st, "pending_confirm")) confirmable = 1;
        if (!strcmp(AfJStr(s, "risk"), "write") && !strcmp(st, "done") && !AfJNum(s, "undone", 0) &&
            cJSON_GetObjectItemCaseSensitive(s, "undo")) undoable = 1;
        if (!strcmp(AfJStr(s, "tool"), "open_page") && !strcmp(st, "done") && res && cJSON_IsObject(res)) {
            cJSON* u = cJSON_CreateObject();
            cJSON_AddStringToObject(u, "type", "open_page");
            cJSON_AddStringToObject(u, "page", AfJStr(res, "page"));
            cJSON_AddStringToObject(u, "page_label", AfJStr(res, "page_label"));
            cJSON_AddStringToObject(u, "case_id", AfJStr(res, "case_id"));
            cJSON_AddStringToObject(u, "case_title", ctx ? ctx->case_title : "");
            cJSON_AddStringToObject(u, "case_no", AfJStr(res, "case_no"));
            cJSON_AddStringToObject(u, "highlight_id", AfJStr(res, "highlight_id"));
            cJSON_AddStringToObject(u, "highlight_label", AfJStr(res, "highlight_label"));
            cJSON_AddItemToArray(ui, u);
        }
        cJSON_AddItemToArray(outSteps, o);
    }
    cJSON_AddBoolToObject(r, "confirmable", confirmable);
    cJSON_AddBoolToObject(r, "undoable", undoable);
    cJSON_AddItemToObject(r, "steps", outSteps);
    cJSON_AddItemToObject(r, "ui", ui);
    if (with_suggestions && AfJStr(plan, "case_id")[0]) {
        int okSig = 0;
        cJSON* sug = AfBuildSuggestions(AfJStr(plan, "case_id"), AfJStr(plan, "session_id"), 1, &okSig);
        cJSON_AddItemToObject(r, "suggestions", sug ? sug : cJSON_CreateArray());
    } else {
        cJSON_AddItemToObject(r, "suggestions", cJSON_CreateArray());
    }
    if (ctx) {
        cJSON* co = cJSON_CreateObject();
        cJSON_AddStringToObject(co, "case_id", ctx->case_id);
        cJSON_AddStringToObject(co, "case_title", ctx->case_title);
        cJSON_AddStringToObject(co, "page", ctx->page);
        cJSON_AddStringToObject(co, "object_type", ctx->object_type);
        cJSON_AddStringToObject(co, "object_id", ctx->object_id);
        cJSON_AddStringToObject(co, "object_label", ctx->object_label);
        cJSON_AddStringToObject(co, "last_plan_id", ctx->last_plan_id);
        cJSON_AddStringToObject(co, "last_job_id", ctx->last_job_id);
        cJSON_AddStringToObject(co, "session_id", ctx->session_id);
        cJSON_AddItemToObject(r, "context", co);
    }
    return r;
}
static char* AfPlanRespPrint(cJSON* plan, AfCtx* ctx, int with_suggestions) {
    cJSON* r = AfPlanRespJson(plan, ctx, with_suggestions);
    char* js;
    if (!r) return NULL;
    js = AfPrint(r);
    cJSON_Delete(r);
    return js;
}
static cJSON* AfConfirmPlan(const char* plan_id, int approve, const char* user, const char* role_in) {
    cJSON* plan = AfLoadPlan(plan_id);
    AfCtx ctx;
    char role[24];
    if (!plan) return NULL;
    AfNormalizeRole(role_in, role, sizeof(role));
    AfCtxLoad(&ctx, user && user[0] ? user : AfJStr(plan, "actor"));
    if (AfJStr(plan, "case_id")[0]) AfCopy(ctx.case_id, sizeof(ctx.case_id), AfJStr(plan, "case_id"));
    AfCtxFillCase(&ctx);
    if (AfJStr(plan, "session_id")[0]) AfCopy(ctx.session_id, sizeof(ctx.session_id), AfJStr(plan, "session_id"));
    AfCopy(ctx.role, sizeof(ctx.role), role);
    AfCopy(ctx.user, sizeof(ctx.user), user && user[0] ? user : "admin");
    if (!approve) {
        char at[32]; NowStr(at, sizeof(at));
        AfCtxSetStr(plan, "status", "cancelled");
        AfCtxSetStr(plan, "reply", "已取消该计划，未执行任何写操作。");
        AfCtxSetStr(plan, "finished_at", at);
        Audit(ctx.user, "ASSIST_CANCEL", "assist_plan", plan_id, "cancelled");
        AfSavePlan(plan);
        AfLogAction(AfJStr(plan, "session_id"), AfJStr(plan, "case_id"), AfJStr(plan, "source"),
                    AfJStr(plan, "raw_text"), AfJStr(plan, "transcript"), AfJStr(plan, "intent"), plan_id,
                    "assist.plan.cancel", "cancelled", AfJStr(plan, "reply"), "{}", ctx.user);
        AfCtxFree(&ctx);
        return plan;
    }
    if (!strcmp(AfJStr(plan, "status"), "done")) {
        AfComposeReply(plan, &ctx, 1);
        AfSavePlan(plan); /* 回复已重新生成，落库以保证后续按 id 重新读取时一致 */
        AfCtxFree(&ctx);
        return plan;
    }
    if (!strcmp(role, "viewer")) {
        cJSON* steps = AfStepsOf(plan);
        int i, n = steps ? cJSON_GetArraySize(steps) : 0;
        for (i = 0; i < n; i++) {
            cJSON* s = cJSON_GetArrayItem(steps, i);
            if (s && !strcmp(AfJStr(s, "risk"), "write") && strcmp(AfJStr(s, "status"), "done") != 0) {
                AfCtxSetStr(s, "status", "denied");
                AfCtxSetStr(s, "error", "权限不足：只读账号（viewer）不允许写操作");
            }
        }
        AfCtxSetStr(plan, "status", "denied");
        AfCtxSetStr(plan, "reply", "权限不足：只读账号（viewer）不允许执行写操作。");
        Audit(ctx.user, "RBAC_DENIED", "assist_plan", plan_id, "viewer_confirm");
        AfSavePlan(plan);
        AfLogAction(AfJStr(plan, "session_id"), AfJStr(plan, "case_id"), AfJStr(plan, "source"),
                    AfJStr(plan, "raw_text"), AfJStr(plan, "transcript"), AfJStr(plan, "intent"), plan_id,
                    "assist.plan.confirm", "denied", AfJStr(plan, "reply"), "{}", ctx.user);
        AfCtxFree(&ctx);
        return plan;
    }
    {
        char at[32];
        NowStr(at, sizeof(at));
        AfCtxSetStr(plan, "confirmed_by", ctx.user);
        AfCtxSetStr(plan, "confirmed_at", at);
        AfCtxSetStr(plan, "role", role);
    }
    {
        cJSON* steps = AfStepsOf(plan);
        int i, n = steps ? cJSON_GetArraySize(steps) : 0;
        for (i = 0; i < n; i++) {
            cJSON* s = cJSON_GetArrayItem(steps, i);
            if (s && !strcmp(AfJStr(s, "status"), "failed")) {
                AfCtxSetStr(s, "status", "pending");
                AfCtxSetStr(s, "error", "");
            }
        }
    }
    AfExecutePlan(plan, &ctx, 1);
    AfComposeReply(plan, &ctx, 1);
    AfUpdateCtxAfterPlan(&ctx, plan);
    AfSavePlan(plan);
    AfSessionTouch(&ctx, AfJStr(plan, "intent"), plan_id);
    AfSessionDigestUpdate(AfJStr(plan, "session_id"), AfJStr(plan, "case_id"), plan, "confirm");
    Audit(ctx.user, "ASSIST_CONFIRM", "assist_plan", plan_id, AfJStr(plan, "status"));
    {
        char meta[400];
        _snprintf(meta, sizeof(meta), "{\"mode\":\"%s\",\"intent\":\"%s\"}", AfJStr(plan, "mode"), AfJStr(plan, "intent"));
        meta[sizeof(meta) - 1] = 0;
        AfLogAction(AfJStr(plan, "session_id"), AfJStr(plan, "case_id"), AfJStr(plan, "source"),
                    AfJStr(plan, "raw_text"), AfJStr(plan, "transcript"), AfJStr(plan, "intent"), plan_id,
                    "assist.plan.confirm", AfJStr(plan, "status"), AfJStr(plan, "reply"), meta, ctx.user);
    }
    AfCtxFree(&ctx);
    return plan;
}
static cJSON* AfCancelPlan(const char* plan_id, const char* user) {
    cJSON* plan = AfLoadPlan(plan_id);
    char status[32];
    if (!plan) return NULL;
    AfCopy(status, sizeof(status), AfJStr(plan, "status"));
    if (!strcmp(status, "awaiting_confirm") || !strcmp(status, "failed") || !strcmp(status, "pending")) {
        char at[32]; NowStr(at, sizeof(at));
        AfCtxSetStr(plan, "status", "cancelled");
        AfCtxSetStr(plan, "reply", "已取消该计划，未执行后续写操作。");
        AfCtxSetStr(plan, "finished_at", at);
        Audit(user && user[0] ? user : "admin", "ASSIST_CANCEL", "assist_plan", plan_id, "cancelled");
        AfSavePlan(plan);
        AfLogAction(AfJStr(plan, "session_id"), AfJStr(plan, "case_id"), AfJStr(plan, "source"),
                    AfJStr(plan, "raw_text"), AfJStr(plan, "transcript"), AfJStr(plan, "intent"), plan_id,
                    "assist.plan.cancel", "cancelled", AfJStr(plan, "reply"), "{}", user && user[0] ? user : "admin");
    } else if (!strcmp(status, "done")) {
        AfCtxSetStr(plan, "reply", "计划已完成，如需回退请使用撤销（assist.plan.undo）。");
        AfSavePlan(plan);
    } else {
        AfCtxSetStr(plan, "reply", "当前状态不可取消。");
        AfSavePlan(plan);
    }
    return plan;
}
static cJSON* AfUpdatePlan(const char* plan_id, cJSON* edits, const char* user) {
    cJSON* plan = AfLoadPlan(plan_id);
    cJSON* steps;
    cJSON* arr;
    int i, n, changed = 0;
    if (!plan) return NULL;
    steps = AfStepsOf(plan);
    if (!steps) { cJSON_Delete(plan); return NULL; }
    {
        const char* st = AfJStr(plan, "status");
        if (strcmp(st, "awaiting_confirm") && strcmp(st, "failed") && strcmp(st, "cancelled") && strcmp(st, "pending")) {
            AfCtxSetStr(plan, "reply", "当前计划状态不可编辑（仅待确认/失败/已取消的计划可编辑）。");
            AfSavePlan(plan);
            return plan;
        }
    }
    arr = edits ? cJSON_GetObjectItemCaseSensitive(edits, "steps") : NULL;
    if (!arr) arr = edits;
    n = cJSON_GetArraySize(steps);
    if (arr && cJSON_IsArray(arr)) {
        int m = cJSON_GetArraySize(arr), j;
        for (j = 0; j < m; j++) {
            cJSON* e = cJSON_GetArrayItem(arr, j);
            int idx = -1;
            if (!e || !cJSON_IsObject(e)) continue;
            idx = AfJNum(e, "idx", -1);
            if (idx < 0) continue;
            for (i = 0; i < n; i++) {
                cJSON* s = cJSON_GetArrayItem(steps, i);
                if (!s || AfJNum(s, "idx", i) != idx) continue;
                {
                    cJSON* ea = cJSON_GetObjectItemCaseSensitive(e, "args");
                    cJSON* et = cJSON_GetObjectItemCaseSensitive(e, "title");
                    cJSON* etool = cJSON_GetObjectItemCaseSensitive(e, "tool");
                    if (etool && cJSON_IsString(etool) && etool->valuestring && AfFindTool(etool->valuestring)) {
                        AfCtxSetStr(s, "tool", etool->valuestring);
                        AfCtxSetStr(s, "risk", AfRiskOf(etool->valuestring));
                    }
                    if (ea && cJSON_IsObject(ea)) {
                        cJSON_DeleteItemFromObjectCaseSensitive(s, "args");
                        cJSON_AddItemToObject(s, "args", cJSON_Duplicate(ea, 1));
                    }
                    if (et && cJSON_IsString(et) && et->valuestring && et->valuestring[0]) AfCtxSetStr(s, "title", et->valuestring);
                    AfCtxSetStr(s, "status", !strcmp(AfJStr(s, "risk"), "write") ? "pending_confirm" : "pending");
                    AfCtxSetStr(s, "error", "");
                    AfCtxSetStr(s, "result_text", "");
                    cJSON_DeleteItemFromObjectCaseSensitive(s, "result");
                    cJSON_DeleteItemFromObjectCaseSensitive(s, "undo");
                    AfCtxSetStr(s, "started_at", "");
                    AfCtxSetStr(s, "finished_at", "");
                    changed = 1;
                }
                break;
            }
        }
    }
    if (changed) {
        AfCtxSetStr(plan, "status", "awaiting_confirm");
        AfCtxSetStr(plan, "confirmed_by", "");
        AfCtxSetStr(plan, "confirmed_at", "");
        AfCtxSetStr(plan, "finished_at", "");
        AfCtxSetStr(plan, "reply", "计划已修改，请确认后执行。");
        Audit(user && user[0] ? user : "admin", "ASSIST_PLAN_EDIT", "assist_plan", plan_id, "edited");
        AfSavePlan(plan);
        AfLogAction(AfJStr(plan, "session_id"), AfJStr(plan, "case_id"), AfJStr(plan, "source"),
                    AfJStr(plan, "raw_text"), AfJStr(plan, "transcript"), AfJStr(plan, "intent"), plan_id,
                    "assist.plan.update", "awaiting_confirm", AfJStr(plan, "reply"), "{}", user && user[0] ? user : "admin");
    } else {
        AfCtxSetStr(plan, "reply", "没有应用任何修改。");
        AfSavePlan(plan);
    }
    return plan;
}
static cJSON* AfRetryPlan(const char* plan_id, const char* user, const char* role_in) {
    cJSON* plan = AfLoadPlan(plan_id);
    AfCtx ctx;
    char role[24];
    cJSON* steps;
    int i, n, failed = 0, has_write_failed = 0;
    if (!plan) return NULL;
    steps = AfStepsOf(plan);
    n = steps ? cJSON_GetArraySize(steps) : 0;
    AfNormalizeRole(role_in, role, sizeof(role));
    AfCtxLoad(&ctx, user && user[0] ? user : AfJStr(plan, "actor"));
    if (AfJStr(plan, "case_id")[0]) AfCopy(ctx.case_id, sizeof(ctx.case_id), AfJStr(plan, "case_id"));
    AfCtxFillCase(&ctx);
    if (AfJStr(plan, "session_id")[0]) AfCopy(ctx.session_id, sizeof(ctx.session_id), AfJStr(plan, "session_id"));
    AfCopy(ctx.role, sizeof(ctx.role), role);
    AfCopy(ctx.user, sizeof(ctx.user), user && user[0] ? user : "admin");
    for (i = 0; i < n; i++) {
        cJSON* s = cJSON_GetArrayItem(steps, i);
        if (!s) continue;
        if (!strcmp(AfJStr(s, "status"), "failed") || !strcmp(AfJStr(s, "status"), "pending") ||
            !strcmp(AfJStr(s, "status"), "pending_confirm")) {
            if (!strcmp(AfJStr(s, "status"), "failed")) {
                AfCtxSetStr(s, "status", "pending");
                AfCtxSetStr(s, "error", "");
                cJSON_DeleteItemFromObjectCaseSensitive(s, "result");
                cJSON_DeleteItemFromObjectCaseSensitive(s, "undo");
                failed = 1;
            }
            if (!strcmp(AfJStr(s, "risk"), "write")) has_write_failed = 1;
        }
    }
    if (!failed && strcmp(AfJStr(plan, "status"), "failed") && strcmp(AfJStr(plan, "status"), "awaiting_confirm")) {
        AfCtxSetStr(plan, "reply", "当前计划无需重试。");
        AfCtxFree(&ctx);
        return plan;
    }
    if (!strcmp(role, "viewer") && has_write_failed) {
        AfCtxSetStr(plan, "status", "denied");
        AfCtxSetStr(plan, "reply", "权限不足：只读账号（viewer）不允许执行写操作。");
        Audit(ctx.user, "RBAC_DENIED", "assist_plan", plan_id, "retry");
        AfSavePlan(plan);
        AfCtxFree(&ctx);
        return plan;
    }
    if (has_write_failed && !AfJStr(plan, "confirmed_at")[0]) {
        AfCtxSetStr(plan, "status", "awaiting_confirm");
        AfCtxSetStr(plan, "reply", "重试将执行写操作，请先确认（回复「确认」或点击确认执行）。");
        AfSavePlan(plan);
        AfCtxFree(&ctx);
        return plan;
    }
    {
        char at[32]; NowStr(at, sizeof(at));
        cJSON_DeleteItemFromObjectCaseSensitive(plan, "retry_count");
        cJSON_AddNumberToObject(plan, "retry_count", AfJNum(plan, "retry_count", 0) + 1);
        AfCtxSetStr(plan, "status", "pending");
        AfCtxSetStr(plan, "finished_at", "");
        AfCtxSetStr(plan, "confirmed_by", ctx.user);
        AfCtxSetStr(plan, "confirmed_at", at);
    }
    AfExecutePlan(plan, &ctx, 1);
    AfComposeReply(plan, &ctx, 1);
    AfUpdateCtxAfterPlan(&ctx, plan);
    AfSavePlan(plan);
    AfSessionDigestUpdate(AfJStr(plan, "session_id"), AfJStr(plan, "case_id"), plan, "retry");
    Audit(ctx.user, "ASSIST_RETRY", "assist_plan", plan_id, AfJStr(plan, "status"));
    AfLogAction(AfJStr(plan, "session_id"), AfJStr(plan, "case_id"), AfJStr(plan, "source"),
                AfJStr(plan, "raw_text"), AfJStr(plan, "transcript"), AfJStr(plan, "intent"), plan_id,
                "assist.plan.retry", AfJStr(plan, "status"), AfJStr(plan, "reply"), "{}", ctx.user);
    AfCtxFree(&ctx);
    return plan;
}
/* 对单个已执行写步骤应用补偿动作；成功返回 1 并写入 msg（供手动撤销与失败自动回滚复用） */
static int AfApplyStepUndo(cJSON* s, const char* actor, char* msg, int mcap) {
    cJSON* u;
    const char* ut, *id;
    int ok = 0;
    if (msg && mcap > 0) msg[0] = 0;
    if (!s) return 0;
    u = cJSON_GetObjectItemCaseSensitive(s, "undo");
    if (!u || !cJSON_IsObject(u)) { AfCopy(msg, mcap, "该步骤不支持撤销"); return 0; }
    ut = AfJStr(u, "type");
    id = AfJStr(u, "id");
    if (!strcmp(ut, "todo_delete")) {
        cJSON* ca = cJSON_CreateObject(); char* rj; cJSON* ro = NULL;
        cJSON_AddStringToObject(ca, "id", id);
        rj = XzDataAction("agent.todos.delete", ca);
        cJSON_Delete(ca);
        ro = rj ? cJSON_Parse(rj) : NULL;
        ok = ro && cJSON_GetObjectItemCaseSensitive(ro, "ok") && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(ro, "ok"));
        if (!ok && ro) AfCopy(msg, mcap, AfJStr(ro, "message"));
        if (ro) cJSON_Delete(ro);
        free(rj);
        if (ok) { Audit(actor, "ASSIST_UNDO_STEP", "agent_todo", id, "todo_delete"); AfCopy(msg, mcap, "已删除新建的待办"); }
        else if (!msg[0]) AfCopy(msg, mcap, "删除待办失败");
    } else if (!strcmp(ut, "todo_status_restore")) {
        cJSON* ca = cJSON_CreateObject(); char* rj; cJSON* ro = NULL;
        cJSON_AddStringToObject(ca, "id", id);
        cJSON_AddStringToObject(ca, "status", AfJStr(u, "status")[0] ? AfJStr(u, "status") : "pending");
        rj = XzDataAction("agent.todos.update", ca);
        cJSON_Delete(ca);
        ro = rj ? cJSON_Parse(rj) : NULL;
        ok = ro && cJSON_GetObjectItemCaseSensitive(ro, "ok") && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(ro, "ok"));
        if (!ok && ro) AfCopy(msg, mcap, AfJStr(ro, "message"));
        if (ro) cJSON_Delete(ro);
        free(rj);
        if (ok) { Audit(actor, "ASSIST_UNDO_STEP", "agent_todo", id, "todo_status_restore"); AfCopy(msg, mcap, "已恢复待办原状态"); }
        else if (!msg[0]) AfCopy(msg, mcap, "恢复待办状态失败");
    } else if (!strcmp(ut, "deadline_status_restore")) {
        int ch = 0;
        const char* dp[2] = { AfJStr(u, "status")[0] ? AfJStr(u, "status") : "PENDING", id };
        ok = DbRunEx("UPDATE deadlines SET status=? WHERE id=?", dp, 2, &ch) && ch > 0;
        if (ok) { Audit(actor, "ASSIST_UNDO_STEP", "deadline", id, "deadline_status_restore"); AfCopy(msg, mcap, "已恢复期限原状态"); }
        else AfCopy(msg, mcap, "恢复期限状态失败");
    } else if (!strcmp(ut, "deadline_delete")) {
        int ch = 0;
        const char* dp[1] = { id };
        ok = DbRunEx("DELETE FROM deadlines WHERE id=?", dp, 1, &ch) && ch > 0;
        if (ok) { Audit(actor, "ASSIST_UNDO_STEP", "deadline", id, "deadline_delete"); AfCopy(msg, mcap, "已删除新建的期限"); }
        else AfCopy(msg, mcap, "期限不存在或删除失败");
    } else if (!strcmp(ut, "ann_delete")) {
        int ch = 0;
        const char* ap[1] = { id };
        ok = DbRunEx("DELETE FROM scene_annotations WHERE id=?", ap, 1, &ch) && ch > 0;
        if (ok) { Audit(actor, "ASSIST_UNDO_STEP", "scene_annotation", id, "ann_delete"); AfCopy(msg, mcap, "已删除新建的现场标注"); }
        else AfCopy(msg, mcap, "标注不存在或删除失败");
    } else if (!strcmp(ut, "doc_delete")) {
        cJSON* ca = cJSON_CreateObject(); char* rj; cJSON* ro = NULL;
        cJSON_AddStringToObject(ca, "id", id);
        rj = XzDataAction("document.delete", ca);
        cJSON_Delete(ca);
        ro = rj ? cJSON_Parse(rj) : NULL;
        ok = ro && cJSON_GetObjectItemCaseSensitive(ro, "ok") && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(ro, "ok"));
        if (!ok && ro) AfCopy(msg, mcap, AfJStr(ro, "message"));
        if (ro) cJSON_Delete(ro);
        free(rj);
        if (ok) { Audit(actor, "ASSIST_UNDO_STEP", "document", id, "doc_delete"); AfCopy(msg, mcap, "已删除新建的文书草稿"); }
        else if (!msg[0]) AfCopy(msg, mcap, "删除文书失败");
    } else if (!strcmp(ut, "doc_restore")) {
        cJSON* ca = cJSON_CreateObject(); char* rj; cJSON* ro = NULL;
        cJSON_AddStringToObject(ca, "id", id);
        cJSON_AddStringToObject(ca, "title", AfJStr(u, "title"));
        cJSON_AddStringToObject(ca, "content", AfJStr(u, "content"));
        rj = XzDataAction("document.update", ca);
        cJSON_Delete(ca);
        ro = rj ? cJSON_Parse(rj) : NULL;
        ok = ro && cJSON_GetObjectItemCaseSensitive(ro, "ok") && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(ro, "ok"));
        if (!ok && ro) AfCopy(msg, mcap, AfJStr(ro, "message"));
        if (ro) cJSON_Delete(ro);
        free(rj);
        if (ok) { Audit(actor, "ASSIST_UNDO_STEP", "document", id, "doc_restore"); AfCopy(msg, mcap, "已恢复文书此前内容"); }
        else if (!msg[0]) AfCopy(msg, mcap, "恢复文书失败");
    } else if (!strcmp(ut, "photo3d_cancel")) {
        char* stat = AfS1("SELECT COALESCE(status,'') FROM photo3d_jobs WHERE id=?", id);
        if (stat && (!strcmp(stat, "running") || !strcmp(stat, "queued"))) {
            cJSON* ca = cJSON_CreateObject(); char* rj; cJSON* ro = NULL;
            cJSON_AddStringToObject(ca, "job_id", id);
            rj = XzDataAction("scene.photo3d.cancel", ca);
            cJSON_Delete(ca);
            ro = rj ? cJSON_Parse(rj) : NULL;
            ok = ro && cJSON_GetObjectItemCaseSensitive(ro, "ok") && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(ro, "ok"));
            if (ro) cJSON_Delete(ro);
            free(rj);
            AfCopy(msg, mcap, ok ? "已取消刚发起的照片3D重建任务" : "取消重建任务失败");
        } else {
            AfCopy(msg, mcap, "重建任务已完成或已结束，无法撤销（可在照片3D任务中删除/重跑）");
        }
        free(stat);
    } else {
        AfCopy(msg, mcap, "该步骤不支持撤销");
    }
    if (ok) {
        cJSON_DeleteItemFromObjectCaseSensitive(s, "undone");
        cJSON_AddNumberToObject(s, "undone", 1);
    }
    return ok;
}

static cJSON* AfUndoPlan(const char* plan_id, const char* user, const char* role_in) {
    cJSON* plan = AfLoadPlan(plan_id);
    cJSON* steps;
    char lines[4096];
    int i, n, any = 0, failcnt = 0, remain = 0;
    char role[24];
    const char* actor = (user && user[0]) ? user : "admin";
    if (!plan) return NULL;
    AfNormalizeRole(role_in, role, sizeof(role));
    lines[0] = 0;
    if (!strcmp(role, "viewer")) {
        AfCtxSetStr(plan, "reply", "权限不足：只读账号（viewer）不允许撤销写操作。");
        Audit(actor, "RBAC_DENIED", "assist_plan", plan_id, "undo");
        return plan;
    }
    steps = AfStepsOf(plan);
    n = steps ? cJSON_GetArraySize(steps) : 0;
    for (i = n - 1; i >= 0; i--) {
        cJSON* s = cJSON_GetArrayItem(steps, i);
        cJSON* u;
        int ok = 0;
        char msg[400] = "";
        if (!s) continue;
        if (strcmp(AfJStr(s, "status"), "done") != 0) continue;
        if (AfJNum(s, "undone", 0)) continue;
        u = cJSON_GetObjectItemCaseSensitive(s, "undo");
        if (!u || !cJSON_IsObject(u)) { remain++; continue; }
        ok = AfApplyStepUndo(s, actor, msg, sizeof(msg));
        if (ok) {
            any++;
            AfAppend(lines, sizeof(lines), "· %s：%s\n", AfJStr(s, "title"), msg);
        } else {
            failcnt++;
            remain++;
            AfAppend(lines, sizeof(lines), "· %s：未撤销（%s）\n", AfJStr(s, "title"), msg);
        }
    }
    if (!any && !failcnt) AfCopy(lines, sizeof(lines), "没有可撤销的已执行写操作。\n");
    AfCtxSetStr(plan, "undo_state", any ? (remain > 0 ? "partial" : "undone") : "none");
    {
        char rb[4600];
        _snprintf(rb, sizeof(rb), "撤销结果：\n%s", lines);
        rb[sizeof(rb) - 1] = 0;
        AfCtxSetStr(plan, "reply", rb);
    }
    Audit(actor, "ASSIST_UNDO", "assist_plan", plan_id, any ? "undone" : "none");
    AfSavePlan(plan);
    AfSessionDigestUpdate(AfJStr(plan, "session_id"), AfJStr(plan, "case_id"), plan, "undo");
    AfLogAction(AfJStr(plan, "session_id"), AfJStr(plan, "case_id"), AfJStr(plan, "source"),
                AfJStr(plan, "raw_text"), AfJStr(plan, "transcript"), AfJStr(plan, "intent"), plan_id,
                "assist.plan.undo", any ? "undone" : "none", AfJStr(plan, "reply"), "{}", actor);
    {
        AfCtx ctx;
        AfCtxLoad(&ctx, actor);
        if (!strcmp(ctx.last_plan_id, plan_id)) {
            AfCopy(ctx.role, sizeof(ctx.role), role);
            AfUpdateCtxAfterPlan(&ctx, plan);
        }
        AfCtxFree(&ctx);
    }
    return plan;
}

/* ================================================================== */
/* 计划生成：LLM 规划 + 离线规则规划                                   */
/* ================================================================== */

static void AfExtractJsonObject(const char* s, char* out, int cap) {
    const char* b;
    const char* e;
    int len;
    out[0] = 0;
    if (!s) return;
    b = strchr(s, '{');
    if (!b) return;
    e = strrchr(b, '}');
    if (!e || e <= b) return;
    len = (int)(e - b + 1);
    if (len >= cap) len = cap - 1;
    memcpy(out, b, (size_t)len);
    out[len] = 0;
}
static cJSON* AfMakeStep(const char* tool, cJSON* args, const char* title, int idx) {
    cJSON* s = cJSON_CreateObject();
    const AfTool* td = AfFindTool(tool);
    cJSON_AddNumberToObject(s, "idx", idx);
    cJSON_AddStringToObject(s, "tool", tool);
    cJSON_AddStringToObject(s, "title", (title && title[0]) ? title : tool);
    cJSON_AddStringToObject(s, "risk", td ? td->risk : "write");
    cJSON_AddStringToObject(s, "status", "pending");
    cJSON_AddItemToObject(s, "args", args ? args : cJSON_CreateObject());
    cJSON_AddStringToObject(s, "result_text", "");
    cJSON_AddStringToObject(s, "error", "");
    cJSON_AddNumberToObject(s, "undone", 0);
    cJSON_AddStringToObject(s, "started_at", "");
    cJSON_AddStringToObject(s, "finished_at", "");
    return s;
}
static void AfStepAddStr(cJSON* args, const char* k, const char* v) {
    cJSON_AddStringToObject(args, k, v ? v : "");
}
static void AfStepAddBool(cJSON* args, const char* k, int v) {
    cJSON_AddBoolToObject(args, k, v ? 1 : 0);
}
static cJSON* AfValidatePlan(cJSON* raw, const char* cid, const char* text) {
    cJSON* out;
    cJSON* outSteps;
    cJSON* rawSteps;
    int i, n;
    if (!raw || !cJSON_IsObject(raw)) return NULL;
    out = cJSON_CreateObject();
    cJSON_AddStringToObject(out, "intent", AfJStr(raw, "intent")[0] ? AfJStr(raw, "intent") : "task");
    cJSON_AddStringToObject(out, "understanding", AfJStr(raw, "understanding"));
    cJSON_AddStringToObject(out, "summary", AfJStr(raw, "summary"));
    cJSON_AddStringToObject(out, "planner_reply", AfJStr(raw, "reply"));
    outSteps = cJSON_CreateArray();
    rawSteps = cJSON_GetObjectItemCaseSensitive(raw, "steps");
    n = (rawSteps && cJSON_IsArray(rawSteps)) ? cJSON_GetArraySize(rawSteps) : 0;
    if (n > AF_MAX_STEPS) n = AF_MAX_STEPS;
    for (i = 0; i < n; i++) {
        cJSON* rs = cJSON_GetArrayItem(rawSteps, i);
        const char* tool;
        cJSON* args, *na, *rk;
        const AfTool* td;
        char title[200];
        if (!rs || !cJSON_IsObject(rs)) continue;
        tool = AfJStr(rs, "tool");
        td = AfFindTool(tool);
        if (!td) {
            cJSON_Delete(out);
            cJSON_Delete(outSteps);
            return NULL;
        }
        args = cJSON_GetObjectItemCaseSensitive(rs, "args");
        na = (args && cJSON_IsObject(args)) ? cJSON_Duplicate(args, 1) : cJSON_CreateObject();
        if (td->uses_case) {
            cJSON* cj = cJSON_GetObjectItemCaseSensitive(na, "case_id");
            if (!cj || !cJSON_IsString(cj) || !cj->valuestring || !cj->valuestring[0]) {
                if (cid && cid[0]) {
                    cJSON_DeleteItemFromObjectCaseSensitive(na, "case_id");
                    cJSON_AddStringToObject(na, "case_id", cid);
                }
            } else {
                char rcid[160];
                if (AfResolveCaseArg(cj->valuestring, rcid, sizeof(rcid))) {
                    cJSON_DeleteItemFromObjectCaseSensitive(na, "case_id");
                    cJSON_AddStringToObject(na, "case_id", rcid);
                }
            }
        }
        rk = cJSON_GetObjectItemCaseSensitive(rs, "title");
        AfCopy(title, sizeof(title), (rk && cJSON_IsString(rk) && rk->valuestring && rk->valuestring[0]) ? rk->valuestring : tool);
        cJSON_AddItemToArray(outSteps, AfMakeStep(tool, na, title, (int)cJSON_GetArraySize(outSteps)));
    }
    cJSON_AddItemToObject(out, "steps", outSteps);
    {
        cJSON* sug = cJSON_GetObjectItemCaseSensitive(raw, "suggestions");
        cJSON* os = cJSON_CreateArray();
        if (sug && cJSON_IsArray(sug)) {
            int m = cJSON_GetArraySize(sug), j;
            for (j = 0; j < m && j < 3; j++) {
                cJSON* it = cJSON_GetArrayItem(sug, j);
                if (it && cJSON_IsString(it) && it->valuestring && it->valuestring[0])
                    cJSON_AddItemToArray(os, cJSON_CreateString(it->valuestring));
            }
        }
        cJSON_AddItemToObject(out, "suggestions", os);
    }
    {
        cJSON* cl = cJSON_GetObjectItemCaseSensitive(raw, "clarify");
        if (cl && cJSON_IsObject(cl)) {
            cJSON_DeleteItemFromObjectCaseSensitive(out, "clarify");
            cJSON_AddItemToObject(out, "clarify", cJSON_Duplicate(cl, 1));
            AfCtxSetStr(out, "intent", "clarify");
        } else if (cJSON_GetArraySize(outSteps) == 0 && AfLooksLikeClarify(AfJStr(out, "planner_reply"))) {
            cJSON* c2 = cJSON_CreateObject();
            cJSON* opts = cJSON_CreateArray();
            cJSON* cargs = cJSON_CreateObject();
            const char* reply = AfJStr(out, "planner_reply");
            const char* intent0 = AfJStr(out, "intent");
            int is_deadline = (strstr(text ? text : "", "期限") || strstr(intent0, "deadline")) &&
                              (strstr(text ? text : "", "登记") || strstr(text ? text : "", "新建") || strstr(text ? text : "", "创建") ||
                               strstr(text ? text : "", "添加") || strstr(text ? text : "", "设") || strstr(text ? text : "", "办") ||
                               strstr(text ? text : "", "期限"));
            int is_todo = strstr(text ? text : "", "待办") &&
                          (strstr(text ? text : "", "新建") || strstr(text ? text : "", "创建") || strstr(text ? text : "", "添加"));
            if (cid && cid[0]) cJSON_AddStringToObject(cargs, "case_id", cid);
            if (is_deadline) {
                cJSON_AddStringToObject(c2, "slot", "type");
                cJSON_AddStringToObject(c2, "tool", "deadline.create");
                cJSON_AddItemToArray(opts, cJSON_CreateString("传唤"));
                cJSON_AddItemToArray(opts, cJSON_CreateString("拘传"));
                cJSON_AddItemToArray(opts, cJSON_CreateString("刑事拘留"));
                cJSON_AddItemToArray(opts, cJSON_CreateString("逮捕"));
                cJSON_AddItemToArray(opts, cJSON_CreateString("取保候审"));
                cJSON_AddItemToArray(opts, cJSON_CreateString("监视居住"));
            } else if (is_todo) {
                cJSON_AddStringToObject(c2, "slot", "title");
                cJSON_AddStringToObject(c2, "tool", "todo.create");
            } else {
                cJSON_AddStringToObject(c2, "slot", "freeform");
                cJSON_AddStringToObject(c2, "tool", "");
            }
            cJSON_AddItemToObject(c2, "args", cargs);
            cJSON_AddStringToObject(c2, "question", reply);
            cJSON_AddStringToObject(c2, "raw_text", text ? text : "");
            cJSON_AddItemToObject(c2, "options", opts);
            cJSON_AddItemToObject(out, "clarify", c2);
            AfCtxSetStr(out, "intent", "clarify");
        }
    }
    if (cJSON_GetArraySize(outSteps) == 0 && !AfJStr(out, "planner_reply")[0]) {
        cJSON_Delete(out);
        return NULL;
    }
    (void)text;
    return out;
}
/* 判断规划器回复是否在向用户追问信息（无工具步骤时转澄清槽位） */
static int AfLooksLikeClarify(const char* r) {
    if (!r || !r[0]) return 0;
    if (strstr(r, "已处理")) return 0;
    if (strchr(r, '?') || strstr(r, "？")) return 1;
    if (strstr(r, "请告诉") || strstr(r, "请说明") || strstr(r, "请提供") || strstr(r, "请补充") ||
        strstr(r, "请确认") || strstr(r, "需要确认") || strstr(r, "需要先") || strstr(r, "哪一") ||
        strstr(r, "哪种") || strstr(r, "哪一个") || strstr(r, "告诉我")) return 1;
    return 0;
}
/* 鸿蒙 clang 兼容：UTF-8 多字节分隔符按字节长度跳过（桌面 MSVC/utf-8 字符字面量与之一致） */
static int AfSepLen(const char* p) {
    if (!p || !*p) return 0;
    unsigned char c = (unsigned char)*p;
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ',' || c == ':') return 1;
    if (!strncmp(p, "：", 3) || !strncmp(p, "，", 3) || !strncmp(p, "、", 3)) return 3;
    return 0;
}

static cJSON* AfFallbackPlan(const char* text, AfCtx* c, int* defer_flag) {
    cJSON* raw = cJSON_CreateObject();
    cJSON* steps = cJSON_CreateArray();
    char understanding[600], title[300];
    cJSON* args;
    understanding[0] = 0; title[0] = 0;
    if (defer_flag) *defer_flag = 0;
    AfAppend(understanding, sizeof(understanding), "结合当前上下文（案件：%s%s%s%s%s%s）理解用户意图。",
             c->case_title[0] ? c->case_title : (c->case_no[0] ? c->case_no : "未指定"),
             c->page[0] ? "，当前页面：" : "", c->page[0] ? c->page : "",
             c->object_label[0] ? "，当前对象：" : "", c->object_label[0] ? c->object_label : "",
             c->last_plan_id[0] ? "，已参考上一轮计划/操作记录" : "");
    if ((strstr(text, "结果") || strstr(text, "进度") || strstr(text, "怎么样了") || strstr(text, "完成了吗") || strstr(text, "到哪一步")) &&
        (c->last_job_id[0] || strstr(text, "重建") || strstr(text, "3D"))) {
        char lid[64] = "";
        if (!c->last_job_id[0] && c->case_id[0]) AfLatestP3(c->case_id, lid, sizeof(lid), NULL, 0, NULL, 0, NULL, NULL, 0, NULL, 0);
        if (c->last_job_id[0] || lid[0]) {
            args = cJSON_CreateObject();
            if (c->last_job_id[0]) cJSON_AddStringToObject(args, "job_id", c->last_job_id);
            else cJSON_AddStringToObject(args, "job_id", lid);
            if (c->case_id[0]) cJSON_AddStringToObject(args, "case_id", c->case_id);
            cJSON_AddItemToArray(steps, AfMakeStep("photo3d.status", args, "查询照片3D重建结果", 0));
            goto done;
        }
    }
    {
        static const char* const defers[] = { "新建案件", "登记案件", "删除案件", "修改设置", "打开设置",
            "透明度", "透明", "墙体", "地板", "聚焦", "户型", "剖面", "全屏", "视角", "镜头",
            "手势", "动态还原", "现场3D", "打开3D", "三维视图", "点云", "高斯泼溅" };
        if (AfHasAny(text, defers, (int)(sizeof(defers) / sizeof(defers[0])))) {
            if (defer_flag) *defer_flag = 1;
            cJSON_Delete(steps); cJSON_Delete(raw);
            return NULL;
        }
    }
    if ((strstr(text, "3D重建") || strstr(text, "三维重建") || strstr(text, "照片重建") || strstr(text, "照片三维") ||
         strstr(text, "发起重建") || (strstr(text, "重建") && (strstr(text, "3D") || strstr(text, "照片"))))) {
        if (strstr(text, "取消") || strstr(text, "停止")) {
            args = cJSON_CreateObject();
            if (c->case_id[0]) cJSON_AddStringToObject(args, "case_id", c->case_id);
            if (c->last_job_id[0]) AfStepAddStr(args, "job_id", c->last_job_id);
            cJSON_AddItemToArray(steps, AfMakeStep("photo3d.cancel", args, "取消照片3D重建任务", 0));
        } else {
            args = cJSON_CreateObject();
            if (c->case_id[0]) cJSON_AddStringToObject(args, "case_id", c->case_id);
            cJSON_AddItemToArray(steps, AfMakeStep("photo3d.reconstruct", args, "把最新现场照片发起3D重建", 0));
        }
        goto done;
    }
    if (strstr(text, "期限") || strstr(text, "强制措施")) {
        static const char* const verb[] = { "新建", "创建", "登记", "添加", "设置", "录入", "生成", "办一个", "加一个" };
        if (AfHasAny(text, verb, (int)(sizeof(verb) / sizeof(verb[0])))) {
            static const char* const types[] = { "取保候审", "监视居住", "刑事拘留", "行政拘留", "拘留", "逮捕", "拘传", "传唤" };
            const char* hit = NULL;
            int i;
            for (i = 0; i < (int)(sizeof(types) / sizeof(types[0])); i++) {
                if (strstr(text, types[i])) { hit = types[i]; break; }
            }
            if (!hit) {
                cJSON* cl = cJSON_CreateObject();
                cJSON* cargs = cJSON_CreateObject();
                cJSON* opts = cJSON_CreateArray();
                cJSON_AddStringToObject(raw, "intent", "clarify");
                cJSON_AddStringToObject(raw, "understanding", understanding);
                cJSON_AddStringToObject(raw, "reply", "需要登记哪种强制措施期限？请说明类型，例如：传唤、拘传、拘留、逮捕、取保候审或监视居住。");
                if (c->case_id[0]) cJSON_AddStringToObject(cargs, "case_id", c->case_id);
                cJSON_AddStringToObject(cl, "slot", "type");
                cJSON_AddStringToObject(cl, "tool", "deadline.create");
                cJSON_AddItemToObject(cl, "args", cargs);
                cJSON_AddStringToObject(cl, "question", "需要登记哪种强制措施期限？");
                cJSON_AddStringToObject(cl, "raw_text", text);
                cJSON_AddItemToArray(opts, cJSON_CreateString("传唤"));
                cJSON_AddItemToArray(opts, cJSON_CreateString("拘传"));
                cJSON_AddItemToArray(opts, cJSON_CreateString("刑事拘留"));
                cJSON_AddItemToArray(opts, cJSON_CreateString("逮捕"));
                cJSON_AddItemToArray(opts, cJSON_CreateString("取保候审"));
                cJSON_AddItemToArray(opts, cJSON_CreateString("监视居住"));
                cJSON_AddItemToObject(cl, "options", opts);
                cJSON_AddItemToObject(raw, "clarify", cl);
                cJSON_AddItemToObject(raw, "steps", steps);
                return raw;
            }
            args = cJSON_CreateObject();
            if (c->case_id[0]) cJSON_AddStringToObject(args, "case_id", c->case_id);
            cJSON_AddStringToObject(args, "type", hit);
            _snprintf(title, sizeof(title), "登记%s期限", hit); title[sizeof(title) - 1] = 0;
            cJSON_AddItemToArray(steps, AfMakeStep("deadline.create", args, title, 0));
            goto done;
        }
    }
    if ((strstr(text, "期限") || strstr(text, "措施")) &&
        (strstr(text, "完成") || strstr(text, "办结") || strstr(text, "标记为完成") || strstr(text, "标记完成") || strstr(text, "已办")) &&
        !strstr(text, "新建") && !strstr(text, "创建") && !strstr(text, "登记") && !strstr(text, "添加")) {
        static const char* const types[] = { "取保候审", "监视居住", "刑事拘留", "行政拘留", "拘留", "逮捕", "拘传", "传唤" };
        const char* hit = NULL;
        int i;
        for (i = 0; i < (int)(sizeof(types) / sizeof(types[0])); i++) {
            if (strstr(text, types[i])) { hit = types[i]; break; }
        }
        args = cJSON_CreateObject();
        if (c->case_id[0]) cJSON_AddStringToObject(args, "case_id", c->case_id);
        if (hit) cJSON_AddStringToObject(args, "type", hit);
        cJSON_AddItemToArray(steps, AfMakeStep("deadline.done", args, hit ? "标记期限完成" : "标记未完成期限完成", 0));
        goto done;
    }
    if (strstr(text, "待办") &&
        (strstr(text, "完成") || strstr(text, "办结") || strstr(text, "勾掉") || strstr(text, "标记") ||
         strstr(text, "关闭") || strstr(text, "更新状态") || strstr(text, "处理掉")) &&
        !strstr(text, "新建") && !strstr(text, "创建") && !strstr(text, "添加") && !strstr(text, "加一个")) {
        const char* kw = "";
        char kwbuf[160] = "";
        const char* lb = strstr(text, "「");
        const char* lb2 = strstr(text, "《");
        if (lb) { const char* e = strstr(lb + 3, "」"); if (e && e > lb + 3) { AfClip(kwbuf, sizeof(kwbuf), lb + 3, (int)(e - (lb + 3))); kw = kwbuf; } }
        else if (lb2) { const char* e = strstr(lb2 + 3, "》"); if (e && e > lb2 + 3) { AfClip(kwbuf, sizeof(kwbuf), lb2 + 3, (int)(e - (lb2 + 3))); kw = kwbuf; } }
        args = cJSON_CreateObject();
        if (c->case_id[0]) cJSON_AddStringToObject(args, "case_id", c->case_id);
        if (kw[0]) cJSON_AddStringToObject(args, "keyword", kw);
        cJSON_AddStringToObject(args, "status", "done");
        cJSON_AddItemToArray(steps, AfMakeStep("todo.update", args, kw[0] ? "办结待办" : "办结最近未完成待办", 0));
        goto done;
    }
    if ((strstr(text, "待办") || strstr(text, "提醒我") ||
         (strstr(text, "任务") && (strstr(text, "新建") || strstr(text, "创建") || strstr(text, "添加") || strstr(text, "加一个")))) &&
        (strstr(text, "新建") || strstr(text, "创建") || strstr(text, "添加") || strstr(text, "加") || strstr(text, "记") || strstr(text, "提醒我"))) {
        const char* colon = strstr(text, "：");
        const char* colon2 = strchr(text, ':');
        const char* tstart = NULL;
        if (colon) tstart = colon + strlen("：");
        else if (colon2) tstart = colon2 + 1;
        else {
            static const char* const marks[] = { "待办", "任务", "提醒我" };
            int i;
            for (i = 0; i < 3; i++) {
                const char* p = strstr(text, marks[i]);
                if (p) { tstart = p + strlen(marks[i]); break; }
            }
        }
        if (tstart) {
            { int sk; while ((sk = AfSepLen(tstart)) > 0) tstart += sk; }
        }
        AfClip(title, sizeof(title), (tstart && tstart[0]) ? tstart : text, 240);
        {
            static const char* const trims[] = { "新建一个", "新建", "创建一个", "创建", "添加一个", "添加", "加个", "加一个", "记一个", "记录", "待办", "任务" };
            int i, changed = 1;
            while (changed) {
                changed = 0;
                for (i = 0; i < (int)(sizeof(trims) / sizeof(trims[0])); i++) {
                    size_t tl = strlen(trims[i]);
                    while (!strncmp(title, trims[i], tl)) { memmove(title, title + tl, strlen(title + tl) + 1); changed = 1; }
                }
                { int sk; while ((sk = AfSepLen(title)) > 0) memmove(title, title + sk, strlen(title + sk) + 1); }
            }
            if (!title[0]) AfClip(title, sizeof(title), text, 200);
        }
        args = cJSON_CreateObject();
        if (c->case_id[0]) cJSON_AddStringToObject(args, "case_id", c->case_id);
        cJSON_AddStringToObject(args, "title", title);
        cJSON_AddItemToArray(steps, AfMakeStep("todo.create", args, title[0] ? title : "新建待办", 0));
        goto done;
    }
    if ((strstr(text, "标注") || strstr(text, "标记")) &&
        (strstr(text, "添加") || strstr(text, "新建") || strstr(text, "创建") || strstr(text, "加") || strstr(text, "打") || strstr(text, "标"))) {
        const char* p = strstr(text, "标注");
        char kindbuf[32];
        if (!p) p = strstr(text, "标记");
        AfMapKind(text, kindbuf, sizeof(kindbuf));
        args = cJSON_CreateObject();
        if (c->case_id[0]) cJSON_AddStringToObject(args, "case_id", c->case_id);
        AfStepAddStr(args, "kind", kindbuf);
        AfCopy(title, sizeof(title), text);
        if (p) {
            const char* q = p + strlen("标注");
            if (!strncmp(q, "：", 3)) q += 3; else if (*q == ':') q++;
            { int sk; while ((sk = AfSepLen(q)) > 0) q += sk; }
            if (*q) AfClip(title, sizeof(title), q, 200);
        }
        cJSON_AddStringToObject(args, "label", title);
        cJSON_AddItemToArray(steps, AfMakeStep("annotation.create", args, title, 0));
        goto done;
    }
    if ((strstr(text, "文书") || strstr(text, "决定书") || strstr(text, "登记表") || strstr(text, "通知书") ||
         strstr(text, "意见书") || strstr(text, "笔录") || strstr(text, "传唤证") || strstr(text, "拘留证") ||
         strstr(text, "逮捕证") || strstr(text, "报告")) &&
        (strstr(text, "起草") || strstr(text, "生成") || strstr(text, "写") || strstr(text, "新建") || strstr(text, "创建") || strstr(text, "拟"))) {
        static const char* const dtypes[] = { "立案决定书", "不予立案通知书", "受案登记表", "传唤证", "拘传证", "拘留证", "逮捕证",
            "取保候审决定书", "监视居住决定书", "起诉意见书", "询问笔录", "讯问笔录", "调解协议书", "文书" };
        const char* dtype = "文书";
        int i;
        for (i = 0; i < (int)(sizeof(dtypes) / sizeof(dtypes[0])); i++) {
            if (strstr(text, dtypes[i])) { dtype = dtypes[i]; break; }
        }
        if (strstr(text, "笔录") && !strstr(text, "询问") && !strstr(text, "讯问")) dtype = "询问笔录";
        args = cJSON_CreateObject();
        if (c->case_id[0]) cJSON_AddStringToObject(args, "case_id", c->case_id);
        cJSON_AddStringToObject(args, "type", dtype);
        _snprintf(title, sizeof(title), "起草%s", dtype); title[sizeof(title) - 1] = 0;
        cJSON_AddItemToArray(steps, AfMakeStep("document.draft", args, title, 0));
        goto done;
    }
    if (strstr(text, "时间线") && (strstr(text, "记录") || strstr(text, "添加") || strstr(text, "写入") || strstr(text, "记入") || strstr(text, "记一下"))) {
        const char* colon = strstr(text, "：");
        const char* colon2 = strchr(text, ':');
        const char* detail;
        if (colon) detail = colon + strlen("：");
        else if (colon2) detail = colon2 + 1;
        else {
            const char* p = strstr(text, "时间线");
            detail = p ? p + strlen("时间线") : text;
        }
        { int sk; while ((sk = AfSepLen(detail)) > 0) detail += sk; }
        if (!*detail) detail = text;
        args = cJSON_CreateObject();
        if (c->case_id[0]) cJSON_AddStringToObject(args, "case_id", c->case_id);
        cJSON_AddStringToObject(args, "detail", detail);
        cJSON_AddItemToArray(steps, AfMakeStep("timeline.add", args, "记录时间线", 0));
        goto done;
    }
    if (strstr(text, "世界") && (strstr(text, "生成") || strstr(text, "创建") || strstr(text, "构建") || strstr(text, "做"))) {
        args = cJSON_CreateObject();
        if (c->case_id[0]) cJSON_AddStringToObject(args, "case_id", c->case_id);
        cJSON_AddItemToArray(steps, AfMakeStep("world.generate", args, "生成3D实景世界", 0));
        goto done;
    }
    if ((strstr(text, "Agent") || strstr(text, "agent") || strstr(text, "智能体") || strstr(text, "蜂群")) &&
        (strstr(text, "运行") || strstr(text, "跑") || strstr(text, "执行") || strstr(text, "启动") || strstr(text, "调"))) {
        static const char* const ank[][2] = {
            { "接处警", "intake" }, { "受立案", "filing" }, { "情报", "intelligence" }, { "画像", "portrait" },
            { "勘查", "scene" }, { "重建", "reconstruction" }, { "视频", "video" }, { "电子数据", "cyber" },
            { "审讯", "interrogation" }, { "证据", "evidence" }, { "资金", "finance" }, { "财物", "property" },
            { "期限", "deadline" }, { "文书", "document" }, { "组卷", "dossier" }, { "监督", "supervision" },
            { "指挥", "command" }, { "培训", "training" }
        };
        const char* code = NULL; int i;
        for (i = 0; i < (int)(sizeof(ank) / sizeof(ank[0])); i++) {
            if (strstr(text, ank[i][0])) { code = ank[i][1]; break; }
        }
        if (code) {
            args = cJSON_CreateObject();
            if (c->case_id[0]) cJSON_AddStringToObject(args, "case_id", c->case_id);
            cJSON_AddStringToObject(args, "agent", code);
            cJSON_AddItemToArray(steps, AfMakeStep("run_agent", args, "运行指定 Agent 分析", 0));
            goto done;
        }
    }
    {
        static const char* const openv[] = { "打开", "切到", "切换到", "进入", "跳转", "转到" };
        if (AfHasAny(text, openv, (int)(sizeof(openv) / sizeof(openv[0]))) ||
            (strstr(text, "页面") && strstr(text, "看看"))) {
            static const char* const pk[][2] = {
                { "证据", "evidence" }, { "文书", "documents" }, { "期限", "deadlines" }, { "财物", "properties" },
                { "人员", "persons" }, { "审计", "audit" }, { "会议", "meetings" }, { "审讯", "meetings" },
                { "编排", "agents" }, { "智能体", "agents" }, { "助手", "assistant" }, { "案件", "cases" }
            };
            const char* page = NULL; int i;
            for (i = 0; i < (int)(sizeof(pk) / sizeof(pk[0])); i++) {
                if (strstr(text, pk[i][0])) { page = pk[i][1]; break; }
            }
            if (page) {
                args = cJSON_CreateObject();
                cJSON_AddStringToObject(args, "page", page);
                if (c->case_id[0]) {
                    cJSON_AddStringToObject(args, "case_id", c->case_id);
                    if (c->case_title[0]) cJSON_AddStringToObject(args, "case_title", c->case_title);
                }
                if (strstr(text, "最新")) AfStepAddBool(args, "highlight_latest", 1);
                _snprintf(title, sizeof(title), "打开%s页面", c->case_title[0] ? c->case_title : "当前案件");
                title[sizeof(title) - 1] = 0;
                cJSON_AddItemToArray(steps, AfMakeStep("open_page", args, title, 0));
                goto done;
            }
        }
    }
    if ((strstr(text, "知识图谱") || strstr(text, "图谱") ||
         (strstr(text, "事实") && (strstr(text, "查看") || strstr(text, "列出") || strstr(text, "有哪些") || strstr(text, "查询") || strstr(text, "看看")))) &&
        !strstr(text, "添加") && !strstr(text, "新增") && !strstr(text, "写入") && !strstr(text, "重建")) {
        args = cJSON_CreateObject();
        if (c->case_id[0]) cJSON_AddStringToObject(args, "case_id", c->case_id);
        cJSON_AddItemToArray(steps, AfMakeStep("kg.facts", args, "查询知识图谱事实", 0));
        goto done;
    }
    if ((strstr(text, "审计") || strstr(text, "操作日志") || strstr(text, "操作记录") || strstr(text, "谁改") || strstr(text, "谁操作")) &&
        (strstr(text, "最近") || strstr(text, "查看") || strstr(text, "列出") || strstr(text, "记录") || strstr(text, "谁") || strstr(text, "看看") || strstr(text, "日志"))) {
        args = cJSON_CreateObject();
        cJSON_AddNumberToObject(args, "limit", 10);
        cJSON_AddItemToArray(steps, AfMakeStep("audit.recent", args, "查看最近审计事件", 0));
        goto done;
    }
    if (strstr(text, "搜索") || strstr(text, "搜一下") || strstr(text, "搜一搜") || strstr(text, "检索") ||
        strstr(text, "查找") || strstr(text, "找一下") || strstr(text, "找找") || strstr(text, "查一下") || strstr(text, "搜 ") ||
        strncmp(text, "搜", 3) == 0) {
        static const char* const trig[] = { "搜索", "搜一下", "搜一搜", "检索", "查找", "找一下", "找找", "查一下" };
        const char* qp = NULL;
        int i;
        for (i = 0; i < (int)(sizeof(trig) / sizeof(trig[0])); i++) {
            const char* p = strstr(text, trig[i]);
            if (p) { qp = p + strlen(trig[i]); break; }
        }
        if (!qp && strncmp(text, "搜", 3) == 0) qp = text + 3;
        if (qp && *qp) {
            static const char* const lead[] = { "一下", "关于", "有关", "所有", "全部", "的" };
            char qbuf[220];
            int changed = 1;
            { int sk; while ((sk = AfSepLen(qp)) > 0) qp += sk; }
            AfClip(qbuf, sizeof(qbuf), qp, 180);
            while (changed) {
                changed = 0;
                for (i = 0; i < (int)(sizeof(lead) / sizeof(lead[0])); i++) {
                    size_t ll = strlen(lead[i]);
                    while (!strncmp(qbuf, lead[i], ll)) { memmove(qbuf, qbuf + ll, strlen(qbuf + ll) + 1); changed = 1; }
                }
                { int sk; while ((sk = AfSepLen(qbuf)) > 0) memmove(qbuf, qbuf + sk, strlen(qbuf + sk) + 1); }
            }
            {
                const char* tails[] = { "的记录", "记录", "相关信息", "信息", "的数据", "数据" };
                for (i = 0; i < 6; i++) {
                    size_t ql = strlen(qbuf), tl = strlen(tails[i]);
                    if (ql > tl && !strcmp(qbuf + ql - tl, tails[i])) { qbuf[ql - tl] = 0; }
                }
            }
            if (qbuf[0]) {
                const char* sc = "all";
                if (strstr(text, "标注")) sc = "annotations";
                else if (strstr(text, "证据")) sc = "evidence";
                else if (strstr(text, "文书")) sc = "documents";
                else if (strstr(text, "人员") || strstr(text, "嫌疑人") || strstr(text, "证人")) sc = "persons";
                else if (strstr(text, "财物")) sc = "properties";
                else if (strstr(text, "待办") || strstr(text, "任务")) sc = "todos";
                else if (strstr(text, "案件")) sc = "cases";
                args = cJSON_CreateObject();
                cJSON_AddStringToObject(args, "q", qbuf);
                cJSON_AddStringToObject(args, "scope", sc);
                if (c->case_id[0] && strcmp(sc, "cases") != 0) cJSON_AddStringToObject(args, "case_id", c->case_id);
                _snprintf(title, sizeof(title), "搜索「%s」", qbuf); title[sizeof(title) - 1] = 0;
                cJSON_AddItemToArray(steps, AfMakeStep("search", args, title, 0));
                goto done;
            }
        }
    }
    if (strstr(text, "超期") && (strstr(text, "期限") || strstr(text, "查看") || strstr(text, "列出"))) {
        args = cJSON_CreateObject();
        if (c->case_id[0]) cJSON_AddStringToObject(args, "case_id", c->case_id);
        AfStepAddBool(args, "overdue_only", 1);
        cJSON_AddItemToArray(steps, AfMakeStep("deadline.list", args, "查看超期期限", 0));
        goto done;
    }
    if (strstr(text, "列出") || strstr(text, "查看") || strstr(text, "有哪些") || strstr(text, "清单") ||
        strstr(text, "多少") || strstr(text, "列表") || strstr(text, "看看")) {
        static const char* const lk[][2] = {
            { "证据", "evidence.list" }, { "文书", "document.list" }, { "期限", "deadline.list" },
            { "财物", "property.list" }, { "人员", "person.list" }, { "标注", "annotation.list" },
            { "待办", "todo.list" }, { "任务", "todo.list" }, { "时间线", "timeline.list" },
            { "重建任务", "photo3d.list" }, { "重建", "photo3d.list" }, { "世界", "world.list" },
            { "案件", "case.list" }
        };
        const char* tool = NULL; int i;
        for (i = 0; i < (int)(sizeof(lk) / sizeof(lk[0])); i++) {
            if (strstr(text, lk[i][0])) { tool = lk[i][1]; break; }
        }
        if (tool) {
            args = cJSON_CreateObject();
            if (strcmp(tool, "case.list") != 0 && c->case_id[0]) cJSON_AddStringToObject(args, "case_id", c->case_id);
            cJSON_AddItemToArray(steps, AfMakeStep(tool, args, "查询相关记录", 0));
            goto done;
        }
    }
    {
        static const char* const sumv[] = { "总结", "缺什么", "下一步", "进展", "风险", "分析", "研判", "整体", "情况", "待办情况", "怎么样", "如何了" };
        if (AfHasAny(text, sumv, (int)(sizeof(sumv) / sizeof(sumv[0])))) {
            args = cJSON_CreateObject();
            if (c->case_id[0]) cJSON_AddStringToObject(args, "case_id", c->case_id);
            cJSON_AddItemToArray(steps, AfMakeStep("case.summary", args, "总结案件进展、缺口与下一步", 0));
            goto done;
        }
    }
    cJSON_Delete(steps);
    cJSON_Delete(raw);
    if (defer_flag) *defer_flag = 1;
    return NULL;
done:
    cJSON_AddStringToObject(raw, "intent", "task");
    cJSON_AddStringToObject(raw, "understanding", understanding);
    cJSON_AddItemToObject(raw, "steps", steps);
    return raw;
}
static cJSON* AfLlmPlan(AfCtx* c, const char* text, const char* prompt, char* err, int ecap, int* defer_flag) {
    char* sys = NULL;
    char* usr = NULL;
    char* out = NULL;
    char* docs = NULL;
    cJSON* parsed = NULL;
    cJSON* plan = NULL;
    if (defer_flag) *defer_flag = 0;
    if (!AiHasDeepSeek()) { AfCopy(err, ecap, "未配置 DeepSeek API Key"); return NULL; }
    docs = (char*)malloc(9000);
    sys = (char*)malloc(16000);
    usr = (char*)malloc(14000);
    out = (char*)malloc(12000);
    if (!docs || !sys || !usr || !out) { free(docs); free(sys); free(usr); free(out); return NULL; }
    AfToolDocs(docs, 9000);
    _snprintf(sys, 16000,
        "你是「犀照」办案系统的智能体规划器。请综合用户输入、真实案件数据、会话上下文、当前页面/对象与最近操作记录，"
        "判断用户当下想做什么、处于哪个流程、此前是否做过或卡在哪，然后输出一个可执行的 JSON 计划。\n"
        "只输出一个合法 JSON 对象（不要 markdown、不要多余文字）：\n"
        "{\"intent\":\"简短意图标识\",\"understanding\":\"一句话说明用户意图+依据的上下文（当前案件/页面/之前做过什么）\","
        "\"steps\":[{\"tool\":\"工具名\",\"args\":{...},\"title\":\"面向用户的简短步骤说明\"}],"
        "\"reply\":\"当无需工具直接回答或信息不足需询问时的一段中文\",\"suggestions\":[\"下一步建议，可选\"]}\n"
        "规则：\n"
        "1. 只能使用下面工具目录中的工具；最多 %d 步；args 必须符合工具说明；case_id 可省略（默认当前案件）。\n"
        "2. 写操作（risk=write）由系统自动要求用户确认后再执行，你正常规划即可，不要假装已执行。\n"
        "3. 用户问案件进展/缺什么/下一步/风险时用 case.summary；用户说“把结果告诉我/进度/怎么样了”且上一轮有重建任务时用 photo3d.status。\n"
        "4. 用户说“打开某案的证据列表/文书/期限/财物…”时用 open_page，并把上下文里已解析出的 case_id 传入；需要定位最新对象可加 highlight_latest=true。\n"
        "4.1 任何与警用装备/警用装备中枢/装备智能中枢/装备管理/无人机·机器狗·无人船·执法记录仪·布控球·生命探测仪·热成像·AR眼镜·电子脚环·对讲机·警车·移动指挥车·检测仪·取证设备·UWB·网关·PDA 等装备查看、调度、登记、巡检、蜂群任务相关的请求，都规划 open_page 且 args:{page:\"equip\"}（无需案件）；这是系统内置的「警用装备智能中枢」界面，不要回答“没有该页面”，也不要用 search 代替。\n"
        "5. 需要用户补充必要信息（如期限类型）时 steps 置空，在 reply 中用一句话询问，不要编造参数。\n"
        "6. 若用户是在操控现场3D界面（墙体透明度/聚焦房间/户型/剖面/视角/全屏/手势/动态还原）或修改设置、新建案件、权限等现有指令，"
        "不要规划工具，直接输出 {\"intent\":\"defer_ui\"}。\n"
        "7. 禁止编造数据或执行结果；工具结果会由系统填入真实内容。\n"
        "工具目录：\n%s", AF_MAX_STEPS, docs);
    _snprintf(usr, 14000, "%s\n\n【用户输入】\n%s\n", prompt, text);
    if (!AiJsonSimpleRole("chat", c->case_id, sys, usr, out, 12000, err, ecap)) {
        free(docs); free(sys); free(usr); free(out);
        return NULL;
    }
    {
        char* ex = (char*)malloc(12000);
        if (ex) {
            AfExtractJsonObject(out, ex, 12000);
            parsed = cJSON_Parse(ex);
            free(ex);
        }
    }
    if (parsed && cJSON_IsObject(parsed) && !strcmp(AfJStr(parsed, "intent"), "defer_ui")) {
        if (defer_flag) *defer_flag = 1;
        cJSON_Delete(parsed);
        free(docs); free(sys); free(usr); free(out);
        return NULL;
    }
    if (parsed) {
        plan = AfValidatePlan(parsed, c->case_id, text);
        cJSON_Delete(parsed);
    }
    free(docs); free(sys); free(usr); free(out);
    return plan;
}

/* ================================================================== */
/* 上下文 Prompt / 建议 / 语音辅助                                     */
/* ================================================================== */

static cJSON* AfCtxPublic(AfCtx* c) {
    cJSON* o = cJSON_CreateObject();
    if (!o || !c) return o ? o : cJSON_CreateObject();
    cJSON_AddStringToObject(o, "case_id", c->case_id);
    cJSON_AddStringToObject(o, "case_title", c->case_title);
    cJSON_AddStringToObject(o, "case_no", c->case_no);
    cJSON_AddStringToObject(o, "page", c->page);
    cJSON_AddStringToObject(o, "object_type", c->object_type);
    cJSON_AddStringToObject(o, "object_id", c->object_id);
    cJSON_AddStringToObject(o, "object_label", c->object_label);
    cJSON_AddStringToObject(o, "last_plan_id", c->last_plan_id);
    cJSON_AddStringToObject(o, "last_job_id", c->last_job_id);
    cJSON_AddStringToObject(o, "session_id", c->session_id);
    cJSON_AddStringToObject(o, "role", c->role);
    return o;
}
static cJSON* AfRecentActionsJson(const char* session_id, const char* case_id, int limit) {
    cJSON* arr = cJSON_CreateArray();
    sqlite3_stmt* st = NULL;
    if (limit < 1) limit = 1;
    if (limit > 100) limit = 100;
    DbLock();
    if (g_db && S.prepare_v2(g_db, "SELECT id,COALESCE(session_id,''),COALESCE(case_id,''),COALESCE(source,''),COALESCE(raw_text,''),"
                                "COALESCE(transcript,''),COALESCE(intent,''),COALESCE(plan_id,''),COALESCE(action,''),COALESCE(status,''),"
                                "COALESCE(result_text,''),COALESCE(created_at,'') FROM assist_actions "
                                "WHERE (?='' OR session_id=?) AND (?='' OR case_id=?) ORDER BY created_at DESC, rowid DESC LIMIT ?",
                                -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, session_id ? session_id : "", -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, session_id ? session_id : "", -1, SQLITE_TRANSIENT);
        S.bind_text(st, 3, case_id ? case_id : "", -1, SQLITE_TRANSIENT);
        S.bind_text(st, 4, case_id ? case_id : "", -1, SQLITE_TRANSIENT);
        S.bind_int64(st, 5, limit);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "id", AfTxt(st, 0));
            cJSON_AddStringToObject(o, "session_id", AfTxt(st, 1));
            cJSON_AddStringToObject(o, "case_id", AfTxt(st, 2));
            cJSON_AddStringToObject(o, "source", AfTxt(st, 3));
            cJSON_AddStringToObject(o, "raw_text", AfTxt(st, 4));
            cJSON_AddStringToObject(o, "transcript", AfTxt(st, 5));
            cJSON_AddStringToObject(o, "intent", AfTxt(st, 6));
            cJSON_AddStringToObject(o, "plan_id", AfTxt(st, 7));
            cJSON_AddStringToObject(o, "action", AfTxt(st, 8));
            cJSON_AddStringToObject(o, "status", AfTxt(st, 9));
            cJSON_AddStringToObject(o, "result_text", AfTxt(st, 10));
            cJSON_AddStringToObject(o, "created_at", AfTxt(st, 11));
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    DbUnlock();
    return arr;
}
static char* AfPlanSummary(const char* plan_id, int maxBytes) {
    cJSON* p = AfLoadPlan(plan_id);
    cJSON* steps;
    char* out;
    int i, n;
    if (!p) return NULL;
    out = (char*)malloc((size_t)maxBytes + 64);
    if (!out) { cJSON_Delete(p); return NULL; }
    out[0] = 0;
    AfAppend(out, maxBytes + 64, "计划 %s 状态=%s 意图=%s 原始指令=%.160s；",
             AfJStr(p, "id"), AfJStr(p, "status"), AfJStr(p, "intent"), AfJStr(p, "raw_text"));
    steps = AfStepsOf(p);
    n = steps ? cJSON_GetArraySize(steps) : 0;
    for (i = 0; i < n; i++) {
        cJSON* s = cJSON_GetArrayItem(steps, i);
        if (!s) continue;
        AfAppend(out, maxBytes + 64, " [%d]%s(%s):%.100s;", i, AfJStr(s, "tool"), AfJStr(s, "status"),
                 AfJStr(s, "result_text")[0] ? AfJStr(s, "result_text") : AfJStr(s, "error"));
    }
    AfAppend(out, maxBytes + 64, " 回复摘要:%.240s", AfJStr(p, "reply"));
    cJSON_Delete(p);
    return out;
}
static char* AfBuildPrompt(AfCtx* c, const char* ui_ctx) {
    int cap = 20000;
    char* buf = (char*)malloc((size_t)cap);
    char snap[5200];
    char* last;
    if (!buf) return NULL;
    buf[0] = 0;
    AfBuildCaseSnapshot(c->case_id, snap, sizeof(snap));
    AfAppend(buf, cap, "【当前上下文】\n");
    AfAppend(buf, cap, "会话：%s；当前案件：%s %s（%s）；当前页面：%s；当前对象：%s %s；上一计划：%s；上一重建任务：%s\n",
             c->session_id, c->case_no, c->case_title, c->case_id,
             c->page[0] ? c->page : "未记录", c->object_type, c->object_label,
             c->last_plan_id[0] ? c->last_plan_id : "无", c->last_job_id[0] ? c->last_job_id : "无");
    AfAppend(buf, cap, "\n【案件真实数据】\n%s\n", snap);
    if (c->session_id[0]) {
        char* djs = AfS1("SELECT COALESCE(context_json,'') FROM assist_sessions WHERE id=?", c->session_id);
        if (djs && djs[0] && strcmp(djs, "{}") != 0) {
            cJSON* dig = cJSON_Parse(djs);
            if (dig && cJSON_IsObject(dig)) {
                cJSON* facts = cJSON_GetObjectItemCaseSensitive(dig, "facts");
                cJSON* plans = cJSON_GetObjectItemCaseSensitive(dig, "plans");
                int i, m;
                AfAppend(buf, cap, "\n【会话记忆摘要（压缩，含计划引用）】\n");
                if (facts && cJSON_IsArray(facts)) {
                    m = cJSON_GetArraySize(facts);
                    for (i = m > 6 ? m - 6 : 0; i < m; i++) {
                        cJSON* f = cJSON_GetArrayItem(facts, i);
                        if (f && cJSON_IsString(f) && f->valuestring) AfAppend(buf, cap, "- %s\n", f->valuestring);
                    }
                }
                if (plans && cJSON_IsArray(plans)) {
                    m = cJSON_GetArraySize(plans);
                    for (i = m > 4 ? m - 4 : 0; i < m; i++) {
                        cJSON* p = cJSON_GetArrayItem(plans, i);
                        if (p && cJSON_IsObject(p))
                            AfAppend(buf, cap, "· 计划 %s [%s/%s] 原指令=%.80s 执行=%.120s 回复=%.120s\n",
                                     AfJStr(p, "plan_id"), AfJStr(p, "intent"), AfJStr(p, "status"),
                                     AfJStr(p, "raw"), AfJStr(p, "summary"), AfJStr(p, "reply"));
                    }
                }
            }
            if (dig) cJSON_Delete(dig);
        }
        free(djs);
    }
    AfAppend(buf, cap, "【最近操作记录（新→旧）】\n");
    {
        cJSON* acts = AfRecentActionsJson(c->session_id, "", 6);
        int i, n = acts ? cJSON_GetArraySize(acts) : 0;
        for (i = 0; i < n; i++) {
            cJSON* a = cJSON_GetArrayItem(acts, i);
            if (!a) continue;
            AfAppend(buf, cap, "- %s [%s] %s → %s/%s（%.100s）\n", AfJStr(a, "created_at"), AfJStr(a, "source"),
                     AfJStr(a, "raw_text"), AfJStr(a, "action"), AfJStr(a, "status"), AfJStr(a, "result_text"));
        }
        if (acts) cJSON_Delete(acts);
    }
    last = AfPlanSummary(c->last_plan_id, 1800);
    if (last && last[0]) AfAppend(buf, cap, "\n【上一轮计划】\n%s\n", last);
    free(last);
    if (c->session_id[0]) {
        char* t = AfS1("SELECT COALESCE(title,'') FROM assist_sessions WHERE id=?", c->session_id);
        if (t && t[0]) AfAppend(buf, cap, "\n【会话标题】%s\n", t);
        free(t);
    }
    if (ui_ctx && ui_ctx[0]) {
        char clipped[900];
        AfClip(clipped, sizeof(clipped), ui_ctx, 800);
        AfAppend(buf, cap, "\n【前端实时界面状态】\n%s\n", clipped);
    }
    AfSanitizeUtf8(buf);
    return buf;
}
static cJSON* AfSugCandidate(const char* key, const char* level, const char* title, const char* text, cJSON* action) {
    cJSON* c = cJSON_CreateObject();
    int shown = key ? DbInt("SELECT COALESCE(SUM(shown_count),0) FROM assist_suggestions WHERE key=?", (const char*[]){ key }, 1) : 0;
    int acc = key ? DbInt("SELECT COALESCE(SUM(shown_count),0) FROM assist_suggestions WHERE key=? AND COALESCE(adopted_at,'')<>''", (const char*[]){ key }, 1) : 0;
    cJSON_AddStringToObject(c, "key", key);
    cJSON_AddStringToObject(c, "level", level);
    cJSON_AddStringToObject(c, "title", title);
    cJSON_AddStringToObject(c, "text", text);
    cJSON_AddNumberToObject(c, "adoption_rate", shown > 0 ? (double)acc / (double)shown : 0.0);
    cJSON_AddBoolToObject(c, "has_history", shown > 0);
    cJSON_AddStringToObject(c, "reason", "基于案件真实数据缺口与操作情境规则生成");
    cJSON_AddItemToObject(c, "action", action ? action : cJSON_CreateObject());
    return c;
}
/* 建议排序分：历史采纳率（平滑）+ 优先级权重 + 被关闭惩罚 */
static double AfSugScoreFor(cJSON* cand) {
    const char* key = AfJStr(cand, "key");
    const char* level = AfJStr(cand, "level");
    int shown = key ? DbInt("SELECT COALESCE(SUM(shown_count),0) FROM assist_suggestions WHERE key=?", (const char*[]){ key }, 1) : 0;
    int acc = key ? DbInt("SELECT COALESCE(SUM(shown_count),0) FROM assist_suggestions WHERE key=? AND COALESCE(adopted_at,'')<>''", (const char*[]){ key }, 1) : 0;
    int dis = key ? DbInt("SELECT COUNT(*) FROM assist_suggestions WHERE key=? AND status='dismissed'", (const char*[]){ key }, 1) : 0;
    double rate = ((double)acc + 0.5) / ((double)shown + 1.0);
    double lvl = !strcmp(level, "high") ? 1.30 : (!strcmp(level, "medium") ? 1.0 : 0.72);
    double pen = dis > acc ? 0.65 : 1.0;
    return rate * lvl * pen;
}
static cJSON* AfSortSuggestions(cJSON* cands) {
    int n = cJSON_GetArraySize(cands), i, j, k;
    typedef struct { cJSON* item; double score; } AfSugSortItem;
    AfSugSortItem* arr;
    cJSON* out = cJSON_CreateArray();
    if (n <= 0) return out;
    arr = (AfSugSortItem*)malloc(sizeof(AfSugSortItem) * (size_t)n);
    if (!arr) return out;
    for (i = 0; i < n; i++) {
        arr[i].item = cJSON_GetArrayItem(cands, i);
        arr[i].score = AfSugScoreFor(arr[i].item);
    }
    for (i = 1; i < n; i++) {
        AfSugSortItem t = arr[i];
        j = i - 1;
        while (j >= 0 && arr[j].score < t.score) { arr[j + 1] = arr[j]; j--; }
        arr[j + 1] = t;
    }
    for (k = 0; k < n; k++) {
        cJSON* cp = cJSON_Duplicate(arr[k].item, 1);
        cJSON_AddNumberToObject(cp, "rank_score", arr[k].score);
        cJSON_AddItemToArray(out, cp);
    }
    free(arr);
    return out;
}
static cJSON* AfActionOpenPage(const char* page, const char* cid, const char* hid, const char* hlabel, const char* label) {
    cJSON* a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "type", "open_page");
    cJSON_AddStringToObject(a, "page", page);
    if (cid) cJSON_AddStringToObject(a, "case_id", cid);
    if (hid) cJSON_AddStringToObject(a, "highlight_id", hid);
    if (hlabel) cJSON_AddStringToObject(a, "highlight_label", hlabel);
    if (label) cJSON_AddStringToObject(a, "label", label);
    return a;
}
static cJSON* AfSuggestStatsJson(void) {
    cJSON* s = cJSON_CreateObject();
    int rows = DbInt("SELECT COUNT(*) FROM assist_suggestions WHERE shown_count>0", NULL, 0);
    int acc = DbInt("SELECT COUNT(*) FROM assist_suggestions WHERE COALESCE(adopted_at,'')<>''", NULL, 0);
    int dis = DbInt("SELECT COUNT(*) FROM assist_suggestions WHERE status='dismissed'", NULL, 0);
    int shown = DbInt("SELECT COALESCE(SUM(shown_count),0) FROM assist_suggestions", NULL, 0);
    cJSON_AddNumberToObject(s, "shown", rows);
    cJSON_AddNumberToObject(s, "shown_total", shown);
    cJSON_AddNumberToObject(s, "accepted", acc);
    cJSON_AddNumberToObject(s, "dismissed", dis);
    cJSON_AddNumberToObject(s, "adoption_rate", rows > 0 ? (double)acc / (double)rows : 0.0);
    return s;
}
static cJSON* AfBuildSuggestions(const char* cid, const char* session_id, int record, int* http_ok) {
    cJSON* cands = cJSON_CreateArray();
    cJSON* out = cJSON_CreateArray();
    int i, n;
    if (http_ok) *http_ok = 200;
    if (!cid || !cid[0]) { cJSON_Delete(cands); return out; }
    {
        sqlite3_stmt* st = NULL; int cnt = 0; char hid[96] = "", hlabel[200] = "";
        DbLock();
        if (g_db && S.prepare_v2(g_db, "SELECT id,COALESCE(node_type,''),COALESCE(due_at,'') FROM deadlines WHERE case_id=? AND status<>'DONE' "
                                   "AND due_at < datetime('now','localtime') ORDER BY due_at LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) { AfCopy(hid, sizeof(hid), AfTxt(st, 0)); AfCopy(hlabel, sizeof(hlabel), AfTxt(st, 1)); }
            S.finalize(st);
        }
        DbUnlock();
        if (hid[0]) {
            char text[400];
            cnt = DbInt("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE' AND due_at < datetime('now','localtime')", (const char*[]){ cid }, 1);
            _snprintf(text, sizeof(text), "有 %d 个期限已超期（如：%s），建议立即处理或办理延期。", cnt, hlabel);
            text[sizeof(text) - 1] = 0;
            cJSON_AddItemToArray(cands, AfSugCandidate("deadline_overdue", "high", "期限超期", text,
                AfActionOpenPage("deadlines", cid, hid, hlabel, "查看期限")));
        }
    }
    {
        int photos = AfCountPhotos(cid);
        if (photos > 0) {
            char p3id[64] = "", p3st[32] = "";
            AfLatestP3(cid, p3id, sizeof(p3id), p3st, sizeof(p3st), NULL, 0, NULL, NULL, 0, NULL, 0);
            if (!strcmp(p3st, "running") || !strcmp(p3st, "queued")) { /* 运行中不打扰 */ }
            else if (!p3st[0] || !strcmp(p3st, "failed") || !strcmp(p3st, "cancelled")) {
                char text[400]; cJSON* a = cJSON_CreateObject(); cJSON* ar = cJSON_CreateObject();
                _snprintf(text, sizeof(text), "现场有 %d 张照片尚未成功完成3D重建，可一键发起照片3D重建。", photos);
                text[sizeof(text) - 1] = 0;
                cJSON_AddStringToObject(a, "type", "tool");
                cJSON_AddStringToObject(a, "tool", "photo3d.reconstruct");
                cJSON_AddStringToObject(ar, "case_id", cid);
                cJSON_AddItemToObject(a, "args", ar);
                cJSON_AddStringToObject(a, "label", "发起3D重建");
                cJSON_AddItemToArray(cands, AfSugCandidate("photo3d_photos", "medium", "照片3D重建", text, a));
            }
        }
    }
    {
        sqlite3_stmt* st = NULL; char hid[96] = "", hlabel[200] = ""; int cnt = 0;
        DbLock();
        if (g_db && S.prepare_v2(g_db, "SELECT id,COALESCE(code,''),COALESCE(status,'') FROM evidence WHERE case_id=? "
                                   "AND COALESCE(status,'') NOT IN ('TESTED','NOTIFIED','TRANSFERRED','ARCHIVED') ORDER BY rowid DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) { AfCopy(hid, sizeof(hid), AfTxt(st, 0)); AfCopy(hlabel, sizeof(hlabel), AfTxt(st, 1)); }
            S.finalize(st);
        }
        DbUnlock();
        if (hid[0]) {
            char text[400];
            cnt = DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=? AND COALESCE(status,'') NOT IN ('TESTED','NOTIFIED','TRANSFERRED','ARCHIVED')", (const char*[]){ cid }, 1);
            _snprintf(text, sizeof(text), "有 %d 项证据尚未鉴定或未完成流转（如 %s），建议推进送检并更新状态。", cnt, hlabel);
            text[sizeof(text) - 1] = 0;
            cJSON_AddItemToArray(cands, AfSugCandidate("evidence_unappraised", "medium", "证据未鉴定", text,
                AfActionOpenPage("evidence", cid, hid, hlabel, "查看证据")));
        }
    }
    {
        sqlite3_stmt* st = NULL; char hid[96] = "", hlabel[200] = "", due[64] = "";
        DbLock();
        if (g_db && S.prepare_v2(g_db, "SELECT id,COALESCE(node_type,''),COALESCE(due_at,'') FROM deadlines WHERE case_id=? AND status<>'DONE' "
                                   "AND due_at >= datetime('now','localtime') AND due_at < datetime('now','localtime','+72 hours') ORDER BY due_at LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) { AfCopy(hid, sizeof(hid), AfTxt(st, 0)); AfCopy(hlabel, sizeof(hlabel), AfTxt(st, 1)); AfCopy(due, sizeof(due), AfTxt(st, 2)); }
            S.finalize(st);
        }
        DbUnlock();
        if (hid[0]) {
            char text[400];
            _snprintf(text, sizeof(text), "期限「%s」将在 72 小时内到期（%s），请提前办理。", hlabel, due);
            text[sizeof(text) - 1] = 0;
            cJSON_AddItemToArray(cands, AfSugCandidate("deadline_soon", "medium", "期限临期", text,
                AfActionOpenPage("deadlines", cid, hid, hlabel, "查看期限")));
        }
    }
    {
        sqlite3_stmt* st = NULL; char hid[96] = "", hlabel[200] = ""; int cnt = 0;
        DbLock();
        if (g_db && S.prepare_v2(g_db, "SELECT id,COALESCE(title,'') FROM documents WHERE case_id=? AND status='DRAFT' ORDER BY rowid DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) { AfCopy(hid, sizeof(hid), AfTxt(st, 0)); AfCopy(hlabel, sizeof(hlabel), AfTxt(st, 1)); }
            S.finalize(st);
        }
        DbUnlock();
        if (hid[0]) {
            char text[400];
            cnt = DbInt("SELECT COUNT(*) FROM documents WHERE case_id=? AND status='DRAFT'", (const char*[]){ cid }, 1);
            _snprintf(text, sizeof(text), "有 %d 份文书仍是草稿（如《%s》），尚未审核签章。", cnt, hlabel);
            text[sizeof(text) - 1] = 0;
            cJSON_AddItemToArray(cands, AfSugCandidate("doc_draft", "low", "文书草稿未签章", text,
                AfActionOpenPage("documents", cid, hid, hlabel, "查看草稿")));
        }
    }
    {
        char pid[96] = "", rawt[300] = "";
        sqlite3_stmt* st = NULL;
        DbLock();
        if (g_db && S.prepare_v2(g_db, "SELECT id,COALESCE(raw_text,'') FROM assist_plans WHERE case_id=? AND status='failed' "
                                   "ORDER BY updated_at DESC, rowid DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) { AfCopy(pid, sizeof(pid), AfTxt(st, 0)); AfCopy(rawt, sizeof(rawt), AfTxt(st, 1)); }
            S.finalize(st);
        }
        DbUnlock();
        if (pid[0]) {
            int failcnt = DbInt("SELECT COUNT(*) FROM assist_plans WHERE case_id=? AND status='failed' AND updated_at >= datetime('now','localtime','-24 hours')",
                                (const char*[]){ cid }, 1);
            char text2[420]; cJSON* a = cJSON_CreateObject();
            _snprintf(text2, sizeof(text2), "检测到最近 24 小时有 %d 次计划执行失败（如：%.60s），可一键复用该计划的步骤重新执行或查看原因。", failcnt > 0 ? failcnt : 1, rawt);
            text2[sizeof(text2) - 1] = 0;
            cJSON_AddStringToObject(a, "type", "reuse_plan");
            cJSON_AddStringToObject(a, "plan_id", pid);
            cJSON_AddStringToObject(a, "label", "复用失败计划");
            cJSON_AddItemToArray(cands, AfSugCandidate("repeat_failure", "high", "失败计划可重试", text2, a));
        }
    }
    {
        char pid[96] = "", rawt[300] = "";
        sqlite3_stmt* st = NULL;
        DbLock();
        if (g_db && S.prepare_v2(g_db, "SELECT id,COALESCE(raw_text,'') FROM assist_plans WHERE case_id=? AND status='awaiting_confirm' "
                                   "ORDER BY updated_at DESC, rowid DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) { AfCopy(pid, sizeof(pid), AfTxt(st, 0)); AfCopy(rawt, sizeof(rawt), AfTxt(st, 1)); }
            S.finalize(st);
        }
        DbUnlock();
        if (pid[0]) {
            char text2[420]; cJSON* a = cJSON_CreateObject();
            _snprintf(text2, sizeof(text2), "有一项计划待确认（%.70s），可一键确认执行，或回到卡片查看依据后取消。", rawt);
            text2[sizeof(text2) - 1] = 0;
            cJSON_AddStringToObject(a, "type", "confirm_plan");
            cJSON_AddStringToObject(a, "plan_id", pid);
            cJSON_AddStringToObject(a, "label", "确认待执行计划");
            cJSON_AddItemToArray(cands, AfSugCandidate("pending_confirm", "medium", "待确认计划", text2, a));
        }
    }
    {
        int pn = DbInt("SELECT COUNT(*) FROM portrait_sketches WHERE case_id=?", (const char*[]){ cid }, 1);
        if (pn > 0) {
            int psn = DbInt("SELECT COUNT(*) FROM portrait_sketches WHERE case_id=? AND COALESCE(target_type,'')='scene'", (const char*[]){ cid }, 1);
            if (psn == 0) {
                sqlite3_stmt* st = NULL; char pid[96] = "", pname[200] = "", ptype[32] = "";
                DbLock();
                if (g_db && S.prepare_v2(g_db, "SELECT id,COALESCE(target_type,''),COALESCE(name,'') FROM portrait_sketches WHERE case_id=? "
                                           "ORDER BY COALESCE(updated_at,created_at,'') DESC, rowid DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                    S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                    if (S.step(st) == SQLITE_ROW) { AfCopy(pid, sizeof(pid), AfTxt(st, 0)); AfCopy(ptype, sizeof(ptype), AfTxt(st, 1)); AfCopy(pname, sizeof(pname), AfTxt(st, 2)); }
                    S.finalize(st);
                }
                DbUnlock();
                if (pid[0]) {
                    char text[420];
                    _snprintf(text, sizeof(text), "已有 %d 张模拟画像（最近：%s·%s），尚未生成现场还原图；可继续在模拟画像室生成现场还原图，或用画像开展言景核验/动态重演/推演沙盘。", pn, ptype, pname);
                    text[sizeof(text) - 1] = 0;
                    cJSON_AddItemToArray(cands, AfSugCandidate("portrait_followup", "low", "画像联动下一步", text,
                        AfActionOpenPage("portrait", cid, pid, pname, "打开模拟画像室")));
                }
            }
        }
    }
    {
        cJSON* sorted = AfSortSuggestions(cands);
        cJSON_Delete(cands);
        cands = sorted;
    }
    n = cJSON_GetArraySize(cands);
    for (i = 0; i < n && cJSON_GetArraySize(out) < 3; i++) {
        cJSON* cand = cJSON_GetArrayItem(cands, i);
        const char* key = AfJStr(cand, "key");
        char existingId[96] = "";
        char* aj = AfPrint(cJSON_GetObjectItemCaseSensitive(cand, "action"));
        char at[32];
        NowStr(at, sizeof(at));
        if (!record) {
            cJSON* o = cJSON_Duplicate(cand, 1);
            cJSON_AddStringToObject(o, "id", "");
            cJSON_AddStringToObject(o, "status", "preview");
            cJSON_AddNumberToObject(o, "shown_count", 0);
            cJSON_AddItemToArray(out, o);
            free(aj);
            continue;
        }
        {
            sqlite3_stmt* st = NULL;
            DbLock();
            if (g_db && S.prepare_v2(g_db, "SELECT id FROM assist_suggestions WHERE case_id=? AND key=? ORDER BY updated_at DESC, rowid DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                S.bind_text(st, 2, key, -1, SQLITE_TRANSIENT);
                if (S.step(st) == SQLITE_ROW) AfCopy(existingId, sizeof(existingId), AfTxt(st, 0));
                S.finalize(st);
            }
            DbUnlock();
        }
        if (existingId[0]) {
            int suppressed = 0;
            if (AfI1("SELECT COUNT(*) FROM assist_suggestions WHERE id=? AND status='dismissed' AND COALESCE(dismissed_until,'') > datetime('now','localtime')", existingId) > 0)
                suppressed = 1;
            if (AfI1("SELECT COUNT(*) FROM assist_suggestions WHERE id=? AND COALESCE(adopted_at,'')<>'' AND adopted_at > datetime('now','localtime','-1 hour')", existingId) > 0)
                suppressed = 1;
            if (suppressed) { free(aj); continue; }
            {
                int setShown = AfI1("SELECT COUNT(*) FROM assist_suggestions WHERE id=? AND COALESCE(last_shown_at,'') > datetime('now','localtime','-10 minutes')", existingId) == 0;
                if (setShown) {
                    const char* ps[7] = { AfJStr(cand, "level"), AfJStr(cand, "title"), AfJStr(cand, "text"), aj ? aj : "{}", at, at, existingId };
                    DbRun("UPDATE assist_suggestions SET level=?, title=?, text=?, action_json=?, updated_at=?, status='shown', "
                          "shown_count=COALESCE(shown_count,0)+1, last_shown_at=?, dismissed_until='' WHERE id=?", ps, 7);
                } else {
                    const char* p2[6] = { AfJStr(cand, "level"), AfJStr(cand, "title"), AfJStr(cand, "text"), aj ? aj : "{}", at, existingId };
                    DbRun("UPDATE assist_suggestions SET level=?, title=?, text=?, action_json=?, updated_at=? WHERE id=?", p2, 6);
                }
            }
            {
                cJSON* o = cJSON_Duplicate(cand, 1);
                cJSON_AddStringToObject(o, "id", existingId);
                cJSON_AddStringToObject(o, "status", "shown");
                cJSON_AddNumberToObject(o, "shown_count", DbInt("SELECT COALESCE(shown_count,0) FROM assist_suggestions WHERE id=?", (const char*[]){ existingId }, 1));
                cJSON_AddItemToArray(out, o);
            }
        } else {
            char nid[64];
            NewId("sug", nid, sizeof(nid));
            {
                const char* ps[15] = { nid, session_id ? session_id : "", cid, key, AfJStr(cand, "level"), AfJStr(cand, "title"),
                    AfJStr(cand, "text"), aj ? aj : "{}", "shown", "1", at, at, at, "", "" };
                DbRun("INSERT INTO assist_suggestions(id,session_id,case_id,key,level,title,text,action_json,status,shown_count,"
                      "last_shown_at,created_at,updated_at,dismissed_until,adopted_at) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", ps, 15);
            }
            {
                cJSON* o = cJSON_Duplicate(cand, 1);
                cJSON_AddStringToObject(o, "id", nid);
                cJSON_AddStringToObject(o, "status", "shown");
                cJSON_AddNumberToObject(o, "shown_count", 1);
                cJSON_AddItemToArray(out, o);
            }
        }
        free(aj);
    }
    cJSON_Delete(cands);
    return out;
}

/* ================================================================== */
/* 上下文追问判断                                                      */
/* ================================================================== */

static int AfIsYesText(const char* t) {
    if (!t || strlen(t) > 48) return 0;
    return strstr(t, "确认") || strstr(t, "确定") || strstr(t, "执行") || strstr(t, "同意") ||
           strstr(t, "批准") || strstr(t, "继续") || strstr(t, "可以") || strstr(t, "好的") ||
           !strcmp(t, "好") || !strcmp(t, "行");
}
static int AfIsNoText(const char* t) {
    if (!t || strlen(t) > 48) return 0;
    return strstr(t, "取消") || strstr(t, "算了") || strstr(t, "不用") || strstr(t, "放弃") ||
           strstr(t, "不要执行") || strstr(t, "不执行") || strstr(t, "先不");
}
static int AfIsUndoText(const char* t) {
    if (!t || strlen(t) > 60) return 0;
    return strstr(t, "撤销") || strstr(t, "回滚") || strstr(t, "撤回") || strstr(t, "恢复刚才") || strstr(t, "反悔");
}
static int AfIsRetryText(const char* t) {
    if (!t || strlen(t) > 48) return 0;
    return strstr(t, "重试") || strstr(t, "再试") || strstr(t, "重新执行") || strstr(t, "重新来");
}
static int AfIsResultAskText(const char* t) {
    if (!t || strlen(t) > 72) return 0;
    return strstr(t, "结果") || strstr(t, "进度") || strstr(t, "怎么样了") || strstr(t, "完成了吗") ||
           strstr(t, "到哪一步") || strstr(t, "状态如何");
}
static char* AfErrJson(const char* msg) {
    cJSON* o = cJSON_CreateObject();
    char* js;
    cJSON_AddBoolToObject(o, "ok", 0);
    cJSON_AddStringToObject(o, "message", msg ? msg : "处理失败");
    js = AfPrint(o);
    cJSON_Delete(o);
    return js;
}
static char* AfFollowRespPrint(const char* plan_id, const char* user, int with_sugg) {
    cJSON* p = AfLoadPlan(plan_id);
    AfCtx c2;
    cJSON* r;
    char* js;
    if (!p) return AfErrJson("计划不存在");
    AfCtxLoad(&c2, user && user[0] ? user : "admin");
    if (AfJStr(p, "case_id")[0]) AfCopy(c2.case_id, sizeof(c2.case_id), AfJStr(p, "case_id"));
    AfCtxFillCase(&c2);
    if (AfJStr(p, "session_id")[0]) AfCopy(c2.session_id, sizeof(c2.session_id), AfJStr(p, "session_id"));
    r = AfPlanRespJson(p, &c2, with_sugg);
    js = r ? AfPrint(r) : NULL;
    if (r) cJSON_Delete(r);
    cJSON_Delete(p);
    AfCtxFree(&c2);
    return js ? js : AfErrJson("序列化失败");
}

/* 计划级置信度（依据规划模式给出等级 + 原因，不伪造执行结果） */
static void AfSetPlanConfidence(cJSON* plan, const char* mode) {
    cJSON* c = cJSON_CreateObject();
    const char* level = "medium";
    const char* label = "中";
    const char* reason = "大模型规划，参数经工具白名单与执行前预检校验；执行结果以真实数据为准";
    if (!strcmp(mode ? mode : "", "fallback")) { level = "high"; label = "高"; reason = "离线规则确定性匹配（无大模型时本地降级），参数由系统预检校验"; }
    else if (!strcmp(mode ? mode : "", "clarify")) { level = "high"; label = "高"; reason = "由上一轮澄清槽位补全生成，已合并原指令参数"; }
    else if (!strcmp(mode ? mode : "", "correction")) { level = "high"; label = "高"; reason = "继承上一轮计划并按用户纠正修改参数"; }
    else if (!strcmp(mode ? mode : "", "reuse")) { level = "high"; label = "高"; reason = "复用历史已执行计划参数，已重新解析案件与权限"; }
    else if (!strcmp(mode ? mode : "", "suggestion")) { level = "high"; label = "高"; reason = "来自真实案件数据缺口规则的主动建议"; }
    cJSON_AddStringToObject(c, "level", level);
    cJSON_AddStringToObject(c, "label", label);
    cJSON_AddStringToObject(c, "reason", reason);
    cJSON_DeleteItemFromObjectCaseSensitive(plan, "confidence");
    cJSON_AddItemToObject(plan, "confidence", c);
}

/* 解析待补充槽位回答：
 * 返回 1=生成可执行计划(*outVplan)；2=用户取消(*replyOut)；-1=无法识别（保持澄清）；3=自由补充合并到 textOut 后继续规划；0=非补充内容（已清除待澄清） */
static int AfClarifyResolve(AfCtx* ctx, const char* text, char* textOut, int tcap,
                            cJSON** outVplan, char* replyOut, int rcap) {
    cJSON* cl, *args, *steps, *raw, *v, *st;
    const char* slot, *tool, *question;
    char val[300] = "";
    if (outVplan) *outVplan = NULL;
    if (!ctx || !ctx->clarify[0]) return 0;
    cl = cJSON_Parse(ctx->clarify);
    if (!cl || !cJSON_IsObject(cl)) { if (cl) cJSON_Delete(cl); ctx->clarify[0] = 0; return 0; }
    slot = AfJStr(cl, "slot");
    tool = AfJStr(cl, "tool");
    question = AfJStr(cl, "question");
    if (AfIsNoText(text) || strstr(text, "取消") || strstr(text, "算了")) {
        ctx->clarify[0] = 0;
        AfCtxSave(ctx);
        _snprintf(replyOut, rcap, "已取消待补充的指令（%s），未执行任何操作。", question[0] ? question : "待补充信息");
        replyOut[rcap - 1] = 0;
        cJSON_Delete(cl);
        return 2;
    }
    if (strlen(text) > 240) { ctx->clarify[0] = 0; AfCtxSave(ctx); cJSON_Delete(cl); return 0; }
    if (!strcmp(slot, "freeform")) {
        const char* orig = AfJStr(cl, "raw_text");
        _snprintf(textOut, tcap, "%s（补充：%s）", orig[0] ? orig : "", text);
        textOut[tcap - 1] = 0;
        ctx->clarify[0] = 0;
        AfCtxSave(ctx);
        cJSON_Delete(cl);
        return 3;
    }
    args = cJSON_GetObjectItemCaseSensitive(cl, "args");
    args = (args && cJSON_IsObject(args)) ? cJSON_Duplicate(args, 1) : cJSON_CreateObject();
    if (!strcmp(slot, "type")) {
        static const char* const types[] = { "取保候审", "监视居住", "刑事拘留", "行政拘留", "拘留", "逮捕", "拘传", "传唤" };
        const char* hit = NULL;
        int i;
        for (i = 0; i < (int)(sizeof(types) / sizeof(types[0])); i++) {
            if (strstr(text, types[i])) { hit = types[i]; break; }
        }
        if (!hit) {
            if (replyOut) { _snprintf(replyOut, rcap, "未识别到期限类型，请回复：传唤/拘传/刑事拘留/逮捕/取保候审/监视居住"); replyOut[rcap - 1] = 0; }
            cJSON_Delete(args); cJSON_Delete(cl);
            return -1;
        }
        AfCopy(val, sizeof(val), hit);
        cJSON_DeleteItemFromObjectCaseSensitive(args, "type");
        cJSON_AddStringToObject(args, "type", val);
    } else if (!strcmp(slot, "title") || !strcmp(slot, "label") || !strcmp(slot, "detail") || !strcmp(slot, "keyword")) {
        const char* p = text;
        static const char* const lead[] = { "叫", "是", "标题是", "名称是", "内容为", "：" };
        int i, changed = 1;
        { int sk; while ((sk = AfSepLen(p)) > 0) p += sk; }
        AfClip(val, sizeof(val), p, 240);
        while (changed) {
            changed = 0;
            for (i = 0; i < (int)(sizeof(lead) / sizeof(lead[0])); i++) {
                size_t ll = strlen(lead[i]);
                while (!strncmp(val, lead[i], ll)) { memmove(val, val + ll, strlen(val + ll) + 1); changed = 1; }
            }
        }
        if (!val[0]) { cJSON_Delete(args); cJSON_Delete(cl); return 0; }
        cJSON_DeleteItemFromObjectCaseSensitive(args, slot);
        cJSON_AddStringToObject(args, slot, val);
    } else if (!strcmp(slot, "q") || !strcmp(slot, "id") || !strcmp(slot, "agent")) {
        AfClip(val, sizeof(val), text, 200);
        cJSON_DeleteItemFromObjectCaseSensitive(args, slot);
        cJSON_AddStringToObject(args, slot, val);
    } else {
        cJSON_Delete(args); cJSON_Delete(cl);
        return 0;
    }
    raw = cJSON_CreateObject();
    steps = cJSON_CreateArray();
    st = cJSON_CreateObject();
    cJSON_AddStringToObject(raw, "intent", "task");
    {
        char ub[400];
        _snprintf(ub, sizeof(ub), "继承上一轮待补充指令，已补充 %s=%.120s", slot, val); ub[sizeof(ub) - 1] = 0;
        cJSON_AddStringToObject(raw, "understanding", ub);
    }
    cJSON_AddStringToObject(st, "tool", tool);
    cJSON_AddItemToObject(st, "args", args);
    {
        char tbuf[240];
        const char* orig = AfJStr(cl, "raw_text");
        _snprintf(tbuf, sizeof(tbuf), "%s（已补充%s）", orig[0] ? orig : tool, val); tbuf[sizeof(tbuf) - 1] = 0;
        cJSON_AddStringToObject(st, "title", tbuf);
    }
    cJSON_AddItemToArray(steps, st);
    cJSON_AddItemToObject(raw, "steps", steps);
    v = AfValidatePlan(raw, ctx->case_id, text);
    cJSON_Delete(raw);
    cJSON_Delete(cl);
    if (!v) {
        if (replyOut) { _snprintf(replyOut, rcap, "补充内容未通过校验，请重新回复补充信息"); replyOut[rcap - 1] = 0; }
        return -1;
    }
    ctx->clarify[0] = 0;
    AfCtxSave(ctx);
    if (outVplan) *outVplan = v; else cJSON_Delete(v);
    return 1;
}

/* 用户纠正继承：识别「不对/改成/改为/应该是/修正」并把上一轮计划参数按纠正内容改写 */
static int AfIsCorrectionText(const char* t) {
    if (!t) return 0;
    if (strstr(t, "不对") || strstr(t, "改成") || strstr(t, "改为") || strstr(t, "应该是") ||
        strstr(t, "修正") || strstr(t, "纠正") || strstr(t, "写错了") || strstr(t, "不是")) return 1;
    return 0;
}
static cJSON* AfCorrectionApply(cJSON* last, const char* text, AfCtx* ctx, char* note, int ncap) {
    cJSON* steps;
    cJSON* raw, *nsteps;
    int i, n, patched = 0;
    const char* tail = NULL;
    const char* kws[] = { "改成", "改为", "应该是", "修正为", "纠正为", "改成：" };
    if (!last || !text) return NULL;
    if (note && ncap > 0) note[0] = 0;
    for (i = 0; i < (int)(sizeof(kws) / sizeof(kws[0])); i++) {
        const char* p = strstr(text, kws[i]);
        if (p) { tail = p + strlen(kws[i]); break; }
    }
    if (tail) { int sk; while ((sk = AfSepLen(tail)) > 0) tail += sk; }
    steps = AfStepsOf(last);
    n = steps ? cJSON_GetArraySize(steps) : 0;
    raw = cJSON_CreateObject();
    nsteps = cJSON_CreateArray();
    for (i = 0; i < n; i++) {
        cJSON* s = cJSON_GetArrayItem(steps, i);
        cJSON* oa, *na;
        const char* tool;
        if (!s) continue;
        tool = AfJStr(s, "tool");
        oa = cJSON_GetObjectItemCaseSensitive(s, "args");
        na = (oa && cJSON_IsObject(oa)) ? cJSON_Duplicate(oa, 1) : cJSON_CreateObject();
        if (!strcmp(tool, "deadline.create") || !strcmp(tool, "deadline.done")) {
            static const char* const types[] = { "取保候审", "监视居住", "刑事拘留", "行政拘留", "拘留", "逮捕", "拘传", "传唤" };
            const char* hit = NULL; int k;
            for (k = 0; k < (int)(sizeof(types) / sizeof(types[0])); k++) if (strstr(text, types[k])) { hit = types[k]; break; }
            if (hit) {
                cJSON_DeleteItemFromObjectCaseSensitive(na, "type");
                cJSON_AddStringToObject(na, "type", hit);
                if (!strcmp(tool, "deadline.done")) cJSON_DeleteItemFromObjectCaseSensitive(na, "id");
                patched = 1;
            }
        } else if (!strcmp(tool, "todo.create") || !strcmp(tool, "todo.update")) {
            if (tail && tail[0]) {
                if (!strcmp(tool, "todo.create")) { cJSON_DeleteItemFromObjectCaseSensitive(na, "title"); cJSON_AddStringToObject(na, "title", tail); }
                else { cJSON_DeleteItemFromObjectCaseSensitive(na, "keyword"); cJSON_AddStringToObject(na, "keyword", tail); }
                patched = 1;
            }
        } else if (!strcmp(tool, "document.draft")) {
            static const char* const dtypes[] = { "立案决定书", "不予立案通知书", "受案登记表", "传唤证", "拘传证", "拘留证", "逮捕证",
                "取保候审决定书", "监视居住决定书", "起诉意见书", "询问笔录", "讯问笔录", "调解协议书" };
            const char* hit = NULL; int k;
            for (k = 0; k < (int)(sizeof(dtypes) / sizeof(dtypes[0])); k++) if (strstr(text, dtypes[k])) { hit = dtypes[k]; break; }
            if (hit) { cJSON_DeleteItemFromObjectCaseSensitive(na, "type"); cJSON_AddStringToObject(na, "type", hit); patched = 1; }
        } else if (!strcmp(tool, "annotation.create")) {
            if (tail && tail[0]) { cJSON_DeleteItemFromObjectCaseSensitive(na, "label"); cJSON_AddStringToObject(na, "label", tail); patched = 1; }
        } else if (!strcmp(tool, "timeline.add")) {
            if (tail && tail[0]) { cJSON_DeleteItemFromObjectCaseSensitive(na, "detail"); cJSON_AddStringToObject(na, "detail", tail); patched = 1; }
        } else if (!strcmp(tool, "search")) {
            if (tail && tail[0]) { cJSON_DeleteItemFromObjectCaseSensitive(na, "q"); cJSON_AddStringToObject(na, "q", tail); patched = 1; }
        }
        {
            cJSON* ns = cJSON_CreateObject();
            cJSON_AddStringToObject(ns, "tool", tool);
            cJSON_AddItemToObject(ns, "args", na);
            cJSON_AddStringToObject(ns, "title", AfJStr(s, "title"));
            cJSON_AddItemToArray(nsteps, ns);
        }
    }
    if (!patched) { cJSON_Delete(raw); cJSON_Delete(nsteps); return NULL; }
    cJSON_AddStringToObject(raw, "intent", "task");
    cJSON_AddStringToObject(raw, "understanding", "用户纠正上一轮计划，已继承原步骤并按纠正修改参数");
    cJSON_AddItemToObject(raw, "steps", nsteps);
    if (note && ncap > 0) AfCopy(note, ncap, "已继承上一轮计划并按纠正改写参数");
    {
        cJSON* v = AfValidatePlan(raw, ctx ? ctx->case_id : "", text);
        cJSON_Delete(raw);
        return v;
    }
}

/* ================================================================== */
/* 统一对话入口：上下文 + 计划 + 执行                                  */
/* ================================================================== */

static char* AfTurnCore(cJSON* req, const char* user, const char* transcript_override, int* defer_flag) {
    char text[4096] = "";
    char actor[64];
    char role[24];
    const char* source;
    const char* case_arg;
    AfCtx ctx;
    cJSON* last = NULL;
    cJSON* vplan = NULL;
    char* prompt = NULL;
    int guardAct = 0;
    cJSON* clarV = NULL;
    const char* clar_mode = NULL;
    char corrected_id[80] = "";
    char clar_reply[500] = "";
    int clar_rc = 0;
    if (defer_flag) *defer_flag = 0;
    AfEnsureTables();
    if (!req) return AfErrJson("缺少请求");
    {
        const char* t = (transcript_override && transcript_override[0]) ? transcript_override : AfJStr(req, "text");
        AfClip(text, sizeof(text), t, 3900);
    }
    if (!text[0]) return AfErrJson("缺少 text");
    AfCopy(actor, sizeof(actor), (user && user[0]) ? user : "admin");
    source = AfJStr(req, "source");
    if (!source[0]) source = (transcript_override && transcript_override[0]) ? "voice" : "text";
    {
        char* gj = CareGuardEvaluateJson(text, "input", 0, &guardAct);
        if (gj) free(gj);
        if (guardAct >= 2) {
            Audit(actor, "GUARD_BLOCK", "assist_input", "", "care_guard");
            {
                cJSON* r = cJSON_CreateObject();
                char* js;
                cJSON_AddBoolToObject(r, "ok", 1);
                cJSON_AddBoolToObject(r, "blocked", 1);
                cJSON_AddStringToObject(r, "status", "blocked");
                cJSON_AddStringToObject(r, "mode", "guard");
                cJSON_AddStringToObject(r, "reply", "该请求触发办案安全护栏，已拒绝执行。请调整为合法合规的办案指令。");
                js = AfPrint(r);
                cJSON_Delete(r);
                return js;
            }
        }
    }
    AfNormalizeRole(AfJStr(req, "role"), role, sizeof(role));
    if (!AfJStr(req, "role")[0]) AfCopy(role, sizeof(role), "admin");
    AfCtxLoad(&ctx, actor);
    AfCopy(ctx.role, sizeof(ctx.role), role);
    AfCopy(ctx.source, sizeof(ctx.source), source);
    if (AfJStr(req, "session_id")[0]) AfCopy(ctx.session_id, sizeof(ctx.session_id), AfJStr(req, "session_id"));
    AfApplyUiContext(&ctx, AfJStr(req, "ui_context"));
    case_arg = AfJStr(req, "case_id");
    if (case_arg[0]) {
        char rcid[160];
        if (!AfResolveCaseArg(case_arg, rcid, sizeof(rcid))) {
            AfCtxFree(&ctx);
            return AfErrJson("案件不存在");
        }
        AfCopy(ctx.case_id, sizeof(ctx.case_id), rcid);
    } else {
        char tcid[160], chk[160];
        if (AfResolveCaseFromText(text, tcid, sizeof(tcid))) AfCopy(ctx.case_id, sizeof(ctx.case_id), tcid);
        else if (ctx.case_id[0] && !AfResolveCaseArg(ctx.case_id, chk, sizeof(chk))) ctx.case_id[0] = 0;
        if (!ctx.case_id[0] && !AfDefaultCase(ctx.case_id, sizeof(ctx.case_id))) ctx.case_id[0] = 0;
    }
    AfCtxFillCase(&ctx);
    AfEnsureSession(&ctx, source, text, actor);
    AfCtxSave(&ctx);

    if (ctx.last_plan_id[0] && AfPlanRecent(ctx.last_plan_id, 45)) last = AfLoadPlan(ctx.last_plan_id);
    if (last) {
        const char* pid = AfJStr(last, "id");
        const char* pst = AfJStr(last, "status");
        if (!strcmp(pst, "awaiting_confirm")) {
            if (AfIsYesText(text)) {
                cJSON* p2 = AfConfirmPlan(pid, 1, actor, role);
                cJSON_Delete(last); AfCtxFree(&ctx);
                if (!p2) return AfErrJson("确认失败：计划不存在");
                cJSON_Delete(p2);
                return AfFollowRespPrint(pid, actor, 1);
            }
            if (AfIsNoText(text)) {
                cJSON* p2 = AfCancelPlan(pid, actor);
                cJSON_Delete(last); AfCtxFree(&ctx);
                if (p2) cJSON_Delete(p2);
                return AfFollowRespPrint(pid, actor, 1);
            }
            if (AfIsUndoText(text)) {
                if (AfHasDoneWriteUndo(last)) {
                    cJSON* p2 = AfUndoPlan(pid, actor, role);
                    cJSON_Delete(last); AfCtxFree(&ctx);
                    if (p2) cJSON_Delete(p2);
                } else {
                    cJSON* p2 = AfCancelPlan(pid, actor);
                    cJSON_Delete(last); AfCtxFree(&ctx);
                    if (p2) cJSON_Delete(p2);
                }
                return AfFollowRespPrint(pid, actor, 1);
            }
            if (AfIsRetryText(text)) {
                cJSON* p2 = AfConfirmPlan(pid, 1, actor, role);
                cJSON_Delete(last); AfCtxFree(&ctx);
                if (p2) cJSON_Delete(p2);
                return AfFollowRespPrint(pid, actor, 1);
            }
            if (AfIsResultAskText(text)) {
                cJSON* r = AfPlanRespJson(last, &ctx, 1);
                char rb[1600];
                _snprintf(rb, sizeof(rb), "上一轮计划尚未确认执行，请先回复「确认」或点击卡片上的确认执行（回复「取消」可放弃）。\n%s", AfJStr(last, "reply"));
                rb[sizeof(rb) - 1] = 0;
                cJSON_DeleteItemFromObjectCaseSensitive(r, "reply");
                cJSON_AddStringToObject(r, "reply", rb);
                cJSON_AddStringToObject(r, "note", "awaiting_confirm");
                AfLogAction(ctx.session_id, ctx.case_id, source, text, (transcript_override && transcript_override[0]) ? text : "",
                            AfJStr(last, "intent"), pid, "assist.followup", "awaiting_confirm", rb, "{}", actor);
                {
                    char* js = AfPrint(r);
                    cJSON_Delete(r); cJSON_Delete(last); AfCtxFree(&ctx);
                    return js;
                }
            }
        } else if (!strcmp(pst, "failed")) {
            if (AfIsRetryText(text)) {
                cJSON* p2 = AfRetryPlan(pid, actor, role);
                cJSON_Delete(last); AfCtxFree(&ctx);
                if (p2) cJSON_Delete(p2);
                return AfFollowRespPrint(pid, actor, 1);
            }
            if (AfIsUndoText(text) && AfHasDoneWriteUndo(last)) {
                cJSON* p2 = AfUndoPlan(pid, actor, role);
                cJSON_Delete(last); AfCtxFree(&ctx);
                if (p2) cJSON_Delete(p2);
                return AfFollowRespPrint(pid, actor, 1);
            }
        } else {
            if (AfIsUndoText(text) && AfHasDoneWriteUndo(last)) {
                cJSON* p2 = AfUndoPlan(pid, actor, role);
                cJSON_Delete(last); AfCtxFree(&ctx);
                if (p2) cJSON_Delete(p2);
                return AfFollowRespPrint(pid, actor, 1);
            }
        }
    }
    if (last) {
        if (!clarV && AfIsCorrectionText(text) && AfJStr(last, "status")[0]) {
            char cnote[200] = "";
            cJSON* cv = AfCorrectionApply(last, text, &ctx, cnote, sizeof(cnote));
            if (cv) {
                clarV = cv;
                clar_mode = "correction";
                AfCopy(corrected_id, sizeof(corrected_id), AfJStr(last, "id"));
            }
        }
    }
    if (last) { cJSON_Delete(last); last = NULL; }

    if (!clarV && ctx.clarify[0] && !AfJBool(req, "confirmed", 0)) {
        char t2[4096] = "";
        clar_rc = AfClarifyResolve(&ctx, text, t2, sizeof(t2), &clarV, clar_reply, sizeof(clar_reply));
        if (clar_rc == 3 && t2[0]) {
            AfCopy(text, sizeof(text), t2);
        } else if (clar_rc == 1 && clarV) {
            clar_mode = "clarify";
        } else if (clar_rc == 2) {
            cJSON* plan = AfNewPlan(ctx.session_id, ctx.case_id, source, text, "", actor, role);
            cJSON* r;
            char* js;
            cJSON_AddItemToObject(plan, "steps", cJSON_CreateArray());
            cJSON_AddItemToObject(plan, "suggestions", cJSON_CreateArray());
            AfCtxSetStr(plan, "status", "cancelled");
            AfCtxSetStr(plan, "intent", "clarify");
            AfCtxSetStr(plan, "mode", "clarify");
            AfCtxSetStr(plan, "reply", clar_reply);
            AfSetPlanConfidence(plan, "clarify");
            AfSavePlan(plan);
            AfSessionTouch(&ctx, "clarify", AfJStr(plan, "id"));
            Audit(actor, "ASSIST_CLARIFY_CANCEL", "assist_plan", AfJStr(plan, "id"), "");
            r = AfPlanRespJson(plan, &ctx, 1);
            js = r ? AfPrint(r) : NULL;
            if (r) cJSON_Delete(r);
            cJSON_Delete(plan);
            AfCtxFree(&ctx);
            return js ? js : AfErrJson("序列化失败");
        } else if (clar_rc == -1) {
            cJSON* plan = AfNewPlan(ctx.session_id, ctx.case_id, source, text, "", actor, role);
            cJSON* cl = cJSON_Parse(ctx.clarify);
            cJSON* r;
            char* js;
            cJSON_AddItemToObject(plan, "steps", cJSON_CreateArray());
            cJSON_AddItemToObject(plan, "suggestions", cJSON_CreateArray());
            if (cl && cJSON_IsObject(cl)) cJSON_AddItemToObject(plan, "clarify", cl); else if (cl) cJSON_Delete(cl);
            AfSetPlanConfidence(plan, "clarify");
            AfCtxSetStr(plan, "status", "clarifying");
            AfCtxSetStr(plan, "intent", "clarify");
            AfCtxSetStr(plan, "mode", "clarify");
            AfComposeReply(plan, &ctx, 0);
            AfSavePlan(plan);
            AfSessionTouch(&ctx, "clarify", AfJStr(plan, "id"));
            Audit(actor, "ASSIST_CLARIFY_RETRY", "assist_plan", AfJStr(plan, "id"), "");
            r = AfPlanRespJson(plan, &ctx, 1);
            js = r ? AfPrint(r) : NULL;
            if (r) cJSON_Delete(r);
            cJSON_Delete(plan);
            AfCtxFree(&ctx);
            return js ? js : AfErrJson("序列化失败");
        }
    }

    prompt = AfBuildPrompt(&ctx, AfJStr(req, "ui_context"));
    if (!prompt) { AfCtxFree(&ctx); return AfErrJson("内存不足"); }
    {
        const char* modeArg = AfJStr(req, "mode");
        int force_fb = !strcmp(modeArg, "fallback") || AfJBool(req, "no_llm", 0);
        int llm_defer = 0;
        const char* plan_mode = "fallback";
        char lerr[300] = "";
        if (clarV) {
            vplan = clarV;
            clarV = NULL;
            plan_mode = clar_mode ? clar_mode : "clarify";
        } else if (!force_fb && AiHasDeepSeek()) {
            vplan = AfLlmPlan(&ctx, text, prompt, lerr, sizeof(lerr), &llm_defer);
            if (vplan) plan_mode = "llm";
            if (llm_defer) {
                cJSON* r = cJSON_CreateObject();
                char* js;
                free(prompt);
                AfCtxSave(&ctx);
                if (defer_flag) *defer_flag = 1;
                cJSON_AddBoolToObject(r, "ok", 1);
                cJSON_AddBoolToObject(r, "defer", 1);
                cJSON_AddStringToObject(r, "session_id", ctx.session_id);
                cJSON_AddStringToObject(r, "case_id", ctx.case_id);
                cJSON_AddStringToObject(r, "mode", "llm");
                js = AfPrint(r);
                cJSON_Delete(r);
                AfCtxFree(&ctx);
                return js;
            }
        }
        if (!vplan) {
            int fb_defer = 0;
            cJSON* raw = AfFallbackPlan(text, &ctx, &fb_defer);
            if (raw) {
                if (!strcmp(AfJStr(raw, "intent"), "clarify")) vplan = cJSON_Duplicate(raw, 1);
                else vplan = AfValidatePlan(raw, ctx.case_id, text);
                cJSON_Delete(raw);
            }
            if (!vplan || fb_defer) {
                cJSON* r = cJSON_CreateObject();
                char* js;
                free(prompt);
                AfCtxSave(&ctx);
                if (defer_flag) *defer_flag = 1;
                cJSON_AddBoolToObject(r, "ok", 1);
                cJSON_AddBoolToObject(r, "defer", 1);
                cJSON_AddStringToObject(r, "session_id", ctx.session_id);
                cJSON_AddStringToObject(r, "case_id", ctx.case_id);
                cJSON_AddStringToObject(r, "mode", plan_mode);
                js = AfPrint(r);
                cJSON_Delete(r);
                AfCtxFree(&ctx);
                return js;
            }
            plan_mode = "fallback";
        }
        {
            char transcript[4096] = "";
            cJSON* plan = AfNewPlan(ctx.session_id, ctx.case_id, source, text, "", actor, role);
            cJSON* steps = cJSON_GetObjectItemCaseSensitive(vplan, "steps");
            cJSON* sug = cJSON_GetObjectItemCaseSensitive(vplan, "suggestions");
            cJSON* vcl = cJSON_GetObjectItemCaseSensitive(vplan, "clarify");
            int allow = AfJBool(req, "confirmed", 0);
            if (transcript_override && transcript_override[0]) {
                AfClip(transcript, sizeof(transcript), transcript_override, 3900);
                AfCtxSetStr(plan, "transcript", transcript);
            }
            AfCtxSetStr(plan, "mode", plan_mode);
            AfCtxSetStr(plan, "intent", AfJStr(vplan, "intent"));
            AfCtxSetStr(plan, "understanding", AfJStr(vplan, "understanding"));
            AfCtxSetStr(plan, "summary", AfJStr(vplan, "summary"));
            AfCtxSetStr(plan, "planner_reply", AfJStr(vplan, "planner_reply"));
            if (steps) cJSON_AddItemToObject(plan, "steps", cJSON_Duplicate(steps, 1));
            else cJSON_AddItemToObject(plan, "steps", cJSON_CreateArray());
            if (sug) cJSON_AddItemToObject(plan, "suggestions", cJSON_Duplicate(sug, 1));
            else cJSON_AddItemToObject(plan, "suggestions", cJSON_CreateArray());
            if (vcl && cJSON_IsObject(vcl)) cJSON_AddItemToObject(plan, "clarify", cJSON_Duplicate(vcl, 1));
            if (corrected_id[0]) AfCtxSetStr(plan, "corrected_from", corrected_id);
            if (AfJStr(req, "corrected_from")[0] && !corrected_id[0]) AfCtxSetStr(plan, "corrected_from", AfJStr(req, "corrected_from"));
            cJSON_Delete(vplan); vplan = NULL;
            {
                const char* p1[2] = { ctx.session_id, AfJStr(plan, "id") };
                DbRun("UPDATE assist_plans SET status='cancelled', reply='已被新的指令取代', updated_at=datetime('now','localtime') "
                      "WHERE session_id=? AND status='awaiting_confirm' AND id<>?", p1, 2);
            }
            {
                int need_clar = 0;
                cJSON* planSteps = AfStepsOf(plan);
                int sn = planSteps ? cJSON_GetArraySize(planSteps) : 0;
                cJSON* pcl = cJSON_GetObjectItemCaseSensitive(plan, "clarify");
                if (pcl && cJSON_IsObject(pcl)) need_clar = 1;
                if (!need_clar && sn > 0) {
                    AfDecorateSteps(plan, &ctx, plan_mode);
                    AfSetPlanConfidence(plan, plan_mode);
                    need_clar = AfPreflightPlan(plan, &ctx);
                } else {
                    AfSetPlanConfidence(plan, plan_mode);
                }
                if (need_clar) {
                    cJSON* cl2 = cJSON_GetObjectItemCaseSensitive(plan, "clarify");
                    if (cl2 && cJSON_IsObject(cl2)) {
                        char* cj = AfPrint(cl2);
                        if (cj) { AfCopy(ctx.clarify, sizeof(ctx.clarify), cj); free(cj); }
                        AfCtxSetStr(plan, "status", "clarifying");
                        if (!AfJStr(plan, "reply")[0]) AfCtxSetStr(plan, "reply", AfJStr(cl2, "question"));
                    }
                    AfCtxSave(&ctx);
                } else {
                    AfExecutePlan(plan, &ctx, allow);
                }
            }
            AfComposeReply(plan, &ctx, 1);
            AfUpdateCtxAfterPlan(&ctx, plan);
            AfSavePlan(plan);
            AfSessionTouch(&ctx, AfJStr(plan, "intent"), AfJStr(plan, "id"));
            {
                AfSessionDigestUpdate(ctx.session_id, ctx.case_id, plan, "turn");
            }
            {
                cJSON* m = cJSON_CreateObject();
                char* mj;
                cJSON_AddStringToObject(m, "mode", plan_mode);
                cJSON_AddStringToObject(m, "intent", AfJStr(plan, "intent"));
                cJSON_AddStringToObject(m, "source", source);
                if (AfJStr(req, "corrected_from")[0]) cJSON_AddStringToObject(m, "corrected_from", AfJStr(req, "corrected_from"));
                if (AfJStr(req, "asr")[0]) cJSON_AddStringToObject(m, "asr", AfJStr(req, "asr"));
                mj = AfPrint(m);
                cJSON_Delete(m);
                AfLogAction(ctx.session_id, ctx.case_id, source, text, transcript, AfJStr(plan, "intent"),
                            AfJStr(plan, "id"), "assist.turn", AfJStr(plan, "status"), AfJStr(plan, "reply"), mj, actor);
                free(mj);
            }
            Audit(actor, "ASSIST_TURN", "assist_plan", AfJStr(plan, "id"), AfJStr(plan, "intent"));
            {
                cJSON* r = AfPlanRespJson(plan, &ctx, 1);
                char* js = r ? AfPrint(r) : NULL;
                if (r) cJSON_Delete(r);
                cJSON_Delete(plan);
                free(prompt);
                AfCtxFree(&ctx);
                return js ? js : AfErrJson("序列化失败");
            }
        }
    }
}

static char* AfVoiceTurn(cJSON* req, const char* user) {
    const char* audio = AfJStr(req, "audio");
    const char* provided = AfJStr(req, "text");
    char transcript[8192] = "";
    char errbuf[512] = "";
    int asr_used = 0;
    cJSON* tReq;
    char* turnJs;
    int defer = 0;
    cJSON* resp;
    char* outStr;
    const char* reply;
    if (!req) return AfErrJson("缺少请求");
    if (provided && provided[0]) {
        AfClip(transcript, sizeof(transcript), provided, 4000);
    } else if (audio && audio[0]) {
        if (!AiAsr(audio, transcript, sizeof(transcript), errbuf, sizeof(errbuf)) || !transcript[0]) {
            cJSON* o = cJSON_CreateObject();
            char* js;
            cJSON_AddBoolToObject(o, "ok", 0);
            cJSON_AddStringToObject(o, "code", "ASR_FAILED");
            cJSON_AddStringToObject(o, "message", errbuf[0] ? errbuf : "语音识别失败");
            cJSON_AddStringToObject(o, "transcript", "");
            js = AfPrint(o);
            cJSON_Delete(o);
            return js;
        }
        asr_used = 1;
    } else {
        return AfErrJson("缺少 audio（WAV base64）或 text");
    }
    tReq = cJSON_CreateObject();
    cJSON_AddStringToObject(tReq, "text", transcript);
    cJSON_AddStringToObject(tReq, "source", "voice");
    if (AfJStr(req, "session_id")[0]) cJSON_AddStringToObject(tReq, "session_id", AfJStr(req, "session_id"));
    if (AfJStr(req, "case_id")[0]) cJSON_AddStringToObject(tReq, "case_id", AfJStr(req, "case_id"));
    if (AfJStr(req, "ui_context")[0]) cJSON_AddStringToObject(tReq, "ui_context", AfJStr(req, "ui_context"));
    if (AfJStr(req, "role")[0]) cJSON_AddStringToObject(tReq, "role", AfJStr(req, "role"));
    if (AfJStr(req, "mode")[0]) cJSON_AddStringToObject(tReq, "mode", AfJStr(req, "mode"));
    if (AfJBool(req, "no_llm", 0)) cJSON_AddBoolToObject(tReq, "no_llm", 1);
    if (AfJBool(req, "confirmed", 0)) cJSON_AddBoolToObject(tReq, "confirmed", 1);
    turnJs = AfTurnCore(tReq, user, transcript, &defer);
    cJSON_Delete(tReq);
    if (!turnJs) return AfErrJson("语音指令处理失败");
    if (defer) {
        cJSON* dj = cJSON_Parse(turnJs);
        if (dj) cJSON_Delete(dj);
        free(turnJs);
        {
            cJSON* o = cJSON_CreateObject();
            char* js;
            cJSON_AddBoolToObject(o, "ok", 1);
            cJSON_AddBoolToObject(o, "defer", 1);
            cJSON_AddStringToObject(o, "transcript", transcript);
            cJSON_AddStringToObject(o, "message", "该语音指令属于界面操控/设置类，需由前端指令总线执行");
            js = AfPrint(o);
            cJSON_Delete(o);
            return js;
        }
    }
    resp = cJSON_Parse(turnJs);
    free(turnJs);
    if (!resp || !cJSON_IsObject(resp)) {
        if (resp) cJSON_Delete(resp);
        return AfErrJson("语音结果解析失败");
    }
    cJSON_AddStringToObject(resp, "transcript", transcript);
    cJSON_AddBoolToObject(resp, "asr", asr_used);
    cJSON_AddStringToObject(resp, "transcript_source", asr_used ? "asr" : "text");
    reply = AfJStr(resp, "reply");
    /* 不再做任何语音合成：回复文本由前端全双工实时语音（XZDuplexVoice）播报，
     * 保持兼容字段 tts=false，不返回 audio（外部旧客户端也不会收到 TTS 音频）。 */
    cJSON_AddBoolToObject(resp, "tts", 0);
    {
        char det[220];
        const char* jid = AfJStr(resp, "plan_id");
        AfClip(det, sizeof(det), transcript, 160);
        Audit((user && user[0]) ? user : "admin", "ASSIST_VOICE", "assist_plan", jid, det);
    }
    outStr = AfPrint(resp);
    cJSON_Delete(resp);
    return outStr ? outStr : AfErrJson("序列化失败");
}

static char* AfRespCtx(AfCtx* c) {
    cJSON* r = cJSON_CreateObject();
    char* js;
    cJSON_AddBoolToObject(r, "ok", 1);
    cJSON_AddItemToObject(r, "context", AfCtxPublic(c));
    js = AfPrint(r);
    cJSON_Delete(r);
    return js;
}
static char* AfHandleCtxReport(cJSON* args, const char* user) {
    AfCtx c;
    char rcid[160];
    const char *page, *cid, *ctitle, *session;
    AfCtxLoad(&c, user);
    page = AfJStr(args, "page");
    if (!page[0]) page = AfJStr(args, "panel");
    if (!page[0]) page = AfJStr(args, "module");
    if (page[0]) AfCopy(c.page, sizeof(c.page), page);
    cid = AfJStr(args, "case_id");
    ctitle = AfJStr(args, "case_title");
    if (cid[0] && AfResolveCaseArg(cid, rcid, sizeof(rcid))) { AfCopy(c.case_id, sizeof(c.case_id), rcid); AfCtxFillCase(&c); }
    else if (ctitle[0] && AfResolveCaseArg(ctitle, rcid, sizeof(rcid))) { AfCopy(c.case_id, sizeof(c.case_id), rcid); AfCtxFillCase(&c); }
    if (AfJStr(args, "object_type")[0]) AfCopy(c.object_type, sizeof(c.object_type), AfJStr(args, "object_type"));
    if (AfJStr(args, "object_id")[0]) AfCopy(c.object_id, sizeof(c.object_id), AfJStr(args, "object_id"));
    if (AfJStr(args, "object_label")[0]) AfCopy(c.object_label, sizeof(c.object_label), AfJStr(args, "object_label"));
    session = AfJStr(args, "session_id");
    if (session[0]) AfCopy(c.session_id, sizeof(c.session_id), session);
    if (AfJStr(args, "role")[0]) AfNormalizeRole(AfJStr(args, "role"), c.role, sizeof(c.role));
    AfCtxSave(&c);
    {
        char* js = AfRespCtx(&c);
        AfCtxFree(&c);
        return js;
    }
}
static char* AfHandleCtxGet(cJSON* args, const char* user) {
    AfCtx c;
    char rcid[160];
    cJSON* r;
    char* js;
    AfCtxLoad(&c, user);
    if (AfJStr(args, "session_id")[0]) AfCopy(c.session_id, sizeof(c.session_id), AfJStr(args, "session_id"));
    if (AfJStr(args, "case_id")[0] && AfResolveCaseArg(AfJStr(args, "case_id"), rcid, sizeof(rcid))) {
        AfCopy(c.case_id, sizeof(c.case_id), rcid); AfCtxFillCase(&c);
    }
    AfApplyUiContext(&c, AfJStr(args, "ui_context"));
    if (AfJStr(args, "role")[0]) AfNormalizeRole(AfJStr(args, "role"), c.role, sizeof(c.role));
    if (!c.case_id[0]) { AfDefaultCase(c.case_id, sizeof(c.case_id)); AfCtxFillCase(&c); }
    AfCtxSave(&c);
    r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", 1);
    cJSON_AddItemToObject(r, "context", AfCtxPublic(&c));
    {
        cJSON* s = cJSON_CreateObject();
        char* t = c.session_id[0] ? AfS1("SELECT COALESCE(title,'') FROM assist_sessions WHERE id=?", c.session_id) : NULL;
        cJSON_AddStringToObject(s, "id", c.session_id);
        cJSON_AddStringToObject(s, "title", t ? t : "");
        cJSON_AddNumberToObject(s, "turn_count", c.session_id[0] ? AfI1("SELECT COALESCE(turn_count,0) FROM assist_sessions WHERE id=?", c.session_id) : 0);
        free(t);
        cJSON_AddItemToObject(r, "session", s);
    }
    cJSON_AddItemToObject(r, "recent_actions", AfRecentActionsJson(c.session_id, "", 10));
    if (c.last_plan_id[0]) {
        cJSON* p = AfLoadPlan(c.last_plan_id);
        if (p) {
            cJSON* ps = cJSON_CreateObject();
            cJSON_AddStringToObject(ps, "id", AfJStr(p, "id"));
            cJSON_AddStringToObject(ps, "status", AfJStr(p, "status"));
            cJSON_AddStringToObject(ps, "intent", AfJStr(p, "intent"));
            cJSON_AddStringToObject(ps, "raw_text", AfJStr(p, "raw_text"));
            cJSON_AddStringToObject(ps, "reply", AfJStr(p, "reply"));
            cJSON_AddStringToObject(ps, "created_at", AfJStr(p, "created_at"));
            cJSON_AddItemToObject(r, "last_plan", ps);
            cJSON_Delete(p);
        }
    }
    if (c.session_id[0]) {
        char* djs = AfS1("SELECT COALESCE(context_json,'') FROM assist_sessions WHERE id=?", c.session_id);
        if (djs && djs[0] && strcmp(djs, "{}") != 0) {
            cJSON* m = cJSON_Parse(djs);
            if (m && cJSON_IsObject(m)) cJSON_AddItemToObject(r, "memory", m);
            else if (m) cJSON_Delete(m);
        }
        free(djs);
    }
    if (c.clarify[0]) {
        cJSON* cl = cJSON_Parse(c.clarify);
        if (cl && cJSON_IsObject(cl)) cJSON_AddItemToObject(r, "clarify", cl);
        else if (cl) cJSON_Delete(cl);
    }
    js = AfPrint(r);
    cJSON_Delete(r);
    AfCtxFree(&c);
    return js;
}
static char* AfNewSession(cJSON* args, const char* user) {
    AfCtx c;
    char nid[64], at[32];
    const char* title = AfJStr(args, "title");
    AfCtxLoad(&c, user);
    /* 前端（案件详情/助手上下文栏）在新建会话时会传入当前案件；
     * 旧实现忽略 case_id，导致切换案件后新会话仍沿用旧案件（甚至已删除案件），
     * 助手回复“案件不存在”。此处优先采用传入的案件上下文并校验案件存在。 */
    {
        const char* in_cid = AfJStr(args, "case_id");
        if (!in_cid[0]) in_cid = AfJStr(args, "caseId");
        if (in_cid[0] && strcmp(in_cid, c.case_id) != 0) {
            AfCopy(c.case_id, sizeof(c.case_id), in_cid);
            c.case_title[0] = 0;
            c.case_no[0] = 0;
        }
        if (c.case_id[0]) {
            const char* in_title = AfJStr(args, "case_title");
            char* db_title = AfS1("SELECT COALESCE(title,'') FROM cases WHERE id=?", c.case_id);
            if (db_title && db_title[0]) {
                AfCopy(c.case_title, sizeof(c.case_title), db_title);
                AfCopy(c.case_no, sizeof(c.case_no), "");
                AfCtxFillCase(&c);
            } else if (in_title[0]) {
                AfCopy(c.case_title, sizeof(c.case_title), in_title);
            }
            free(db_title);
        }
    }
    NewId("asess", nid, sizeof(nid));
    NowStr(at, sizeof(at));
    AfCopy(c.session_id, sizeof(c.session_id), nid);
    c.last_plan_id[0] = 0;
    c.last_job_id[0] = 0;
    c.clarify[0] = 0;
    c.object_type[0] = 0;
    c.object_id[0] = 0;
    c.object_label[0] = 0;
    c.page[0] = 0;
    {
        const char* ps[11] = { nid, title[0] ? title : "新会话", c.case_id, "text", at, at, "", "", "{}", "0", user ? user : "admin" };
        DbRun("INSERT INTO assist_sessions(id,title,case_id,source,created_at,updated_at,last_intent,last_plan_id,context_json,turn_count,actor) "
              "VALUES(?,?,?,?,?,?,?,?,?,?,?)", ps, 11);
    }
    AfCtxSave(&c);
    {
        char* js = AfRespCtx(&c);
        AfCtxFree(&c);
        return js;
    }
}
static char* AfHandlePlanList(cJSON* args) {
    int limit = AfJNum(args, "limit", 20);
    const char* sid = AfJStr(args, "session_id");
    const char* cid = AfJStr(args, "case_id");
    const char* stf = AfJStr(args, "status");
    cJSON* r = cJSON_CreateObject(); cJSON* arr = cJSON_CreateArray();
    sqlite3_stmt* st = NULL;
    char* js;
    if (limit < 1) limit = 1;
    if (limit > 100) limit = 100;
    DbLock();
    if (g_db && S.prepare_v2(g_db, "SELECT id,COALESCE(session_id,''),COALESCE(case_id,''),COALESCE(source,''),COALESCE(raw_text,''),"
                                "COALESCE(transcript,''),COALESCE(intent,''),COALESCE(status,''),COALESCE(mode,''),COALESCE(reply,''),"
                                "COALESCE(undo_state,''),COALESCE(retry_count,0),COALESCE(created_at,''),COALESCE(updated_at,'') "
                                "FROM assist_plans WHERE (?='' OR session_id=?) AND (?='' OR case_id=?) AND (?='' OR status=?) "
                                "ORDER BY created_at DESC, rowid DESC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, sid, -1, SQLITE_TRANSIENT); S.bind_text(st, 2, sid, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 3, cid, -1, SQLITE_TRANSIENT); S.bind_text(st, 4, cid, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 5, stf, -1, SQLITE_TRANSIENT); S.bind_text(st, 6, stf, -1, SQLITE_TRANSIENT);
        S.bind_int64(st, 7, limit);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "id", AfTxt(st, 0));
            cJSON_AddStringToObject(o, "session_id", AfTxt(st, 1));
            cJSON_AddStringToObject(o, "case_id", AfTxt(st, 2));
            cJSON_AddStringToObject(o, "source", AfTxt(st, 3));
            cJSON_AddStringToObject(o, "raw_text", AfTxt(st, 4));
            cJSON_AddStringToObject(o, "transcript", AfTxt(st, 5));
            cJSON_AddStringToObject(o, "intent", AfTxt(st, 6));
            cJSON_AddStringToObject(o, "status", AfTxt(st, 7));
            cJSON_AddStringToObject(o, "mode", AfTxt(st, 8));
            cJSON_AddStringToObject(o, "reply", AfTxt(st, 9));
            cJSON_AddStringToObject(o, "undo_state", AfTxt(st, 10));
            cJSON_AddNumberToObject(o, "retry_count", S.column_int(st, 11));
            cJSON_AddStringToObject(o, "created_at", AfTxt(st, 12));
            cJSON_AddStringToObject(o, "updated_at", AfTxt(st, 13));
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    DbUnlock();
    cJSON_AddBoolToObject(r, "ok", 1);
    cJSON_AddNumberToObject(r, "count", cJSON_GetArraySize(arr));
    cJSON_AddItemToObject(r, "plans", arr);
    js = AfPrint(r);
    cJSON_Delete(r);
    return js;
}
static char* AfHandleSessions(cJSON* args) {
    int limit = AfJNum(args, "limit", 20);
    cJSON* r = cJSON_CreateObject(); cJSON* arr = cJSON_CreateArray();
    sqlite3_stmt* st = NULL; char* js;
    if (limit < 1) limit = 1; if (limit > 100) limit = 100;
    DbLock();
    if (g_db && S.prepare_v2(g_db, "SELECT id,COALESCE(title,''),COALESCE(case_id,''),COALESCE(source,''),COALESCE(last_intent,''),"
                                "COALESCE(last_plan_id,''),COALESCE(turn_count,0),COALESCE(created_at,''),COALESCE(updated_at,'') "
                                "FROM assist_sessions ORDER BY updated_at DESC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_int64(st, 1, limit);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "id", AfTxt(st, 0));
            cJSON_AddStringToObject(o, "title", AfTxt(st, 1));
            cJSON_AddStringToObject(o, "case_id", AfTxt(st, 2));
            cJSON_AddStringToObject(o, "source", AfTxt(st, 3));
            cJSON_AddStringToObject(o, "last_intent", AfTxt(st, 4));
            cJSON_AddStringToObject(o, "last_plan_id", AfTxt(st, 5));
            cJSON_AddNumberToObject(o, "turn_count", S.column_int(st, 6));
            cJSON_AddStringToObject(o, "created_at", AfTxt(st, 7));
            cJSON_AddStringToObject(o, "updated_at", AfTxt(st, 8));
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    DbUnlock();
    cJSON_AddBoolToObject(r, "ok", 1);
    cJSON_AddItemToObject(r, "sessions", arr);
    js = AfPrint(r);
    cJSON_Delete(r);
    return js;
}
static char* AfHandleSuggestDismiss(cJSON* args, const char* user) {
    const char* id = AfJStr(args, "id");
    char found[96] = "";
    if (!id[0]) {
        const char* key = AfJStr(args, "key");
        char cid[160];
        AfCtx c;
        AfCtxLoad(&c, user);
        if (AfJStr(args, "case_id")[0] && AfResolveCaseArg(AfJStr(args, "case_id"), cid, sizeof(cid))) { /* use */ }
        else AfCopy(cid, sizeof(cid), c.case_id);
        AfCtxFree(&c);
        if (key[0] && cid[0]) {
            sqlite3_stmt* st = NULL;
            DbLock();
            if (g_db && S.prepare_v2(g_db, "SELECT id FROM assist_suggestions WHERE case_id=? AND key=? ORDER BY updated_at DESC, rowid DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                S.bind_text(st, 2, key, -1, SQLITE_TRANSIENT);
                if (S.step(st) == SQLITE_ROW) AfCopy(found, sizeof(found), AfTxt(st, 0));
                S.finalize(st);
            }
            DbUnlock();
        }
        id = found;
    }
    if (!id || !id[0]) return AfErrJson("未找到对应建议");
    {
        int ch = 0;
        const char* ps[1] = { id };
        cJSON* r = cJSON_CreateObject(); char* js;
        DbRunEx("UPDATE assist_suggestions SET status='dismissed', dismissed_until=datetime('now','localtime','+4 hours'), "
                "updated_at=datetime('now','localtime') WHERE id=?", ps, 1, &ch);
        Audit(user && user[0] ? user : "admin", "ASSIST_SUGGEST_DISMISS", "assist_suggestion", id, "dismissed");
        cJSON_AddBoolToObject(r, "ok", ch > 0);
        cJSON_AddStringToObject(r, "id", id);
        cJSON_AddStringToObject(r, "message", ch > 0 ? "已关闭该建议（4 小时内不再提示）" : "建议不存在或已移除");
        cJSON_AddItemToObject(r, "stats", AfSuggestStatsJson());
        js = AfPrint(r);
        cJSON_Delete(r);
        return js;
    }
}
static char* AfHandleSuggestAccept(cJSON* args, const char* user) {
    const char* id = AfJStr(args, "id");
    char sid[96] = "", cid[160] = "", key[64] = "", title[300] = "", actionJson[4000] = "";
    char role[24];
    const char* actor = (user && user[0]) ? user : "admin";
    cJSON* act = NULL;
    cJSON* raw = NULL; cJSON* steps = NULL; cJSON* step = NULL;
    cJSON* vplan = NULL;
    AfCtx ctx;
    cJSON* plan = NULL;
    int found = 0;
    if (!id[0]) return AfErrJson("缺少建议 id");
    DbLock();
    {
        sqlite3_stmt* st = NULL;
        if (g_db && S.prepare_v2(g_db, "SELECT COALESCE(session_id,''),COALESCE(case_id,''),COALESCE(key,''),COALESCE(title,''),"
                                   "COALESCE(action_json,'') FROM assist_suggestions WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                found = 1;
                AfCopy(sid, sizeof(sid), AfTxt(st, 0));
                AfCopy(cid, sizeof(cid), AfTxt(st, 1));
                AfCopy(key, sizeof(key), AfTxt(st, 2));
                AfCopy(title, sizeof(title), AfTxt(st, 3));
                AfCopy(actionJson, sizeof(actionJson), AfTxt(st, 4));
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    if (!found) return AfErrJson("建议不存在");
    act = cJSON_Parse(actionJson);
    if (!act || !cJSON_IsObject(act)) { if (act) cJSON_Delete(act); return AfErrJson("建议动作数据无效"); }
    AfNormalizeRole(AfJStr(args, "role"), role, sizeof(role));
    AfCtxLoad(&ctx, actor);
    if (AfJStr(args, "session_id")[0]) AfCopy(ctx.session_id, sizeof(ctx.session_id), AfJStr(args, "session_id"));
    else if (sid[0]) AfCopy(ctx.session_id, sizeof(ctx.session_id), sid);
    if (cid[0]) { AfCopy(ctx.case_id, sizeof(ctx.case_id), cid); AfCtxFillCase(&ctx); }
    if (!ctx.case_id[0]) { AfDefaultCase(ctx.case_id, sizeof(ctx.case_id)); AfCtxFillCase(&ctx); }
    AfCopy(ctx.role, sizeof(ctx.role), role);
    AfCopy(ctx.user, sizeof(ctx.user), actor);
    AfEnsureSession(&ctx, "suggestion", title, actor);
    {
        const char* atype = AfJStr(act, "type");
        if (!strcmp(atype, "confirm_plan")) {
            const char* pid = AfJStr(act, "plan_id");
            cJSON* p2 = AfConfirmPlan(pid, 1, actor, role);
            cJSON* r;
            char* js;
            if (!p2) { cJSON_Delete(act); AfCtxFree(&ctx); return AfErrJson("待确认计划不存在或已失效"); }
            if (!strcmp(AfJStr(p2, "status"), "done")) {
                DbRun("UPDATE assist_suggestions SET status='accepted', adopted_at=datetime('now','localtime'), "
                      "updated_at=datetime('now','localtime') WHERE id=?", (const char*[]){ id }, 1);
            }
            Audit(actor, "ASSIST_SUGGEST_ACCEPT", "assist_suggestion", id, key);
            AfLogAction(ctx.session_id, ctx.case_id, "suggestion", title, "", "suggestion", AfJStr(p2, "id"),
                        "assist.suggest.accept", AfJStr(p2, "status"), AfJStr(p2, "reply"), "{}", actor);
            r = AfPlanRespJson(p2, &ctx, 0);
            {
                cJSON* sg = cJSON_CreateObject();
                cJSON_AddStringToObject(sg, "id", id);
                cJSON_AddStringToObject(sg, "key", key);
                cJSON_AddStringToObject(sg, "status", !strcmp(AfJStr(p2, "status"), "done") ? "accepted" : "shown");
                cJSON_AddItemToObject(r, "suggestion", sg);
                cJSON_AddItemToObject(r, "stats", AfSuggestStatsJson());
            }
            js = AfPrint(r);
            cJSON_Delete(r);
            cJSON_Delete(p2);
            cJSON_Delete(act);
            AfCtxFree(&ctx);
            return js ? js : AfErrJson("序列化失败");
        }
        if (!strcmp(atype, "reuse_plan")) {
            const char* pid = AfJStr(act, "plan_id");
            cJSON* old = AfLoadPlan(pid);
            cJSON* osteps = old ? AfStepsOf(old) : NULL;
            int sn = osteps ? cJSON_GetArraySize(osteps) : 0, i;
            cJSON* nsteps = cJSON_CreateArray();
            if (!old || sn == 0) {
                if (old) cJSON_Delete(old);
                cJSON_Delete(nsteps);
                cJSON_Delete(act);
                AfCtxFree(&ctx);
                return AfErrJson("历史计划不存在或没有步骤");
            }
            for (i = 0; i < sn; i++) {
                cJSON* s = cJSON_GetArrayItem(osteps, i);
                cJSON* ns, *oa, *na;
                const char* ac;
                char rcid[160];
                if (!s) continue;
                ns = cJSON_CreateObject();
                cJSON_AddStringToObject(ns, "tool", AfJStr(s, "tool"));
                cJSON_AddStringToObject(ns, "title", AfJStr(s, "title"));
                oa = cJSON_GetObjectItemCaseSensitive(s, "args");
                na = (oa && cJSON_IsObject(oa)) ? cJSON_Duplicate(oa, 1) : cJSON_CreateObject();
                ac = AfJStr(na, "case_id");
                if (ac[0]) {
                    if (AfResolveCaseArg(ac, rcid, sizeof(rcid))) {
                        cJSON_DeleteItemFromObjectCaseSensitive(na, "case_id");
                        cJSON_AddStringToObject(na, "case_id", rcid);
                    } else {
                        cJSON_DeleteItemFromObjectCaseSensitive(na, "case_id");
                    }
                }
                cJSON_AddItemToObject(ns, "args", na);
                cJSON_AddItemToArray(nsteps, ns);
            }
            {
                cJSON* rawR = cJSON_CreateObject();
                cJSON* vp;
                cJSON* nplan;
                cJSON* r;
                char* js;
                cJSON_AddStringToObject(rawR, "intent", "reuse");
                cJSON_AddStringToObject(rawR, "understanding", "复用历史计划步骤重新执行（已重新解析案件）");
                cJSON_AddItemToObject(rawR, "steps", cJSON_Duplicate(nsteps, 1));
                vp = AfValidatePlan(rawR, ctx.case_id, title);
                cJSON_Delete(rawR);
                if (!vp) {
                    cJSON_Delete(nsteps); cJSON_Delete(old); cJSON_Delete(act); AfCtxFree(&ctx);
                    return AfErrJson("复用计划校验失败");
                }
                nplan = AfNewPlan(ctx.session_id, ctx.case_id, "suggestion", title, "", actor, role);
                AfCtxSetStr(nplan, "mode", "reuse");
                AfCtxSetStr(nplan, "intent", "reuse");
                AfCtxSetStr(nplan, "understanding", "复用历史计划步骤重新执行（已重新解析案件）");
                cJSON_AddItemToObject(nplan, "steps", cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(vp, "steps"), 1));
                cJSON_AddItemToObject(nplan, "suggestions", cJSON_CreateArray());
                AfCtxSetStr(nplan, "reused_from", pid);
                AfDecorateSteps(nplan, &ctx, "reuse");
                AfSetPlanConfidence(nplan, "reuse");
                AfExecutePlan(nplan, &ctx, 0);
                AfComposeReply(nplan, &ctx, 1);
                AfUpdateCtxAfterPlan(&ctx, nplan);
                AfSavePlan(nplan);
                AfSessionTouch(&ctx, "reuse", AfJStr(nplan, "id"));
                AfSessionDigestUpdate(ctx.session_id, ctx.case_id, nplan, "reuse");
                if (!strcmp(AfJStr(nplan, "status"), "done")) {
                    DbRun("UPDATE assist_suggestions SET status='accepted', adopted_at=datetime('now','localtime'), "
                          "updated_at=datetime('now','localtime') WHERE id=?", (const char*[]){ id }, 1);
                }
                Audit(actor, "ASSIST_SUGGEST_ACCEPT", "assist_suggestion", id, key);
                Audit(actor, "ASSIST_PLAN_REUSE", "assist_plan", AfJStr(nplan, "id"), pid);
                AfLogAction(ctx.session_id, ctx.case_id, "suggestion", title, "", "reuse", AfJStr(nplan, "id"),
                            "assist.suggest.accept", AfJStr(nplan, "status"), AfJStr(nplan, "reply"), "{}", actor);
                r = AfPlanRespJson(nplan, &ctx, 0);
                {
                    cJSON* sg = cJSON_CreateObject();
                    cJSON_AddStringToObject(sg, "id", id);
                    cJSON_AddStringToObject(sg, "key", key);
                    cJSON_AddStringToObject(sg, "status", !strcmp(AfJStr(nplan, "status"), "done") ? "accepted" : "shown");
                    cJSON_AddItemToObject(r, "suggestion", sg);
                    cJSON_AddItemToObject(r, "stats", AfSuggestStatsJson());
                }
                js = AfPrint(r);
                cJSON_Delete(r); cJSON_Delete(nplan); cJSON_Delete(vp);
                cJSON_Delete(nsteps); cJSON_Delete(old); cJSON_Delete(act); AfCtxFree(&ctx);
                return js ? js : AfErrJson("序列化失败");
            }
        }
    }
    raw = cJSON_CreateObject();
    steps = cJSON_CreateArray();
    step = cJSON_CreateObject();
    {
        const char* atype = AfJStr(act, "type");
        if (!strcmp(atype, "open_page")) {
            cJSON* sa = cJSON_CreateObject();
            cJSON_AddStringToObject(step, "tool", "open_page");
            cJSON_AddStringToObject(sa, "page", AfJStr(act, "page"));
            if (AfJStr(act, "case_id")[0]) cJSON_AddStringToObject(sa, "case_id", AfJStr(act, "case_id"));
            else cJSON_AddStringToObject(sa, "case_id", ctx.case_id);
            if (AfJStr(act, "highlight_id")[0]) cJSON_AddStringToObject(sa, "highlight_id", AfJStr(act, "highlight_id"));
            if (AfJStr(act, "highlight_label")[0]) cJSON_AddStringToObject(sa, "highlight_label", AfJStr(act, "highlight_label"));
            cJSON_AddItemToObject(step, "args", sa);
        } else if (!strcmp(atype, "tool")) {
            const char* tool = AfJStr(act, "tool");
            cJSON* sa = cJSON_GetObjectItemCaseSensitive(act, "args");
            cJSON_AddStringToObject(step, "tool", tool);
            cJSON_AddItemToObject(step, "args", (sa && cJSON_IsObject(sa)) ? cJSON_Duplicate(sa, 1) : cJSON_CreateObject());
        } else {
            cJSON_Delete(step); cJSON_Delete(steps); cJSON_Delete(raw); cJSON_Delete(act); AfCtxFree(&ctx);
            return AfErrJson("不支持的建议动作类型");
        }
    }
    cJSON_AddStringToObject(step, "title", title[0] ? title : AfJStr(act, "label"));
    cJSON_AddItemToArray(steps, step);
    cJSON_AddStringToObject(raw, "intent", "suggestion");
    cJSON_AddStringToObject(raw, "understanding", title);
    cJSON_AddItemToObject(raw, "steps", steps);
    vplan = AfValidatePlan(raw, ctx.case_id, title);
    cJSON_Delete(raw);
    cJSON_Delete(act);
    if (!vplan) { AfCtxFree(&ctx); return AfErrJson("建议动作校验失败"); }
    plan = AfNewPlan(ctx.session_id, ctx.case_id, "suggestion", title, "", actor, role);
    cJSON_AddStringToObject(plan, "mode", "suggestion");
    cJSON_AddStringToObject(plan, "intent", "suggestion");
    cJSON_AddStringToObject(plan, "understanding", title);
    cJSON_AddItemToObject(plan, "steps", cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(vplan, "steps"), 1));
    cJSON_AddItemToObject(plan, "suggestions", cJSON_CreateArray());
    cJSON_Delete(vplan);
    {
        char att[32]; NowStr(att, sizeof(att));
        AfCtxSetStr(plan, "confirmed_by", "suggestion_click");
        AfCtxSetStr(plan, "confirmed_at", att);
    }
    AfExecutePlan(plan, &ctx, 1);
    AfComposeReply(plan, &ctx, 1);
    AfUpdateCtxAfterPlan(&ctx, plan);
    AfSavePlan(plan);
    AfSessionTouch(&ctx, "suggestion", AfJStr(plan, "id"));
    if (!strcmp(AfJStr(plan, "status"), "done")) {
        DbRun("UPDATE assist_suggestions SET status='accepted', adopted_at=datetime('now','localtime'), "
              "updated_at=datetime('now','localtime') WHERE id=?", (const char*[]){ id }, 1);
    }
    Audit(actor, "ASSIST_SUGGEST_ACCEPT", "assist_suggestion", id, key);
    Audit(actor, "ASSIST_TURN", "assist_plan", AfJStr(plan, "id"), "suggestion");
    AfLogAction(ctx.session_id, ctx.case_id, "suggestion", title, "", "suggestion", AfJStr(plan, "id"),
                "assist.suggest.accept", AfJStr(plan, "status"), AfJStr(plan, "reply"), "{}", actor);
    {
        cJSON* r = AfPlanRespJson(plan, &ctx, 0);
        cJSON* sg = cJSON_CreateObject();
        char* js;
        cJSON_AddStringToObject(sg, "id", id);
        cJSON_AddStringToObject(sg, "key", key);
        cJSON_AddStringToObject(sg, "status", !strcmp(AfJStr(plan, "status"), "done") ? "accepted" : "shown");
        cJSON_AddItemToObject(r, "suggestion", sg);
        cJSON_AddItemToObject(r, "stats", AfSuggestStatsJson());
        js = AfPrint(r);
        cJSON_Delete(r);
        cJSON_Delete(plan);
        AfCtxFree(&ctx);
        return js;
    }
}
/* 复用历史计划：按历史步骤重建待执行计划，重新解析案件与权限；写步骤仍需确认 */
static char* AfReusePlan(cJSON* args, const char* user) {
    const char* pid = AfJStr(args, "plan_id");
    const char* actor = (user && user[0]) ? user : "admin";
    char role[24];
    cJSON* old;
    cJSON* osteps;
    cJSON* nsteps;
    cJSON* vp;
    cJSON* nplan;
    cJSON* r;
    AfCtx ctx;
    char* js;
    int i, sn;
    if (!pid[0]) pid = AfJStr(args, "id");
    if (!pid[0]) return AfErrJson("缺少 plan_id");
    old = AfLoadPlan(pid);
    osteps = old ? AfStepsOf(old) : NULL;
    sn = osteps ? cJSON_GetArraySize(osteps) : 0;
    if (!old || sn == 0) { if (old) cJSON_Delete(old); return AfErrJson("历史计划不存在或没有可复用步骤"); }
    AfNormalizeRole(AfJStr(args, "role"), role, sizeof(role));
    AfCtxLoad(&ctx, actor);
    if (AfJStr(args, "case_id")[0]) {
        char rcid[160];
        if (AfResolveCaseArg(AfJStr(args, "case_id"), rcid, sizeof(rcid))) { AfCopy(ctx.case_id, sizeof(ctx.case_id), rcid); AfCtxFillCase(&ctx); }
    } else if (AfJStr(old, "case_id")[0]) {
        char rcid[160];
        if (AfResolveCaseArg(AfJStr(old, "case_id"), rcid, sizeof(rcid))) { AfCopy(ctx.case_id, sizeof(ctx.case_id), rcid); AfCtxFillCase(&ctx); }
    }
    if (!ctx.case_id[0]) { AfDefaultCase(ctx.case_id, sizeof(ctx.case_id)); AfCtxFillCase(&ctx); }
    if (AfJStr(args, "session_id")[0]) AfCopy(ctx.session_id, sizeof(ctx.session_id), AfJStr(args, "session_id"));
    else if (AfJStr(old, "session_id")[0]) AfCopy(ctx.session_id, sizeof(ctx.session_id), AfJStr(old, "session_id"));
    AfCopy(ctx.role, sizeof(ctx.role), role);
    AfCopy(ctx.user, sizeof(ctx.user), actor);
    AfEnsureSession(&ctx, "reuse", AfJStr(old, "raw_text")[0] ? AfJStr(old, "raw_text") : "复用计划", actor);
    nsteps = cJSON_CreateArray();
    for (i = 0; i < sn; i++) {
        cJSON* s = cJSON_GetArrayItem(osteps, i);
        cJSON* ns, *oa, *na;
        const char* ac;
        char rcid[160];
        if (!s) continue;
        ns = cJSON_CreateObject();
        cJSON_AddStringToObject(ns, "tool", AfJStr(s, "tool"));
        cJSON_AddStringToObject(ns, "title", AfJStr(s, "title"));
        oa = cJSON_GetObjectItemCaseSensitive(s, "args");
        na = (oa && cJSON_IsObject(oa)) ? cJSON_Duplicate(oa, 1) : cJSON_CreateObject();
        ac = AfJStr(na, "case_id");
        if (ac[0]) {
            if (AfResolveCaseArg(ac, rcid, sizeof(rcid))) {
                cJSON_DeleteItemFromObjectCaseSensitive(na, "case_id");
                cJSON_AddStringToObject(na, "case_id", rcid);
            } else {
                cJSON_DeleteItemFromObjectCaseSensitive(na, "case_id");
            }
        }
        cJSON_AddItemToObject(ns, "args", na);
        cJSON_AddItemToArray(nsteps, ns);
    }
    {
        cJSON* rawR = cJSON_CreateObject();
        cJSON_AddStringToObject(rawR, "intent", "reuse");
        cJSON_AddStringToObject(rawR, "understanding", "复用历史计划步骤重新执行（已重新解析案件与权限）");
        cJSON_AddItemToObject(rawR, "steps", cJSON_Duplicate(nsteps, 1));
        vp = AfValidatePlan(rawR, ctx.case_id, AfJStr(old, "raw_text"));
        cJSON_Delete(rawR);
    }
    cJSON_Delete(nsteps);
    if (!vp) { cJSON_Delete(old); AfCtxFree(&ctx); return AfErrJson("复用计划校验失败"); }
    nplan = AfNewPlan(ctx.session_id, ctx.case_id, AfJStr(args, "source")[0] ? AfJStr(args, "source") : "text",
                      AfJStr(old, "raw_text"), "", actor, role);
    AfCtxSetStr(nplan, "mode", "reuse");
    AfCtxSetStr(nplan, "intent", AfJStr(old, "intent")[0] ? AfJStr(old, "intent") : "reuse");
    AfCtxSetStr(nplan, "understanding", "复用历史计划步骤重新执行（已重新解析案件与权限）");
    cJSON_AddItemToObject(nplan, "steps", cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(vp, "steps"), 1));
    cJSON_AddItemToObject(nplan, "suggestions", cJSON_CreateArray());
    AfCtxSetStr(nplan, "reused_from", pid);
    AfDecorateSteps(nplan, &ctx, "reuse");
    AfSetPlanConfidence(nplan, "reuse");
    AfExecutePlan(nplan, &ctx, 0);
    AfComposeReply(nplan, &ctx, 1);
    AfUpdateCtxAfterPlan(&ctx, nplan);
    AfSavePlan(nplan);
    AfSessionTouch(&ctx, AfJStr(nplan, "intent"), AfJStr(nplan, "id"));
    AfSessionDigestUpdate(ctx.session_id, ctx.case_id, nplan, "reuse");
    Audit(actor, "ASSIST_PLAN_REUSE", "assist_plan", AfJStr(nplan, "id"), pid);
    AfLogAction(ctx.session_id, ctx.case_id, AfJStr(nplan, "source"), AfJStr(old, "raw_text"), "", AfJStr(nplan, "intent"),
                AfJStr(nplan, "id"), "assist.plan.reuse", AfJStr(nplan, "status"), AfJStr(nplan, "reply"), "{}", actor);
    r = AfPlanRespJson(nplan, &ctx, 1);
    js = r ? AfPrint(r) : NULL;
    if (r) cJSON_Delete(r);
    cJSON_Delete(nplan);
    cJSON_Delete(vp);
    cJSON_Delete(old);
    AfCtxFree(&ctx);
    return js ? js : AfErrJson("序列化失败");
}
static char* AfUndoLastPlan(const char* actor, const char* role) {
    AfCtx c;
    char pid[96] = "";
    cJSON* p;
    char* out;
    AfCtxLoad(&c, actor);
    AfCopy(pid, sizeof(pid), c.last_plan_id);
    AfCtxFree(&c);
    if (!pid[0]) return AfErrJson("没有可撤销的最近计划");
    p = AfUndoPlan(pid, actor, role);
    if (!p) return AfErrJson("计划不存在");
    out = AfFollowRespPrint(pid, actor, 1);
    cJSON_Delete(p);
    return out;
}
char* XzAgentflowAction(const char* name, cJSON* args, const char* user) {
    char* out = NULL;
    cJSON* empty = NULL;
    const char* actor = (user && user[0]) ? user : "admin";
    if (!name || !name[0]) return NULL;
    if (!args) { empty = cJSON_CreateObject(); args = empty; }
    AfEnsureTables();
    if (!strcmp(name, "assist.ctx.report") || !strcmp(name, "assist.context.report")) {
        out = AfHandleCtxReport(args, actor);
    } else if (!strcmp(name, "assist.ctx.get") || !strcmp(name, "assist.context.get") || !strcmp(name, "assist.context")) {
        out = AfHandleCtxGet(args, actor);
    } else if (!strcmp(name, "assist.session.new")) {
        out = AfNewSession(args, actor);
    } else if (!strcmp(name, "assist.sessions")) {
        out = AfHandleSessions(args);
    } else if (!strcmp(name, "assist.turn")) {
        int defer = 0;
        out = AfTurnCore(args, actor, NULL, &defer);
    } else if (!strcmp(name, "assist.voice.turn")) {
        out = AfVoiceTurn(args, actor);
    } else if (!strcmp(name, "assist.plan.confirm")) {
        const char* pid = AfJStr(args, "plan_id");
        int approve = AfJBool(args, "approve", AfJBool(args, "confirm", 1));
        cJSON* p;
        if (!pid[0]) pid = AfJStr(args, "id");
        p = AfConfirmPlan(pid, approve, actor, AfJStr(args, "role"));
        if (!p) out = AfErrJson("计划不存在");
        else { out = AfFollowRespPrint(AfJStr(p, "id"), actor, 1); cJSON_Delete(p); }
    } else if (!strcmp(name, "assist.plan.cancel")) {
        const char* pid = AfJStr(args, "plan_id");
        cJSON* p;
        if (!pid[0]) pid = AfJStr(args, "id");
        p = AfCancelPlan(pid, actor);
        if (!p) out = AfErrJson("计划不存在");
        else { out = AfFollowRespPrint(AfJStr(p, "id"), actor, 1); cJSON_Delete(p); }
    } else if (!strcmp(name, "assist.plan.update")) {
        const char* pid = AfJStr(args, "plan_id");
        cJSON* p;
        if (!pid[0]) pid = AfJStr(args, "id");
        p = AfUpdatePlan(pid, args, actor);
        if (!p) out = AfErrJson("计划不存在或不可编辑");
        else { out = AfFollowRespPrint(AfJStr(p, "id"), actor, 1); cJSON_Delete(p); }
    } else if (!strcmp(name, "assist.plan.retry")) {
        const char* pid = AfJStr(args, "plan_id");
        cJSON* p;
        if (!pid[0]) pid = AfJStr(args, "id");
        p = AfRetryPlan(pid, actor, AfJStr(args, "role"));
        if (!p) out = AfErrJson("计划不存在");
        else { out = AfFollowRespPrint(AfJStr(p, "id"), actor, 1); cJSON_Delete(p); }
    } else if (!strcmp(name, "assist.plan.undo")) {
        const char* pid = AfJStr(args, "plan_id");
        cJSON* p;
        if (!pid[0]) pid = AfJStr(args, "id");
        if (!pid[0]) {
            out = AfUndoLastPlan(actor, AfJStr(args, "role"));
            if (empty) cJSON_Delete(empty);
            AfSanitizeUtf8(out);
            return out;
        }
        p = AfUndoPlan(pid, actor, AfJStr(args, "role"));
        if (!p) out = AfErrJson("计划不存在");
        else { out = AfFollowRespPrint(AfJStr(p, "id"), actor, 1); cJSON_Delete(p); }
    } else if (!strcmp(name, "assist.plan.reuse")) {
        out = AfReusePlan(args, actor);
    } else if (!strcmp(name, "assist.plan.get")) {
        const char* pid = AfJStr(args, "plan_id");
        cJSON* p;
        if (!pid[0]) pid = AfJStr(args, "id");
        p = AfLoadPlan(pid);
        if (!p) out = AfErrJson("计划不存在");
        else {
            cJSON* r = cJSON_CreateObject();
            cJSON_AddBoolToObject(r, "ok", 1);
            cJSON_AddItemToObject(r, "plan", p);
            out = AfPrint(r);
            cJSON_Delete(r);
        }
    } else if (!strcmp(name, "assist.plan.list") || !strcmp(name, "assist.plans")) {
        out = AfHandlePlanList(args);
    } else if (!strcmp(name, "assist.actions")) {
        int limit = AfJNum(args, "limit", 30);
        cJSON* r = cJSON_CreateObject();
        if (limit < 1) limit = 1; if (limit > 200) limit = 200;
        cJSON_AddBoolToObject(r, "ok", 1);
        cJSON_AddItemToObject(r, "actions", AfRecentActionsJson(AfJStr(args, "session_id"), AfJStr(args, "case_id"), limit));
        out = AfPrint(r);
        cJSON_Delete(r);
    } else if (!strcmp(name, "assist.suggest") || !strcmp(name, "assist.suggestions")) {
        AfCtx c;
        char cid[160] = "";
        cJSON* r = cJSON_CreateObject();
        int sig = 0;
        AfCtxLoad(&c, actor);
        AfApplyUiContext(&c, AfJStr(args, "ui_context"));
        if (AfJStr(args, "case_id")[0] && AfResolveCaseArg(AfJStr(args, "case_id"), cid, sizeof(cid))) { /* use */ }
        else if (c.case_id[0]) AfCopy(cid, sizeof(cid), c.case_id);
        else AfDefaultCase(cid, sizeof(cid));
        if (AfJStr(args, "session_id")[0]) AfCopy(c.session_id, sizeof(c.session_id), AfJStr(args, "session_id"));
        if (AfJStr(args, "role")[0]) AfNormalizeRole(AfJStr(args, "role"), c.role, sizeof(c.role));
        cJSON_AddBoolToObject(r, "ok", 1);
        cJSON_AddStringToObject(r, "case_id", cid);
        cJSON_AddItemToObject(r, "suggestions", AfBuildSuggestions(cid, c.session_id, 1, &sig));
        cJSON_AddItemToObject(r, "stats", AfSuggestStatsJson());
        cJSON_AddItemToObject(r, "context", AfCtxPublic(&c));
        out = AfPrint(r);
        cJSON_Delete(r);
        AfCtxFree(&c);
    } else if (!strcmp(name, "assist.suggest.dismiss")) {
        out = AfHandleSuggestDismiss(args, actor);
    } else if (!strcmp(name, "assist.suggest.accept")) {
        out = AfHandleSuggestAccept(args, actor);
    } else if (!strcmp(name, "assist.suggest.stats")) {
        cJSON* r = cJSON_CreateObject();
        cJSON_AddBoolToObject(r, "ok", 1);
        cJSON_AddItemToObject(r, "stats", AfSuggestStatsJson());
        out = AfPrint(r);
        cJSON_Delete(r);
    } else {
        if (empty) cJSON_Delete(empty);
        return NULL;
    }
    if (empty) cJSON_Delete(empty);
    if (!out) out = AfErrJson("处理失败");
    AfSanitizeUtf8(out);
    return out;
}

