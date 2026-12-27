#define _CRT_SECURE_NO_WARNINGS
/* harness.c - 犀照桌面端 Harness 能力扩展实现（详见 harness.h）。
 * 注意：本模块所有 DB 访问均通过 db.h（DbRun/DbScalar/DbLock），
 * 不持有 DbLock 跨越任何网络调用；HMAC 密钥只以 DPAPI 密文形式落库。 */
#include "harness.h"
#include "db.h"
#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ======================= 通用小工具 ======================= */

static void HCpy(char* d, int cap, const char* s) {
    if (!d || cap <= 0) return;
    _snprintf(d, (size_t)cap, "%s", s ? s : "");
    d[cap - 1] = 0;
}

static const char* HStr(cJSON* o, const char* k) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    return (v && cJSON_IsString(v) && v->valuestring) ? v->valuestring : "";
}

static double HNum(cJSON* o, const char* k, double def) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (!v) return def;
    if (cJSON_IsNumber(v)) return v->valuedouble;
    if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) return atof(v->valuestring);
    return def;
}

static int HHas(cJSON* o, const char* k) {
    return o && cJSON_GetObjectItemCaseSensitive(o, k) != NULL;
}

/* UTF-8 安全截断（最多保留 cap-1 字节，不切断多字节字符） */
static void HClip(char* dst, int cap, const char* src) {
    int n;
    if (!dst || cap <= 0) return;
    if (!src) { dst[0] = 0; return; }
    n = (int)strlen(src);
    if (n > cap - 1) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    memcpy(dst, src, (size_t)n);
    dst[n] = 0;
}

static int Utf8CharsN(const char* s, int len) {
    int n = 0, i = 0;
    if (!s) return 0;
    while (i < len && s[i]) {
        if (((unsigned char)s[i] & 0xC0) != 0x80) n++;
        i++;
    }
    return n;
}

/* 复制 UTF-8 字符串的前 maxBytes 字节（字符边界对齐），返回实际拷贝字节数 */
static int Utf8TakeHead(const char* s, int maxBytes, char* out, int outCap) {
    int len = s ? (int)strlen(s) : 0;
    int n = len > maxBytes ? maxBytes : len;
    if (n < 0) n = 0;
    while (n > 0 && n < len && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
    if (n > outCap - 1) {
        n = outCap - 1;
        while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
    }
    if (n > 0) memcpy(out, s, (size_t)n);
    out[n] = 0;
    return n;
}

/* 复制 UTF-8 字符串的尾部 maxBytes 字节（字符边界对齐） */
static void Utf8TakeTail(const char* s, int maxBytes, char* out, int outCap) {
    int len = s ? (int)strlen(s) : 0;
    int start = len > maxBytes ? len - maxBytes : 0;
    if (start < 0) start = 0;
    while (start < len && ((unsigned char)s[start] & 0xC0) == 0x80) start++;
    if (len - start > outCap - 1) {
        start = len - (outCap - 1);
        while (start < len && ((unsigned char)s[start] & 0xC0) == 0x80) start++;
    }
    memcpy(out, s + start, (size_t)(len - start));
    out[len - start] = 0;
}

static char* HPrint(cJSON* o) {
    char* s = cJSON_PrintUnformatted(o);
    return s ? s : _strdup("{\"ok\":false,\"message\":\"序列化失败\"}");
}

static char* HFail(int* http, int status, const char* msg) {
    cJSON* o = cJSON_CreateObject();
    char* s;
    if (http) *http = status;
    if (!o) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    cJSON_AddBoolToObject(o, "ok", 0);
    cJSON_AddStringToObject(o, "message", msg ? msg : "请求失败");
    s = HPrint(o);
    cJSON_Delete(o);
    return s;
}

void HarnessEstimateTokens(const char* s, int* chars_out, int* tokens_out) {
    int chars = Utf8CharsN(s ? s : "", s ? (int)strlen(s) : 0);
    if (chars_out) *chars_out = chars;
    if (tokens_out) *tokens_out = chars <= 0 ? 0 : (chars * 2 + 2) / 3;
}

int HarnessRoleValid(const char* role) {
    static const char* ok[] = { "chat", "vision", "extract", "summary", "embedding" };
    if (!role || !role[0]) return 0;
    for (int i = 0; i < (int)(sizeof(ok) / sizeof(ok[0])); i++) {
        if (_stricmp(role, ok[i]) == 0) return 1;
    }
    return 0;
}

/* ======================= 建表 ======================= */

static volatile LONG g_h_ddl_done = 0;

void HarnessEnsureTables(void) {
    int ok = 1;
    if (!g_db) return;
    if (InterlockedCompareExchange(&g_h_ddl_done, 0, 0) != 0) return;
    DbLock();
    if (InterlockedCompareExchange(&g_h_ddl_done, 0, 0) == 0) {
        ok &= DbRun("CREATE TABLE IF NOT EXISTS agent_todos("
              "id TEXT PRIMARY KEY, case_id TEXT DEFAULT '', run_id TEXT DEFAULT '', agent TEXT DEFAULT '', "
              "title TEXT, status TEXT DEFAULT 'pending', priority INTEGER DEFAULT 2, "
              "created_at TEXT, updated_at TEXT, meta_json TEXT DEFAULT '{}')", NULL, 0);
        ok &= DbRun("CREATE INDEX IF NOT EXISTS ix_agent_todos_case ON agent_todos(case_id)", NULL, 0);
        ok &= DbRun("CREATE INDEX IF NOT EXISTS ix_agent_todos_run ON agent_todos(run_id)", NULL, 0);
        ok &= DbRun("CREATE TABLE IF NOT EXISTS agent_usage("
              "id TEXT PRIMARY KEY, case_id TEXT DEFAULT '', agent TEXT DEFAULT '', role TEXT DEFAULT '', "
              "model TEXT DEFAULT '', prompt_tokens INTEGER DEFAULT 0, completion_tokens INTEGER DEFAULT 0, "
              "total_tokens INTEGER DEFAULT 0, estimated INTEGER DEFAULT 0, chars_in INTEGER DEFAULT 0, "
              "chars_out INTEGER DEFAULT 0, duration_ms INTEGER DEFAULT 0, ok INTEGER DEFAULT 0, "
              "error TEXT DEFAULT '', created_at TEXT)", NULL, 0);
        ok &= DbRun("CREATE INDEX IF NOT EXISTS ix_agent_usage_created ON agent_usage(created_at)", NULL, 0);
        ok &= DbRun("CREATE INDEX IF NOT EXISTS ix_agent_usage_case ON agent_usage(case_id)", NULL, 0);
        ok &= DbRun("CREATE TABLE IF NOT EXISTS agent_budgets("
              "scope TEXT NOT NULL DEFAULT 'global', role TEXT NOT NULL DEFAULT '*', "
              "period TEXT NOT NULL DEFAULT 'daily', max_tokens INTEGER DEFAULT 0, "
              "max_calls INTEGER DEFAULT 0, updated_at TEXT, PRIMARY KEY(scope, role, period))", NULL, 0);
        ok &= DbRun("CREATE TABLE IF NOT EXISTS app_settings(k TEXT PRIMARY KEY, v TEXT)", NULL, 0);
        /* 旧库补列：列已存在时失败属正常，不影响就绪标记 */
        DbRun("ALTER TABLE agent_todos ADD COLUMN meta_json TEXT DEFAULT '{}'", NULL, 0);
        if (ok) InterlockedExchange(&g_h_ddl_done, 1);
    }
    DbUnlock();
}

/* ======================= A. Plan/Todo ======================= */

static int TodoStatusValid(const char* s) {
    return s && (!strcmp(s, "pending") || !strcmp(s, "doing") ||
                 !strcmp(s, "done") || !strcmp(s, "blocked"));
}

static const char* TodoStatusNorm(const char* s, char* out, int cap) {
    char tmp[32];
    HClip(tmp, (int)sizeof(tmp), s ? s : "");
    for (char* p = tmp; *p; p++) if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
    if (!tmp[0]) tmp[0] = 0;
    if (tmp[0] && !TodoStatusValid(tmp)) return NULL;
    if (!tmp[0]) HClip(out, cap, "pending");
    else HClip(out, cap, tmp);
    return out;
}

static int TodoIdValid(const char* id) {
    size_t n;
    if (!id || !id[0]) return 0;
    n = strlen(id);
    if (n > 80) return 0;
    for (size_t i = 0; i < n; i++) {
        char c = id[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-' || c == '.')) return 0;
    }
    return 1;
}

static cJSON* TodoRowToJson(sqlite3_stmt* st) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddStringToObject(o, "id", (const char*)S.column_text(st, 0) ? (const char*)S.column_text(st, 0) : "");
    cJSON_AddStringToObject(o, "case_id", (const char*)S.column_text(st, 1) ? (const char*)S.column_text(st, 1) : "");
    cJSON_AddStringToObject(o, "run_id", (const char*)S.column_text(st, 2) ? (const char*)S.column_text(st, 2) : "");
    cJSON_AddStringToObject(o, "agent", (const char*)S.column_text(st, 3) ? (const char*)S.column_text(st, 3) : "");
    cJSON_AddStringToObject(o, "title", (const char*)S.column_text(st, 4) ? (const char*)S.column_text(st, 4) : "");
    cJSON_AddStringToObject(o, "status", (const char*)S.column_text(st, 5) ? (const char*)S.column_text(st, 5) : "pending");
    cJSON_AddNumberToObject(o, "priority", S.column_int(st, 6));
    cJSON_AddStringToObject(o, "created_at", (const char*)S.column_text(st, 7) ? (const char*)S.column_text(st, 7) : "");
    cJSON_AddStringToObject(o, "updated_at", (const char*)S.column_text(st, 8) ? (const char*)S.column_text(st, 8) : "");
    {
        const char* mj = (const char*)S.column_text(st, 9);
        cJSON* m = (mj && mj[0]) ? cJSON_Parse(mj) : NULL;
        if (m) cJSON_AddItemToObject(o, "meta", m);
        else cJSON_AddItemToObject(o, "meta", cJSON_CreateObject());
    }
    return o;
}

#define TODO_SELECT_COLS \
    "id,COALESCE(case_id,''),COALESCE(run_id,''),COALESCE(agent,''),COALESCE(title,'')," \
    "COALESCE(status,'pending'),COALESCE(priority,2),COALESCE(created_at,''),COALESCE(updated_at,'')," \
    "COALESCE(meta_json,'{}')"

static cJSON* TodoByIdLocked(const char* id) {
    cJSON* o = NULL;
    sqlite3_stmt* st = NULL;
    if (S.prepare_v2(g_db, "SELECT " TODO_SELECT_COLS " FROM agent_todos WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, id ? id : "", -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) o = TodoRowToJson(st);
        S.finalize(st);
    }
    return o;
}

char* HarnessTodosJson(const char* case_id, const char* run_id, const char* agent,
                       const char* status, int limit) {
    cJSON* root = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    char sql[1024];
    const char* ps[6];
    int np = 0;
    if (!root || !arr) { if (root) cJSON_Delete(root); if (arr) cJSON_Delete(arr); return _strdup("{\"ok\":false,\"message\":\"内存不足\"}"); }
    if (limit <= 0) limit = 100;
    if (limit > 500) limit = 500;
    {
        size_t used = (size_t)_snprintf(sql, sizeof(sql), "SELECT " TODO_SELECT_COLS " FROM agent_todos WHERE 1=1");
        if (case_id && case_id[0]) {
            strncat(sql, " AND case_id=?", sizeof(sql) - strlen(sql) - 1);
            ps[np++] = case_id;
        }
        if (run_id && run_id[0]) {
            strncat(sql, " AND run_id=?", sizeof(sql) - strlen(sql) - 1);
            ps[np++] = run_id;
        }
        if (agent && agent[0]) {
            strncat(sql, " AND agent=?", sizeof(sql) - strlen(sql) - 1);
            ps[np++] = agent;
        }
        if (status && status[0]) {
            strncat(sql, " AND status=?", sizeof(sql) - strlen(sql) - 1);
            ps[np++] = status;
        }
        strncat(sql, " ORDER BY CASE COALESCE(status,'pending') WHEN 'doing' THEN 0 WHEN 'pending' THEN 1 "
                "WHEN 'blocked' THEN 2 ELSE 3 END, COALESCE(priority,2) ASC, created_at DESC, rowid DESC LIMIT ?",
                sizeof(sql) - strlen(sql) - 1);
        sql[sizeof(sql) - 1] = 0;
        (void)used;
    }
    DbLock();
    if (g_db) {
        sqlite3_stmt* st = NULL;
        HarnessEnsureTables();
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            for (int i = 0; i < np; i++) S.bind_text(st, i + 1, ps[i], -1, SQLITE_TRANSIENT);
            S.bind_int64(st, np + 1, limit);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = TodoRowToJson(st);
                if (o) cJSON_AddItemToArray(arr, o);
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddStringToObject(root, "case_id", case_id ? case_id : "");
    cJSON_AddNumberToObject(root, "count", cJSON_GetArraySize(arr));
    cJSON_AddItemToObject(root, "todos", arr);
    {
        char* out = HPrint(root);
        cJSON_Delete(root);
        return out;
    }
}

static char* TodoMetaFromReq(cJSON* req, const char* curMeta) {
    cJSON* m = cJSON_GetObjectItemCaseSensitive(req, "meta");
    if (!m) m = cJSON_GetObjectItemCaseSensitive(req, "meta_json");
    if (!m) return _strdup(curMeta ? curMeta : "{}");
    if (cJSON_IsString(m) && m->valuestring) {
        cJSON* parsed = m->valuestring[0] ? cJSON_Parse(m->valuestring) : NULL;
        if (parsed) {
            char* s = cJSON_PrintUnformatted(parsed);
            cJSON_Delete(parsed);
            if (s && strlen(s) <= 8000) return s;
            free(s);
            return _strdup("{}");
        }
        return _strdup("{}");
    }
    if (cJSON_IsObject(m) || cJSON_IsArray(m)) {
        char* s = cJSON_PrintUnformatted(m);
        if (s && strlen(s) <= 8000) return s;
        free(s);
        return _strdup("{}");
    }
    return _strdup(curMeta ? curMeta : "{}");
}

char* HarnessTodoSaveJson(cJSON* req, int* http_status) {
    char id[96] = "";
    char case_id[160] = "", run_id[96] = "", agent[64] = "";
    char title[520] = "", status[24] = "";
    char prib[16];
    int priority = 2;
    char* meta = NULL;
    int existed = 0, ok = 0;
    char* result = NULL;
    if (http_status) *http_status = 200;
    if (!req || !cJSON_IsObject(req)) return HFail(http_status, 400, "请求体必须为 JSON 对象");

    HClip(id, (int)sizeof(id), HStr(req, "id"));
    HClip(case_id, (int)sizeof(case_id), HStr(req, "case_id"));
    if (!case_id[0]) HClip(case_id, (int)sizeof(case_id), HStr(req, "caseId"));
    HClip(run_id, (int)sizeof(run_id), HStr(req, "run_id"));
    HClip(agent, (int)sizeof(agent), HStr(req, "agent"));
    HClip(title, (int)sizeof(title), HStr(req, "title"));
    if (!title[0]) HClip(title, (int)sizeof(title), HStr(req, "text"));
    if (!title[0]) return HFail(http_status, 400, "缺少任务标题 title");
    if (!TodoStatusNorm(HStr(req, "status"), status, (int)sizeof(status)))
        return HFail(http_status, 400, "status 必须为 pending/doing/done/blocked");
    if (HHas(req, "priority")) {
        priority = (int)HNum(req, "priority", 2);
        if (priority < 0) priority = 0;
        if (priority > 9) priority = 9;
    }
    if (id[0] && !TodoIdValid(id)) return HFail(http_status, 400, "id 非法");
    meta = TodoMetaFromReq(req, "{}");
    if (!meta) return HFail(http_status, 500, "内存不足");
    _snprintf(prib, sizeof(prib), "%d", priority);
    prib[sizeof(prib) - 1] = 0;

    DbLock();
    if (!g_db) { DbUnlock(); free(meta); return HFail(http_status, 500, "数据库未就绪"); }
    HarnessEnsureTables();
    {
        char at[32];
        NowStr(at, (int)sizeof(at));
        if (!id[0]) NewId("todo", id, (int)sizeof(id));
        existed = DbInt("SELECT COUNT(*) FROM agent_todos WHERE id=?", (const char*[]){ id }, 1) > 0;
        if (existed) {
            /* 同 id 重复保存按更新处理（幂等） */
            ok = DbRun("UPDATE agent_todos SET case_id=?,run_id=?,agent=?,title=?,status=?,priority=?,meta_json=?,updated_at=? WHERE id=?",
                       (const char*[]){ case_id, run_id, agent, title, status, prib, meta, at, id }, 9) ? 1 : 0;
        } else {
            ok = DbRun("INSERT INTO agent_todos(id,case_id,run_id,agent,title,status,priority,created_at,updated_at,meta_json) "
                       "VALUES(?,?,?,?,?,?,?,?,?,?)",
                       (const char*[]){ id, case_id, run_id, agent, title, status, prib, at, at, meta }, 10) ? 1 : 0;
        }
        if (ok) {
            cJSON* out = cJSON_CreateObject();
            cJSON* t = TodoByIdLocked(id);
            if (!out) {
                cJSON_Delete(t);
                ok = 0;
            } else {
                cJSON_AddBoolToObject(out, "ok", 1);
                cJSON_AddStringToObject(out, "action", existed ? "update" : "save");
                cJSON_AddBoolToObject(out, "created", existed ? 0 : 1);
                if (t) cJSON_AddItemToObject(out, "todo", t);
                result = HPrint(out);
                cJSON_Delete(out);
            }
        }
    }
    DbUnlock();
    free(meta);
    if (!ok || !result) {
        free(result);
        return HFail(http_status, 500, "任务保存失败");
    }
    {
        char det[200];
        _snprintf(det, sizeof(det), "{\"status\":\"%s\",\"priority\":%d,\"created\":%d}", status, priority, existed ? 0 : 1);
        det[sizeof(det) - 1] = 0;
        Audit("api", "TODO_SAVE", "agent_todo", id, det);
    }
    return result;
}

char* HarnessTodoUpdateJson(cJSON* req, int* http_status) {
    char id[96] = "";
    char sets[1024];
    const char* ps[12];
    int np = 0;
    char curTitle[520] = "", curStatus[24] = "pending", curMeta[1400] = "{}";
    int curPri = 2;
    char newTitle[520], newStatus[24], newMeta[1400], priBuf[16];
    int newPri;
    int found = 0, updated = 0;
    char* result = NULL;
    if (http_status) *http_status = 200;
    if (!req || !cJSON_IsObject(req)) return HFail(http_status, 400, "请求体必须为 JSON 对象");
    HClip(id, (int)sizeof(id), HStr(req, "id"));
    if (!id[0]) HClip(id, (int)sizeof(id), HStr(req, "todo_id"));
    if (!id[0]) return HFail(http_status, 400, "缺少任务 id");
    if (!TodoIdValid(id)) return HFail(http_status, 400, "id 非法");

    /* 先读取当前值（未加锁前先不持有）；读取与更新分两次短锁，冲突由单线程外部串行化保障 */
    DbLock();
    if (!g_db) { DbUnlock(); return HFail(http_status, 500, "数据库未就绪"); }
    HarnessEnsureTables();
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(title,''),COALESCE(status,'pending'),COALESCE(priority,2),"
                               "COALESCE(meta_json,'{}') FROM agent_todos WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                HClip(curTitle, (int)sizeof(curTitle), (const char*)S.column_text(st, 0));
                HClip(curStatus, (int)sizeof(curStatus), (const char*)S.column_text(st, 1));
                curPri = S.column_int(st, 2);
                HClip(curMeta, (int)sizeof(curMeta), (const char*)S.column_text(st, 3));
                found = 1;
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    if (!found) return HFail(http_status, 404, "任务不存在");

    HClip(newTitle, (int)sizeof(newTitle), curTitle);
    HClip(newStatus, (int)sizeof(newStatus), curStatus);
    HClip(newMeta, (int)sizeof(newMeta), curMeta);
    newPri = curPri;
    sets[0] = 0;
    if (HHas(req, "title") || HHas(req, "text")) {
        HClip(newTitle, (int)sizeof(newTitle), HHas(req, "title") ? HStr(req, "title") : HStr(req, "text"));
        if (!newTitle[0]) return HFail(http_status, 400, "title 不能为空");
        strncat(sets, "title=?,", sizeof(sets) - strlen(sets) - 1);
        ps[np++] = newTitle;
    }
    if (HHas(req, "status")) {
        if (!TodoStatusNorm(HStr(req, "status"), newStatus, (int)sizeof(newStatus)))
            return HFail(http_status, 400, "status 必须为 pending/doing/done/blocked");
        strncat(sets, "status=?,", sizeof(sets) - strlen(sets) - 1);
        ps[np++] = newStatus;
    }
    if (HHas(req, "priority")) {
        newPri = (int)HNum(req, "priority", curPri);
        if (newPri < 0) newPri = 0;
        if (newPri > 9) newPri = 9;
        _snprintf(priBuf, sizeof(priBuf), "%d", newPri);
        priBuf[sizeof(priBuf) - 1] = 0;
        strncat(sets, "priority=?,", sizeof(sets) - strlen(sets) - 1);
        ps[np++] = priBuf;
    }
    if (HHas(req, "meta") || HHas(req, "meta_json")) {
        char* m = TodoMetaFromReq(req, curMeta);
        if (!m) return HFail(http_status, 500, "内存不足");
        HClip(newMeta, (int)sizeof(newMeta), m);
        free(m);
        strncat(sets, "meta_json=?,", sizeof(sets) - strlen(sets) - 1);
        ps[np++] = newMeta;
    }
    if (np == 0) return HFail(http_status, 400, "没有可更新的字段");
    {
        char sql[1200];
        char at[32];
        int ch = 0;
        if (sets[0] && sets[strlen(sets) - 1] == ',') sets[strlen(sets) - 1] = 0;
        NowStr(at, (int)sizeof(at));
        _snprintf(sql, sizeof(sql), "UPDATE agent_todos SET %s,updated_at=? WHERE id=?", sets);
        sql[sizeof(sql) - 1] = 0;
        ps[np++] = at;
        ps[np++] = id;
        {
            int rc = DbRunEx(sql, ps, np, &ch);
            updated = rc && ch > 0;
            if (!rc) return HFail(http_status, 500, "任务更新失败");
            if (ch == 0) return HFail(http_status, 404, "任务不存在");
        }
    }
    DbLock();
    if (g_db) {
        cJSON* out = cJSON_CreateObject();
        cJSON* t = TodoByIdLocked(id);
        if (out) {
            cJSON_AddBoolToObject(out, "ok", 1);
            cJSON_AddStringToObject(out, "action", "update");
            if (t) cJSON_AddItemToObject(out, "todo", t);
            result = HPrint(out);
            cJSON_Delete(out);
        } else if (t) cJSON_Delete(t);
    }
    DbUnlock();
    if (!result) return HFail(http_status, 500, "内存不足");
    Audit("api", "TODO_UPDATE", "agent_todo", id, "");
    return result;
}

char* HarnessTodoDeleteJson(cJSON* req, int* http_status) {
    if (http_status) *http_status = 200;
    if (!req || !cJSON_IsObject(req)) return HFail(http_status, 400, "请求体必须为 JSON 对象");
    DbLock();
    HarnessEnsureTables();
    DbUnlock();
    {
        cJSON* ids = cJSON_GetObjectItemCaseSensitive(req, "ids");
        if (ids && cJSON_IsArray(ids)) {
            int deleted = 0, n = cJSON_GetArraySize(ids);
            for (int i = 0; i < n && i < 200; i++) {
                cJSON* it = cJSON_GetArrayItem(ids, i);
                if (!it || !cJSON_IsString(it) || !it->valuestring || !TodoIdValid(it->valuestring)) continue;
                {
                    int ch = 0;
                    if (DbRunEx("DELETE FROM agent_todos WHERE id=?", (const char*[]){ it->valuestring }, 1, &ch) && ch > 0)
                        deleted++;
                }
            }
            {
                cJSON* out = cJSON_CreateObject();
                char* js;
                if (!out) return HFail(http_status, 500, "内存不足");
                cJSON_AddBoolToObject(out, "ok", 1);
                cJSON_AddNumberToObject(out, "deleted", deleted);
                js = HPrint(out);
                cJSON_Delete(out);
                if (deleted > 0) {
                    char det[64];
                    _snprintf(det, sizeof(det), "{\"deleted\":%d}", deleted);
                    Audit("api", "TODO_DELETE", "agent_todo", "batch", det);
                }
                return js;
            }
        }
    }
    {
        char id[96] = "";
        int ch = 0;
        HClip(id, (int)sizeof(id), HStr(req, "id"));
        if (!id[0]) HClip(id, (int)sizeof(id), HStr(req, "todo_id"));
        if (!id[0]) return HFail(http_status, 400, "缺少任务 id");
        if (!TodoIdValid(id)) return HFail(http_status, 400, "id 非法");
        if (!DbRunEx("DELETE FROM agent_todos WHERE id=?", (const char*[]){ id }, 1, &ch) || ch <= 0)
            return HFail(http_status, 404, "任务不存在");
        Audit("api", "TODO_DELETE", "agent_todo", id, "");
        {
            cJSON* out = cJSON_CreateObject();
            char* js;
            if (!out) return HFail(http_status, 500, "内存不足");
            cJSON_AddBoolToObject(out, "ok", 1);
            cJSON_AddStringToObject(out, "deleted", id);
            cJSON_AddNumberToObject(out, "count", 1);
            js = HPrint(out);
            cJSON_Delete(out);
            return js;
        }
    }
}

char* HarnessTodoPostJson(cJSON* req, int* http_status) {
    const char* action = HStr(req, "action");
    if (!action[0]) action = HStr(req, "op");
    if (!action[0]) action = "save";
    if (http_status) *http_status = 200;
    if (!req || !cJSON_IsObject(req)) return HFail(http_status, 400, "请求体必须为 JSON 对象");
    if (_stricmp(action, "list") == 0) {
        return HarnessTodosJson(HStr(req, "case_id"), HStr(req, "run_id"), HStr(req, "agent"),
                                HStr(req, "status"), (int)HNum(req, "limit", 100));
    }
    if (_stricmp(action, "save") == 0 || _stricmp(action, "create") == 0 || _stricmp(action, "add") == 0)
        return HarnessTodoSaveJson(req, http_status);
    if (_stricmp(action, "update") == 0 || _stricmp(action, "status") == 0 || _stricmp(action, "set") == 0)
        return HarnessTodoUpdateJson(req, http_status);
    if (_stricmp(action, "delete") == 0 || _stricmp(action, "remove") == 0)
        return HarnessTodoDeleteJson(req, http_status);
    return HFail(http_status, 400, "未知 action（支持 save/update/delete/list）");
}

/* ======================= B. 用量与预算 ======================= */

void HarnessUsageRecord(const char* case_id, const char* agent, const char* role, const char* model,
                        int prompt_tokens, int completion_tokens, int total_tokens, int estimated,
                        int chars_in, int chars_out, int duration_ms, int ok, const char* error) {
    char id[64], at[32];
    char cid[160], ag[64], rl[32], md[96], er[300];
    char ptb[24], ctb[24], ttb[24], estb[8], cib[24], cob[24], dmb[24], okb[8];
    static volatile LONG seq = 0;
    if (!g_db) return;
    if (prompt_tokens < 0) prompt_tokens = 0;
    if (completion_tokens < 0) completion_tokens = 0;
    if (chars_in < 0) chars_in = 0;
    if (chars_out < 0) chars_out = 0;
    /* 调用方标注为估算（estimated=1）但未给出数值时，按统一公式 tokens≈chars*2/3 估算 */
    if (estimated && prompt_tokens == 0 && completion_tokens == 0 && total_tokens <= 0) {
        prompt_tokens = (chars_in * 2 + 2) / 3;
        completion_tokens = (chars_out * 2 + 2) / 3;
        total_tokens = prompt_tokens + completion_tokens;
    }
    if (total_tokens <= 0) total_tokens = prompt_tokens + completion_tokens;
    if (total_tokens < 0) total_tokens = 0;
    HClip(cid, (int)sizeof(cid), case_id ? case_id : "");
    HClip(ag, (int)sizeof(ag), agent ? agent : "");
    HClip(rl, (int)sizeof(rl), role && role[0] ? role : "chat");
    HClip(md, (int)sizeof(md), model ? model : "");
    HClip(er, (int)sizeof(er), error ? error : "");
    NewId("use", id, (int)sizeof(id));
    NowStr(at, (int)sizeof(at));
    _snprintf(ptb, sizeof(ptb), "%d", prompt_tokens); ptb[sizeof(ptb) - 1] = 0;
    _snprintf(ctb, sizeof(ctb), "%d", completion_tokens); ctb[sizeof(ctb) - 1] = 0;
    _snprintf(ttb, sizeof(ttb), "%d", total_tokens); ttb[sizeof(ttb) - 1] = 0;
    _snprintf(estb, sizeof(estb), "%d", estimated ? 1 : 0); estb[sizeof(estb) - 1] = 0;
    _snprintf(cib, sizeof(cib), "%d", chars_in < 0 ? 0 : chars_in); cib[sizeof(cib) - 1] = 0;
    _snprintf(cob, sizeof(cob), "%d", chars_out < 0 ? 0 : chars_out); cob[sizeof(cob) - 1] = 0;
    _snprintf(dmb, sizeof(dmb), "%d", duration_ms < 0 ? 0 : duration_ms); dmb[sizeof(dmb) - 1] = 0;
    _snprintf(okb, sizeof(okb), "%d", ok ? 1 : 0); okb[sizeof(okb) - 1] = 0;
    DbLock();
    HarnessEnsureTables();
    DbUnlock();
    {
        const char* ps[15] = { id, cid, ag, rl, md, ptb, ctb, ttb, estb, cib, cob, dmb, okb, er, at };
        if (DbRun("INSERT INTO agent_usage(id,case_id,agent,role,model,prompt_tokens,completion_tokens,"
                  "total_tokens,estimated,chars_in,chars_out,duration_ms,ok,error,created_at) "
                  "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", ps, 15)) {
            LONG n = InterlockedIncrement(&seq);
            if ((n % 200) == 0) {
                DbRun("DELETE FROM agent_usage WHERE rowid NOT IN "
                      "(SELECT rowid FROM agent_usage ORDER BY rowid DESC LIMIT 20000)", NULL, 0);
            }
        }
    }
}

/* 读取某项预算行（scope/role/period=daily） */
static int BudgetRowLimits(const char* scope, const char* role, int* max_calls, int* max_tokens) {
    char* s1 = DbScalar("SELECT COALESCE(max_calls,0) FROM agent_budgets WHERE scope=? AND role=? AND period='daily'",
                        (const char*[]){ scope, role }, 2);
    char* s2 = DbScalar("SELECT COALESCE(max_tokens,0) FROM agent_budgets WHERE scope=? AND role=? AND period='daily'",
                        (const char*[]){ scope, role }, 2);
    int found = (s1 != NULL);
    if (max_calls) *max_calls = s1 ? atoi(s1) : 0;
    if (max_tokens) *max_tokens = s2 ? atoi(s2) : 0;
    free(s1); free(s2);
    return found;
}

/* 今日用量聚合：case_filter 为 NULL/"" 统计全局，否则统计该案件 */
static void UsageTodayTotals(const char* case_filter, int* calls, long long* tokens) {
    char day[16] = "";
    char* now = DbScalar("SELECT date('now','localtime')", NULL, 0);
    char cb[64], tb[64];
    *calls = 0;
    *tokens = 0;
    if (now) HClip(day, (int)sizeof(day), now);
    free(now);
    if (case_filter && case_filter[0]) {
        char* c = DbScalar("SELECT COUNT(*) FROM agent_usage WHERE substr(created_at,1,10)=? AND case_id=?",
                           (const char*[]){ day, case_filter }, 2);
        char* t = DbScalar("SELECT COALESCE(SUM(total_tokens),0) FROM agent_usage WHERE substr(created_at,1,10)=? AND case_id=?",
                           (const char*[]){ day, case_filter }, 2);
        if (c) { *calls = atoi(c); free(c); }
        if (t) { *tokens = _strtoi64(t, NULL, 10); free(t); }
    } else {
        char* c = DbScalar("SELECT COUNT(*) FROM agent_usage WHERE substr(created_at,1,10)=?", (const char*[]){ day }, 1);
        char* t = DbScalar("SELECT COALESCE(SUM(total_tokens),0) FROM agent_usage WHERE substr(created_at,1,10)=?", (const char*[]){ day }, 1);
        if (c) { *calls = atoi(c); free(c); }
        if (t) { *tokens = _strtoi64(t, NULL, 10); free(t); }
    }
    (void)cb; (void)tb;
}

int HarnessBudgetCheck(const char* case_id, const char* role, int est_tokens, char* reason, int rcap) {
    char scope_case[160] = "", role_s[32] = "*";
    char deny[220] = "";
    int allow = 1;
    if (reason && rcap > 0) reason[0] = 0;
    HClip(scope_case, (int)sizeof(scope_case), case_id ? case_id : "");
    if (role && role[0]) HClip(role_s, (int)sizeof(role_s), role);
    if (est_tokens < 0) est_tokens = 0;

    DbLock();
    HarnessEnsureTables();
    if (g_db) {
        const char* scopes[2] = { "global", scope_case };
        const char* roles[2] = { "*", role_s };
        int nc = 0;
        for (int si = 0; si < 2 && allow; si++) {
            if (!scopes[si][0]) continue;
            for (int ri = 0; ri < 2 && allow; ri++) {
                int mc = 0, mt = 0;
                if (!BudgetRowLimits(scopes[si], roles[ri], &mc, &mt)) continue;
                if (mc <= 0 && mt <= 0) continue;
                {
                    int calls = 0;
                    long long tokens = 0;
                    UsageTodayTotals(si == 1 ? scope_case : NULL, &calls, &tokens);
                    if (mc > 0 && calls >= mc) {
                        allow = 0;
                        _snprintf(deny, sizeof(deny), "daily_calls_exceeded:scope=%s,role=%s,%d/%d",
                                  scopes[si], roles[ri], calls, mc);
                        break;
                    }
                    if (mt > 0 && tokens + (long long)est_tokens > (long long)mt) {
                        allow = 0;
                        _snprintf(deny, sizeof(deny), "daily_tokens_exceeded:scope=%s,role=%s,%lld+%d/%d",
                                  scopes[si], roles[ri], tokens, est_tokens, mt);
                        break;
                    }
                }
                nc++;
            }
        }
        if (allow) {
            /* app_settings 兜底全局预算（当 agent_budgets 无对应行时生效） */
            int mc = 0, mt = 0;
            char* sc = DbScalar("SELECT v FROM app_settings WHERE k='ai_budget_daily_calls'", NULL, 0);
            char* st = DbScalar("SELECT v FROM app_settings WHERE k='ai_budget_daily_tokens'", NULL, 0);
            if (sc) { mc = atoi(sc); free(sc); }
            if (st) { mt = atoi(st); free(st); }
            if (mc > 0 || mt > 0) {
                int calls = 0;
                long long tokens = 0;
                UsageTodayTotals(scope_case[0] ? scope_case : NULL, &calls, &tokens);
                if (mc > 0 && calls >= mc) {
                    allow = 0;
                    _snprintf(deny, sizeof(deny), "daily_calls_exceeded:scope=%s,role=%s,%d/%d",
                              scope_case[0] ? scope_case : "global", role_s, calls, mc);
                } else if (mt > 0 && tokens + (long long)est_tokens > (long long)mt) {
                    allow = 0;
                    _snprintf(deny, sizeof(deny), "daily_tokens_exceeded:scope=%s,role=%s,%lld+%d/%d",
                              scope_case[0] ? scope_case : "global", role_s, tokens, est_tokens, mt);
                }
            }
        }
        (void)nc;
    }
    DbUnlock();
    if (!allow) {
        if (reason && rcap > 0) HClip(reason, rcap, deny);
        Audit("ai_budget", "AI_BUDGET_EXCEEDED", "agent_usage", scope_case[0] ? scope_case : "global", deny);
    }
    return allow;
}

char* HarnessUsageJson(const char* case_id, const char* from, const char* to,
                       const char* role, int limit) {
    cJSON* root = cJSON_CreateObject();
    char where[768];
    const char* ps[8];
    int np = 0;
    char from_n[40] = "", to_n[40] = "";
    int summary_ok = 0;
    long long s_prompt = 0, s_comp = 0, s_total = 0, s_dur = 0, s_cin = 0, s_cout = 0;
    int s_calls = 0, s_ok = 0, s_est = 0;

    if (!root) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    if (limit <= 0) limit = 100;
    if (limit > 500) limit = 500;
    if (from && from[0]) {
        HClip(from_n, (int)sizeof(from_n), from);
        /* 允许传入毫秒/秒时间戳字符串：仅保留原样，按字典序比较需 YYYY-MM-DD 形态 */
    }
    if (to && to[0]) {
        HClip(to_n, (int)sizeof(to_n), to);
        if (strlen(to_n) == 10) strncat(to_n, " 23:59:59", sizeof(to_n) - strlen(to_n) - 1);
    }
    {
        size_t ul = (size_t)_snprintf(where, sizeof(where), " FROM agent_usage WHERE 1=1");
        if (case_id && case_id[0]) { strncat(where, " AND case_id=?", sizeof(where) - strlen(where) - 1); ps[np++] = case_id; }
        if (from_n[0]) { strncat(where, " AND created_at>=?", sizeof(where) - strlen(where) - 1); ps[np++] = from_n; }
        if (to_n[0]) { strncat(where, " AND created_at<=?", sizeof(where) - strlen(where) - 1); ps[np++] = to_n; }
        if (role && role[0]) { strncat(where, " AND role=?", sizeof(where) - strlen(where) - 1); ps[np++] = role; }
        where[sizeof(where) - 1] = 0;
        (void)ul;
    }

    DbLock();
    if (g_db) {
        sqlite3_stmt* st = NULL;
        HarnessEnsureTables();
        /* 汇总 */
        {
            char sql[1100];
            _snprintf(sql, sizeof(sql),
                      "SELECT COUNT(*),COALESCE(SUM(CASE WHEN ok=1 THEN 1 ELSE 0 END),0),"
                      "COALESCE(SUM(prompt_tokens),0),COALESCE(SUM(completion_tokens),0),"
                      "COALESCE(SUM(total_tokens),0),COALESCE(SUM(CASE WHEN estimated=1 THEN 1 ELSE 0 END),0),"
                      "COALESCE(SUM(duration_ms),0),COALESCE(SUM(chars_in),0),COALESCE(SUM(chars_out),0)%s", where);
            sql[sizeof(sql) - 1] = 0;
            if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
                for (int i = 0; i < np; i++) S.bind_text(st, i + 1, ps[i], -1, SQLITE_TRANSIENT);
                if (S.step(st) == SQLITE_ROW) {
                    s_calls = S.column_int(st, 0);
                    s_ok = S.column_int(st, 1);
                    s_prompt = S.column_int64(st, 2);
                    s_comp = S.column_int64(st, 3);
                    s_total = S.column_int64(st, 4);
                    s_est = S.column_int(st, 5);
                    s_dur = S.column_int64(st, 6);
                    s_cin = S.column_int64(st, 7);
                    s_cout = S.column_int64(st, 8);
                    summary_ok = 1;
                }
                S.finalize(st);
            }
        }
        /* 按角色 + 模型聚合 */
        {
            cJSON* byRole = cJSON_CreateArray();
            cJSON* byModel = cJSON_CreateArray();
            char sql[1200];
            _snprintf(sql, sizeof(sql),
                      "SELECT COALESCE(role,''),COALESCE(model,''),COUNT(*),"
                      "COALESCE(SUM(prompt_tokens),0),COALESCE(SUM(completion_tokens),0),"
                      "COALESCE(SUM(total_tokens),0),COALESCE(SUM(duration_ms),0),"
                      "COALESCE(SUM(CASE WHEN estimated=1 THEN 1 ELSE 0 END),0)%s GROUP BY role,model", where);
            sql[sizeof(sql) - 1] = 0;
            if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
                for (int i = 0; i < np; i++) S.bind_text(st, i + 1, ps[i], -1, SQLITE_TRANSIENT);
                while (S.step(st) == SQLITE_ROW) {
                    const char* rn = (const char*)S.column_text(st, 0);
                    const char* mn = (const char*)S.column_text(st, 1);
                    cJSON* o = cJSON_CreateObject();
                    cJSON_AddStringToObject(o, "role", rn ? rn : "");
                    cJSON_AddStringToObject(o, "model", mn ? mn : "");
                    cJSON_AddNumberToObject(o, "calls", S.column_int(st, 2));
                    cJSON_AddNumberToObject(o, "prompt_tokens", (double)S.column_int64(st, 3));
                    cJSON_AddNumberToObject(o, "completion_tokens", (double)S.column_int64(st, 4));
                    cJSON_AddNumberToObject(o, "total_tokens", (double)S.column_int64(st, 5));
                    cJSON_AddNumberToObject(o, "duration_ms", (double)S.column_int64(st, 6));
                    cJSON_AddNumberToObject(o, "estimated_calls", S.column_int(st, 7));
                    cJSON_AddItemToArray(byModel, o);
                }
                S.finalize(st);
            }
            /* 按角色汇总（从模型行合并） */
            {
                int nm = cJSON_GetArraySize(byModel);
                for (int i = 0; i < nm; i++) {
                    cJSON* m = cJSON_GetArrayItem(byModel, i);
                    const char* rn = HStr(m, "role");
                    cJSON* tgt = NULL;
                    for (int j = 0; j < cJSON_GetArraySize(byRole); j++) {
                        cJSON* x = cJSON_GetArrayItem(byRole, j);
                        if (strcmp(HStr(x, "role"), rn) == 0) { tgt = x; break; }
                    }
                    if (!tgt) {
                        tgt = cJSON_CreateObject();
                        cJSON_AddStringToObject(tgt, "role", rn);
                        cJSON_AddNumberToObject(tgt, "calls", 0);
                        cJSON_AddNumberToObject(tgt, "prompt_tokens", 0);
                        cJSON_AddNumberToObject(tgt, "completion_tokens", 0);
                        cJSON_AddNumberToObject(tgt, "total_tokens", 0);
                        cJSON_AddNumberToObject(tgt, "duration_ms", 0);
                        cJSON_AddNumberToObject(tgt, "estimated_calls", 0);
                        cJSON_AddItemToArray(byRole, tgt);
                    }
                    {
                        cJSON* v;
                        v = cJSON_GetObjectItemCaseSensitive(tgt, "calls");
                        cJSON_ReplaceItemInObjectCaseSensitive(tgt, "calls", cJSON_CreateNumber(v->valuedouble + HNum(m, "calls", 0)));
                        v = cJSON_GetObjectItemCaseSensitive(tgt, "prompt_tokens");
                        cJSON_ReplaceItemInObjectCaseSensitive(tgt, "prompt_tokens", cJSON_CreateNumber(v->valuedouble + HNum(m, "prompt_tokens", 0)));
                        v = cJSON_GetObjectItemCaseSensitive(tgt, "completion_tokens");
                        cJSON_ReplaceItemInObjectCaseSensitive(tgt, "completion_tokens", cJSON_CreateNumber(v->valuedouble + HNum(m, "completion_tokens", 0)));
                        v = cJSON_GetObjectItemCaseSensitive(tgt, "total_tokens");
                        cJSON_ReplaceItemInObjectCaseSensitive(tgt, "total_tokens", cJSON_CreateNumber(v->valuedouble + HNum(m, "total_tokens", 0)));
                        v = cJSON_GetObjectItemCaseSensitive(tgt, "duration_ms");
                        cJSON_ReplaceItemInObjectCaseSensitive(tgt, "duration_ms", cJSON_CreateNumber(v->valuedouble + HNum(m, "duration_ms", 0)));
                        v = cJSON_GetObjectItemCaseSensitive(tgt, "estimated_calls");
                        cJSON_ReplaceItemInObjectCaseSensitive(tgt, "estimated_calls", cJSON_CreateNumber(v->valuedouble + HNum(m, "estimated_calls", 0)));
                    }
                }
            }
            cJSON_AddItemToObject(root, "by_role", byRole);
            cJSON_AddItemToObject(root, "by_model", byModel);
        }
        /* 最近明细 */
        {
            cJSON* arr = cJSON_CreateArray();
            char sql[1200];
            _snprintf(sql, sizeof(sql),
                      "SELECT id,COALESCE(case_id,''),COALESCE(agent,''),COALESCE(role,''),COALESCE(model,''),"
                      "COALESCE(prompt_tokens,0),COALESCE(completion_tokens,0),COALESCE(total_tokens,0),"
                      "COALESCE(estimated,0),COALESCE(chars_in,0),COALESCE(chars_out,0),COALESCE(duration_ms,0),"
                      "COALESCE(ok,0),COALESCE(error,''),COALESCE(created_at,'')%s ORDER BY created_at DESC, rowid DESC LIMIT ?", where);
            sql[sizeof(sql) - 1] = 0;
            if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
                for (int i = 0; i < np; i++) S.bind_text(st, i + 1, ps[i], -1, SQLITE_TRANSIENT);
                S.bind_int64(st, np + 1, limit);
                while (S.step(st) == SQLITE_ROW) {
                    cJSON* o = cJSON_CreateObject();
                    cJSON_AddStringToObject(o, "id", (const char*)S.column_text(st, 0) ? (const char*)S.column_text(st, 0) : "");
                    cJSON_AddStringToObject(o, "case_id", (const char*)S.column_text(st, 1) ? (const char*)S.column_text(st, 1) : "");
                    cJSON_AddStringToObject(o, "agent", (const char*)S.column_text(st, 2) ? (const char*)S.column_text(st, 2) : "");
                    cJSON_AddStringToObject(o, "role", (const char*)S.column_text(st, 3) ? (const char*)S.column_text(st, 3) : "");
                    cJSON_AddStringToObject(o, "model", (const char*)S.column_text(st, 4) ? (const char*)S.column_text(st, 4) : "");
                    cJSON_AddNumberToObject(o, "prompt_tokens", (double)S.column_int64(st, 5));
                    cJSON_AddNumberToObject(o, "completion_tokens", (double)S.column_int64(st, 6));
                    cJSON_AddNumberToObject(o, "total_tokens", (double)S.column_int64(st, 7));
                    cJSON_AddBoolToObject(o, "estimated", S.column_int(st, 8) ? 1 : 0);
                    cJSON_AddNumberToObject(o, "chars_in", (double)S.column_int64(st, 9));
                    cJSON_AddNumberToObject(o, "chars_out", (double)S.column_int64(st, 10));
                    cJSON_AddNumberToObject(o, "duration_ms", (double)S.column_int64(st, 11));
                    cJSON_AddBoolToObject(o, "ok", S.column_int(st, 12) ? 1 : 0);
                    cJSON_AddStringToObject(o, "error", (const char*)S.column_text(st, 13) ? (const char*)S.column_text(st, 13) : "");
                    cJSON_AddStringToObject(o, "created_at", (const char*)S.column_text(st, 14) ? (const char*)S.column_text(st, 14) : "");
                    cJSON_AddItemToArray(arr, o);
                }
                S.finalize(st);
            }
            cJSON_AddItemToObject(root, "usage", arr);
        }
    }
    DbUnlock();

    {
        cJSON* summary = cJSON_CreateObject();
        cJSON* filters = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", 1);
        cJSON_AddStringToObject(filters, "case_id", case_id ? case_id : "");
        cJSON_AddStringToObject(filters, "from", from_n);
        cJSON_AddStringToObject(filters, "to", to_n);
        cJSON_AddStringToObject(filters, "role", role ? role : "");
        cJSON_AddItemToObject(root, "filters", filters);
        cJSON_AddNumberToObject(summary, "calls", s_calls);
        cJSON_AddNumberToObject(summary, "ok_calls", s_ok);
        cJSON_AddNumberToObject(summary, "failed_calls", s_calls - s_ok);
        cJSON_AddNumberToObject(summary, "prompt_tokens", (double)s_prompt);
        cJSON_AddNumberToObject(summary, "completion_tokens", (double)s_comp);
        cJSON_AddNumberToObject(summary, "total_tokens", (double)s_total);
        cJSON_AddNumberToObject(summary, "estimated_calls", s_est);
        cJSON_AddNumberToObject(summary, "duration_ms", (double)s_dur);
        cJSON_AddNumberToObject(summary, "chars_in", (double)s_cin);
        cJSON_AddNumberToObject(summary, "chars_out", (double)s_cout);
        cJSON_AddItemToObject(root, "summary", summary);
        cJSON_AddStringToObject(root, "note",
            "token 用量优先取服务商响应 usage（estimated=false）；服务商未返回时为按字符数的估算（estimated=true，tokens≈chars*2/3），仅用于预算参考");
        (void)summary_ok;
    }
    {
        char* out = HPrint(root);
        cJSON_Delete(root);
        return out;
    }
}

static cJSON* BudgetRowJson(const char* scope, const char* role, const char* period,
                            int max_calls, int max_tokens, const char* updated_at) {
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "scope", scope ? scope : "global");
    cJSON_AddStringToObject(o, "role", role ? role : "*");
    cJSON_AddStringToObject(o, "period", period ? period : "daily");
    cJSON_AddNumberToObject(o, "max_calls", max_calls);
    cJSON_AddNumberToObject(o, "max_tokens", max_tokens);
    cJSON_AddStringToObject(o, "updated_at", updated_at ? updated_at : "");
    return o;
}

char* HarnessBudgetsJson(void) {
    cJSON* root = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    if (!root || !arr) { if (root) cJSON_Delete(root); if (arr) cJSON_Delete(arr); return _strdup("{\"ok\":false,\"message\":\"内存不足\"}"); }
    DbLock();
    if (g_db) {
        sqlite3_stmt* st = NULL;
        HarnessEnsureTables();
        if (S.prepare_v2(g_db, "SELECT scope,role,period,COALESCE(max_calls,0),COALESCE(max_tokens,0),"
                               "COALESCE(updated_at,'') FROM agent_budgets ORDER BY scope,role,period",
                        -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = BudgetRowJson((const char*)S.column_text(st, 0), (const char*)S.column_text(st, 1),
                                         (const char*)S.column_text(st, 2), S.column_int(st, 3),
                                         S.column_int(st, 4), (const char*)S.column_text(st, 5));
                if (o) cJSON_AddItemToArray(arr, o);
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddItemToObject(root, "budgets", arr);
    {
        cJSON* eff = cJSON_CreateObject();
        char* sc = DbScalar("SELECT v FROM app_settings WHERE k='ai_budget_daily_calls'", NULL, 0);
        char* st = DbScalar("SELECT v FROM app_settings WHERE k='ai_budget_daily_tokens'", NULL, 0);
        cJSON_AddNumberToObject(eff, "settings_daily_calls", sc ? atoi(sc) : 0);
        cJSON_AddNumberToObject(eff, "settings_daily_tokens", st ? atoi(st) : 0);
        free(sc); free(st);
        cJSON_AddItemToObject(root, "settings_fallback", eff);
    }
    {
        char* out = HPrint(root);
        cJSON_Delete(root);
        return out;
    }
}

char* HarnessBudgetPostJson(cJSON* req, int* http_status) {
    char scope[160] = "global", role[32] = "*", period[16] = "daily";
    const char* action;
    int max_calls = -1, max_tokens = -1;
    if (http_status) *http_status = 200;
    if (!req || !cJSON_IsObject(req)) return HFail(http_status, 400, "请求体必须为 JSON 对象");
    action = HStr(req, "action");
    HClip(scope, (int)sizeof(scope), HStr(req, "scope"));
    if (!scope[0]) HClip(scope, (int)sizeof(scope), HStr(req, "case_id"));
    if (!scope[0]) HClip(scope, (int)sizeof(scope), "global");
    HClip(role, (int)sizeof(role), HStr(req, "role"));
    if (!role[0]) HClip(role, (int)sizeof(role), "*");
    HClip(period, (int)sizeof(period), HStr(req, "period"));
    if (!period[0]) HClip(period, (int)sizeof(period), "daily");
    if (_stricmp(period, "daily") != 0) return HFail(http_status, 400, "period 仅支持 daily");
    if (HHas(req, "max_calls")) max_calls = (int)HNum(req, "max_calls", -1);
    if (HHas(req, "max_tokens")) max_tokens = (int)HNum(req, "max_tokens", -1);
    if (max_calls > 1000000000) max_calls = 1000000000;
    if (max_tokens > 1000000000) max_tokens = 1000000000;

    if (_stricmp(action, "delete") == 0 || _stricmp(action, "clear") == 0 ||
        (action[0] && _stricmp(action, "set") != 0 && _stricmp(action, "save") != 0 &&
         max_calls == 0 && max_tokens == 0)) {
        int ch = 0;
        if (!DbRunEx("DELETE FROM agent_budgets WHERE scope=? AND role=? AND period=?",
                     (const char*[]){ scope, role, period }, 3, &ch))
            return HFail(http_status, 500, "删除预算失败");
        Audit("api", "BUDGET_DELETE", "agent_budget", scope, role);
        {
            cJSON* out = cJSON_CreateObject();
            char* js;
            if (!out) return HFail(http_status, 500, "内存不足");
            cJSON_AddBoolToObject(out, "ok", 1);
            cJSON_AddBoolToObject(out, "deleted", 1);
            cJSON_AddStringToObject(out, "scope", scope);
            cJSON_AddStringToObject(out, "role", role);
            js = HPrint(out);
            cJSON_Delete(out);
            return js;
        }
    }
    if (max_calls < 0) max_calls = 0;
    if (max_tokens < 0) max_tokens = 0;
    if (max_calls == 0 && max_tokens == 0) return HFail(http_status, 400, "max_calls 与 max_tokens 至少需设置一个大于 0 的值");
    {
        char at[32], mcb[24], mtb[24];
        NowStr(at, (int)sizeof(at));
        _snprintf(mcb, sizeof(mcb), "%d", max_calls); mcb[sizeof(mcb) - 1] = 0;
        _snprintf(mtb, sizeof(mtb), "%d", max_tokens); mtb[sizeof(mtb) - 1] = 0;
        if (!DbRun("INSERT INTO agent_budgets(scope,role,period,max_calls,max_tokens,updated_at) VALUES(?,?,?,?,?,?) "
                   "ON CONFLICT(scope,role,period) DO UPDATE SET max_calls=excluded.max_calls,"
                   "max_tokens=excluded.max_tokens,updated_at=excluded.updated_at",
                   (const char*[]){ scope, role, period, mcb, mtb, at }, 6))
            return HFail(http_status, 500, "保存预算失败");
        Audit("api", "BUDGET_SET", "agent_budget", scope, role);
        {
            cJSON* out = cJSON_CreateObject();
            char* js;
            if (!out) return HFail(http_status, 500, "内存不足");
            cJSON_AddBoolToObject(out, "ok", 1);
            cJSON_AddItemToObject(out, "budget", BudgetRowJson(scope, role, period, max_calls, max_tokens, at));
            js = HPrint(out);
            cJSON_Delete(out);
            return js;
        }
    }
}

/* ======================= E. 上下文压缩 ======================= */

static int MsgContentChars(cJSON* msg) {
    cJSON* c = msg ? cJSON_GetObjectItemCaseSensitive(msg, "content") : NULL;
    if (!c || !cJSON_IsString(c) || !c->valuestring) return 0;
    return Utf8CharsN(c->valuestring, (int)strlen(c->valuestring));
}

static void MsgReplaceContent(cJSON* msg, const char* content) {
    cJSON* c = cJSON_CreateString(content ? content : "");
    if (!c) return;
    if (!cJSON_ReplaceItemInObjectCaseSensitive(msg, "content", c)) cJSON_Delete(c);
}

double HarnessCompressMessages(cJSON* messages, int max_chars, char* note, int ncap) {
    int n, total = 0, orig = 0, after = 0, kept = 0;
    double ratio = 1.0;
    char noteBuf[256] = "";
    if (note && ncap > 0) note[0] = 0;
    if (!messages || !cJSON_IsArray(messages)) return 1.0;
    n = cJSON_GetArraySize(messages);
    for (int i = 0; i < n; i++) total += MsgContentChars(cJSON_GetArrayItem(messages, i));
    orig = total;
    if (max_chars <= 0) max_chars = 12000;
    if (total <= max_chars || n <= 2) {
        ratio = 1.0;
        _snprintf(noteBuf, sizeof(noteBuf), "[上下文压缩] ratio=1.000 orig_chars=%d compressed_chars=%d", orig, total);
        if (note && ncap > 0) HClip(note, ncap, noteBuf);
        return 1.0;
    }

    /* 保留：全部 system；最近 2 条非 system。其余旧消息确定性裁剪。 */
    {
        int nonSys = 0;
        for (int i = 0; i < n; i++) {
            cJSON* m = cJSON_GetArrayItem(messages, i);
            const char* role = HStr(m, "role");
            if (strcmp(role, "system") != 0) nonSys++;
        }
        kept = nonSys < 2 ? nonSys : 2;
    }
    {
        int nonSysIdx = 0;
        int nonSysTotal = 0;
        for (int i = 0; i < n; i++) {
            cJSON* m = cJSON_GetArrayItem(messages, i);
            if (strcmp(HStr(m, "role"), "system") != 0) nonSysTotal++;
        }
        int compressible = nonSysTotal - kept;
        /* 多轮按预算收紧裁剪长度：420 → 260 → 160 → 90 → 48 */
        static const int caps[] = { 420, 260, 160, 90, 48 };
        int target = max_chars - 140;
        if (target < 256) target = 256;
        for (int pass = 0; pass < (int)(sizeof(caps) / sizeof(caps[0])); pass++) {
            int clipMax = caps[pass];
            int curTotal = 140; /* 预留注解 */
            for (int i = 0; i < n; i++) {
                cJSON* m = cJSON_GetArrayItem(messages, i);
                const char* role = HStr(m, "role");
                if (strcmp(role, "system") == 0) { curTotal += MsgContentChars(m); continue; }
                {
                    int idx = 0;
                    for (int k = 0; k < i; k++) {
                        cJSON* mm = cJSON_GetArrayItem(messages, k);
                        if (strcmp(HStr(mm, "role"), "system") != 0) idx++;
                    }
                    if (idx >= compressible) { curTotal += MsgContentChars(m); continue; }
                    {
                        cJSON* c = cJSON_GetObjectItemCaseSensitive(m, "content");
                        const char* src = (c && cJSON_IsString(c) && c->valuestring) ? c->valuestring : "";
                        int cc = Utf8CharsN(src, (int)strlen(src));
                        curTotal += cc > clipMax ? clipMax : cc;
                    }
                }
            }
            if (curTotal <= target || pass == (int)(sizeof(caps) / sizeof(caps[0])) - 1) {
                /* 应用该轮裁剪 */
                for (int i = 0; i < n; i++) {
                    cJSON* m = cJSON_GetArrayItem(messages, i);
                    const char* role = HStr(m, "role");
                    int idx = 0;
                    if (strcmp(role, "system") == 0) continue;
                    for (int k = 0; k < i; k++) {
                        cJSON* mm = cJSON_GetArrayItem(messages, k);
                        if (strcmp(HStr(mm, "role"), "system") != 0) idx++;
                    }
                    if (idx >= compressible) continue;
                    {
                        cJSON* c = cJSON_GetObjectItemCaseSensitive(m, "content");
                        const char* src = (c && cJSON_IsString(c) && c->valuestring) ? c->valuestring : "";
                        /* 字符数裁剪：按 2 字节/字符近似取字节上限需精确；直接按字符截取 */
                        int cc = Utf8CharsN(src, (int)strlen(src));
                        if (cc > clipMax) {
                            int headChars = (clipMax * 2) / 3;
                            int tailChars = clipMax - headChars;
                            if (headChars < 8) headChars = clipMax > 4 ? clipMax - 4 : clipMax;
                            if (tailChars < 4) tailChars = 0;
                            {
                                /* 定位 head 字节结束位置 */
                                int blen = (int)strlen(src), bi = 0, cn = 0;
                                int headBytes = 0, tailStartByte = blen;
                                while (bi < blen && cn < headChars) {
                                    bi++;
                                    while (bi < blen && ((unsigned char)src[bi] & 0xC0) == 0x80) bi++;
                                    cn++;
                                }
                                headBytes = bi;
                                if (tailChars > 0) {
                                    int ti = blen, tn = 0;
                                    while (ti > 0 && tn < tailChars) {
                                        ti--;
                                        while (ti > 0 && ((unsigned char)src[ti] & 0xC0) == 0x80) ti--;
                                        tn++;
                                    }
                                    tailStartByte = ti;
                                    if (tailStartByte < headBytes) tailStartByte = headBytes;
                                }
                                {
                                    char* buf = (char*)malloc((size_t)headBytes + (size_t)(blen - tailStartByte) + 32);
                                    if (buf) {
                                        size_t w = 0;
                                        memcpy(buf, src, (size_t)headBytes);
                                        w = (size_t)headBytes;
                                        if (tailChars > 0 && blen > tailStartByte) {
                                            const char* mid = " …(已压缩)… ";
                                            memcpy(buf + w, mid, strlen(mid));
                                            w += strlen(mid);
                                            memcpy(buf + w, src + tailStartByte, (size_t)(blen - tailStartByte));
                                            w += (size_t)(blen - tailStartByte);
                                        }
                                        buf[w] = 0;
                                        MsgReplaceContent(m, buf);
                                        free(buf);
                                    }
                                }
                            }
                        }
                    }
                }
                break;
            }
        }
        (void)nonSysIdx;
    }
    after = 0;
    for (int i = 0; i < n; i++) after += MsgContentChars(cJSON_GetArrayItem(messages, i));
    ratio = orig > 0 ? (double)after / (double)orig : 1.0;
    if (ratio > 1.0) ratio = 1.0;
    if (ratio < 0.0) ratio = 0.0;
    _snprintf(noteBuf, sizeof(noteBuf),
              "[上下文压缩] ratio=%.3f orig_chars=%d compressed_chars=%d（system 与最近消息保留，旧消息确定性裁剪）",
              ratio, orig, after);
    noteBuf[sizeof(noteBuf) - 1] = 0;
    /* 插入 system 注解（紧跟首条 system 之后；否则置于开头） */
    {
        cJSON* noteItem = cJSON_CreateObject();
        if (noteItem) {
            cJSON_AddStringToObject(noteItem, "role", "system");
            cJSON_AddStringToObject(noteItem, "content", noteBuf);
            {
                int insertAt = 0;
                cJSON* first = cJSON_GetArrayItem(messages, 0);
                if (first && strcmp(HStr(first, "role"), "system") == 0) insertAt = 1;
                if (!cJSON_InsertItemInArray(messages, insertAt, noteItem)) cJSON_Delete(noteItem);
            }
        }
    }
    if (note && ncap > 0) HClip(note, ncap, noteBuf);
    return ratio;
}

/* ======================= F① HMAC 签名 ======================= */

static char* HGetSettingDup(const char* k) {
    if (!g_db) return NULL;
    return DbScalar("SELECT v FROM app_settings WHERE k=?", (const char*[]){ k }, 1);
}

static int HSetSetting(const char* k, const char* v) {
    const char* ps[2] = { k, v ? v : "" };
    DbRun("CREATE TABLE IF NOT EXISTS app_settings(k TEXT PRIMARY KEY, v TEXT)", NULL, 0);
    return DbRun("INSERT INTO app_settings(k,v) VALUES(?,?) ON CONFLICT(k) DO UPDATE SET v=excluded.v", ps, 2);
}

/* 读取并解密 HMAC 密钥：1 启用且密钥有效；0 未启用；-1 已启用但密钥异常 */
static int HLoadHmacKey(char* out, int cap) {
    char* en = NULL;
    char* enc = NULL;
    if (out && cap > 0) out[0] = 0;
    if (!g_db) return 0;
    en = HGetSettingDup("hmac_enabled");
    if (!en || strcmp(en, "1") != 0) { free(en); return 0; }
    free(en);
    enc = HGetSettingDup("hmac_key_enc");
    if (!enc || !enc[0]) { free(enc); return -1; }
    {
        char* plain = UnprotectHex(enc);
        free(enc);
        if (!plain) return -1;
        if (!plain[0]) { free(plain); return -1; }
        if (out && cap > 0) HClip(out, cap, plain);
        SecureZeroMemory(plain, strlen(plain));
        free(plain);
        return 1;
    }
}

int HarnessHmacEnabled(void) {
    char key[512];
    int r = HLoadHmacKey(key, (int)sizeof(key));
    if (r == 1) { SecureZeroMemory(key, sizeof(key)); return 1; }
    return r;
}

static int HmacSha256Raw(const unsigned char* key, int keyLen, const char* data, int dlen, unsigned char out[32]) {
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE h = NULL;
    int ok = 0;
    if (!key || keyLen <= 0) return 0;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, BCRYPT_ALG_HANDLE_HMAC_FLAG) != 0) return 0;
    if (BCryptCreateHash(alg, &h, NULL, 0, (PUCHAR)key, (ULONG)keyLen, 0) == 0) {
        if (BCryptHashData(h, (PUCHAR)data, (ULONG)(data ? dlen : 0), 0) == 0 &&
            BCryptFinishHash(h, out, 32, 0) == 0) ok = 1;
        BCryptDestroyHash(h);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

int HarnessHmacHex(const char* key, const char* data, char out[65]) {
    unsigned char raw[32];
    static const char* hex = "0123456789abcdef";
    if (!out) return 0;
    out[0] = 0;
    if (!key || !key[0]) return 0;
    if (!HmacSha256Raw((const unsigned char*)key, (int)strlen(key), data ? data : "",
                       data ? (int)strlen(data) : 0, raw)) return 0;
    for (int i = 0; i < 32; i++) {
        out[i * 2] = hex[raw[i] >> 4];
        out[i * 2 + 1] = hex[raw[i] & 15];
    }
    out[64] = 0;
    return 1;
}

static int CtEqHex(const char* a, const char* b, int n) {
    unsigned diff = 0;
    for (int i = 0; i < n; i++) diff |= (unsigned)((unsigned char)a[i] ^ (unsigned char)b[i]);
    return diff == 0;
}

int HarnessHmacVerify(const char* method, const char* path_query, const char* ts, const char* sig,
                      const char* body, int blen, long long now_epoch, char* reason, int rcap) {
    char key[512];
    int kr;
    char tsb[64] = "", sigb[128] = "";
    long long tv = 0;
    long long now = now_epoch > 0 ? now_epoch : (long long)time(NULL);
    if (reason && rcap > 0) reason[0] = 0;
    kr = HLoadHmacKey(key, (int)sizeof(key));
    if (kr == 0) return 1; /* 未启用：放行 */
    if (kr < 0) {
        if (reason && rcap > 0) HClip(reason, rcap, "hmac_config_invalid");
        return 0;
    }
    do {
        if (kr != 1) break;
        HClip(tsb, (int)sizeof(tsb), ts ? ts : "");
        /* 去首尾空白 */
        {
            char* p = tsb;
            while (*p == ' ' || *p == '\t') p++;
            if (p != tsb) memmove(tsb, p, strlen(p) + 1);
            int l = (int)strlen(tsb);
            while (l > 0 && (tsb[l - 1] == ' ' || tsb[l - 1] == '\t')) tsb[--l] = 0;
        }
        if (!tsb[0]) { if (reason && rcap > 0) HClip(reason, rcap, "missing_timestamp"); break; }
        {
            int digits = 1;
            for (const char* p = tsb; *p; p++) {
                if (*p < '0' || *p > '9') { digits = 0; break; }
            }
            if (!digits || strlen(tsb) > 18) { if (reason && rcap > 0) HClip(reason, rcap, "bad_timestamp"); break; }
            tv = _strtoi64(tsb, NULL, 10);
            if (tv > 100000000000LL) tv /= 1000; /* 毫秒归一化为秒 */
        }
        {
            long long diff = tv - now;
            if (diff < 0) diff = -diff;
            if (diff > 300) { if (reason && rcap > 0) HClip(reason, rcap, "timestamp_out_of_window"); break; }
        }
        HClip(sigb, (int)sizeof(sigb), sig ? sig : "");
        {
            char* p = sigb;
            while (*p == ' ' || *p == '\t') p++;
            if (p != sigb) memmove(sigb, p, strlen(p) + 1);
            int l = (int)strlen(sigb);
            while (l > 0 && (sigb[l - 1] == ' ' || sigb[l - 1] == '\t')) sigb[--l] = 0;
        }
        if (_strnicmp(sigb, "sha256=", 7) == 0) memmove(sigb, sigb + 7, strlen(sigb + 7) + 1);
        for (char* p = sigb; *p; p++) if (*p >= 'A' && *p <= 'F') *p = (char)(*p - 'A' + 'a');
        if (strlen(sigb) != 64) { if (reason && rcap > 0) HClip(reason, rcap, "bad_signature_format"); break; }
        {
            int mlen = method ? (int)strlen(method) : 0;
            int plen = path_query ? (int)strlen(path_query) : 0;
            int tlen = (int)strlen(tsb);
            int bl = (body && blen > 0) ? blen : 0;
            int canonLen = mlen + 1 + plen + 1 + tlen + 1 + bl;
            char* canon = (char*)malloc((size_t)canonLen + 1);
            if (!canon) { if (reason && rcap > 0) HClip(reason, rcap, "oom"); break; }
            {
                char* w = canon;
                memcpy(w, method ? method : "", (size_t)mlen); w += mlen;
                *w++ = '\n';
                memcpy(w, path_query ? path_query : "", (size_t)plen); w += plen;
                *w++ = '\n';
                memcpy(w, tsb, (size_t)tlen); w += tlen;
                *w++ = '\n';
                if (bl > 0 && body) memcpy(w, body, (size_t)bl);
                w += bl;
                *w = 0;
            }
            {
                char calc[65];
                int ok = HarnessHmacHex(key, canon, calc) && CtEqHex(calc, sigb, 64);
                free(canon);
                SecureZeroMemory(key, sizeof(key));
                if (!ok) { if (reason && rcap > 0) HClip(reason, rcap, "signature_mismatch"); return 0; }
                return 1;
            }
        }
    } while (0);
    SecureZeroMemory(key, sizeof(key));
    return 0;
}

char* HarnessHmacSignJson(const char* method, const char* path_query, const char* timestamp,
                          const char* body, int blen) {
    cJSON* o = cJSON_CreateObject();
    char key[512];
    int kr;
    char tsb[64] = "";
    if (!o) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    kr = HLoadHmacKey(key, (int)sizeof(key));
    if (kr < 0) {
        cJSON_AddBoolToObject(o, "ok", 0);
        cJSON_AddBoolToObject(o, "enabled", 1);
        cJSON_AddStringToObject(o, "code", "E_HMAC_INVALID");
        cJSON_AddStringToObject(o, "message", "HMAC 已启用但密钥缺失或损坏");
        goto done;
    }
    if (kr == 0) {
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddBoolToObject(o, "enabled", 0);
        goto done;
    }
    /* 时间戳：外部传入合法纯数字则沿用，否则使用当前 UTC 秒 */
    {
        int digits = 1;
        const char* p = timestamp ? timestamp : "";
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) digits = 0;
        for (const char* q = p; *q; q++) {
            if (*q < '0' || *q > '9') { digits = 0; break; }
        }
        if (digits && strlen(p) <= 18) _snprintf(tsb, sizeof(tsb), "%s", p);
        else _snprintf(tsb, sizeof(tsb), "%lld", (long long)time(NULL));
        tsb[sizeof(tsb) - 1] = 0;
    }
    {
        int mlen = method ? (int)strlen(method) : 0;
        int plen = path_query ? (int)strlen(path_query) : 0;
        int tlen = (int)strlen(tsb);
        int bl = (body && blen > 0) ? blen : 0;
        int canonLen = mlen + 1 + plen + 1 + tlen + 1 + bl;
        char* canon = (char*)malloc((size_t)canonLen + 1);
        char sig[65] = "";
        if (!canon) {
            cJSON_AddBoolToObject(o, "ok", 0);
            cJSON_AddBoolToObject(o, "enabled", 1);
            cJSON_AddStringToObject(o, "code", "E_OOM");
            cJSON_AddStringToObject(o, "message", "内存不足");
            goto done;
        }
        {
            char* w = canon;
            memcpy(w, method ? method : "", (size_t)mlen); w += mlen;
            *w++ = '\n';
            memcpy(w, path_query ? path_query : "", (size_t)plen); w += plen;
            *w++ = '\n';
            memcpy(w, tsb, (size_t)tlen); w += tlen;
            *w++ = '\n';
            if (bl > 0 && body) memcpy(w, body, (size_t)bl);
            w += bl;
            *w = 0;
        }
        if (!HarnessHmacHex(key, canon, sig)) {
            free(canon);
            cJSON_AddBoolToObject(o, "ok", 0);
            cJSON_AddBoolToObject(o, "enabled", 1);
            cJSON_AddStringToObject(o, "code", "E_HMAC_SIGN");
            cJSON_AddStringToObject(o, "message", "HMAC 签名计算失败");
            goto done;
        }
        free(canon);
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddBoolToObject(o, "enabled", 1);
        cJSON_AddStringToObject(o, "timestamp", tsb);
        cJSON_AddStringToObject(o, "signature", sig);
        cJSON_AddStringToObject(o, "algorithm", "HMAC-SHA256");
    }
done:
    if (kr == 1) SecureZeroMemory(key, sizeof(key));
    {
        char* s = HPrint(o);
        cJSON_Delete(o);
        return s;
    }
}

char* HarnessHmacStatusJson(void) {
    cJSON* o = cJSON_CreateObject();
    char key[512];
    int kr;
    if (!o) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    kr = HLoadHmacKey(key, (int)sizeof(key));
    if (kr == 1) SecureZeroMemory(key, sizeof(key));
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddBoolToObject(o, "enabled", kr == 1 ? 1 : 0);
    cJSON_AddBoolToObject(o, "key_set", kr == 1 ? 1 : 0);
    cJSON_AddBoolToObject(o, "config_invalid", kr < 0 ? 1 : 0);
    cJSON_AddStringToObject(o, "algorithm", "HMAC-SHA256");
    cJSON_AddNumberToObject(o, "window_seconds", 300);
    cJSON_AddStringToObject(o, "canonical", "METHOD\\nPATH_AND_QUERY\\nTIMESTAMP_HEADER\\nBODY");
    {
        cJSON* h = cJSON_CreateArray();
        cJSON_AddItemToArray(h, cJSON_CreateString("X-Xz-Timestamp"));
        cJSON_AddItemToArray(h, cJSON_CreateString("X-Xz-Signature"));
        cJSON_AddItemToObject(o, "headers", h);
    }
    {
        char* s = HPrint(o);
        cJSON_Delete(o);
        return s;
    }
}

char* HarnessHmacManageJson(cJSON* req, int* http_status) {
    const char* action = HStr(req, "action");
    if (http_status) *http_status = 200;
    if (!req || !cJSON_IsObject(req)) return HFail(http_status, 400, "请求体必须为 JSON 对象");
    if (!action[0]) action = "status";
    if (_stricmp(action, "status") == 0 || _stricmp(action, "get") == 0)
        return HarnessHmacStatusJson();
    if (_stricmp(action, "disable") == 0 || _stricmp(action, "off") == 0) {
        int ok1 = HSetSetting("hmac_enabled", "0");
        int ok2 = HSetSetting("hmac_key_enc", "");
        if (!ok1 || !ok2) return HFail(http_status, 500, "关闭 HMAC 失败");
        Audit("system", "HMAC_DISABLED", "app_settings", "hmac_enabled", "");
        {
            cJSON* o = cJSON_CreateObject();
            char* s;
            cJSON_AddBoolToObject(o, "ok", 1);
            cJSON_AddBoolToObject(o, "enabled", 0);
            cJSON_AddStringToObject(o, "message", "HMAC 签名校验已关闭");
            s = HPrint(o);
            cJSON_Delete(o);
            return s;
        }
    }
    if (_stricmp(action, "enable") == 0 || _stricmp(action, "on") == 0 ||
        _stricmp(action, "rotate") == 0) {
        char secret[256] = "";
        int generated = 0;
        const char* custom = HStr(req, "key");
        if (custom[0]) {
            size_t n = strlen(custom);
            if (n < 16 || n > 250) return HFail(http_status, 400, "key 长度需在 16-250 字符之间");
            HClip(secret, (int)sizeof(secret), custom);
        } else {
            RandomHex(32, secret, (int)sizeof(secret)); /* 64 hex 字符 */
            generated = 1;
        }
        {
            char* enc = ProtectHex(secret);
            if (!enc) { SecureZeroMemory(secret, sizeof(secret)); return HFail(http_status, 500, "密钥加密失败"); }
            if (!HSetSetting("hmac_key_enc", enc) || !HSetSetting("hmac_enabled", "1")) {
                SecureZeroMemory(enc, strlen(enc));
                free(enc);
                SecureZeroMemory(secret, sizeof(secret));
                return HFail(http_status, 500, "启用 HMAC 失败");
            }
            SecureZeroMemory(enc, strlen(enc));
            free(enc);
        }
        Audit("system", generated ? "HMAC_ENABLED_GENERATED" : "HMAC_ENABLED", "app_settings", "hmac_enabled", "");
        {
            cJSON* o = cJSON_CreateObject();
            char* s;
            cJSON_AddBoolToObject(o, "ok", 1);
            cJSON_AddBoolToObject(o, "enabled", 1);
            cJSON_AddBoolToObject(o, "generated", generated);
            cJSON_AddStringToObject(o, "algorithm", "HMAC-SHA256");
            cJSON_AddNumberToObject(o, "window_seconds", 300);
            cJSON_AddStringToObject(o, "key", generated ? secret : "");
            cJSON_AddStringToObject(o, "message", generated ? "已生成随机密钥并启用（密钥仅本次返回，请妥善保存）"
                                                           : "已启用 HMAC 签名校验");
            s = HPrint(o);
            cJSON_Delete(o);
            SecureZeroMemory(secret, sizeof(secret));
            return s;
        }
    }
    return HFail(http_status, 400, "未知 action（支持 enable/disable/rotate/status）");
}

/* ======================= F② 令牌轮换 ======================= */

char* HarnessRotateSyncTokenJson(void) {
    char tok[65], at[32];
    RandomHex(16, tok, (int)sizeof(tok));
    NowStr(at, (int)sizeof(at));
    if (!HSetSetting("sync_token", tok)) {
        SecureZeroMemory(tok, sizeof(tok));
        return _strdup("{\"ok\":false,\"message\":\"令牌轮换失败\"}");
    }
    Audit("system", "SYNC_TOKEN_ROTATED", "app_settings", "sync_token", "old token revoked");
    {
        cJSON* o = cJSON_CreateObject();
        char* s;
        if (!o) { SecureZeroMemory(tok, sizeof(tok)); return _strdup("{\"ok\":false,\"message\":\"内存不足\"}"); }
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "token", tok);
        cJSON_AddStringToObject(o, "rotated_at", at);
        cJSON_AddStringToObject(o, "message", "同步令牌已轮换，旧令牌立即失效（新令牌仅返回一次）");
        s = HPrint(o);
        cJSON_Delete(o);
        SecureZeroMemory(tok, sizeof(tok));
        return s;
    }
}

/* ======================= F③ 失败限流 ======================= */

#define HFL_SLOTS   64
#define HFL_KEYMAX  96
#define HFL_MAX     5
#define HFL_WINDOW  60000ULL

typedef struct {
    char key[HFL_KEYMAX];
    ULONGLONG win_start;
    int fails;
    ULONGLONG blocked_until;
    int used;
} HflSlot;

static CRITICAL_SECTION g_hfl_cs;
static INIT_ONCE g_hfl_once = INIT_ONCE_STATIC_INIT;
static HflSlot g_hfl[HFL_SLOTS];

static BOOL CALLBACK InitHflCs(PINIT_ONCE o, PVOID p, PVOID* c) {
    (void)o; (void)p; (void)c;
    InitializeCriticalSection(&g_hfl_cs);
    return TRUE;
}

static HflSlot* HflFind(const char* key, int create) {
    ULONGLONG now = GetTickCount64();
    int freeIdx = -1, oldest = 0;
    for (int i = 0; i < HFL_SLOTS; i++) {
        if (g_hfl[i].used && strcmp(g_hfl[i].key, key) == 0) return &g_hfl[i];
        if (!g_hfl[i].used && freeIdx < 0) freeIdx = i;
        if (g_hfl[i].used && g_hfl[i].win_start < g_hfl[oldest].win_start) oldest = i;
    }
    if (!create) return NULL;
    {
        int idx = freeIdx >= 0 ? freeIdx : oldest;
        HflSlot* s = &g_hfl[idx];
        memset(s, 0, sizeof(*s));
        _snprintf(s->key, sizeof(s->key), "%s", key);
        s->used = 1;
        s->win_start = now;
        return s;
    }
}

int HarnessFailLimitCheck(const char* key) {
    ULONGLONG now = GetTickCount64();
    int allow = 1;
    const char* k = (key && key[0]) ? key : "anon";
    InitOnceExecuteOnce(&g_hfl_once, InitHflCs, NULL, NULL);
    EnterCriticalSection(&g_hfl_cs);
    {
        HflSlot* s = HflFind(k, 0);
        if (s && s->blocked_until > now) allow = 0;
    }
    LeaveCriticalSection(&g_hfl_cs);
    return allow;
}

/* 封禁剩余秒数（向上取整，至少 1 秒）；未封禁返回 0，供 429 响应 Retry-After 使用 */
int HarnessFailLimitRetryAfter(const char* key) {
    ULONGLONG now = GetTickCount64();
    int secs = 0;
    const char* k = (key && key[0]) ? key : "anon";
    InitOnceExecuteOnce(&g_hfl_once, InitHflCs, NULL, NULL);
    EnterCriticalSection(&g_hfl_cs);
    {
        HflSlot* s = HflFind(k, 0);
        if (s && s->blocked_until > now) {
            ULONGLONG rem = s->blocked_until - now;
            secs = (int)((rem + 999ULL) / 1000ULL);
            if (secs < 1) secs = 1;
        }
    }
    LeaveCriticalSection(&g_hfl_cs);
    return secs;
}

void HarnessFailLimitRecordFailure(const char* key) {
    ULONGLONG now = GetTickCount64();
    const char* k = (key && key[0]) ? key : "anon";
    InitOnceExecuteOnce(&g_hfl_once, InitHflCs, NULL, NULL);
    EnterCriticalSection(&g_hfl_cs);
    {
        HflSlot* s = HflFind(k, 1);
        if (s) {
            if (now - s->win_start >= HFL_WINDOW) {
                s->win_start = now;
                s->fails = 0;
                s->blocked_until = 0;
            }
            s->fails++;
            if (s->fails >= HFL_MAX) {
                s->blocked_until = s->win_start + HFL_WINDOW;
                if (s->blocked_until <= now) s->blocked_until = now + HFL_WINDOW;
            }
        }
    }
    LeaveCriticalSection(&g_hfl_cs);
}

void HarnessFailLimitReset(const char* key) {
    const char* k = (key && key[0]) ? key : "anon";
    InitOnceExecuteOnce(&g_hfl_once, InitHflCs, NULL, NULL);
    EnterCriticalSection(&g_hfl_cs);
    {
        HflSlot* s = HflFind(k, 0);
        if (s) {
            s->fails = 0;
            s->blocked_until = 0;
            s->used = 0;
            s->key[0] = 0;
        }
    }
    LeaveCriticalSection(&g_hfl_cs);
}
