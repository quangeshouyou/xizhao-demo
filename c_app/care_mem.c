#define _CRT_SECURE_NO_WARNINGS
/* care_mem.c - 案件长期记忆库实现（详见 care_mem.h） */
#include "care_mem.h"
#include "db.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

/* ---- 基础辅助 ------------------------------------------------------------ */

static void CmClip(char* d, int cap, const char* s) {
    int n;
    if (!d || cap <= 0) return;
    if (!s) { d[0] = 0; return; }
    n = (int)strlen(s);
    if (n > cap - 1) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
    }
    memcpy(d, s, (size_t)n);
    d[n] = 0;
}

static const char* CmStr(cJSON* o, const char* k) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    return (v && cJSON_IsString(v) && v->valuestring) ? v->valuestring : "";
}

static double CmNum(cJSON* o, const char* k, double def) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (!v) return def;
    if (cJSON_IsNumber(v)) return v->valuedouble;
    if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) return atof(v->valuestring);
    return def;
}

static int CmBool(cJSON* o, const char* k, int def) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (!v) return def;
    if (cJSON_IsBool(v)) return cJSON_IsTrue(v) ? 1 : 0;
    if (cJSON_IsNumber(v)) return v->valuedouble != 0 ? 1 : 0;
    if (cJSON_IsString(v) && v->valuestring) {
        return (!strcmp(v->valuestring, "1") || _stricmp(v->valuestring, "true") == 0 ||
                _stricmp(v->valuestring, "yes") == 0) ? 1 : 0;
    }
    return def;
}

static const char* CmTxt(sqlite3_stmt* st, int i) {
    const unsigned char* t = S.column_text(st, i);
    return t ? (const char*)t : "";
}

static char* CmPrint(cJSON* o) {
    char* s = cJSON_PrintUnformatted(o);
    return s ? s : _strdup("{\"ok\":false,\"message\":\"序列化失败\"}");
}

static char* CmErr(const char* code, const char* msg, int status, int* http_status) {
    cJSON* o = cJSON_CreateObject();
    char* s;
    if (http_status) *http_status = status;
    if (!o) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    cJSON_AddBoolToObject(o, "ok", 0);
    if (code && code[0]) cJSON_AddStringToObject(o, "code", code);
    cJSON_AddStringToObject(o, "message", msg ? msg : "请求失败");
    s = CmPrint(o);
    cJSON_Delete(o);
    return s;
}

/* 解析案件：id 优先，其次 case_no；成功返回 malloc 的案件 id */
static char* CmResolveCase(const char* val) {
    char* r;
    if (!val || !val[0]) return NULL;
    r = DbScalar("SELECT id FROM cases WHERE id=? LIMIT 1", (const char*[]){ val }, 1);
    if (r && r[0]) return r;
    free(r);
    r = DbScalar("SELECT id FROM cases WHERE case_no=? ORDER BY created_at DESC LIMIT 1",
                 (const char*[]){ val }, 1);
    if (r && r[0]) return r;
    free(r);
    return NULL;
}

static int CmKindOk(const char* k) {
    size_t n, i;
    if (!k || !k[0]) return 0;
    n = strlen(k);
    if (n > 32) return 0;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)k[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return 0;
    }
    return 1;
}

static int CmSourceOk(const char* s) {
    return s && (!strcmp(s, "manual") || !strcmp(s, "meeting") ||
                 !strcmp(s, "reflect") || !strcmp(s, "wenjian") || !strcmp(s, "agent"));
}

/* ---- 建表 + FTS5 探测 ---------------------------------------------------- */

static sqlite3* g_cm_ddl_for = NULL;
static int g_cm_fts = -1; /* -1 未探测 / 0 不支持 / 1 支持 */

static int CmFtsProbeLocked(void) {
    int ok = 0;
    if (g_cm_fts >= 0) return g_cm_fts;
    if (g_db) {
        /* 尝试创建 FTS5 外部内容虚表；当前 amalgamation 未开 SQLITE_ENABLE_FTS5 时此语句失败 */
        if (S.exec(g_db,
                   "CREATE VIRTUAL TABLE IF NOT EXISTS case_memory_fts USING fts5("
                   "title,content,tags,content='case_memory',content_rowid='rowid',tokenize='unicode61')",
                   NULL, NULL, NULL) == SQLITE_OK) {
            S.exec(g_db,
                   "CREATE TRIGGER IF NOT EXISTS trg_case_memory_ai AFTER INSERT ON case_memory BEGIN "
                   "INSERT INTO case_memory_fts(rowid,title,content,tags) VALUES(new.rowid,new.title,new.content,new.tags); END",
                   NULL, NULL, NULL);
            S.exec(g_db,
                   "CREATE TRIGGER IF NOT EXISTS trg_case_memory_ad AFTER DELETE ON case_memory BEGIN "
                   "INSERT INTO case_memory_fts(case_memory_fts,rowid,title,content,tags) VALUES('delete',old.rowid,old.title,old.content,old.tags); END",
                   NULL, NULL, NULL);
            S.exec(g_db,
                   "CREATE TRIGGER IF NOT EXISTS trg_case_memory_au AFTER UPDATE ON case_memory BEGIN "
                   "INSERT INTO case_memory_fts(case_memory_fts,rowid,title,content,tags) VALUES('delete',old.rowid,old.title,old.content,old.tags); "
                   "INSERT INTO case_memory_fts(rowid,title,content,tags) VALUES(new.rowid,new.title,new.content,new.tags); END",
                   NULL, NULL, NULL);
            S.exec(g_db, "INSERT INTO case_memory_fts(case_memory_fts) VALUES('rebuild')", NULL, NULL, NULL);
            ok = 1;
        }
    }
    g_cm_fts = ok;
    return ok;
}

int CareMemFtsAvailable(void) {
    int v;
    DbLock();
    if (g_db) {
        CareMemEnsureTables();
        v = CmFtsProbeLocked();
    } else v = 0;
    DbUnlock();
    return v;
}

void CareMemEnsureTables(void) {
    if (!g_db) return;
    if (g_cm_ddl_for == g_db) return;
    DbLock();
    DbRun("CREATE TABLE IF NOT EXISTS case_memory("
          "id TEXT PRIMARY KEY, case_id TEXT NOT NULL, kind TEXT DEFAULT 'fact', "
          "title TEXT DEFAULT '', content TEXT DEFAULT '', source TEXT DEFAULT 'manual', "
          "ref_id TEXT DEFAULT '', importance REAL DEFAULT 0.5, tags TEXT DEFAULT '', "
          "created_at TEXT DEFAULT '', updated_at TEXT DEFAULT '', access_count INTEGER DEFAULT 0, "
          "meta_json TEXT DEFAULT '{}')", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_case_memory_case ON case_memory(case_id)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_case_memory_kind ON case_memory(case_id, kind)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_case_memory_src ON case_memory(case_id, source, ref_id)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_case_memory_imp ON case_memory(case_id, importance)", NULL, 0);
    /* 探测 FTS5（结果缓存到 g_cm_fts） */
    CmFtsProbeLocked();
    g_cm_ddl_for = g_db;
    DbUnlock();
}

/* ---- 行 -> JSON ---------------------------------------------------------- */

static void CmRowToJson(sqlite3_stmt* st, cJSON* o, int with_score, double score) {
    const char* mj;
    cJSON_AddStringToObject(o, "id", CmTxt(st, 0));
    cJSON_AddStringToObject(o, "case_id", CmTxt(st, 1));
    cJSON_AddStringToObject(o, "kind", CmTxt(st, 2));
    cJSON_AddStringToObject(o, "title", CmTxt(st, 3));
    cJSON_AddStringToObject(o, "content", CmTxt(st, 4));
    cJSON_AddStringToObject(o, "source", CmTxt(st, 5));
    cJSON_AddStringToObject(o, "ref_id", CmTxt(st, 6));
    cJSON_AddNumberToObject(o, "importance", atof(CmTxt(st, 7)));
    cJSON_AddStringToObject(o, "tags", CmTxt(st, 8));
    cJSON_AddStringToObject(o, "created_at", CmTxt(st, 9));
    cJSON_AddStringToObject(o, "updated_at", CmTxt(st, 10));
    cJSON_AddNumberToObject(o, "access_count", S.column_int(st, 11));
    mj = CmTxt(st, 12);
    {
        cJSON* p = (mj && mj[0]) ? cJSON_Parse(mj) : NULL;
        if (p) cJSON_AddItemToObject(o, "meta", p);
        else cJSON_AddItemToObject(o, "meta", cJSON_CreateObject());
    }
    if (with_score) cJSON_AddNumberToObject(o, "score", score);
}

#define CM_SELECT_COLS \
    "id,case_id,COALESCE(kind,''),COALESCE(title,''),COALESCE(content,''),COALESCE(source,'')," \
    "COALESCE(ref_id,''),COALESCE(CAST(importance AS TEXT),'0.5'),COALESCE(tags,'')," \
    "COALESCE(created_at,''),COALESCE(updated_at,''),COALESCE(access_count,0),COALESCE(meta_json,'{}')"

/* LIKE 通配符转义（ESCAPE '\'） */
static void CmLikeEsc(char* out, int cap, const char* s) {
    int j = 0;
    if (!out || cap <= 0) return;
    out[0] = 0;
    for (const char* p = s ? s : ""; *p && j < cap - 2; p++) {
        if (*p == '%' || *p == '_' || *p == '\\') out[j++] = '\\';
        out[j++] = *p;
    }
    out[j] = 0;
}

/* 拆分检索词（空格分隔，最多 4 个，每词最长 64 字节） */
static int CmSplitTerms(const char* q, char terms[4][128]) {
    int n = 0;
    const char* p = q ? q : "";
    while (*p && n < 4) {
        char tmp[128];
        int j = 0;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (!*p) break;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
            if (j < (int)sizeof(tmp) - 2) tmp[j++] = *p;
            p++;
        }
        tmp[j] = 0;
        if (tmp[0]) CmClip(terms[n++], 128, tmp);
    }
    return n;
}

/* ---- GET /agent/memory --------------------------------------------------- */

char* CareMemListJson(const char* case_in, const char* q, const char* kind, int limit, int* http_status) {
    cJSON* root = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    char cid[160] = "";
    char kfilter[48] = "";
    int fts = 0;
    char* out = NULL;
    if (http_status) *http_status = 200;
    if (!root || !arr) { if (root) cJSON_Delete(root); if (arr) cJSON_Delete(arr); return CmErr("E_INTERNAL", "内存不足", 500, http_status); }
    if (limit <= 0) limit = 50;
    if (limit > 500) limit = 500;
    if (kind && kind[0]) CmClip(kfilter, (int)sizeof(kfilter), kind);

    DbLock();
    if (!g_db) { DbUnlock(); cJSON_Delete(root); cJSON_Delete(arr); return CmErr("E_INTERNAL", "数据库未就绪", 500, http_status); }
    CareMemEnsureTables();
    if (case_in && case_in[0]) {
        char* rc = CmResolveCase(case_in);
        if (!rc || !rc[0]) {
            free(rc);
            DbUnlock();
            cJSON_Delete(root); cJSON_Delete(arr);
            return CmErr("E_CASE_NOT_FOUND", "案件不存在", 404, http_status);
        }
        CmClip(cid, (int)sizeof(cid), rc);
        free(rc);
        (void)0;
    }

    /* 检索分支 */
        char terms[4][128];
        int nt = (q && q[0]) ? CmSplitTerms(q, terms) : 0;
        if (nt > 0) {
        if (CmFtsProbeLocked()) {
            /* FTS5 检索：多词 quoted + 隐式 AND */
            char match[1100];
            int ml = 0, trunc = 0;
            sqlite3_stmt* st = NULL;
            char sql[1400];
            match[0] = 0;
            for (int i = 0; i < nt; i++) {
                char qt[256];
                int j = 0;
                int rem, w;
                qt[j++] = '"';
                for (const char* p = terms[i]; *p && j < (int)sizeof(qt) - 4; p++) {
                    if (*p == '"') { qt[j++] = '"'; qt[j++] = '"'; }
                    else qt[j++] = *p;
                }
                qt[j++] = '"';
                qt[j] = 0;
                if (i > 0 && ml < (int)sizeof(match) - 1) match[ml++] = ' ';
                rem = (int)sizeof(match) - ml;
                w = _snprintf(match + ml, (size_t)rem, "%s", qt);
                if (w < 0 || w >= rem) { trunc = 1; break; }
                ml += w;
            }
            _snprintf(sql, sizeof(sql),
                      "SELECT cm.id,cm.case_id,COALESCE(cm.kind,''),COALESCE(cm.title,''),COALESCE(cm.content,''),"
                      "COALESCE(cm.source,''),COALESCE(cm.ref_id,''),COALESCE(CAST(cm.importance AS TEXT),'0.5'),"
                      "COALESCE(cm.tags,''),COALESCE(cm.created_at,''),COALESCE(cm.updated_at,''),"
                      "COALESCE(cm.access_count,0),COALESCE(cm.meta_json,'{}'),(0.0 - bm25(case_memory_fts)) "
                      "FROM case_memory cm JOIN case_memory_fts ON case_memory_fts.rowid=cm.rowid "
                      "WHERE case_memory_fts MATCH ? AND (?='' OR cm.case_id=?) AND (?='' OR cm.kind=?) "
                      "ORDER BY bm25(case_memory_fts), cm.importance DESC, cm.updated_at DESC LIMIT ?");
            sql[sizeof(sql) - 1] = 0;
            if (!trunc && S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
                int before = cJSON_GetArraySize(arr);
                int rc = SQLITE_DONE;
                S.bind_text(st, 1, match, -1, SQLITE_TRANSIENT);
                S.bind_text(st, 2, cid[0] ? cid : "", -1, SQLITE_TRANSIENT);
                S.bind_text(st, 3, cid[0] ? cid : "", -1, SQLITE_TRANSIENT);
                S.bind_text(st, 4, kfilter, -1, SQLITE_TRANSIENT);
                S.bind_text(st, 5, kfilter, -1, SQLITE_TRANSIENT);
                S.bind_int64(st, 6, limit);
                while ((rc = S.step(st)) == SQLITE_ROW) {
                    cJSON* o = cJSON_CreateObject();
                    if (!o) continue;
                    CmRowToJson(st, o, 1, atof(CmTxt(st, 13)));
                    cJSON_AddItemToArray(arr, o);
                }
                S.finalize(st);
                if (rc == SQLITE_DONE) {
                    fts = 1;
                } else {
                    /* FTS 查询执行出错（如 MATCH 语法问题）：清掉已追加行并回退 LIKE，避免静默返回空结果 */
                    while (cJSON_GetArraySize(arr) > before)
                        cJSON_DeleteItemFromArray(arr, cJSON_GetArraySize(arr) - 1);
                }
            }
        }
        if (!fts) {
            /* LIKE 相关度排序：title/tags/content 命中权重 + importance + 访问热度 */
            sqlite3_stmt* st = NULL;
            char sql[2000];
            char esc[4][260];
            char patt[4][300];
            const char* ps[24];
            int np = 0;
            int sl = 0;
            for (int i = 0; i < nt; i++) {
                CmLikeEsc(esc[i], (int)sizeof(esc[i]), terms[i]);
                _snprintf(patt[i], sizeof(patt[i]), "%%%s%%", esc[i]);
                patt[i][sizeof(patt[i]) - 1] = 0;
            }
            sl = _snprintf(sql, sizeof(sql),
                           "SELECT %s, ("
                           "CASE WHEN title LIKE ? ESCAPE '\\' THEN 40 ELSE 0 END + "
                           "CASE WHEN tags LIKE ? ESCAPE '\\' THEN 15 ELSE 0 END + "
                           "CASE WHEN content LIKE ? ESCAPE '\\' THEN 10 ELSE 0 END + "
                           "COALESCE(importance,0.5)*20 + MIN(COALESCE(access_count,0),20)*0.5"
                           ") AS sc FROM case_memory WHERE 1=1", CM_SELECT_COLS);
            if (sl < 0) sl = (int)strlen(sql);
            ps[np++] = patt[0];
            ps[np++] = patt[0];
            ps[np++] = patt[0];
            strncat(sql, " AND (?='' OR case_id=?)", sizeof(sql) - strlen(sql) - 1);
            ps[np++] = cid;
            ps[np++] = cid;
            strncat(sql, " AND (?='' OR kind=?)", sizeof(sql) - strlen(sql) - 1);
            ps[np++] = kfilter;
            ps[np++] = kfilter;
            for (int i = 0; i < nt; i++) {
                strncat(sql, " AND (title LIKE ? ESCAPE '\\' OR content LIKE ? ESCAPE '\\' OR tags LIKE ? ESCAPE '\\')",
                        sizeof(sql) - strlen(sql) - 1);
                ps[np++] = patt[i];
                ps[np++] = patt[i];
                ps[np++] = patt[i];
            }
            strncat(sql, " ORDER BY sc DESC, COALESCE(importance,0.5) DESC, updated_at DESC, rowid DESC LIMIT ?",
                    sizeof(sql) - strlen(sql) - 1);
            sql[sizeof(sql) - 1] = 0;
            if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
                for (int i = 0; i < np; i++) S.bind_text(st, i + 1, ps[i], -1, SQLITE_TRANSIENT);
                S.bind_int64(st, np + 1, limit);
                while (S.step(st) == SQLITE_ROW) {
                    cJSON* o = cJSON_CreateObject();
                    if (!o) continue;
                    CmRowToJson(st, o, 1, atof(CmTxt(st, 13)));
                    cJSON_AddItemToArray(arr, o);
                }
                S.finalize(st);
            }
        }
        } else {
        /* 无关键词：按重要度 / 更新时间列表 */
        sqlite3_stmt* st = NULL;
        char sql[1200];
        _snprintf(sql, sizeof(sql),
                  "SELECT %s FROM case_memory WHERE (?='' OR case_id=?) AND (?='' OR kind=?) "
                  "ORDER BY COALESCE(importance,0.5) DESC, updated_at DESC, COALESCE(access_count,0) DESC, rowid DESC LIMIT ?",
                  CM_SELECT_COLS);
        sql[sizeof(sql) - 1] = 0;
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, cid, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 3, kfilter, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 4, kfilter, -1, SQLITE_TRANSIENT);
            S.bind_int64(st, 5, limit);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                if (!o) continue;
                CmRowToJson(st, o, 0, 0);
                cJSON_AddItemToArray(arr, o);
            }
            S.finalize(st);
        }
    }
    DbUnlock();

    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddStringToObject(root, "case_id", cid);
    cJSON_AddStringToObject(root, "q", q ? q : "");
    cJSON_AddStringToObject(root, "kind", kfilter);
    cJSON_AddStringToObject(root, "search", (q && q[0]) ? (fts ? "fts5" : "like") : "none");
    cJSON_AddBoolToObject(root, "fts5", g_cm_fts == 1 ? 1 : 0);
    cJSON_AddNumberToObject(root, "count", cJSON_GetArraySize(arr));
    cJSON_AddItemToObject(root, "memory", arr);
    out = CmPrint(root);
    cJSON_Delete(root);
    return out;
}

/* ---- 内部写入（去重） ---------------------------------------------------- */

int CareMemSave(const char* case_id, const char* kind, const char* title, const char* content,
                const char* source, const char* ref_id, double importance,
                const char* tags, const char* meta_json, char* out_id, int out_cap) {
    char cid[160] = "";
    char kk[40] = "fact";
    char src[24] = "manual";
    char title_b[300] = "";
    char* content_p = NULL;
    char tags_b[400] = "";
    char ref_b[200] = "";
    char meta_b[2000] = "{}";
    char id[64] = "";
    int ok = 0;
    if (out_id && out_cap > 0) out_id[0] = 0;
    if (!content || !content[0]) return 0;
    if (kind && kind[0]) {
        CmClip(kk, (int)sizeof(kk), kind);
        for (char* p = kk; *p; p++) if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
        if (!CmKindOk(kk)) CmClip(kk, (int)sizeof(kk), "fact");
    }
    if (source && source[0] && CmSourceOk(source)) CmClip(src, (int)sizeof(src), source);
    if (title && title[0]) CmClip(title_b, (int)sizeof(title_b), title);
    else {
        int n = (int)strlen(content);
        if (n > 120) n = 120;
        {
            int k = n;
            while (k > 0 && ((unsigned char)content[k] & 0xC0) == 0x80) k--;
            n = k;
        }
        memcpy(title_b, content, (size_t)n);
        title_b[n] = 0;
    }
    content_p = (char*)malloc(strlen(content) + 1);
    if (!content_p) return 0;
    strcpy(content_p, content);
    if (!(importance >= 0.0)) importance = 0.0;
    if (importance > 1.0) importance = 1.0;
    if (tags && tags[0]) CmClip(tags_b, (int)sizeof(tags_b), tags);
    if (ref_id && ref_id[0]) CmClip(ref_b, (int)sizeof(ref_b), ref_id);
    if (meta_json && meta_json[0]) CmClip(meta_b, (int)sizeof(meta_b), meta_json);

    DbLock();
    if (!g_db) { DbUnlock(); free(content_p); return 0; }
    CareMemEnsureTables();
    {
        char* rc = CmResolveCase(case_id);
        if (rc && rc[0]) CmClip(cid, (int)sizeof(cid), rc);
        free(rc);
    }
    if (!cid[0]) { DbUnlock(); free(content_p); return 0; }
    {
        char at[32];
        char impb[32];
        NowStr(at, (int)sizeof(at));
        _snprintf(impb, sizeof(impb), "%.3f", importance);
        impb[sizeof(impb) - 1] = 0;
        if (ref_b[0]) {
            char* ex = DbScalar("SELECT id FROM case_memory WHERE case_id=? AND source=? AND ref_id=? LIMIT 1",
                                (const char*[]){ cid, src, ref_b }, 3);
            if (ex && ex[0]) {
                CmClip(id, (int)sizeof(id), ex);
                free(ex);
                ok = DbRun("UPDATE case_memory SET kind=?,title=?,content=?,importance=?,tags=?,meta_json=?,updated_at=? WHERE id=?",
                           (const char*[]){ kk, title_b, content_p, impb, tags_b, meta_b, at, id }, 8) ? 1 : 0;
            } else {
                free(ex);
            }
        }
        if (!ok && !id[0]) {
            NewId("mem", id, (int)sizeof(id));
            ok = DbRun("INSERT INTO case_memory(id,case_id,kind,title,content,source,ref_id,importance,tags,"
                       "created_at,updated_at,access_count,meta_json) VALUES(?,?,?,?,?,?,?,?,?,?,?,0,?)",
                       (const char*[]){ id, cid, kk, title_b, content_p, src, ref_b, impb, tags_b, at, at, meta_b }, 12) ? 1 : 0;
        }
    }
    DbUnlock();
    free(content_p);
    if (ok && out_id && out_cap > 0) CmClip(out_id, out_cap, id);
    return ok ? 1 : 0;
}

/* ---- POST /agent/memory -------------------------------------------------- */

static char* CmTagsFromReq(cJSON* req, const char* key, char* out, int cap) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(req, key);
    out[0] = 0;
    if (!v) return out;
    if (cJSON_IsString(v) && v->valuestring) { CmClip(out, cap, v->valuestring); return out; }
    if (cJSON_IsArray(v)) {
        int n = cJSON_GetArraySize(v), used = 0;
        for (int i = 0; i < n && used < cap - 2; i++) {
            cJSON* it = cJSON_GetArrayItem(v, i);
            if (!it || !cJSON_IsString(it) || !it->valuestring) continue;
            if (used > 0) out[used++] = ',';
            _snprintf(out + used, (size_t)(cap - used), "%s", it->valuestring);
            used = (int)strlen(out);
        }
        out[cap - 1] = 0;
    }
    return out;
}

static char* CmMetaFromReq(cJSON* req, const char* cur, char* out, int cap) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(req, "meta");
    if (!v) v = cJSON_GetObjectItemCaseSensitive(req, "meta_json");
    CmClip(out, cap, cur && cur[0] ? cur : "{}");
    if (!v) return out;
    if (cJSON_IsString(v) && v->valuestring) {
        cJSON* p = v->valuestring[0] ? cJSON_Parse(v->valuestring) : NULL;
        if (p) {
            char* s = cJSON_PrintUnformatted(p);
            cJSON_Delete(p);
            if (s) { CmClip(out, cap, s); free(s); }
        }
        return out;
    }
    if (cJSON_IsObject(v) || cJSON_IsArray(v)) {
        char* s = cJSON_PrintUnformatted(v);
        if (s) { CmClip(out, cap, s); free(s); }
    }
    return out;
}

char* CareMemPostJson(cJSON* req, int* http_status) {
    const char* action;
    if (http_status) *http_status = 200;
    if (!req || !cJSON_IsObject(req)) return CmErr("E_BAD_REQUEST", "请求体必须为 JSON 对象", 400, http_status);
    action = CmStr(req, "action");
    if (!action[0]) action = CmStr(req, "op");
    if (!action[0]) action = "save";

    if (_stricmp(action, "list") == 0) {
        const char* cin = CmStr(req, "case_id");
        if (!cin[0]) cin = CmStr(req, "caseId");
        return CareMemListJson(cin, CmStr(req, "q"), CmStr(req, "kind"), (int)CmNum(req, "limit", 50), http_status);
    }

    if (_stricmp(action, "delete") == 0 || _stricmp(action, "remove") == 0) {
        const char* id = CmStr(req, "id");
        int ch = 0;
        if (!id[0]) return CmErr("E_BAD_REQUEST", "缺少记忆 id", 400, http_status);
        DbLock();
        if (!g_db) { DbUnlock(); return CmErr("E_INTERNAL", "数据库未就绪", 500, http_status); }
        CareMemEnsureTables();
        {
            char* cidr = DbScalar("SELECT COALESCE(case_id,'') FROM case_memory WHERE id=? LIMIT 1",
                                  (const char*[]){ id }, 1);
            if (!cidr || !cidr[0]) { free(cidr); DbUnlock(); return CmErr("E_NOT_FOUND", "记忆不存在", 404, http_status); }
            free(cidr);
        }
        if (!DbRunEx("DELETE FROM case_memory WHERE id=?", (const char*[]){ id }, 1, &ch)) {
            DbUnlock();
            return CmErr("E_INTERNAL", "删除记忆失败", 500, http_status);
        }
        DbUnlock();
        Audit("api", "MEMORY_DELETE", "case_memory", id, "");
        {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddBoolToObject(o, "ok", 1);
            cJSON_AddStringToObject(o, "action", "delete");
            cJSON_AddStringToObject(o, "id", id);
            cJSON_AddNumberToObject(o, "deleted", ch);
            return CmPrint(o);
        }
    }

    if (_stricmp(action, "update") == 0) {
        const char* id = CmStr(req, "id");
        if (!id[0]) return CmErr("E_BAD_REQUEST", "缺少记忆 id", 400, http_status);
        DbLock();
        if (!g_db) { DbUnlock(); return CmErr("E_INTERNAL", "数据库未就绪", 500, http_status); }
        CareMemEnsureTables();
        {
            char cur_kind[40] = "", cur_title[300] = "", cur_tags[400] = "", cur_meta[2000] = "{}";
            char cur_src[24] = "", cur_ref[200] = "", cur_cid[160] = "";
            char* cur_content = NULL;
            double cur_imp = 0.5;
            int found = 0;
            sqlite3_stmt* st = NULL;
            if (S.prepare_v2(g_db,
                    "SELECT COALESCE(kind,''),COALESCE(title,''),COALESCE(content,''),COALESCE(tags,''),"
                    "COALESCE(meta_json,'{}'),COALESCE(CAST(importance AS TEXT),'0.5'),COALESCE(source,''),"
                    "COALESCE(ref_id,''),COALESCE(case_id,'') FROM case_memory WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
                if (S.step(st) == SQLITE_ROW) {
                    CmClip(cur_kind, (int)sizeof(cur_kind), CmTxt(st, 0));
                    CmClip(cur_title, (int)sizeof(cur_title), CmTxt(st, 1));
                    /* 正文不截断读取，避免仅修改标题等字段时把长正文（如复核稿）截短丢失 */
                    cur_content = _strdup(CmTxt(st, 2));
                    CmClip(cur_tags, (int)sizeof(cur_tags), CmTxt(st, 3));
                    CmClip(cur_meta, (int)sizeof(cur_meta), CmTxt(st, 4));
                    cur_imp = atof(CmTxt(st, 5));
                    CmClip(cur_src, (int)sizeof(cur_src), CmTxt(st, 6));
                    CmClip(cur_ref, (int)sizeof(cur_ref), CmTxt(st, 7));
                    CmClip(cur_cid, (int)sizeof(cur_cid), CmTxt(st, 8));
                    found = 1;
                }
                S.finalize(st);
            }
            if (!found || !cur_content) {
                free(cur_content);
                DbUnlock();
                return CmErr(found ? "E_INTERNAL" : "E_NOT_FOUND", found ? "内存不足" : "记忆不存在", found ? 500 : 404, http_status);
            }
            {
                char nk[40], nt[300], ng[400], nm[2000], impb[32], at[32];
                const char* nc = NULL;
                double imp = CmNum(req, "importance", cur_imp);
                cJSON* it;
                CmClip(nk, (int)sizeof(nk), CmStr(req, "kind")[0] ? CmStr(req, "kind") : cur_kind);
                for (char* p = nk; *p; p++) if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
                if (!CmKindOk(nk)) { free(cur_content); DbUnlock(); return CmErr("E_BAD_REQUEST", "kind 非法", 400, http_status); }
                it = cJSON_GetObjectItemCaseSensitive(req, "title");
                CmClip(nt, (int)sizeof(nt), (it && cJSON_IsString(it) && it->valuestring) ? it->valuestring : cur_title);
                it = cJSON_GetObjectItemCaseSensitive(req, "content");
                nc = (it && cJSON_IsString(it) && it->valuestring) ? it->valuestring : cur_content;
                if (!nt[0] && !nc[0]) { free(cur_content); DbUnlock(); return CmErr("E_BAD_REQUEST", "title/content 不能同时为空", 400, http_status); }
                CmTagsFromReq(req, "tags", ng, (int)sizeof(ng));
                if (!ng[0]) CmClip(ng, (int)sizeof(ng), cur_tags);
                CmMetaFromReq(req, cur_meta, nm, (int)sizeof(nm));
                if (!(imp >= 0.0)) imp = 0.0;
                if (imp > 1.0) imp = 1.0;
                _snprintf(impb, sizeof(impb), "%.3f", imp);
                impb[sizeof(impb) - 1] = 0;
                NowStr(at, (int)sizeof(at));
                if (!DbRun("UPDATE case_memory SET kind=?,title=?,content=?,importance=?,tags=?,meta_json=?,updated_at=? WHERE id=?",
                           (const char*[]){ nk, nt, nc, impb, ng, nm, at, id }, 8)) {
                    free(cur_content);
                    DbUnlock();
                    return CmErr("E_INTERNAL", "更新记忆失败", 500, http_status);
                }
                Audit("api", "MEMORY_UPDATE", "case_memory", id, cur_cid);
                (void)cur_src; (void)cur_ref;
                {
                    cJSON* o = cJSON_CreateObject();
                    char* s;
                    cJSON_AddBoolToObject(o, "ok", 1);
                    cJSON_AddStringToObject(o, "action", "update");
                    cJSON_AddStringToObject(o, "id", id);
                    cJSON_AddStringToObject(o, "case_id", cur_cid);
                    cJSON_AddStringToObject(o, "kind", nk);
                    cJSON_AddStringToObject(o, "title", nt);
                    cJSON_AddStringToObject(o, "updated_at", at);
                    s = CmPrint(o);
                    cJSON_Delete(o);
                    free(cur_content);
                    DbUnlock();
                    return s;
                }
            }
        }
    }

    if (_stricmp(action, "save") != 0 && _stricmp(action, "create") != 0 && _stricmp(action, "add") != 0)
        return CmErr("E_BAD_REQUEST", "未知 action（支持 save/update/delete/list）", 400, http_status);

    {
        const char* cin = CmStr(req, "case_id");
        const char* kind = CmStr(req, "kind");
        const char* title = CmStr(req, "title");
        const char* content = CmStr(req, "content");
        const char* source = CmStr(req, "source");
        const char* ref_id = CmStr(req, "ref_id");
        double importance = CmNum(req, "importance", 0.5);
        char tags[400];
        char meta_b[2000];
        char kk[40] = "fact";
        char src[24] = "manual";
        char cid[160] = "";
        char id[64] = "", ex_id[64] = "";
        char title_b[300];
        if (!cin[0]) cin = CmStr(req, "caseId");
        if (!cin[0]) return CmErr("E_BAD_REQUEST", "缺少 case_id", 400, http_status);
        if (!content[0] && title[0]) content = title;
        if (!content[0]) return CmErr("E_BAD_REQUEST", "缺少 content", 400, http_status);
        if (kind[0]) {
            CmClip(kk, (int)sizeof(kk), kind);
            for (char* p = kk; *p; p++) if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
            if (!CmKindOk(kk)) return CmErr("E_BAD_REQUEST", "kind 非法（小写字母/数字/下划线，最长 32）", 400, http_status);
        }
        if (source[0]) {
            if (!CmSourceOk(source))
                return CmErr("E_BAD_REQUEST", "source 必须为 manual/meeting/reflect/wenjian/agent", 400, http_status);
            CmClip(src, (int)sizeof(src), source);
        }
        if (!(importance >= 0.0)) importance = 0.0;
        if (importance > 1.0) importance = 1.0;
        CmTagsFromReq(req, "tags", tags, (int)sizeof(tags));
        CmMetaFromReq(req, "{}", meta_b, (int)sizeof(meta_b));

        DbLock();
        if (!g_db) { DbUnlock(); return CmErr("E_INTERNAL", "数据库未就绪", 500, http_status); }
        CareMemEnsureTables();
        {
            char* rc = CmResolveCase(cin);
            if (!rc || !rc[0]) {
                free(rc);
                DbUnlock();
                return CmErr("E_CASE_NOT_FOUND", "案件不存在", 404, http_status);
            }
            CmClip(cid, (int)sizeof(cid), rc);
            free(rc);
        }
        if (title[0]) CmClip(title_b, (int)sizeof(title_b), title);
        else {
            int n = (int)strlen(content);
            if (n > 120) n = 120;
            while (n > 0 && ((unsigned char)content[n] & 0xC0) == 0x80) n--;
            memcpy(title_b, content, (size_t)n);
            title_b[n] = 0;
        }
        {
            char at[32], impb[32];
            const char* ref_b = ref_id ? ref_id : "";
            int updated = 0;
            NowStr(at, (int)sizeof(at));
            _snprintf(impb, sizeof(impb), "%.3f", importance);
            impb[sizeof(impb) - 1] = 0;
            if (ref_b[0]) {
                char* ex = DbScalar("SELECT id FROM case_memory WHERE case_id=? AND source=? AND ref_id=? LIMIT 1",
                                    (const char*[]){ cid, src, ref_b }, 3);
                if (ex && ex[0]) { CmClip(ex_id, (int)sizeof(ex_id), ex); }
                free(ex);
            }
            if (ex_id[0]) {
                if (!DbRun("UPDATE case_memory SET kind=?,title=?,content=?,importance=?,tags=?,meta_json=?,updated_at=? WHERE id=?",
                           (const char*[]){ kk, title_b, content, impb, tags, meta_b, at, ex_id }, 8)) {
                    DbUnlock();
                    return CmErr("E_INTERNAL", "保存记忆失败", 500, http_status);
                }
                CmClip(id, (int)sizeof(id), ex_id);
                updated = 1;
            } else {
                NewId("mem", id, (int)sizeof(id));
                if (!DbRun("INSERT INTO case_memory(id,case_id,kind,title,content,source,ref_id,importance,tags,"
                           "created_at,updated_at,access_count,meta_json) VALUES(?,?,?,?,?,?,?,?,?,?,?,0,?)",
                           (const char*[]){ id, cid, kk, title_b, content, src, ref_b, impb, tags, at, at, meta_b }, 12)) {
                    DbUnlock();
                    return CmErr("E_INTERNAL", "保存记忆失败", 500, http_status);
                }
            }
            Audit("api", updated ? "MEMORY_UPDATE" : "MEMORY_SAVE", "case_memory", id, cid);
            {
                cJSON* o = cJSON_CreateObject();
                cJSON* mem = cJSON_CreateObject();
                char* s;
                cJSON_AddBoolToObject(o, "ok", 1);
                cJSON_AddStringToObject(o, "action", updated ? "update" : "save");
                cJSON_AddBoolToObject(o, "created", updated ? 0 : 1);
                cJSON_AddStringToObject(o, "id", id);
                cJSON_AddStringToObject(o, "case_id", cid);
                cJSON_AddStringToObject(o, "kind", kk);
                cJSON_AddStringToObject(o, "title", title_b);
                cJSON_AddStringToObject(o, "source", src);
                cJSON_AddStringToObject(o, "ref_id", ref_b);
                cJSON_AddNumberToObject(o, "importance", importance);
                cJSON_AddStringToObject(o, "updated_at", at);
                cJSON_AddStringToObject(mem, "id", id);
                cJSON_AddStringToObject(mem, "title", title_b);
                cJSON_AddStringToObject(mem, "content", content);
                cJSON_AddItemToObject(o, "memory", mem);
                s = CmPrint(o);
                cJSON_Delete(o);
                DbUnlock();
                return s;
            }
        }
    }
}

/* ---- 提示注入：案件 top 记忆上下文 --------------------------------------- */

char* CareMemContextForCase(const char* case_id, int max_items, int max_chars) {
    char cid[160] = "";
    char* buf = NULL;
    int cap = max_chars > 0 ? max_chars + 1024 : 3072;
    int used = 0;
    char ids[32][64];
    int nid = 0;
    if (max_chars <= 0) max_chars = 1200;
    if (cap > 32768) cap = 32768;
    if (!case_id || !case_id[0]) return _strdup("");
    buf = (char*)malloc((size_t)cap);
    if (!buf) return _strdup("");
    buf[0] = 0;
    if (max_items <= 0) max_items = 8;
    if (max_items > 32) max_items = 32;

    DbLock();
    if (!g_db) { DbUnlock(); return buf; }
    CareMemEnsureTables();
    {
        char* rc = CmResolveCase(case_id);
        if (rc && rc[0]) CmClip(cid, (int)sizeof(cid), rc);
        free(rc);
    }
    if (!cid[0]) { DbUnlock(); return buf; }
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(kind,''),COALESCE(title,''),COALESCE(content,''),COALESCE(CAST(importance AS TEXT),'0.5'),"
                "COALESCE(tags,'') FROM case_memory WHERE case_id=? "
                "ORDER BY COALESCE(importance,0.5) DESC, updated_at DESC, COALESCE(access_count,0) DESC LIMIT ?",
                -1, &st, NULL) == SQLITE_OK) {
            int rows = 0;
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            S.bind_int64(st, 2, max_items);
            while (S.step(st) == SQLITE_ROW) {
                char line[900];
                char ct[420];
                int need = 0;
                if (rows == 0) {
                    used += _snprintf(buf + used, (size_t)(cap - used),
                                      "【案件长期记忆（自动积累，按重要度；未经核实内容需人工复核）】\n");
                    if (used < 0) used = 0;
                    if (used >= cap - 1) break;
                }
                CmClip(ct, (int)sizeof(ct), CmTxt(st, 3));
                _snprintf(line, sizeof(line), "- [%s] %s（重要度 %s）：%s\n",
                          CmTxt(st, 1), CmTxt(st, 2), CmTxt(st, 4), ct);
                line[sizeof(line) - 1] = 0;
                need = (int)strlen(line);
                if (used + need >= max_chars || used + need >= cap - 1) break;
                memcpy(buf + used, line, (size_t)need);
                used += need;
                buf[used] = 0;
                if (nid < 32) CmClip(ids[nid++], 64, CmTxt(st, 0));
                rows++;
            }
            S.finalize(st);
        }
    }
    /* 命中记忆累加 access_count（真实使用统计） */
    for (int i = 0; i < nid; i++) {
        DbRun("UPDATE case_memory SET access_count=COALESCE(access_count,0)+1 WHERE id=?",
              (const char*[]){ ids[i] }, 1);
    }
    DbUnlock();
    buf[used] = 0;
    return buf;
}
