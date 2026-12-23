/* xz_brain.c - 犀照「自主侦查大脑」核心模块（桌面/鸿蒙双端同源）
 *
 * 设计：
 *  1) 可持续运行的案件自主循环：定时（后台线程按配置间隔/每日简报）与事件（证据/文书/期限/标注/
 *     监控/会议等业务动作写入后脏位触发）双通道；每个案件可启用/暂停/调参。
 *  2) 每次循环：拉取案件全景（复用案件健康度 10 维评估 + 真实业务表统计）→ 计算变更指纹与关键变化 →
 *     生成/更新侦查计划与优先级 → 按安全策略自动执行安全动作（转待办、期限提醒、记忆同步、可选文书草稿、
 *     可选蜂群研判、可选跨案扫描；敏感动作需人工确认）→ 生成今日案件简报 → 写审计/时间线/主动收件箱（去重）。
 *  3) 每次自主决策完整记录输入依据（评估/指标/引用）、计划、动作与结果，可追溯、可确认/驳回、可回滚安全动作。
 *
 * 表：brain_state / brain_plans / brain_decisions / brain_actions / brain_briefs（幂等创建）
 * 动作（case.brain.*）：status / tick / run / plan / brief / briefs / decisions / get / actions /
 *   action.confirm / action.reject / action.rollback / settings / settings.save / pause / resume / export / delete
 */
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h>
#include <math.h>
#include "db.h"
#include "cJSON.h"
#include "xz_innov_util.h"
#include "xz_health.h"
#include "xz_memory.h"
#include "xz_linker.h"
#include "xz_brain.h"

extern char* XzDataAction(const char* name, cJSON* args);

/* ================= 表结构与状态 ================= */

typedef struct BState {
    int enabled, paused;
    char auto_level[16];
    int auto_swarm, auto_doc, auto_link, auto_memory, auto_todos, notify;
    int interval_sec, quiet_minutes, brief_hour;
    char last_fp[65], last_tick_at[32], last_brief_at[32], last_notified_at[32];
    char last_decision_id[64], last_brief_id[64], last_snapshot_json[4096];
} BState;

static void BEnsureTables(void) {
    if (!g_db) return;
    DbRun("CREATE TABLE IF NOT EXISTS brain_state("
          "case_id TEXT PRIMARY KEY, enabled INTEGER DEFAULT 1, paused INTEGER DEFAULT 0, "
          "auto_level TEXT DEFAULT 'safe', auto_swarm INTEGER DEFAULT 0, auto_doc INTEGER DEFAULT 0, "
          "auto_link INTEGER DEFAULT 0, auto_memory INTEGER DEFAULT 1, auto_todos INTEGER DEFAULT 1, "
          "notify INTEGER DEFAULT 1, interval_sec INTEGER DEFAULT 180, quiet_minutes INTEGER DEFAULT 120, "
          "brief_hour INTEGER DEFAULT 8, last_fp TEXT DEFAULT '', last_tick_at TEXT DEFAULT '', "
          "last_brief_at TEXT DEFAULT '', last_notified_at TEXT DEFAULT '', last_decision_id TEXT DEFAULT '', "
          "last_brief_id TEXT DEFAULT '', last_snapshot_json TEXT DEFAULT '{}', "
          "created_at TEXT DEFAULT '', updated_at TEXT DEFAULT '')", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS brain_plans("
          "id TEXT PRIMARY KEY, case_id TEXT, title TEXT DEFAULT '', summary TEXT DEFAULT '', "
          "items_json TEXT DEFAULT '[]', fp TEXT DEFAULT '', status TEXT DEFAULT 'active', "
          "created_at TEXT DEFAULT '', updated_at TEXT DEFAULT '')", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_brain_plans_case ON brain_plans(case_id, created_at)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS brain_decisions("
          "id TEXT PRIMARY KEY, case_id TEXT, trigger TEXT DEFAULT '', fingerprint TEXT DEFAULT '', "
          "health_score REAL DEFAULT 0, health_grade TEXT DEFAULT '', assessment_json TEXT DEFAULT '{}', "
          "input_json TEXT DEFAULT '{}', plan_id TEXT DEFAULT '', plan_json TEXT DEFAULT '[]', "
          "changes_json TEXT DEFAULT '[]', actions_summary_json TEXT DEFAULT '[]', brief_text TEXT DEFAULT '', "
          "status TEXT DEFAULT 'done', skipped_reason TEXT DEFAULT '', pushed INTEGER DEFAULT 0, "
          "elapsed_ms INTEGER DEFAULT 0, model TEXT DEFAULT '', ai_used INTEGER DEFAULT 0, "
          "created_by TEXT DEFAULT '', created_at TEXT DEFAULT '')", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_brain_dec_case ON brain_decisions(case_id, created_at)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS brain_actions("
          "id TEXT PRIMARY KEY, decision_id TEXT DEFAULT '', case_id TEXT, action_type TEXT DEFAULT '', "
          "title TEXT DEFAULT '', detail TEXT DEFAULT '', target_type TEXT DEFAULT '', target_id TEXT DEFAULT '', "
          "status TEXT DEFAULT 'done', reversible INTEGER DEFAULT 0, undo_json TEXT DEFAULT '{}', "
          "result_json TEXT DEFAULT '{}', note TEXT DEFAULT '', created_by TEXT DEFAULT '', "
          "created_at TEXT DEFAULT '', updated_at TEXT DEFAULT '', confirmed_by TEXT DEFAULT '', "
          "confirmed_at TEXT DEFAULT '', reverted_by TEXT DEFAULT '', reverted_at TEXT DEFAULT '')", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_brain_act_case ON brain_actions(case_id, created_at)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_brain_act_dec ON brain_actions(decision_id)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS brain_briefs("
          "id TEXT PRIMARY KEY, case_id TEXT, decision_id TEXT DEFAULT '', title TEXT DEFAULT '', "
          "content_md TEXT DEFAULT '', changes_json TEXT DEFAULT '[]', suggestions_json TEXT DEFAULT '[]', "
          "refs_json TEXT DEFAULT '[]', hash TEXT DEFAULT '', pushed INTEGER DEFAULT 0, "
          "created_at TEXT DEFAULT '')", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_brain_brief_case ON brain_briefs(case_id, created_at)", NULL, 0);
}

static void BLoadState(const char* cid, BState* st, int ensure) {
    cJSON* row = NULL;
    memset(st, 0, sizeof(*st));
    st->enabled = 1; st->paused = 0;
    XuCopy(st->auto_level, sizeof(st->auto_level), "safe");
    st->auto_swarm = 0; st->auto_doc = 0; st->auto_link = 0; st->auto_memory = 1; st->auto_todos = 1; st->notify = 1;
    st->interval_sec = 180; st->quiet_minutes = 120; st->brief_hour = 8;
    XuCopy(st->last_snapshot_json, sizeof(st->last_snapshot_json), "{}");
    if (ensure) {
        char at[32];
        NowStr(at, sizeof(at));
        DbRun("INSERT OR IGNORE INTO brain_state(case_id,created_at,updated_at) VALUES(?,?,?)", (const char*[]){ cid, at, at }, 3);
    }
    row = XuQ1("SELECT * FROM brain_state WHERE case_id=?", cid, NULL, NULL);
    if (!row) return;
    st->enabled = atoi(XuJStr(row, "enabled"));
    st->paused = atoi(XuJStr(row, "paused"));
    {
        const char* al = XuJStr(row, "auto_level");
        if (!strcmp(al, "full")) XuCopy(st->auto_level, sizeof(st->auto_level), "full");
        else XuCopy(st->auto_level, sizeof(st->auto_level), "safe");
    }
    st->auto_swarm = atoi(XuJStr(row, "auto_swarm"));
    st->auto_doc = atoi(XuJStr(row, "auto_doc"));
    st->auto_link = atoi(XuJStr(row, "auto_link"));
    st->auto_memory = atoi(XuJStr(row, "auto_memory"));
    st->auto_todos = atoi(XuJStr(row, "auto_todos"));
    st->notify = atoi(XuJStr(row, "notify"));
    st->interval_sec = atoi(XuJStr(row, "interval_sec"));
    st->quiet_minutes = atoi(XuJStr(row, "quiet_minutes"));
    st->brief_hour = atoi(XuJStr(row, "brief_hour"));
    if (st->interval_sec < 30) st->interval_sec = 30;
    if (st->interval_sec > 3600) st->interval_sec = 3600;
    if (st->quiet_minutes < 0) st->quiet_minutes = 0;
    if (st->quiet_minutes > 1440) st->quiet_minutes = 1440;
    if (st->brief_hour < 0 || st->brief_hour > 23) st->brief_hour = 8;
    XuCopy(st->last_fp, sizeof(st->last_fp), XuJStr(row, "last_fp"));
    XuCopy(st->last_tick_at, sizeof(st->last_tick_at), XuJStr(row, "last_tick_at"));
    XuCopy(st->last_brief_at, sizeof(st->last_brief_at), XuJStr(row, "last_brief_at"));
    XuCopy(st->last_notified_at, sizeof(st->last_notified_at), XuJStr(row, "last_notified_at"));
    XuCopy(st->last_decision_id, sizeof(st->last_decision_id), XuJStr(row, "last_decision_id"));
    XuCopy(st->last_brief_id, sizeof(st->last_brief_id), XuJStr(row, "last_brief_id"));
    XuCopy(st->last_snapshot_json, sizeof(st->last_snapshot_json), XuJStr(row, "last_snapshot_json"));
    cJSON_Delete(row);
}

static void BSaveState(const char* cid, const BState* st) {
    char at[32], en[8], pa[8], as[8], ad[8], al[8], am[8], atd[8], nf[8], iv[16], qm[16], bh[8];
    NowStr(at, sizeof(at));
    snprintf(en, sizeof(en), "%d", st->enabled ? 1 : 0);
    snprintf(pa, sizeof(pa), "%d", st->paused ? 1 : 0);
    snprintf(as, sizeof(as), "%d", st->auto_swarm ? 1 : 0);
    snprintf(ad, sizeof(ad), "%d", st->auto_doc ? 1 : 0);
    snprintf(al, sizeof(al), "%d", st->auto_link ? 1 : 0);
    snprintf(am, sizeof(am), "%d", st->auto_memory ? 1 : 0);
    snprintf(atd, sizeof(atd), "%d", st->auto_todos ? 1 : 0);
    snprintf(nf, sizeof(nf), "%d", st->notify ? 1 : 0);
    snprintf(iv, sizeof(iv), "%d", st->interval_sec);
    snprintf(qm, sizeof(qm), "%d", st->quiet_minutes);
    snprintf(bh, sizeof(bh), "%d", st->brief_hour);
    {
        const char* ps[20];
        ps[0] = en; ps[1] = pa; ps[2] = st->auto_level; ps[3] = as; ps[4] = ad; ps[5] = al; ps[6] = am;
        ps[7] = atd; ps[8] = nf; ps[9] = iv; ps[10] = qm; ps[11] = bh;
        ps[12] = st->last_fp; ps[13] = st->last_tick_at; ps[14] = st->last_brief_at; ps[15] = st->last_notified_at;
        ps[16] = st->last_decision_id; ps[17] = st->last_brief_id; ps[18] = (const char*)st->last_snapshot_json; ps[19] = at;
        DbRun("INSERT INTO brain_state(case_id,enabled,paused,auto_level,auto_swarm,auto_doc,auto_link,auto_memory,auto_todos,notify,"
              "interval_sec,quiet_minutes,brief_hour,last_fp,last_tick_at,last_brief_at,last_notified_at,last_decision_id,last_brief_id,"
              "last_snapshot_json,created_at,updated_at) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?) "
              "ON CONFLICT(case_id) DO UPDATE SET enabled=excluded.enabled,paused=excluded.paused,auto_level=excluded.auto_level,"
              "auto_swarm=excluded.auto_swarm,auto_doc=excluded.auto_doc,auto_link=excluded.auto_link,auto_memory=excluded.auto_memory,"
              "auto_todos=excluded.auto_todos,notify=excluded.notify,interval_sec=excluded.interval_sec,quiet_minutes=excluded.quiet_minutes,"
              "brief_hour=excluded.brief_hour,last_fp=excluded.last_fp,last_tick_at=excluded.last_tick_at,last_brief_at=excluded.last_brief_at,"
              "last_notified_at=excluded.last_notified_at,last_decision_id=excluded.last_decision_id,last_brief_id=excluded.last_brief_id,"
              "last_snapshot_json=excluded.last_snapshot_json,updated_at=excluded.updated_at",
              (const char*[]){ cid, ps[0], ps[1], ps[2], ps[3], ps[4], ps[5], ps[6], ps[7], ps[8], ps[9], ps[10], ps[11],
                               ps[12], ps[13], ps[14], ps[15], ps[16], ps[17], ps[18], at, at }, 22);
    }
}

/* ================= 指纹与指标采集 ================= */

static int BHasTableL(const char* table) {
    int ok;
    DbLock();
    ok = XuHasTableLocked(table);
    DbUnlock();
    return ok;
}

static char* BAgg(const char* cid, const char* table, const char* agg) {
    char sql[512];
    char* out = NULL;
    if (!table || !cid) return _strdup("");
    DbLock();
    if (!XuHasTableLocked(table)) { DbUnlock(); return _strdup(""); }
    snprintf(sql, sizeof(sql), "SELECT %s FROM %s WHERE case_id=?", agg, table);
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                const unsigned char* v = S.column_text(st, 0);
                out = _strdup(v ? (const char*)v : "");
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    return out ? out : _strdup("");
}

static int BCountIf(const char* cid, const char* table) {
    char* s = BAgg(cid, table, "COUNT(*)");
    int n = s ? atoi(s) : 0;
    free(s);
    return n;
}

static int BCountSql(const char* cid, const char* table, const char* where) {
    char sql[512];
    int n = 0;
    if (!table || !cid) return 0;
    DbLock();
    if (XuHasTableLocked(table)) {
        sqlite3_stmt* st = NULL;
        snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM %s WHERE case_id=? AND (%s)", table, where);
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) n = S.column_int(st, 0);
            S.finalize(st);
        }
    }
    DbUnlock();
    return n;
}

/* 采集指纹：聚合各业务表计数/状态长度/最大时间/最大行号 */
static void BFingerprint(const char* cid, char* out65, char* sumOut, int scap) {
    static const char* aggs[][2] = {
        { "evidence", "COALESCE(COUNT(*),0)||'|'||COALESCE(SUM(LENGTH(COALESCE(status,''))),0)||'|'||COALESCE(SUM(LENGTH(COALESCE(description,''))),0)||'|'||COALESCE(MAX(COALESCE(collected_at,'')),'')||'|'||COALESCE(MAX(rowid),0)" },
        { "documents", "COALESCE(COUNT(*),0)||'|'||COALESCE(SUM(LENGTH(COALESCE(status,''))),0)||'|'||COALESCE(SUM(version),0)||'|'||COALESCE(SUM(LENGTH(COALESCE(content,''))),0)||'|'||COALESCE(MAX(rowid),0)" },
        { "deadlines", "COALESCE(COUNT(*),0)||'|'||COALESCE(SUM(LENGTH(COALESCE(status,''))),0)||'|'||COALESCE(MAX(COALESCE(due_at,'')),'')||'|'||COALESCE(MAX(rowid),0)" },
        { "measures", "COALESCE(COUNT(*),0)||'|'||COALESCE(SUM(LENGTH(COALESCE(status,''))),0)" },
        { "properties", "COALESCE(COUNT(*),0)||'|'||COALESCE(SUM(LENGTH(COALESCE(status,''))),0)||'|'||COALESCE(SUM(LENGTH(COALESCE(value,''))),0)" },
        { "case_persons", "COALESCE(COUNT(*),0)||'|'||COALESCE(MAX(rowid),0)" },
        { "case_events", "COALESCE(COUNT(*),0)||'|'||COALESCE(MAX(seq),0)||'|'||COALESCE(MAX(COALESCE(at,'')),'')" },
        { "scene_annotations", "COALESCE(COUNT(*),0)||'|'||COALESCE(MAX(rowid),0)||'|'||COALESCE(SUM(LENGTH(COALESCE(label,''))),0)" },
        { "scene_models", "COALESCE(COUNT(*),0)||'|'||COALESCE(MAX(rowid),0)" },
        { "agent_todos", "COALESCE(COUNT(*),0)||'|'||COALESCE(SUM(LENGTH(COALESCE(status,''))),0)||'|'||COALESCE(MAX(COALESCE(updated_at,'')),'')" },
        { "meetings", "COALESCE(COUNT(*),0)||'|'||COALESCE(MAX(rowid),0)" },
        { "surveil_analyses", "COALESCE(COUNT(*),0)||'|'||COALESCE(MAX(COALESCE(updated_at,'')),'')||'|'||COALESCE(SUM(LENGTH(COALESCE(status,''))),0)" },
        { "surveil_events", "COALESCE(COUNT(*),0)||'|'||COALESCE(MAX(rowid),0)" },
        { "surveil_videos", "COALESCE(COUNT(*),0)||'|'||COALESCE(MAX(rowid),0)" },
        { "memory_items", "COALESCE(COUNT(*),0)||'|'||COALESCE(MAX(COALESCE(updated_at,'')),'')||'|'||COALESCE(SUM(LENGTH(COALESCE(status,''))),0)" },
        { "memory_conflicts", "COALESCE(SUM(CASE WHEN COALESCE(status,'open')='open' THEN 1 ELSE 0 END),0)" },
        { "swarm_runs", "COALESCE(COUNT(*),0)||'|'||COALESCE(MAX(COALESCE(created_at,'')),'')||'|'||COALESCE(MAX(COALESCE(status,'')),'')" },
        { "swarm_findings", "COALESCE(COUNT(*),0)||'|'||COALESCE(MAX(COALESCE(updated_at,'')),'')" },
        { "photo3d_jobs", "COALESCE(COUNT(*),0)||'|'||COALESCE(MAX(COALESCE(updated_at,'')),'')" },
        { "scene_worlds", "COALESCE(COUNT(*),0)||'|'||COALESCE(MAX(rowid),0)" },
        { "ingested_files", "COALESCE(COUNT(*),0)||'|'||COALESCE(MAX(COALESCE(created_at,'')),'')" }
    };
    XuBuf b;
    int i;
    char* caseAgg;
    XuBufInit(&b);
    caseAgg = BAgg(cid, "cases_sub", "1"); /* 仅占位，避免未使用告警 */
    free(caseAgg);
    {
        cJSON* c = XuQ1("SELECT COALESCE(title,'')||'|'||COALESCE(status,'')||'|'||COALESCE(summary,'')||'|'||COALESCE(updated_at,'') s FROM cases WHERE id=?", cid, NULL, NULL);
        (void)c; /* cases 表无 updated_at，直接拼接标题与摘要长度 */
        if (c) cJSON_Delete(c);
    }
    {
        char* t = DbScalar2("SELECT COALESCE(title,'')||'|'||COALESCE(status,'')||'|'||COALESCE(summary,'') FROM cases WHERE id=?", cid, NULL);
        XuBufAdd(&b, t ? t : "");
        free(t);
    }
    for (i = 0; i < (int)(sizeof(aggs) / sizeof(aggs[0])); i++) {
        char* s = BAgg(cid, aggs[i][0], aggs[i][1]);
        XuBufAdd(&b, "|");
        XuBufAdd(&b, aggs[i][0]);
        XuBufAdd(&b, "=");
        XuBufAdd(&b, s ? s : "");
        free(s);
    }
    Sha256Hex(b.p ? b.p : "", out65);
    if (sumOut && scap > 0) { XuCopy(sumOut, (size_t)scap, "证据/文书/期限/标注/监控/记忆/蜂群等表聚合指纹"); }
    XuBufFree(&b);
}

/* 采集结构化指标（同时写入 snapshot 供变化对比与前端展示） */
static cJSON* BCollectMetrics(const char* cid, cJSON* healthJ) {
    cJSON* m = cJSON_CreateObject();
    int dlPending, dlOverdue, dlSoon, todoOpen, todoDone, docDraft, openConf;
    dlPending = BCountSql(cid, "deadlines", "COALESCE(status,'') NOT IN ('DONE','CANCELLED','COMPLETED','CLOSED')");
    dlOverdue = BCountSql(cid, "deadlines", "COALESCE(status,'') NOT IN ('DONE','CANCELLED','COMPLETED','CLOSED') AND COALESCE(due_at,'')<>'' AND due_at < datetime('now','localtime')");
    dlSoon = BCountSql(cid, "deadlines", "COALESCE(status,'') NOT IN ('DONE','CANCELLED','COMPLETED','CLOSED') AND COALESCE(due_at,'')<>'' AND due_at >= datetime('now','localtime') AND due_at <= datetime('now','localtime','+7 days')");
    todoOpen = BCountSql(cid, "agent_todos", "COALESCE(status,'') NOT IN ('done','completed','cancelled')");
    todoDone = BCountSql(cid, "agent_todos", "COALESCE(status,'') IN ('done','completed')");
    docDraft = BCountSql(cid, "documents", "COALESCE(status,'')='DRAFT'");
    openConf = BCountSql(cid, "memory_conflicts", "COALESCE(status,'open')='open'");
    cJSON_AddNumberToObject(m, "evTotal", BCountIf(cid, "evidence"));
    cJSON_AddNumberToObject(m, "docTotal", BCountIf(cid, "documents"));
    cJSON_AddNumberToObject(m, "docDraft", docDraft);
    cJSON_AddNumberToObject(m, "dlTotal", BCountIf(cid, "deadlines"));
    cJSON_AddNumberToObject(m, "dlPending", dlPending);
    cJSON_AddNumberToObject(m, "dlOverdue", dlOverdue);
    cJSON_AddNumberToObject(m, "dlSoon", dlSoon);
    cJSON_AddNumberToObject(m, "measureTotal", BCountIf(cid, "measures"));
    cJSON_AddNumberToObject(m, "propTotal", BCountIf(cid, "properties"));
    cJSON_AddNumberToObject(m, "perTotal", BCountIf(cid, "case_persons"));
    cJSON_AddNumberToObject(m, "evtTotal", BCountIf(cid, "case_events"));
    cJSON_AddNumberToObject(m, "annTotal", BCountIf(cid, "scene_annotations"));
    cJSON_AddNumberToObject(m, "modelTotal", BCountIf(cid, "scene_models"));
    cJSON_AddNumberToObject(m, "todoTotal", BCountIf(cid, "agent_todos"));
    cJSON_AddNumberToObject(m, "todoOpen", todoOpen);
    cJSON_AddNumberToObject(m, "todoDone", todoDone);
    cJSON_AddNumberToObject(m, "meetingTotal", BCountIf(cid, "meetings"));
    cJSON_AddNumberToObject(m, "svVideos", BCountIf(cid, "surveil_videos"));
    cJSON_AddNumberToObject(m, "svAnalyses", BCountIf(cid, "surveil_analyses"));
    cJSON_AddNumberToObject(m, "svEvents", BCountIf(cid, "surveil_events"));
    cJSON_AddNumberToObject(m, "memItems", BCountIf(cid, "memory_items"));
    cJSON_AddNumberToObject(m, "memOpenConf", openConf);
    cJSON_AddNumberToObject(m, "swarmRuns", BCountIf(cid, "swarm_runs"));
    cJSON_AddNumberToObject(m, "swarmFindings", BCountIf(cid, "swarm_findings"));
    cJSON_AddNumberToObject(m, "p3dJobs", BCountIf(cid, "photo3d_jobs"));
    cJSON_AddNumberToObject(m, "worldTotal", BCountIf(cid, "scene_worlds"));
    cJSON_AddNumberToObject(m, "ingTotal", BCountIf(cid, "ingested_files"));
    if (healthJ) {
        cJSON_AddNumberToObject(m, "healthScore", XuJNum(healthJ, "score", 0));
        cJSON_AddStringToObject(m, "healthGrade", XuJStr(healthJ, "grade"));
        {
            cJSON* iss = cJSON_GetObjectItemCaseSensitive(healthJ, "issues");
            cJSON_AddNumberToObject(m, "healthIssues", iss && cJSON_IsArray(iss) ? cJSON_GetArraySize(iss) : 0);
        }
    }
    return m;
}

/* ================= 动作落地辅助 ================= */

static int BNowSinceMinutes(const char* ts) {
    /* 计算 ts 到当前时间经过的分钟数；解析失败返回 99999 */
    int y, mo, d, h, mi, se;
    struct tm tmv;
    time_t tt;
    if (!ts || sscanf(ts, "%d-%d-%d %d:%d:%d", &y, &mo, &d, &h, &mi, &se) < 3) return 99999;
    memset(&tmv, 0, sizeof(tmv));
    tmv.tm_year = y - 1900; tmv.tm_mon = mo - 1; tmv.tm_mday = d; tmv.tm_hour = h; tmv.tm_min = mi; tmv.tm_sec = se;
    tt = mktime(&tmv);
    if (tt == (time_t)-1) return 99999;
    return (int)((time(NULL) - tt) / 60);
}

static void BInsertActionRow(const char* id, const char* decId, const char* cid, const char* type,
                             const char* title, const char* detail, const char* targetType, const char* targetId,
                             const char* status, int reversible, const char* undoJson, const char* resultJson,
                             const char* actor, const char* at) {
    const char* ps[15];
    ps[0] = id; ps[1] = decId; ps[2] = cid; ps[3] = type; ps[4] = title ? title : ""; ps[5] = detail ? detail : "";
    ps[6] = targetType ? targetType : ""; ps[7] = targetId ? targetId : ""; ps[8] = status ? status : "done";
    ps[9] = reversible ? "1" : "0"; ps[10] = undoJson ? undoJson : "{}"; ps[11] = resultJson ? resultJson : "{}";
    ps[12] = (actor && actor[0]) ? actor : "system"; ps[13] = at; ps[14] = at;
    DbRun("INSERT INTO brain_actions(id,decision_id,case_id,action_type,title,detail,target_type,target_id,status,reversible,"
          "undo_json,result_json,created_by,created_at,updated_at) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", ps, 15);
}

static int BTodoExists(const char* cid, const char* key) {
    char pat[160];
    snprintf(pat, sizeof(pat), "%%\"brain_key\":\"%s\"%%", key ? key : "");
    return DbInt("SELECT COUNT(*) FROM agent_todos WHERE case_id=? AND meta_json LIKE ?", (const char*[]){ cid, pat }, 2);
}

static char* BCreateTodo(const char* cid, const char* key, const char* title, int priority, const char* decId, const char* at) {
    char todoId[64], meta[400], pr[8];
    if (!cid || !title || !title[0]) return NULL;
    NewId("todo", todoId, sizeof(todoId));
    snprintf(pr, sizeof(pr), "%d", priority < 1 ? 2 : (priority > 3 ? 3 : priority));
    snprintf(meta, sizeof(meta), "{\"source\":\"brain\",\"brain_key\":\"%s\",\"decision_id\":\"%s\",\"reversible\":1}", key ? key : "", decId ? decId : "");
    {
        const char* ps[10];
        ps[0] = todoId; ps[1] = cid; ps[2] = "brain"; ps[3] = title; ps[4] = "pending"; ps[5] = pr; ps[6] = at; ps[7] = at; ps[8] = meta; ps[9] = NULL;
        if (!DbRun("INSERT INTO agent_todos(id,case_id,run_id,agent,title,status,priority,created_at,updated_at,meta_json) VALUES(?,?,'',?,?,?,?,?,?,?)", ps, 9)) return NULL;
    }
    return _strdup(todoId);
}

/* 生成文书草稿（直接写 documents，便于回滚时精确删除） */
static char* BCreateDocDraft(const char* cid, const char* docType, const char* title, const char* why, const char* actor, const char* at) {
    cJSON* c = NULL;
    char docId[64], no[64] = "", ttl[256] = "", owner[64] = "", summary[600] = "";
    char content[4096], finalTitle[300];
    const char* ps[8];
    c = XuQ1("SELECT COALESCE(case_no,'') case_no,COALESCE(title,'') title,COALESCE(owner,'') owner,COALESCE(summary,'') summary FROM cases WHERE id=?", cid, NULL, NULL);
    if (!c) return NULL;
    XuCopy(no, sizeof(no), XuJStr(c, "case_no"));
    XuClipUtf8(ttl, sizeof(ttl), XuJStr(c, "title"), 120);
    XuCopy(owner, sizeof(owner), XuJStr(c, "owner"));
    XuClipUtf8(summary, sizeof(summary), XuJStr(c, "summary"), 400);
    snprintf(finalTitle, sizeof(finalTitle), "%s · %s%s", docType && docType[0] ? docType : "文书", no, title && title[0] ? title : "（自主大脑草稿）");
    snprintf(content, sizeof(content),
        "%s\n\n案号：%s\n案件：%s\n承办人：%s\n\n一、基本情况\n%s\n\n二、自动研判说明\n%s\n\n三、待核实事项\n请办案人员逐项核对上述内容与引用材料，确认无误后按流程提交审核、签章。\n\n（本文件由犀照自主侦查大脑依据本机真实业务数据自动生成草稿，尚未经人工审核，不具法律效力。）\n",
        docType && docType[0] ? docType : "文书", no, ttl, owner[0] ? owner : "（待定）",
        summary[0] ? summary : "（案件摘要待补充）", why && why[0] ? why : "（无）");
    cJSON_Delete(c);
    NewId("doc", docId, sizeof(docId));
    ps[0] = docId; ps[1] = cid; ps[2] = docType && docType[0] ? docType : "文书"; ps[3] = finalTitle;
    ps[4] = "DRAFT"; ps[5] = content; ps[6] = at; ps[7] = NULL;
    if (!DbRun("INSERT INTO documents(id,case_id,type,title,status,content,version,created_at) VALUES(?,?,?,?,?,?,1,?)", ps, 7)) return NULL;
    /* 记录文书事件（哈希链字段按表结构填真实值） */
    {
        char evId[64], h[65], seed[512];
        NewId("dev", evId, sizeof(evId));
        snprintf(seed, sizeof(seed), "%s|%s|DRAFT|%s", docId, cid, at);
        Sha256Hex(seed, h);
        DbRun("INSERT INTO document_events(id,document_id,case_id,actor,from_status,to_status,detail,at,hash) VALUES(?,?,?,?,?,?,?,?,?)",
              (const char*[]){ evId, docId, cid, actor && actor[0] ? actor : "system", "", "DRAFT", "自主大脑自动起草", at, h }, 9);
    }
    return _strdup(docId);
}

static int BLaunchSwarm(const char* cid, const char* focus, const char* actor, char* runOut, int cap, char* errOut, int ecap) {
    cJSON* a = cJSON_CreateObject();
    char* rj;
    int ok = 0;
    if (runOut && cap > 0) runOut[0] = 0;
    if (errOut && ecap > 0) errOut[0] = 0;
    cJSON_AddStringToObject(a, "case_id", cid);
    cJSON_AddStringToObject(a, "mode", "standard");
    cJSON_AddStringToObject(a, "trigger", "brain");
    cJSON_AddStringToObject(a, "focus", focus ? focus : "");
    rj = XzDataAction("case.swarm.analyze", a);
    cJSON_Delete(a);
    if (rj) {
        cJSON* r = cJSON_Parse(rj);
        if (r) {
            if (XuJBool(r, "ok", 0)) {
                ok = 1;
                if (runOut && cap > 0) XuCopy(runOut, (size_t)cap, XuJStr(r, "run_id"));
            } else if (errOut && ecap > 0) XuCopy(errOut, (size_t)ecap, XuJStr(r, "message"));
            cJSON_Delete(r);
        } else if (errOut && ecap > 0) XuCopy(errOut, (size_t)ecap, "蜂群返回解析失败");
        free(rj);
    } else if (errOut && ecap > 0) XuCopy(errOut, (size_t)ecap, "蜂群模块不可用");
    (void)actor;
    return ok;
}

static int BMemorySync(const char* cid, const char* actor, char* msgOut, int cap) {
    char* rj = XzMemorySyncCase(cid, actor ? actor : "system");
    int ok = 0;
    if (msgOut && cap > 0) msgOut[0] = 0;
    if (rj) {
        cJSON* r = cJSON_Parse(rj);
        if (r) {
            ok = XuJBool(r, "ok", 0);
            if (msgOut && cap > 0) XuCopy(msgOut, (size_t)cap, XuJStr(r, "message"));
            cJSON_Delete(r);
        }
        free(rj);
    }
    return ok;
}

static char* BCreateInbox(const char* cid, const char* kind, const char* trigger, const char* title,
                          const char* message, int priority, const char* action, const char* seed) {
    char id[80], at[32], hash[65];
    char pat[260];
    NowStr(at, sizeof(at));
    Sha256Hex(seed ? seed : title, hash);
    /* 去重：同 hash 或同案同类型未处理建议不重复写 */
    snprintf(pat, sizeof(pat), "%%\"case_id\":\"%s\"%%", cid);
    {
        int dup = DbInt("SELECT COUNT(*) FROM proactive_inbox WHERE (hash=? OR (kind=? AND status='new' AND action LIKE ?))",
                        (const char*[]){ hash, kind, pat }, 3);
        if (dup > 0) return NULL;
    }
    NewId("pmsg", id, sizeof(id));
    {
        const char* psv[12];
        char pr[8];
        snprintf(pr, sizeof(pr), "%d", priority);
        psv[0] = id; psv[1] = at; psv[2] = trigger; psv[3] = title; psv[4] = message;
        psv[5] = kind; psv[6] = pr; psv[7] = "0.85"; psv[8] = action; psv[9] = seed ? seed : "";
        psv[10] = hash; psv[11] = "new";
        DbLock();
        ProactiveEnsureTables();
        DbRun("INSERT INTO proactive_inbox(id,ts,trigger,title,message,kind,priority,confidence,action,reason,hash,status) VALUES(?,?,?,?,?,?,?,?,?,?,?,?)", psv, 12);
        DbUnlock();
    }
    return _strdup(id);
}

/* ================= 变更对比与简报 ================= */

static const char* BMetricLabel(const char* key) {
    if (!strcmp(key, "evTotal")) return "证据";
    if (!strcmp(key, "docTotal")) return "文书";
    if (!strcmp(key, "docDraft")) return "草稿文书";
    if (!strcmp(key, "dlPending")) return "未结期限";
    if (!strcmp(key, "dlOverdue")) return "超期期限";
    if (!strcmp(key, "dlSoon")) return "临近期限";
    if (!strcmp(key, "perTotal")) return "涉案人员";
    if (!strcmp(key, "evtTotal")) return "时间线事件";
    if (!strcmp(key, "annTotal")) return "现场标注";
    if (!strcmp(key, "modelTotal")) return "现场模型";
    if (!strcmp(key, "todoOpen")) return "未完成待办";
    if (!strcmp(key, "svAnalyses")) return "监控分析";
    if (!strcmp(key, "svEvents")) return "监控事件";
    if (!strcmp(key, "memItems")) return "记忆材料";
    if (!strcmp(key, "memOpenConf")) return "未解决矛盾";
    if (!strcmp(key, "swarmRuns")) return "蜂群研判";
    if (!strcmp(key, "swarmFindings")) return "蜂群发现";
    if (!strcmp(key, "p3dJobs")) return "照片3D任务";
    if (!strcmp(key, "healthScore")) return "健康度";
    return NULL;
}

static cJSON* BDetectChanges(cJSON* oldSnap, cJSON* newM) {
    static const char* keys[] = { "healthScore", "evTotal", "docTotal", "dlPending", "dlOverdue", "dlSoon", "evtTotal",
        "annTotal", "modelTotal", "perTotal", "todoOpen", "svAnalyses", "svEvents", "memItems", "memOpenConf",
        "swarmRuns", "swarmFindings", "p3dJobs" };
    cJSON* arr = cJSON_CreateArray();
    int i, oldCount = oldSnap && cJSON_IsObject(oldSnap) ? cJSON_GetArraySize(oldSnap) : 0;
    if (oldCount == 0) {
        char s[400];
        snprintf(s, sizeof(s), "首次自主评估：证据 %.0f 件、文书 %.0f 份、未完成待办 %.0f 项、健康度 %.1f（%s）",
                 XuJNum(newM, "evTotal", 0), XuJNum(newM, "docTotal", 0), XuJNum(newM, "todoOpen", 0),
                 XuJNum(newM, "healthScore", 0), XuJStr(newM, "healthGrade"));
        cJSON_AddItemToArray(arr, cJSON_CreateString(s));
        return arr;
    }
    for (i = 0; i < (int)(sizeof(keys) / sizeof(keys[0])); i++) {
        cJSON* ov = cJSON_GetObjectItemCaseSensitive(oldSnap, keys[i]);
        cJSON* nv = cJSON_GetObjectItemCaseSensitive(newM, keys[i]);
        if (!ov || !nv) continue;
        {
            double o = cJSON_IsNumber(ov) ? ov->valuedouble : atof(ov->valuestring ? ov->valuestring : "0");
            double n = cJSON_IsNumber(nv) ? nv->valuedouble : atof(nv->valuestring ? nv->valuestring : "0");
            const char* lbl = BMetricLabel(keys[i]);
            if (!lbl) continue;
            if (fabs(n - o) > 0.05) {
                char s[200];
                if (!strcmp(keys[i], "healthScore"))
                    snprintf(s, sizeof(s), "%s %.1f → %.1f（%+.1f）", lbl, o, n, n - o);
                else
                    snprintf(s, sizeof(s), "%s %.0f → %.0f（%+.0f）", lbl, o, n, n - o);
                cJSON_AddItemToArray(arr, cJSON_CreateString(s));
            }
        }
    }
    if (cJSON_GetArraySize(arr) == 0) cJSON_AddItemToArray(arr, cJSON_CreateString("本轮无显著数据变化（例行体检与计划更新）"));
    return arr;
}

static int BSevRank(const char* sev) {
    if (!sev) return 3;
    if (!strcmp(sev, "critical")) return 0;
    if (!strcmp(sev, "high")) return 1;
    if (!strcmp(sev, "medium")) return 2;
    return 3;
}

/* ================= 自主循环核心 ================= */

static char* BBrainTick(const char* case_in, const char* triggerIn, int force, int autoMode, const char* actor) {
    char* cid = NULL;
    cJSON* caseRow = NULL;
    BState st;
    char at[32], fp[65];
    char title[256] = "", cno[64] = "";
    double elapsedStart = (double)GetTickCount();
    const char* trigger = (triggerIn && triggerIn[0]) ? triggerIn : (autoMode ? "auto" : "manual");
    if (!g_db) return XuFail("数据库未就绪");
    cid = XuResolveCaseId(case_in);
    if (!cid) return XuFail("案件不存在");
    BEnsureTables();
    BLoadState(cid, &st, 1);
    XzHealthEnsureTables();
    NowStr(at, sizeof(at));

    /* 自动模式：未启用/暂停则跳过；手动模式：暂停且非强制时也跳过 */
    if (autoMode && (!st.enabled || st.paused)) {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddBoolToObject(o, "skipped", 1);
        cJSON_AddStringToObject(o, "reason", !st.enabled ? "disabled" : "paused");
        cJSON_AddStringToObject(o, "message", !st.enabled ? "自主大脑未启用，已跳过自动循环" : "自主大脑已暂停，已跳过自动循环");
        cJSON_AddStringToObject(o, "case_id", cid);
        free(cid);
        return XuPrint(o);
    }
    if (!autoMode && st.paused && !force) {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddBoolToObject(o, "skipped", 1);
        cJSON_AddStringToObject(o, "reason", "paused");
        cJSON_AddStringToObject(o, "message", "自主大脑已暂停；如需强制运行请传 force=true 或先恢复");
        cJSON_AddStringToObject(o, "case_id", cid);
        free(cid);
        return XuPrint(o);
    }

    caseRow = XuQ1("SELECT COALESCE(title,'') title,COALESCE(case_no,'') case_no,COALESCE(status,'') status,"
                   "COALESCE(summary,'') summary,COALESCE(owner,'') owner FROM cases WHERE id=?", cid, NULL, NULL);
    if (!caseRow) { free(cid); return XuFail("案件不存在"); }
    XuClipUtf8(title, sizeof(title), XuJStr(caseRow, "title"), 200);
    XuCopy(cno, sizeof(cno), XuJStr(caseRow, "case_no"));

    BFingerprint(cid, fp, NULL, 0);
    if (!force && !strcmp(trigger, "auto") && !strcmp(fp, st.last_fp)) {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddBoolToObject(o, "skipped", 1);
        cJSON_AddStringToObject(o, "reason", "no_change");
        cJSON_AddStringToObject(o, "message", "案件材料无变化，跳过本轮自主循环");
        cJSON_AddStringToObject(o, "case_id", cid);
        cJSON_AddStringToObject(o, "fingerprint", fp);
        cJSON_Delete(caseRow);
        free(cid);
        return XuPrint(o);
    }
    if (!force && !strcmp(trigger, "daily")) {
        /* 每日简报：即使无变化也执行；其它自动触发若指纹相同则跳过 */
    } else if (!force && autoMode && !strcmp(fp, st.last_fp)) {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddBoolToObject(o, "skipped", 1);
        cJSON_AddStringToObject(o, "reason", "no_change");
        cJSON_AddStringToObject(o, "message", "案件材料无变化，跳过本轮自主循环");
        cJSON_AddStringToObject(o, "case_id", cid);
        cJSON_AddStringToObject(o, "fingerprint", fp);
        cJSON_Delete(caseRow);
        free(cid);
        return XuPrint(o);
    }

    {
        char* healthStr = NULL;
        cJSON* healthJ = NULL;
        cJSON* metrics = NULL;
        cJSON* oldSnap = NULL;
        cJSON* changes = NULL;
        cJSON* planItems = cJSON_CreateArray();
        cJSON* actionsOut = cJSON_CreateArray();
        cJSON* pendingOut = cJSON_CreateArray();
        cJSON* refsArr = cJSON_CreateArray();
        char decId[64], planId[64], briefId[64], briefHash[65], briefTextHash[65];
        char briefTitle[300];
        XuBuf brief;
        cJSON* issueList = NULL;
        int i, aiUsed = 0, pushed = 0, issueCount = 0;

        NewId("bdec", decId, sizeof(decId));
        NowStr(at, sizeof(at));
        XuBufInit(&brief);

        /* 1) 健康度评估（持久化：快照 + 问题清单） */
        healthStr = XzHealthComputeJson(cid, actor, 1);
        healthJ = healthStr ? cJSON_Parse(healthStr) : NULL;
        if (!healthJ) {
            cJSON* fallback = cJSON_CreateObject();
            cJSON_AddNumberToObject(fallback, "score", 0);
            cJSON_AddStringToObject(fallback, "grade", "D");
            cJSON_AddStringToObject(fallback, "grade_label", "风险高");
            cJSON_AddItemToObject(fallback, "issues", cJSON_CreateArray());
            cJSON_AddStringToObject(fallback, "error", "健康度计算失败");
            healthJ = fallback;
        }
        metrics = BCollectMetrics(cid, healthJ);
        oldSnap = cJSON_Parse(st.last_snapshot_json);
        if (!oldSnap || !cJSON_IsObject(oldSnap)) { if (oldSnap) cJSON_Delete(oldSnap); oldSnap = cJSON_CreateObject(); }
        changes = BDetectChanges(oldSnap, metrics);
        issueList = cJSON_GetObjectItemCaseSensitive(healthJ, "issues");
        issueCount = issueList && cJSON_IsArray(issueList) ? cJSON_GetArraySize(issueList) : 0;

        /* 2) 生成侦查计划（来自健康度问题 + 专项规则） */
        {
            int added = 0;
            /* 按严重度两轮遍历，确保 critical/high 在前 */
            int pass;
            for (pass = 0; pass < 2; pass++) {
                cJSON* it;
                cJSON_ArrayForEach(it, issueList) {
                    char key[96], ptitle[260], why[420], act[32], tgt[80];
                    int prio, rank = BSevRank(XuJStr(it, "severity"));
                    cJSON* pi;
                    if (added >= 6) break;
                    if (pass == 0 && rank > 1) continue;
                    if (pass == 1 && rank <= 1) continue;
                    XuCopy(key, sizeof(key), XuJStr(it, "code"));
                    XuClipUtf8(ptitle, sizeof(ptitle), XuJStr(it, "title"), 120);
                    snprintf(why, sizeof(why), "%s。建议：%s", XuJStr(it, "detail"), XuJStr(it, "suggestion"));
                    XuClipUtf8(why, sizeof(why), why, 360);
                    prio = rank == 0 ? 1 : (rank == 1 ? 1 : 2);
                    XuCopy(act, sizeof(act), "todo_create");
                    tgt[0] = 0;
                    if (!strcmp(key, "DOC_MISSING_CORE") || !strcmp(key, "DOC_NONE")) {
                        XuCopy(act, sizeof(act), "doc_draft");
                        XuCopy(tgt, sizeof(tgt), "立案决定书");
                        if (strstr(why, "受案")) XuCopy(tgt, sizeof(tgt), "受案登记表");
                        if (strstr(why, "起诉意见书")) XuCopy(tgt, sizeof(tgt), "起诉意见书");
                    } else if (!strcmp(key, "DL_OVERDUE") || !strcmp(key, "DL_DUE_SOON")) {
                        XuCopy(act, sizeof(act), "deadline_reminder");
                        XuCopy(tgt, sizeof(tgt), "deadline");
                        prio = 1;
                    } else if (!strcmp(key, "SCENE_NONE") || !strcmp(key, "EV_NONE")) {
                        prio = 1;
                    }
                    pi = cJSON_CreateObject();
                    cJSON_AddStringToObject(pi, "seq", "");
                    {
                        char sq[16]; snprintf(sq, sizeof(sq), "%d", added + 1);
                        cJSON_AddStringToObject(pi, "seq", sq);
                    }
                    cJSON_AddStringToObject(pi, "key", key);
                    cJSON_AddStringToObject(pi, "title", ptitle);
                    cJSON_AddStringToObject(pi, "why", why);
                    cJSON_AddNumberToObject(pi, "priority", prio);
                    cJSON_AddStringToObject(pi, "action_type", act);
                    cJSON_AddStringToObject(pi, "target", tgt);
                    cJSON_AddStringToObject(pi, "size", XuJStr(it, "severity"));
                    cJSON_AddStringToObject(pi, "status", "pending");
                    cJSON_AddStringToObject(pi, "action_id", "");
                    {
                        cJSON* srcRefs = cJSON_GetObjectItemCaseSensitive(it, "refs");
                        cJSON_AddItemToObject(pi, "refs", srcRefs ? cJSON_Duplicate(srcRefs, 1) : cJSON_CreateArray());
                    }
                    cJSON_AddItemToArray(planItems, pi);
                    added++;
                }
                /* 二次补充专项计划项 */
                if (pass == 1 && added < 8) {
                    double hs = XuJNum(healthJ, "score", 0);
                    int openConf = BCountSql(cid, "memory_conflicts", "COALESCE(status,'open')='open'");
                    int swarmGap = BCountSql(cid, "swarm_findings", "COALESCE(status,'')='active' AND COALESCE(category,'') IN ('gap','contradiction')");
                    int swarmRuns = BCountIf(cid, "swarm_runs");
                    if (added < 8 && (hs < 75 || openConf > 0 || swarmGap > 0 || swarmRuns == 0) && BCountIf(cid, "evidence") >= 2) {
                        cJSON* pi = cJSON_CreateObject();
                        char sq[16], why[300];
                        snprintf(sq, sizeof(sq), "%d", added + 1);
                        snprintf(why, sizeof(why), "案件健康度 %.1f 分，存在 %d 条未解决矛盾、%d 条蜂群缺口，历史研判 %d 次；建议发起蜂群全路径研判获取最新突破口与行动清单。",
                                 hs, openConf, swarmGap, swarmRuns);
                        XuClipUtf8(why, sizeof(why), why, 280);
                        cJSON_AddStringToObject(pi, "seq", sq);
                        cJSON_AddStringToObject(pi, "key", "SWARM_RUN");
                        cJSON_AddStringToObject(pi, "title", "发起蜂群全路径研判");
                        cJSON_AddStringToObject(pi, "why", why);
                        cJSON_AddNumberToObject(pi, "priority", hs < 60 ? 1 : 2);
                        cJSON_AddStringToObject(pi, "action_type", "swarm_trigger");
                        cJSON_AddStringToObject(pi, "target", "standard");
                        cJSON_AddStringToObject(pi, "size", hs < 60 ? "high" : "medium");
                        cJSON_AddStringToObject(pi, "status", "pending");
                        cJSON_AddStringToObject(pi, "action_id", "");
                        cJSON_AddItemToObject(pi, "refs", cJSON_CreateArray());
                        cJSON_AddItemToArray(planItems, pi);
                        added++;
                    }
                    if (added < 8 && BCountIf(cid, "cases") >= 0 && (BCountIf(cid, "case_persons") >= 1 || BCountIf(cid, "evidence") >= 2)) {
                        cJSON* pi = cJSON_CreateObject();
                        char sq[16];
                        snprintf(sq, sizeof(sq), "%d", added + 1);
                        cJSON_AddStringToObject(pi, "seq", sq);
                        cJSON_AddStringToObject(pi, "key", "LINK_SCAN");
                        cJSON_AddStringToObject(pi, "title", "跨案件串并扫描");
                        cJSON_AddStringToObject(pi, "why", "依据人员、电话、证件、账户、车牌、地址、手法与证据哈希，与其它案件比对并生成并案候选建议。");
                        cJSON_AddNumberToObject(pi, "priority", 2);
                        cJSON_AddStringToObject(pi, "action_type", "link_scan");
                        cJSON_AddStringToObject(pi, "target", "case");
                        cJSON_AddStringToObject(pi, "size", "medium");
                        cJSON_AddStringToObject(pi, "status", "pending");
                        cJSON_AddStringToObject(pi, "action_id", "");
                        cJSON_AddItemToObject(pi, "refs", cJSON_CreateArray());
                        cJSON_AddItemToArray(planItems, pi);
                        added++;
                    }
                    if (added < 8 && BCountIf(cid, "memory_items") == 0) {
                        cJSON* pi = cJSON_CreateObject();
                        char sq[16];
                        snprintf(sq, sizeof(sq), "%d", added + 1);
                        cJSON_AddStringToObject(pi, "seq", sq);
                        cJSON_AddStringToObject(pi, "key", "MEMORY_SYNC");
                        cJSON_AddStringToObject(pi, "title", "同步长期记忆索引");
                        cJSON_AddStringToObject(pi, "why", "案件材料尚未进入长期记忆与知识库，建议立即同步以便检索、摘要与实体关联。");
                        cJSON_AddNumberToObject(pi, "priority", 2);
                        cJSON_AddStringToObject(pi, "action_type", "memory_sync");
                        cJSON_AddStringToObject(pi, "target", "case");
                        cJSON_AddStringToObject(pi, "size", "medium");
                        cJSON_AddStringToObject(pi, "status", "pending");
                        cJSON_AddStringToObject(pi, "action_id", "");
                        cJSON_AddItemToObject(pi, "refs", cJSON_CreateArray());
                        cJSON_AddItemToArray(planItems, pi);
                        added++;
                    }
                }
            }
        }

        /* 3) 执行安全动作 / 生成待确认动作 */
        {
            int execCount = 0, pendCount = 0;
            cJSON* pi;
            int noDocs = BCountIf(cid, "documents");
            cJSON_ArrayForEach(pi, planItems) {
                const char* atype = XuJStr(pi, "action_type");
                const char* key = XuJStr(pi, "key");
                const char* ptitle = XuJStr(pi, "title");
                const char* why = XuJStr(pi, "why");
                const char* target = XuJStr(pi, "target");
                int prio = (int)XuJNum(pi, "priority", 2);
                char actId[64], result[600] = "{}", undo[300] = "{}";
                char todoTitle[320], detail[500];
                int handled = 0;

                if (!strcmp(atype, "todo_create")) {
                    if (st.auto_todos && execCount < 6) {
                        if (BTodoExists(cid, key)) {
                            cJSON_AddStringToObject(pi, "status", "exists");
                        } else {
                            snprintf(todoTitle, sizeof(todoTitle), "【自主大脑】%s", ptitle);
                            XuClipUtf8(todoTitle, sizeof(todoTitle), todoTitle, 280);
                            {
                                char* tid = BCreateTodo(cid, key, todoTitle, prio, decId, at);
                                if (tid) {
                                    NewId("bact", actId, sizeof(actId));
                                    snprintf(undo, sizeof(undo), "{\"kind\":\"todo\",\"id\":\"%s\"}", tid);
                                    snprintf(result, sizeof(result), "{\"todo_id\":\"%s\",\"title\":\"%s\"}", tid, ptitle);
                                    BInsertActionRow(actId, decId, cid, "todo_create", todoTitle, why, "todo", tid, "done", 1, undo, result, actor, at);
                                    cJSON_AddStringToObject(pi, "status", "done");
                                    cJSON_AddStringToObject(pi, "action_id", actId);
                                    {
                                        cJSON* ao = cJSON_CreateObject();
                                        cJSON_AddStringToObject(ao, "id", actId);
                                        cJSON_AddStringToObject(ao, "action_type", "todo_create");
                                        cJSON_AddStringToObject(ao, "title", todoTitle);
                                        cJSON_AddStringToObject(ao, "status", "done");
                                        cJSON_AddNumberToObject(ao, "reversible", 1);
                                        cJSON_AddStringToObject(ao, "target_type", "todo");
                                        cJSON_AddStringToObject(ao, "target_id", tid);
                                        cJSON_AddStringToObject(ao, "result_summary", "已创建待办");
                                        cJSON_AddItemToArray(actionsOut, ao);
                                    }
                                    execCount++;
                                    free(tid);
                                }
                            }
                        }
                        handled = 1;
                    } else if (!st.auto_todos) {
                        cJSON_AddStringToObject(pi, "status", "suggested");
                        handled = 1;
                    }
                } else if (!strcmp(atype, "deadline_reminder")) {
                    int overdue = BCountSql(cid, "deadlines", "COALESCE(status,'') NOT IN ('DONE','CANCELLED','COMPLETED','CLOSED') AND COALESCE(due_at,'')<>'' AND due_at < datetime('now','localtime')");
                    int soon = BCountSql(cid, "deadlines", "COALESCE(status,'') NOT IN ('DONE','CANCELLED','COMPLETED','CLOSED') AND COALESCE(due_at,'')<>'' AND due_at >= datetime('now','localtime') AND due_at <= datetime('now','localtime','+7 days')");
                    if (overdue + soon > 0) {
                        char title2[260], msg[600], actJson[260], seed[300];
                        const char* inboxId = NULL;
                        snprintf(title2, sizeof(title2), "期限预警：%s", title);
                        snprintf(msg, sizeof(msg), "案件「%s」（%s）存在 %d 项超期期限、%d 项 7 日内到期期限，请及时处置或申请延期。",
                                 title, cno, overdue, soon);
                        snprintf(actJson, sizeof(actJson), "{\"type\":\"open_deadlines\",\"case_id\":\"%s\"}", cid);
                        snprintf(seed, sizeof(seed), "brain_deadline|%s|%s", cid, at);
                        inboxId = BCreateInbox(cid, "deadline_alert", "brain_deadline", title2, msg, 1, actJson, seed);
                        if (inboxId) {
                            char* iid = _strdup(inboxId);
                            NewId("bact", actId, sizeof(actId));
                            snprintf(undo, sizeof(undo), "{\"kind\":\"inbox\",\"id\":\"%s\"}", iid);
                            snprintf(result, sizeof(result), "{\"inbox_id\":\"%s\"}", iid);
                            BInsertActionRow(actId, decId, cid, "notify", title2, msg, "proactive_inbox", iid, "done", 1, undo, result, actor, at);
                            cJSON_AddStringToObject(pi, "status", "done");
                            cJSON_AddStringToObject(pi, "action_id", actId);
                            {
                                cJSON* ao = cJSON_CreateObject();
                                cJSON_AddStringToObject(ao, "id", actId);
                                cJSON_AddStringToObject(ao, "action_type", "notify");
                                cJSON_AddStringToObject(ao, "title", title2);
                                cJSON_AddStringToObject(ao, "status", "done");
                                cJSON_AddNumberToObject(ao, "reversible", 1);
                                cJSON_AddStringToObject(ao, "target_type", "proactive_inbox");
                                cJSON_AddStringToObject(ao, "target_id", iid);
                                cJSON_AddStringToObject(ao, "result_summary", "已推送期限预警");
                                cJSON_AddItemToArray(actionsOut, ao);
                            }
                            execCount++;
                            free(iid);
                        } else {
                            cJSON_AddStringToObject(pi, "status", "exists");
                        }
                    } else {
                        cJSON_AddStringToObject(pi, "status", "suggested");
                    }
                    handled = 1;
                } else if (!strcmp(atype, "doc_draft")) {
                    if (!st.auto_doc) {
                        cJSON_AddStringToObject(pi, "status", "suggested");
                        handled = 1;
                    } else if (strcmp(st.auto_level, "full") != 0) {
                        /* 安全级：生成待确认动作（去重） */
                        int dup = DbInt("SELECT COUNT(*) FROM brain_actions WHERE case_id=? AND action_type='doc_draft' AND status='pending_confirm' AND target_id=?", (const char*[]){ cid, target[0] ? target : "案件分析报告" }, 2);
                        if (!dup && pendCount < 3) {
                            NewId("bact", actId, sizeof(actId));
                            snprintf(detail, sizeof(detail), "%s（拟起草：%s）", why, target[0] ? target : "文书草稿");
                            BInsertActionRow(actId, decId, cid, "doc_draft", ptitle, why, "doc_type", target[0] ? target : "案件分析报告", "pending_confirm", 1, "{}", "{}", actor, at);
                            cJSON_AddStringToObject(pi, "status", "pending_confirm");
                            cJSON_AddStringToObject(pi, "action_id", actId);
                            {
                                cJSON* ao = cJSON_CreateObject();
                                cJSON_AddStringToObject(ao, "id", actId);
                                cJSON_AddStringToObject(ao, "action_type", "doc_draft");
                                cJSON_AddStringToObject(ao, "title", ptitle);
                                cJSON_AddStringToObject(ao, "status", "pending_confirm");
                                cJSON_AddNumberToObject(ao, "reversible", 1);
                                cJSON_AddStringToObject(ao, "target_type", "doc_type");
                                cJSON_AddStringToObject(ao, "target_id", target[0] ? target : "案件分析报告");
                                cJSON_AddStringToObject(ao, "result_summary", "等待人工确认后起草文书");
                                cJSON_AddItemToArray(pendingOut, ao);
                                cJSON_AddItemToArray(actionsOut, cJSON_Duplicate(ao, 1));
                            }
                            pendCount++;
                        } else {
                            cJSON_AddStringToObject(pi, "status", "pending_confirm");
                        }
                        handled = 1;
                    } else if (st.auto_level && !strcmp(st.auto_level, "full")) {
                        char* did = BCreateDocDraft(cid, target[0] ? target : "案件分析报告", "（自主大脑草稿）", why, actor, at);
                        if (did && execCount < 6) {
                            NewId("bact", actId, sizeof(actId));
                            snprintf(undo, sizeof(undo), "{\"kind\":\"document\",\"id\":\"%s\"}", did);
                            snprintf(result, sizeof(result), "{\"document_id\":\"%s\"}", did);
                            BInsertActionRow(actId, decId, cid, "doc_draft", ptitle, why, "document", did, "done", 1, undo, result, actor, at);
                            XuCaseEvent(cid, actor, "自主起草文书", target[0] ? target : "文书");
                            cJSON_AddStringToObject(pi, "status", "done");
                            cJSON_AddStringToObject(pi, "action_id", actId);
                            {
                                cJSON* ao = cJSON_CreateObject();
                                cJSON_AddStringToObject(ao, "id", actId);
                                cJSON_AddStringToObject(ao, "action_type", "doc_draft");
                                cJSON_AddStringToObject(ao, "title", ptitle);
                                cJSON_AddStringToObject(ao, "status", "done");
                                cJSON_AddNumberToObject(ao, "reversible", 1);
                                cJSON_AddStringToObject(ao, "target_type", "document");
                                cJSON_AddStringToObject(ao, "target_id", did);
                                cJSON_AddStringToObject(ao, "result_summary", "已起草文书草稿");
                                cJSON_AddItemToArray(actionsOut, ao);
                            }
                            execCount++;
                            free(did);
                        } else if (did) free(did);
                        handled = 1;
                    }
                } else if (!strcmp(atype, "swarm_trigger")) {
                    if (!st.auto_swarm) {
                        cJSON_AddStringToObject(pi, "status", "suggested");
                        handled = 1;
                    } else {
                        int runNow = !strcmp(st.auto_level, "full") && execCount < 6;
                        if (!runNow) {
                            int dup = DbInt("SELECT COUNT(*) FROM brain_actions WHERE case_id=? AND action_type='swarm_trigger' AND status='pending_confirm' AND target_id=?", (const char*[]){ cid, key }, 2);
                            if (!dup && pendCount < 3) {
                                NewId("bact", actId, sizeof(actId));
                                BInsertActionRow(actId, decId, cid, "swarm_trigger", ptitle, why, "swarm", key, "pending_confirm", 0, "{}", "{}", actor, at);
                                cJSON_AddStringToObject(pi, "status", "pending_confirm");
                                cJSON_AddStringToObject(pi, "action_id", actId);
                                {
                                    cJSON* ao = cJSON_CreateObject();
                                    cJSON_AddStringToObject(ao, "id", actId);
                                    cJSON_AddStringToObject(ao, "action_type", "swarm_trigger");
                                    cJSON_AddStringToObject(ao, "title", ptitle);
                                    cJSON_AddStringToObject(ao, "status", "pending_confirm");
                                    cJSON_AddNumberToObject(ao, "reversible", 0);
                                    cJSON_AddStringToObject(ao, "target_type", "swarm");
                                    cJSON_AddStringToObject(ao, "target_id", key);
                                    cJSON_AddStringToObject(ao, "result_summary", "等待人工确认后发起蜂群研判");
                                    cJSON_AddItemToArray(pendingOut, ao);
                                    cJSON_AddItemToArray(actionsOut, cJSON_Duplicate(ao, 1));
                                }
                                pendCount++;
                            } else cJSON_AddStringToObject(pi, "status", "pending_confirm");
                            handled = 1;
                        } else {
                            char runId[96] = "", err[200] = "";
                            int ok = BLaunchSwarm(cid, why, actor, runId, sizeof(runId), err, sizeof(err));
                            if (ok) {
                                NewId("bact", actId, sizeof(actId));
                                snprintf(undo, sizeof(undo), "{\"kind\":\"swarm_run\",\"id\":\"%s\"}", runId);
                                snprintf(result, sizeof(result), "{\"run_id\":\"%s\"}", runId);
                                BInsertActionRow(actId, decId, cid, "swarm_trigger", ptitle, why, "swarm", runId, "done", 1, undo, result, actor, at);
                                XuCaseEvent(cid, actor, "自主发起蜂群研判", ptitle);
                                cJSON_AddStringToObject(pi, "status", "done");
                                cJSON_AddStringToObject(pi, "action_id", actId);
                                {
                                    cJSON* ao = cJSON_CreateObject();
                                    cJSON_AddStringToObject(ao, "id", actId);
                                    cJSON_AddStringToObject(ao, "action_type", "swarm_trigger");
                                    cJSON_AddStringToObject(ao, "title", ptitle);
                                    cJSON_AddStringToObject(ao, "status", "done");
                                    cJSON_AddNumberToObject(ao, "reversible", 1);
                                    cJSON_AddStringToObject(ao, "target_type", "swarm");
                                    cJSON_AddStringToObject(ao, "target_id", runId);
                                    cJSON_AddStringToObject(ao, "result_summary", "已发起蜂群研判");
                                    cJSON_AddItemToArray(actionsOut, ao);
                                }
                                execCount++;
                            } else {
                                cJSON_AddStringToObject(pi, "status", "failed");
                                NewId("bact", actId, sizeof(actId));
                                snprintf(result, sizeof(result), "{\"error\":\"%s\"}", err[0] ? err : "蜂群启动失败");
                                BInsertActionRow(actId, decId, cid, "swarm_trigger", ptitle, why, "swarm", "", "failed", 0, "{}", result, actor, at);
                            }
                            handled = 1;
                        }
                    }
                } else if (!strcmp(atype, "link_scan")) {
                    if (!st.auto_link) {
                        cJSON_AddStringToObject(pi, "status", "suggested");
                        handled = 1;
                    } else {
                        int runNow = !strcmp(st.auto_level, "full") && execCount < 6;
                        if (!runNow) {
                            int dup = DbInt("SELECT COUNT(*) FROM brain_actions WHERE case_id=? AND action_type='link_scan' AND status='pending_confirm' AND target_id=?", (const char*[]){ cid, key }, 2);
                            if (!dup && pendCount < 3) {
                                NewId("bact", actId, sizeof(actId));
                                BInsertActionRow(actId, decId, cid, "link_scan", ptitle, why, "link", key, "pending_confirm", 0, "{}", "{}", actor, at);
                                cJSON_AddStringToObject(pi, "status", "pending_confirm");
                                cJSON_AddStringToObject(pi, "action_id", actId);
                                {
                                    cJSON* ao = cJSON_CreateObject();
                                    cJSON_AddStringToObject(ao, "id", actId);
                                    cJSON_AddStringToObject(ao, "action_type", "link_scan");
                                    cJSON_AddStringToObject(ao, "title", ptitle);
                                    cJSON_AddStringToObject(ao, "status", "pending_confirm");
                                    cJSON_AddNumberToObject(ao, "reversible", 0);
                                    cJSON_AddStringToObject(ao, "target_type", "link");
                                    cJSON_AddStringToObject(ao, "target_id", key);
                                    cJSON_AddStringToObject(ao, "result_summary", "等待人工确认后跨案扫描");
                                    cJSON_AddItemToArray(pendingOut, ao);
                                    cJSON_AddItemToArray(actionsOut, cJSON_Duplicate(ao, 1));
                                }
                                pendCount++;
                            } else cJSON_AddStringToObject(pi, "status", "pending_confirm");
                            handled = 1;
                        } else {
                            char* sj = XzLinkScanJson(cid, actor, "brain");
                            cJSON* sr = sj ? cJSON_Parse(sj) : NULL;
                            if (sr && XuJBool(sr, "ok", 0)) {
                                NewId("bact", actId, sizeof(actId));
                                snprintf(result, sizeof(result), "{\"scan_id\":\"%s\",\"candidates\":%d}", XuJStr(sr, "scan_id"), XuJInt(sr, "candidates_count", 0));
                                BInsertActionRow(actId, decId, cid, "link_scan", ptitle, why, "link_scan", XuJStr(sr, "scan_id"), "done", 0, "{}", result, actor, at);
                                cJSON_AddStringToObject(pi, "status", "done");
                                cJSON_AddStringToObject(pi, "action_id", actId);
                                {
                                    cJSON* ao = cJSON_CreateObject();
                                    cJSON_AddStringToObject(ao, "id", actId);
                                    cJSON_AddStringToObject(ao, "action_type", "link_scan");
                                    cJSON_AddStringToObject(ao, "title", ptitle);
                                    cJSON_AddStringToObject(ao, "status", "done");
                                    cJSON_AddNumberToObject(ao, "reversible", 0);
                                    cJSON_AddStringToObject(ao, "target_type", "link_scan");
                                    cJSON_AddStringToObject(ao, "target_id", XuJStr(sr, "scan_id"));
                                    cJSON_AddStringToObject(ao, "result_summary", "已完成跨案扫描");
                                    cJSON_AddItemToArray(actionsOut, ao);
                                }
                                execCount++;
                            } else {
                                cJSON_AddStringToObject(pi, "status", "failed");
                            }
                            if (sr) cJSON_Delete(sr);
                            if (sj) free(sj);
                            handled = 1;
                        }
                    }
                } else if (!strcmp(atype, "memory_sync")) {
                    if (st.auto_memory) {
                        char msg[300] = "";
                        if (BMemorySync(cid, actor, msg, sizeof(msg)) && execCount < 6) {
                            NewId("bact", actId, sizeof(actId));
                            BInsertActionRow(actId, decId, cid, "memory_sync", ptitle, why, "memory", cid, "done", 0, "{}", "{\"ok\":true}", actor, at);
                            cJSON_AddStringToObject(pi, "status", "done");
                            cJSON_AddStringToObject(pi, "action_id", actId);
                            {
                                cJSON* ao = cJSON_CreateObject();
                                cJSON_AddStringToObject(ao, "id", actId);
                                cJSON_AddStringToObject(ao, "action_type", "memory_sync");
                                cJSON_AddStringToObject(ao, "title", ptitle);
                                cJSON_AddStringToObject(ao, "status", "done");
                                cJSON_AddNumberToObject(ao, "reversible", 0);
                                cJSON_AddStringToObject(ao, "target_type", "memory");
                                cJSON_AddStringToObject(ao, "target_id", cid);
                                cJSON_AddStringToObject(ao, "result_summary", "已同步记忆索引");
                                cJSON_AddItemToArray(actionsOut, ao);
                            }
                            execCount++;
                        } else {
                            cJSON_AddStringToObject(pi, "status", "failed");
                        }
                    } else {
                        cJSON_AddStringToObject(pi, "status", "suggested");
                    }
                    handled = 1;
                }
                if (!handled) cJSON_AddStringToObject(pi, "status", "suggested");
            }
            (void)noDocs;
        }

        /* 4) 生成简报 */
        {
            cJSON* it;
            char scoreTxt[64];
            snprintf(scoreTxt, sizeof(scoreTxt), "%.1f", XuJNum(healthJ, "score", 0));
            snprintf(briefTitle, sizeof(briefTitle), "案件自主侦查简报 · %s（%s）", title, cno);
            XuBufAddF(&brief, "# %s\n\n- 生成时间：%s\n- 触发方式：%s\n- 决策编号：%s\n\n", briefTitle, at, trigger, decId);
            XuBufAdd(&brief, "## 一、态势概览\n\n");
            XuBufAddF(&brief, "- 健康度：%s / 100（%s 级 · %s）\n", scoreTxt, XuJStr(healthJ, "grade"), XuJStr(healthJ, "grade_label"));
            XuBufAddF(&brief, "- 证据 %.0f 件｜文书 %.0f 份（草稿 %.0f）｜期限未结 %.0f（超期 %.0f，7日内 %.0f）\n",
                      XuJNum(metrics, "evTotal", 0), XuJNum(metrics, "docTotal", 0), XuJNum(metrics, "docDraft", 0),
                      XuJNum(metrics, "dlPending", 0), XuJNum(metrics, "dlOverdue", 0), XuJNum(metrics, "dlSoon", 0));
            XuBufAddF(&brief, "- 人员 %.0f｜时间线事件 %.0f｜现场标注 %.0f｜监控分析 %.0f｜蜂群研判 %.0f｜待办未完成 %.0f｜未解决矛盾 %.0f\n\n",
                      XuJNum(metrics, "perTotal", 0), XuJNum(metrics, "evtTotal", 0), XuJNum(metrics, "annTotal", 0),
                      XuJNum(metrics, "svAnalyses", 0), XuJNum(metrics, "swarmRuns", 0), XuJNum(metrics, "todoOpen", 0), XuJNum(metrics, "memOpenConf", 0));
            XuBufAdd(&brief, "## 二、关键变化\n\n");
            cJSON_ArrayForEach(it, changes) {
                if (cJSON_IsString(it) && it->valuestring) XuBufAddF(&brief, "- %s\n", it->valuestring);
            }
            XuBufAdd(&brief, "\n## 三、风险与缺口（前 6 项，含真实引用）\n\n");
            {
                int shown = 0, pass;
                for (pass = 0; pass < 2 && shown < 6; pass++) {
                    cJSON_ArrayForEach(it, issueList) {
                        const char* sev = XuJStr(it, "severity");
                        int rank = BSevRank(sev);
                        char tmp[700];
                        if (shown >= 6) break;
                        if (pass == 0 && rank > 1) continue;
                        if (pass == 1 && rank <= 1) continue;
                        snprintf(tmp, sizeof(tmp), "- **[%s] %s**：%s（建议：%s）\n", sev, XuJStr(it, "title"), XuJStr(it, "detail"), XuJStr(it, "suggestion"));
                        XuBufAdd(&brief, tmp);
                        {
                            cJSON* refs = cJSON_GetObjectItemCaseSensitive(it, "refs");
                            cJSON* rf;
                            int first = 1;
                            cJSON_ArrayForEach(rf, refs) {
                                if (cJSON_IsString(rf) && rf->valuestring && rf->valuestring[0]) {
                                    XuBufAddF(&brief, "  引用：`%s`", rf->valuestring);
                                    {
                                        int exists = 0;
                                        cJSON* rr;
                                        cJSON_ArrayForEach(rr, refsArr) if (cJSON_IsString(rr) && !strcmp(rr->valuestring, rf->valuestring)) { exists = 1; break; }
                                        if (!exists && cJSON_GetArraySize(refsArr) < 16) cJSON_AddItemToArray(refsArr, cJSON_CreateString(rf->valuestring));
                                    }
                                    first = 0;
                                }
                            }
                            if (!first) XuBufAdd(&brief, "\n");
                        }
                        shown++;
                    }
                }
                if (shown == 0) XuBufAdd(&brief, "- 暂无未解决风险与缺口\n");
            }
            XuBufAdd(&brief, "\n## 四、本轮自主动作\n\n");
            {
                int nAct = 0;
                cJSON_ArrayForEach(it, actionsOut) {
                    const char* stt = XuJStr(it, "status");
                    XuBufAddF(&brief, "- %s：%s（%s）\n", stt && !strcmp(stt, "pending_confirm") ? "待人工确认" : (!strcmp(stt, "done") ? "已自动执行" : stt),
                              XuJStr(it, "title"), XuJStr(it, "result_summary"));
                    nAct++;
                }
                if (nAct == 0) XuBufAdd(&brief, "- 本轮仅评估与规划，未执行/生成动作（可在设置中开启自动转待办、自动提醒等）\n");
            }
            XuBufAdd(&brief, "\n## 五、下一步建议（侦查计划）\n\n");
            {
                cJSON* pi;
                int n = 0;
                cJSON_ArrayForEach(pi, planItems) {
                    if (n++ >= 8) break;
                    {
                        char tmp[600];
                        snprintf(tmp, sizeof(tmp), "%d. **[P%d] %s**（%s）— %s\n", n, (int)XuJNum(pi, "priority", 2), XuJStr(pi, "title"), XuJStr(pi, "status"), XuJStr(pi, "why"));
                        XuBufAdd(&brief, tmp);
                    }
                }
                if (n == 0) XuBufAdd(&brief, "1. 当前数据完整，保持例行巡检与期限跟踪。\n");
            }
            XuBufAddF(&brief, "\n---\n本简报由犀照自主侦查大脑依据本机 SQLite 真实业务数据生成（决策 %s，规则引擎，%s），所列动作已写入审计链，可追溯/确认/回滚。\n",
                      decId, aiUsed ? "含 AI 辅助" : "本次未调用外部 AI");
        }
        (void)issueCount;

        /* 5) 落库：计划 / 决策 / 简报 / 状态 / 推送 */
        {
            char *pj = cJSON_PrintUnformatted(planItems);
            char *cj = cJSON_PrintUnformatted(changes);
            char *aj = cJSON_PrintUnformatted(actionsOut);
            char *mj = cJSON_PrintUnformatted(metrics);
            char summary[300], planTitle[260];
            cJSON* assessment = cJSON_CreateObject();
            cJSON* healthBrief = cJSON_CreateObject();
            char *hj;
            cJSON_AddNumberToObject(healthBrief, "score", XuJNum(healthJ, "score", 0));
            cJSON_AddStringToObject(healthBrief, "grade", XuJStr(healthJ, "grade"));
            cJSON_AddStringToObject(healthBrief, "grade_label", XuJStr(healthJ, "grade_label"));
            {
                cJSON* iss = cJSON_GetObjectItemCaseSensitive(healthJ, "issues");
                cJSON* copy = cJSON_CreateArray();
                int cnt = 0;
                cJSON* it;
                cJSON_ArrayForEach(it, iss) {
                    if (cnt++ >= 8) break;
                    cJSON_AddItemToArray(copy, cJSON_Duplicate(it, 1));
                }
                cJSON_AddItemToObject(healthBrief, "issues", copy);
            }
            cJSON_AddItemToObject(assessment, "health", healthBrief);
            cJSON_AddItemToObject(assessment, "metrics", cJSON_Duplicate(metrics, 1));
            cJSON_AddStringToObject(assessment, "trigger", trigger);
            cJSON_AddStringToObject(assessment, "fingerprint", fp);
            cJSON_AddNumberToObject(assessment, "issue_count", issueCount);
            hj = cJSON_PrintUnformatted(assessment);

            NewId("bpl", planId, sizeof(planId));
            NewId("bbr", briefId, sizeof(briefId));
            NowStr(at, sizeof(at));
            snprintf(planTitle, sizeof(planTitle), "%s 侦查计划", title);
            snprintf(summary, sizeof(summary), "共 %d 项，已执行/待确认 %d 项", cJSON_GetArraySize(planItems), cJSON_GetArraySize(actionsOut));
            DbRun("UPDATE brain_plans SET status='archived',updated_at=? WHERE case_id=? AND status='active'", (const char*[]){ at, cid }, 2);
            DbRun("INSERT INTO brain_plans(id,case_id,title,summary,items_json,fp,status,created_at,updated_at) VALUES(?,?,?,?,?,?, 'active',?,?)",
                  (const char*[]){ planId, cid, planTitle, summary, pj ? pj : "[]", fp, at, at }, 8);

            Sha256Hex(brief.p ? brief.p : "", briefTextHash);
            {
                char seed[500];
                snprintf(seed, sizeof(seed), "brain_brief|%s|%s", cid, fp);
                Sha256Hex(seed, briefHash);
            }

            /* 主动推送（去重、静默频率） */
            {
                int canPush = st.notify != 0;
                if (canPush) {
                    int mins = BNowSinceMinutes(st.last_notified_at);
                    if (st.quiet_minutes > 0 && mins < st.quiet_minutes) canPush = 0;
                }
                if (canPush) {
                    char msg[900], action[220], seed[300];
                    char* inboxId;
                    snprintf(msg, sizeof(msg), "案件「%s」（%s）健康度 %.1f（%s），关键变化：%s。已生成《今日案件简报》，建议按侦查计划推进。",
                             title, cno, XuJNum(healthJ, "score", 0), XuJStr(healthJ, "grade"),
                             cJSON_GetArraySize(changes) > 0 && cJSON_IsString(cJSON_GetArrayItem(changes, 0)) ? cJSON_GetArrayItem(changes, 0)->valuestring : "见简报");
                    snprintf(action, sizeof(action), "{\"type\":\"open_brain\",\"case_id\":\"%s\",\"label\":\"打开自主大脑\"}", cid);
                    snprintf(seed, sizeof(seed), "brain_brief|%s|%s", cid, briefHash);
                    inboxId = BCreateInbox(cid, "brain", "brain_auto", briefTitle, msg, 2, action, seed);
                    if (inboxId) { pushed = 1; free(inboxId); }
                }
            }
            if (pushed) {
                XuCaseEvent(cid, actor, "自主大脑", "生成今日案件简报并推送");
                Audit(actor, "BRAIN_PUSHED", "case", cid, briefId);
            }

            {
                char* rf = cJSON_PrintUnformatted(refsArr);
                DbRun("INSERT INTO brain_briefs(id,case_id,decision_id,title,content_md,changes_json,suggestions_json,refs_json,hash,pushed,created_at) VALUES(?,?,?,?,?,?,?,?,?,?,?)",
                      (const char*[]){ briefId, cid, decId, briefTitle, brief.p ? brief.p : "", cj ? cj : "[]", pj ? pj : "[]",
                                       rf ? rf : "[]", briefTextHash, pushed ? "1" : "0", at }, 11);
                if (rf) free(rf);
            }

            {
                double hs = XuJNum(healthJ, "score", 0);
                char hsb[32], el[32], psh[8], aib[8];
                snprintf(hsb, sizeof(hsb), "%.1f", hs);
                snprintf(el, sizeof(el), "%.0f", (double)GetTickCount() - elapsedStart);
                snprintf(psh, sizeof(psh), "%d", pushed);
                snprintf(aib, sizeof(aib), "%d", aiUsed);
                DbRun("INSERT INTO brain_decisions(id,case_id,trigger,fingerprint,health_score,health_grade,assessment_json,input_json,plan_id,plan_json,changes_json,actions_summary_json,brief_text,status,skipped_reason,pushed,elapsed_ms,model,ai_used,created_by,created_at) "
                      "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
                      (const char*[]){ decId, cid, trigger, fp, hsb, XuJStr(healthJ, "grade"),
                                       hj ? hj : "{}", mj ? mj : "{}", planId, pj ? pj : "[]", cj ? cj : "[]",
                                       aj ? aj : "[]", brief.p ? brief.p : "", "done", "", psh, el, "", aib, actor, at }, 21);
            }

            /* 更新 state */
            XuCopy(st.last_fp, sizeof(st.last_fp), fp);
            XuCopy(st.last_tick_at, sizeof(st.last_tick_at), at);
            XuCopy(st.last_decision_id, sizeof(st.last_decision_id), decId);
            XuCopy(st.last_brief_id, sizeof(st.last_brief_id), briefId);
            XuCopy(st.last_brief_at, sizeof(st.last_brief_at), at);
            if (pushed) XuCopy(st.last_notified_at, sizeof(st.last_notified_at), at);
            XuCopy(st.last_snapshot_json, sizeof(st.last_snapshot_json), mj ? mj : "{}");
            BSaveState(cid, &st);
            Audit(actor, "BRAIN_TICK", "case", cid, decId);

            if (hj) free(hj);
            if (pj) free(pj);
            if (cj) free(cj);
            if (aj) free(aj);
            if (mj) free(mj);
            cJSON_Delete(assessment);

            /* 组装响应 */
            {
                cJSON* o = cJSON_CreateObject();
                cJSON_AddBoolToObject(o, "ok", 1);
                cJSON_AddStringToObject(o, "case_id", cid);
                cJSON_AddStringToObject(o, "decision_id", decId);
                cJSON_AddStringToObject(o, "plan_id", planId);
                cJSON_AddStringToObject(o, "brief_id", briefId);
                cJSON_AddStringToObject(o, "trigger", trigger);
                cJSON_AddStringToObject(o, "fingerprint", fp);
                cJSON_AddNumberToObject(o, "health_score", XuJNum(healthJ, "score", 0));
                cJSON_AddStringToObject(o, "health_grade", XuJStr(healthJ, "grade"));
                cJSON_AddItemToObject(o, "metrics", cJSON_Duplicate(metrics, 1));
                cJSON_AddItemToObject(o, "changes", cJSON_Duplicate(changes, 1));
                cJSON_AddItemToObject(o, "plan", cJSON_Duplicate(planItems, 1));
                cJSON_AddItemToObject(o, "actions", actionsOut);
                cJSON_AddItemToObject(o, "pending_confirm", pendingOut);
                cJSON_AddStringToObject(o, "brief_md", brief.p ? brief.p : "");
                cJSON_AddBoolToObject(o, "pushed", pushed);
                cJSON_AddNumberToObject(o, "elapsed_ms", (double)GetTickCount() - elapsedStart);
                cJSON_AddStringToObject(o, "model", "");
                cJSON_AddBoolToObject(o, "ai_used", 0);
                cJSON_AddStringToObject(o, "message", "自主循环已完成");
                XuBufFree(&brief);
                if (healthJ) cJSON_Delete(healthJ);
                if (metrics) cJSON_Delete(metrics);
                if (oldSnap) cJSON_Delete(oldSnap);
                cJSON_Delete(changes);
                cJSON_Delete(planItems);
                cJSON_Delete(refsArr);
                if (healthStr) free(healthStr);
                cJSON_Delete(caseRow);
                free(cid);
                return XuPrint(o);
            }
        }
    }
}

/* ================= 动作查询辅助 ================= */

static char* BStateJson(const char* cid, const BState* st) {
    cJSON* o = cJSON_CreateObject();
    int pending = DbInt("SELECT COUNT(*) FROM brain_actions WHERE case_id=? AND status='pending_confirm'", (const char*[]){ cid }, 1);
    int openIssues = DbInt("SELECT COUNT(*) FROM health_issues WHERE case_id=? AND status='open'", (const char*[]){ cid }, 1);
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddStringToObject(o, "case_id", cid);
    cJSON_AddBoolToObject(o, "enabled", st->enabled ? 1 : 0);
    cJSON_AddBoolToObject(o, "paused", st->paused ? 1 : 0);
    cJSON_AddStringToObject(o, "auto_level", st->auto_level);
    cJSON_AddBoolToObject(o, "auto_swarm", st->auto_swarm ? 1 : 0);
    cJSON_AddBoolToObject(o, "auto_doc", st->auto_doc ? 1 : 0);
    cJSON_AddBoolToObject(o, "auto_link", st->auto_link ? 1 : 0);
    cJSON_AddBoolToObject(o, "auto_memory", st->auto_memory ? 1 : 0);
    cJSON_AddBoolToObject(o, "auto_todos", st->auto_todos ? 1 : 0);
    cJSON_AddBoolToObject(o, "notify", st->notify ? 1 : 0);
    cJSON_AddNumberToObject(o, "interval_sec", st->interval_sec);
    cJSON_AddNumberToObject(o, "quiet_minutes", st->quiet_minutes);
    cJSON_AddNumberToObject(o, "brief_hour", st->brief_hour);
    cJSON_AddStringToObject(o, "last_tick_at", st->last_tick_at);
    cJSON_AddStringToObject(o, "last_brief_at", st->last_brief_at);
    cJSON_AddStringToObject(o, "last_notified_at", st->last_notified_at);
    cJSON_AddStringToObject(o, "last_decision_id", st->last_decision_id);
    cJSON_AddStringToObject(o, "last_brief_id", st->last_brief_id);
    cJSON_AddNumberToObject(o, "pending_actions", pending);
    cJSON_AddNumberToObject(o, "open_issues", openIssues);
    cJSON_AddStringToObject(o, "note", "safe 级别自动执行安全可回滚动作（转待办/期限提醒/记忆同步/简报）；蜂群/文书草稿/跨案扫描需开启对应开关并人工确认，或切到 full 级别自动执行。");
    return XuPrint(o);
}

static cJSON* BParseField(cJSON* row, const char* field, int wantArray) {
    const char* s = XuJStr(row, field);
    cJSON* v = (s && s[0]) ? cJSON_Parse(s) : NULL;
    if (!v) return wantArray ? cJSON_CreateArray() : cJSON_CreateObject();
    if (wantArray && !cJSON_IsArray(v)) { cJSON_Delete(v); return cJSON_CreateArray(); }
    if (!wantArray && !cJSON_IsObject(v)) { cJSON_Delete(v); return cJSON_CreateObject(); }
    return v;
}

static cJSON* BActionRowJson(cJSON* r) {
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "id", XuJStr(r, "id"));
    cJSON_AddStringToObject(o, "decision_id", XuJStr(r, "decision_id"));
    cJSON_AddStringToObject(o, "case_id", XuJStr(r, "case_id"));
    cJSON_AddStringToObject(o, "action_type", XuJStr(r, "action_type"));
    cJSON_AddStringToObject(o, "title", XuJStr(r, "title"));
    cJSON_AddStringToObject(o, "detail", XuJStr(r, "detail"));
    cJSON_AddStringToObject(o, "target_type", XuJStr(r, "target_type"));
    cJSON_AddStringToObject(o, "target_id", XuJStr(r, "target_id"));
    cJSON_AddStringToObject(o, "status", XuJStr(r, "status"));
    cJSON_AddBoolToObject(o, "reversible", atoi(XuJStr(r, "reversible")) ? 1 : 0);
    cJSON_AddItemToObject(o, "undo", BParseField(r, "undo_json", 0));
    cJSON_AddItemToObject(o, "result", BParseField(r, "result_json", 0));
    cJSON_AddStringToObject(o, "note", XuJStr(r, "note"));
    cJSON_AddStringToObject(o, "created_by", XuJStr(r, "created_by"));
    cJSON_AddStringToObject(o, "created_at", XuJStr(r, "created_at"));
    cJSON_AddStringToObject(o, "updated_at", XuJStr(r, "updated_at"));
    cJSON_AddStringToObject(o, "confirmed_by", XuJStr(r, "confirmed_by"));
    cJSON_AddStringToObject(o, "confirmed_at", XuJStr(r, "confirmed_at"));
    cJSON_AddStringToObject(o, "reverted_by", XuJStr(r, "reverted_by"));
    cJSON_AddStringToObject(o, "reverted_at", XuJStr(r, "reverted_at"));
    return o;
}

static cJSON* BDecisionRowJson(cJSON* r, int full) {
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "id", XuJStr(r, "id"));
    cJSON_AddStringToObject(o, "case_id", XuJStr(r, "case_id"));
    cJSON_AddStringToObject(o, "trigger", XuJStr(r, "trigger"));
    cJSON_AddStringToObject(o, "fingerprint", XuJStr(r, "fingerprint"));
    cJSON_AddNumberToObject(o, "health_score", atof(XuJStr(r, "health_score")));
    cJSON_AddStringToObject(o, "health_grade", XuJStr(r, "health_grade"));
    cJSON_AddStringToObject(o, "status", XuJStr(r, "status"));
    cJSON_AddStringToObject(o, "skipped_reason", XuJStr(r, "skipped_reason"));
    cJSON_AddBoolToObject(o, "pushed", atoi(XuJStr(r, "pushed")) ? 1 : 0);
    cJSON_AddStringToObject(o, "created_by", XuJStr(r, "created_by"));
    cJSON_AddStringToObject(o, "created_at", XuJStr(r, "created_at"));
    cJSON_AddStringToObject(o, "plan_id", XuJStr(r, "plan_id"));
    cJSON_AddNumberToObject(o, "elapsed_ms", atof(XuJStr(r, "elapsed_ms")));
    cJSON_AddBoolToObject(o, "ai_used", atoi(XuJStr(r, "ai_used")) ? 1 : 0);
    if (full) {
        cJSON_AddItemToObject(o, "assessment", BParseField(r, "assessment_json", 0));
        cJSON_AddItemToObject(o, "metrics", BParseField(r, "input_json", 0));
        cJSON_AddItemToObject(o, "plan", BParseField(r, "plan_json", 1));
        cJSON_AddItemToObject(o, "changes", BParseField(r, "changes_json", 1));
        cJSON_AddItemToObject(o, "actions_summary", BParseField(r, "actions_summary_json", 1));
        cJSON_AddStringToObject(o, "brief_md", XuJStr(r, "brief_text"));
    }
    return o;
}

/* ================= 动作实现 ================= */

char* XzBrainAction(const char* name, cJSON* args, const char* user) {
    const char* u = (user && user[0]) ? user : "admin";
    if (!name || strncmp(name, "case.brain.", 11) != 0) return NULL;
    if (!g_db) return XuFail("数据库未就绪");
    BEnsureTables();
    XzHealthEnsureTables();

    if (!strcmp(name, "case.brain.tick") || !strcmp(name, "case.brain.run") || !strcmp(name, "case.brain.tick_now")) {
        const char* cin = XuJStr(args, "case_id");
        const char* trg = XuJStr(args, "trigger");
        int force = XuJBool(args, "force", 1);
        if (!cin[0]) cin = XuJStr(args, "id");
        if (!cin[0]) return XuFail("缺少 case_id");
        return BBrainTick(cin, trg[0] ? trg : "manual", force, 0, u);
    }
    if (!strcmp(name, "case.brain.status")) {
        const char* cin = XuJStr(args, "case_id");
        char* cid;
        BState st;
        cJSON* o;
        if (!cin[0]) cin = XuJStr(args, "id");
        if (!cin[0]) return XuFail("缺少 case_id");
        cid = XuResolveCaseId(cin);
        if (!cid) return XuFail("案件不存在");
        BLoadState(cid, &st, 1);
        {
            char* js = BStateJson(cid, &st);
            cJSON* base = (js && js[0]) ? cJSON_Parse(js) : NULL;
            free(js);
            if (!base) { free(cid); return XuFail("状态序列化失败"); }
            o = base;
        }
        {
            cJSON* lb = XuQ1("SELECT id,title,substr(content_md,1,320) preview,created_at,pushed,hash FROM brain_briefs WHERE case_id=? ORDER BY created_at DESC, rowid DESC LIMIT 1", cid, NULL, NULL);
            cJSON* ld = XuQ1("SELECT id,trigger,health_score,health_grade,pushed,created_at FROM brain_decisions WHERE case_id=? ORDER BY created_at DESC, rowid DESC LIMIT 1", cid, NULL, NULL);
            if (lb) cJSON_AddItemToObject(o, "latest_brief", lb);
            else cJSON_AddNullToObject(o, "latest_brief");
            if (ld) cJSON_AddItemToObject(o, "latest_decision", ld);
            else cJSON_AddNullToObject(o, "latest_decision");
        }
        cJSON_AddNumberToObject(o, "plan_count", DbInt("SELECT COUNT(*) FROM brain_plans WHERE case_id=?", (const char*[]){ cid }, 1));
        cJSON_AddNumberToObject(o, "decision_count", DbInt("SELECT COUNT(*) FROM brain_decisions WHERE case_id=?", (const char*[]){ cid }, 1));
        cJSON_AddNumberToObject(o, "brief_count", DbInt("SELECT COUNT(*) FROM brain_briefs WHERE case_id=?", (const char*[]){ cid }, 1));
        free(cid);
        return XuPrint(o);
    }
    if (!strcmp(name, "case.brain.plan")) {
        const char* cin = XuJStr(args, "case_id");
        char* cid;
        cJSON* row;
        cJSON* o;
        if (!cin[0]) return XuFail("缺少 case_id");
        cid = XuResolveCaseId(cin);
        if (!cid) return XuFail("案件不存在");
        row = XuQ1("SELECT * FROM brain_plans WHERE case_id=? AND status='active' ORDER BY created_at DESC, rowid DESC LIMIT 1", cid, NULL, NULL);
        o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "case_id", cid);
        if (row) {
            cJSON* plan = cJSON_CreateObject();
            cJSON_AddStringToObject(plan, "id", XuJStr(row, "id"));
            cJSON_AddStringToObject(plan, "title", XuJStr(row, "title"));
            cJSON_AddStringToObject(plan, "summary", XuJStr(row, "summary"));
            cJSON_AddStringToObject(plan, "status", XuJStr(row, "status"));
            cJSON_AddStringToObject(plan, "created_at", XuJStr(row, "created_at"));
            cJSON_AddStringToObject(plan, "updated_at", XuJStr(row, "updated_at"));
            cJSON_AddItemToObject(plan, "items", BParseField(row, "items_json", 1));
            cJSON_AddItemToObject(o, "plan", plan);
            cJSON_Delete(row);
        } else {
            cJSON_AddNullToObject(o, "plan");
            cJSON_AddStringToObject(o, "message", "尚未生成侦查计划，请先运行一轮自主循环");
        }
        cJSON_AddNumberToObject(o, "historical_plans", DbInt("SELECT COUNT(*) FROM brain_plans WHERE case_id=? AND status='archived'", (const char*[]){ cid }, 1));
        free(cid);
        return XuPrint(o);
    }
    if (!strcmp(name, "case.brain.briefs")) {
        const char* cin = XuJStr(args, "case_id");
        int limit = XuJInt(args, "limit", 20);
        char* cid;
        cJSON* rows;
        cJSON* o;
        if (!cin[0]) return XuFail("缺少 case_id");
        cid = XuResolveCaseId(cin);
        if (!cid) return XuFail("案件不存在");
        if (limit < 1) limit = 1;
        if (limit > 100) limit = 100;
        {
            char sql[400];
            snprintf(sql, sizeof(sql), "SELECT id,decision_id,title,substr(content_md,1,300) preview,hash,pushed,created_at FROM brain_briefs WHERE case_id=? ORDER BY created_at DESC, rowid DESC LIMIT %d", limit);
            rows = XuQ(sql, cid, NULL, NULL, 0);
        }
        o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "case_id", cid);
        cJSON_AddItemToObject(o, "briefs", rows);
        free(cid);
        return XuPrint(o);
    }
    if (!strcmp(name, "case.brain.brief")) {
        const char* bid = XuJStr(args, "brief_id");
        const char* cin = XuJStr(args, "case_id");
        cJSON* row = NULL;
        cJSON* o;
        if (bid[0]) {
            row = XuQ1("SELECT * FROM brain_briefs WHERE id=?", bid, NULL, NULL);
        } else {
            char* cid;
            if (!cin[0]) return XuFail("缺少 case_id 或 brief_id");
            cid = XuResolveCaseId(cin);
            if (!cid) return XuFail("案件不存在");
            row = XuQ1("SELECT * FROM brain_briefs WHERE case_id=? ORDER BY created_at DESC, rowid DESC LIMIT 1", cid, NULL, NULL);
            free(cid);
        }
        if (!row) return XuFail("简报不存在");
        o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "id", XuJStr(row, "id"));
        cJSON_AddStringToObject(o, "case_id", XuJStr(row, "case_id"));
        cJSON_AddStringToObject(o, "decision_id", XuJStr(row, "decision_id"));
        cJSON_AddStringToObject(o, "title", XuJStr(row, "title"));
        cJSON_AddStringToObject(o, "content_md", XuJStr(row, "content_md"));
        cJSON_AddItemToObject(o, "changes", BParseField(row, "changes_json", 1));
        cJSON_AddItemToObject(o, "suggestions", BParseField(row, "suggestions_json", 1));
        cJSON_AddItemToObject(o, "refs", BParseField(row, "refs_json", 1));
        cJSON_AddStringToObject(o, "hash", XuJStr(row, "hash"));
        cJSON_AddBoolToObject(o, "pushed", atoi(XuJStr(row, "pushed")) ? 1 : 0);
        cJSON_AddStringToObject(o, "created_at", XuJStr(row, "created_at"));
        cJSON_Delete(row);
        return XuPrint(o);
    }
    if (!strcmp(name, "case.brain.decisions")) {
        const char* cin = XuJStr(args, "case_id");
        int limit = XuJInt(args, "limit", 20);
        char* cid;
        cJSON* rows;
        cJSON* arr = cJSON_CreateArray();
        cJSON* r;
        cJSON* o;
        if (!cin[0]) return XuFail("缺少 case_id");
        cid = XuResolveCaseId(cin);
        if (!cid) return XuFail("案件不存在");
        if (limit < 1) limit = 1;
        if (limit > 100) limit = 100;
        {
            char sql[400];
            snprintf(sql, sizeof(sql), "SELECT * FROM brain_decisions WHERE case_id=? ORDER BY created_at DESC, rowid DESC LIMIT %d", limit);
            rows = XuQ(sql, cid, NULL, NULL, 0);
        }
        cJSON_ArrayForEach(r, rows) cJSON_AddItemToArray(arr, BDecisionRowJson(r, 0));
        cJSON_Delete(rows);
        o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "case_id", cid);
        cJSON_AddItemToObject(o, "decisions", arr);
        free(cid);
        return XuPrint(o);
    }
    if (!strcmp(name, "case.brain.get") || !strcmp(name, "case.brain.decision")) {
        const char* did = XuJStr(args, "decision_id");
        if (!did[0]) did = XuJStr(args, "id");
        cJSON* row;
        cJSON* o;
        if (!did[0]) return XuFail("缺少 decision_id");
        row = XuQ1("SELECT * FROM brain_decisions WHERE id=?", did, NULL, NULL);
        if (!row) return XuFail("决策记录不存在");
        o = BDecisionRowJson(row, 1);
        cJSON_AddBoolToObject(o, "ok", 1);
        {
            cJSON* acts = XuQ("SELECT * FROM brain_actions WHERE decision_id=? ORDER BY created_at, rowid", did, NULL, NULL, 0);
            cJSON* arr = cJSON_CreateArray();
            cJSON* a;
            cJSON_ArrayForEach(a, acts) cJSON_AddItemToArray(arr, BActionRowJson(a));
            cJSON_Delete(acts);
            cJSON_AddItemToObject(o, "actions", arr);
        }
        {
            cJSON* br = XuQ1("SELECT id,title,hash,pushed,created_at FROM brain_briefs WHERE decision_id=? ORDER BY created_at DESC LIMIT 1", did, NULL, NULL);
            if (br) cJSON_AddItemToObject(o, "brief", br);
            else cJSON_AddNullToObject(o, "brief");
        }
        cJSON_Delete(row);
        return XuPrint(o);
    }
    if (!strcmp(name, "case.brain.actions")) {
        const char* did = XuJStr(args, "decision_id");
        const char* cin = XuJStr(args, "case_id");
        const char* stt = XuJStr(args, "status");
        int limit = XuJInt(args, "limit", 100);
        cJSON* rows;
        cJSON* arr = cJSON_CreateArray();
        cJSON* r;
        cJSON* o = cJSON_CreateObject();
        char* cid = NULL;
        if (cin[0]) {
            cid = XuResolveCaseId(cin);
            if (!cid) return XuFail("案件不存在");
        }
        if (limit < 1) limit = 1;
        if (limit > 300) limit = 300;
        if (did[0]) rows = XuQ("SELECT * FROM brain_actions WHERE decision_id=? ORDER BY created_at DESC, rowid DESC", did, NULL, NULL, limit);
        else if (cid && cid[0]) {
            if (stt[0]) rows = XuQ("SELECT * FROM brain_actions WHERE case_id=? AND status=? ORDER BY created_at DESC, rowid DESC", cid, stt, NULL, limit);
            else rows = XuQ("SELECT * FROM brain_actions WHERE case_id=? ORDER BY created_at DESC, rowid DESC", cid, NULL, NULL, limit);
        } else rows = XuQ("SELECT * FROM brain_actions ORDER BY created_at DESC, rowid DESC", NULL, NULL, NULL, limit);
        cJSON_ArrayForEach(r, rows) {
            if (stt[0] && strcmp(XuJStr(r, "status"), stt)) continue;
            cJSON_AddItemToArray(arr, BActionRowJson(r));
        }
        cJSON_Delete(rows);
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddItemToObject(o, "actions", arr);
        if (cid) { cJSON_AddStringToObject(o, "case_id", cid); free(cid); }
        return XuPrint(o);
    }
    if (!strcmp(name, "case.brain.settings")) {
        const char* cin = XuJStr(args, "case_id");
        char* cid;
        BState st;
        if (!cin[0]) return XuFail("缺少 case_id");
        cid = XuResolveCaseId(cin);
        if (!cid) return XuFail("案件不存在");
        BLoadState(cid, &st, 1);
        {
            char* r = BStateJson(cid, &st);
            free(cid);
            return r;
        }
    }
    if (!strcmp(name, "case.brain.settings.save")) {
        const char* cin = XuJStr(args, "case_id");
        char* cid;
        BState st;
        char* rj;
        if (!cin[0]) return XuFail("缺少 case_id");
        cid = XuResolveCaseId(cin);
        if (!cid) return XuFail("案件不存在");
        BLoadState(cid, &st, 0);
        if (cJSON_HasObjectItem(args, "enabled")) st.enabled = XuJBool(args, "enabled", 1) ? 1 : 0;
        if (cJSON_HasObjectItem(args, "paused")) st.paused = XuJBool(args, "paused", 0) ? 1 : 0;
        if (cJSON_HasObjectItem(args, "auto_level")) {
            const char* al = XuJStr(args, "auto_level");
            XuCopy(st.auto_level, sizeof(st.auto_level), !strcmp(al, "full") ? "full" : "safe");
        }
        if (cJSON_HasObjectItem(args, "auto_swarm")) st.auto_swarm = XuJBool(args, "auto_swarm", 0) ? 1 : 0;
        if (cJSON_HasObjectItem(args, "auto_doc")) st.auto_doc = XuJBool(args, "auto_doc", 0) ? 1 : 0;
        if (cJSON_HasObjectItem(args, "auto_link")) st.auto_link = XuJBool(args, "auto_link", 0) ? 1 : 0;
        if (cJSON_HasObjectItem(args, "auto_memory")) st.auto_memory = XuJBool(args, "auto_memory", 1) ? 1 : 0;
        if (cJSON_HasObjectItem(args, "auto_todos")) st.auto_todos = XuJBool(args, "auto_todos", 1) ? 1 : 0;
        if (cJSON_HasObjectItem(args, "notify")) st.notify = XuJBool(args, "notify", 1) ? 1 : 0;
        if (cJSON_HasObjectItem(args, "interval_sec")) {
            int v = XuJInt(args, "interval_sec", 180);
            if (v < 30) v = 30;
            if (v > 3600) v = 3600;
            st.interval_sec = v;
        }
        if (cJSON_HasObjectItem(args, "quiet_minutes")) {
            int v = XuJInt(args, "quiet_minutes", 120);
            if (v < 0) v = 0;
            if (v > 1440) v = 1440;
            st.quiet_minutes = v;
        }
        if (cJSON_HasObjectItem(args, "brief_hour")) {
            int v = XuJInt(args, "brief_hour", 8);
            if (v < 0) v = 0;
            if (v > 23) v = 23;
            st.brief_hour = v;
        }
        BSaveState(cid, &st);
        Audit(u, "BRAIN_SETTINGS", "case", cid, "settings saved");
        rj = BStateJson(cid, &st);
        free(cid);
        return rj;
    }
    if (!strcmp(name, "case.brain.pause") || !strcmp(name, "case.brain.resume")) {
        const char* cin = XuJStr(args, "case_id");
        char* cid;
        BState st;
        char* rj;
        if (!cin[0]) return XuFail("缺少 case_id");
        cid = XuResolveCaseId(cin);
        if (!cid) return XuFail("案件不存在");
        BLoadState(cid, &st, 1);
        st.paused = !strcmp(name, "case.brain.pause") ? 1 : 0;
        BSaveState(cid, &st);
        Audit(u, st.paused ? "BRAIN_PAUSED" : "BRAIN_RESUMED", "case", cid, "");
        rj = BStateJson(cid, &st);
        free(cid);
        return rj;
    }
    if (!strcmp(name, "case.brain.action.confirm")) {
        const char* aid = XuJStr(args, "action_id");
        if (!aid[0]) aid = XuJStr(args, "id");
        if (!aid[0]) return XuFail("缺少 action_id");
        {
            cJSON* row = XuQ1("SELECT * FROM brain_actions WHERE id=?", aid, NULL, NULL);
            char at[32];
            const char* atype;
            const char* cid;
            char result[700] = "{}", undo[300] = "{}";
            char newTarget[128] = "";
            int ok = 0, rever = 0;
            char err[240] = "";
            NowStr(at, sizeof(at));
            if (!row) return XuFail("动作不存在");
            if (strcmp(XuJStr(row, "status"), "pending_confirm")) {
                cJSON* o = cJSON_CreateObject();
                cJSON_AddBoolToObject(o, "ok", 0);
                cJSON_AddStringToObject(o, "message", "该动作当前不是待确认状态");
                cJSON_AddStringToObject(o, "status", XuJStr(row, "status"));
                cJSON_Delete(row);
                return XuPrint(o);
            }
            atype = XuJStr(row, "action_type");
            cid = XuJStr(row, "case_id");
            XuCopy(newTarget, sizeof(newTarget), XuJStr(row, "target_id"));
            if (!strcmp(atype, "swarm_trigger")) {
                char runId[96] = "";
                ok = BLaunchSwarm(cid, XuJStr(row, "detail")[0] ? XuJStr(row, "detail") : XuJStr(row, "title"), u, runId, sizeof(runId), err, sizeof(err));
                if (ok) {
                    rever = 1;
                    XuCopy(newTarget, sizeof(newTarget), runId);
                    snprintf(undo, sizeof(undo), "{\"kind\":\"swarm_run\",\"id\":\"%s\"}", runId);
                    snprintf(result, sizeof(result), "{\"run_id\":\"%s\"}", runId);
                }
            } else if (!strcmp(atype, "doc_draft")) {
                char docId[64];
                char why[600];
                char* did;
                snprintf(why, sizeof(why), "%s", XuJStr(row, "detail"));
                did = BCreateDocDraft(cid, newTarget[0] ? newTarget : "案件分析报告", "（自主大脑草稿）", why, u, at);
                if (did) {
                    XuCopy(docId, sizeof(docId), did);
                    free(did);
                    ok = 1; rever = 1;
                    XuCopy(newTarget, sizeof(newTarget), docId);
                    snprintf(undo, sizeof(undo), "{\"kind\":\"document\",\"id\":\"%s\"}", docId);
                    snprintf(result, sizeof(result), "{\"document_id\":\"%s\"}", docId);
                }
            } else if (!strcmp(atype, "link_scan")) {
                char* sj = XzLinkScanJson(cid, u, "brain_confirm");
                cJSON* sr = sj ? cJSON_Parse(sj) : NULL;
                if (sr && XuJBool(sr, "ok", 0)) {
                    ok = 1;
                    XuCopy(newTarget, sizeof(newTarget), XuJStr(sr, "scan_id"));
                    snprintf(result, sizeof(result), "{\"scan_id\":\"%s\",\"candidates\":%d}", XuJStr(sr, "scan_id"), XuJInt(sr, "candidates_count", 0));
                } else if (sr) XuCopy(err, sizeof(err), XuJStr(sr, "message"));
                else XuCopy(err, sizeof(err), "跨案扫描失败");
                if (sr) cJSON_Delete(sr);
                if (sj) free(sj);
            } else if (!strcmp(atype, "memory_sync")) {
                ok = BMemorySync(cid, u, err, sizeof(err));
                if (ok) snprintf(result, sizeof(result), "{\"ok\":true}");
            } else {
                XuCopy(err, sizeof(err), "不支持确认该类型动作");
            }
            if (ok) {
                DbRun("UPDATE brain_actions SET status='done',reversible=?,undo_json=?,result_json=?,confirmed_by=?,confirmed_at=?,updated_at=?,"
                      "target_type=CASE WHEN action_type='doc_draft' THEN 'document' WHEN action_type='swarm_trigger' THEN 'swarm' WHEN action_type='link_scan' THEN 'link_scan' ELSE target_type END,"
                      "target_id=? WHERE id=?",
                      (const char*[]){ rever ? "1" : "0", undo, result, u, at, at, newTarget, aid }, 8);
                XuCaseEvent(cid, u, "自主动作已确认", XuJStr(row, "title"));
                Audit(u, "BRAIN_ACTION_CONFIRMED", "brain_action", aid, XuJStr(row, "title"));
            } else {
                DbRun("UPDATE brain_actions SET note=?,updated_at=? WHERE id=?", (const char*[]){ err, at, aid }, 3);
            }
            {
                cJSON* fresh = XuQ1("SELECT * FROM brain_actions WHERE id=?", aid, NULL, NULL);
                cJSON* o = cJSON_CreateObject();
                cJSON_AddBoolToObject(o, "ok", ok ? 1 : 0);
                cJSON_AddStringToObject(o, "message", ok ? "动作已确认执行" : (err[0] ? err : "执行失败"));
                if (fresh) { cJSON_AddItemToObject(o, "action", BActionRowJson(fresh)); cJSON_Delete(fresh); }
                cJSON_Delete(row);
                return XuPrint(o);
            }
        }
    }
    if (!strcmp(name, "case.brain.action.reject")) {
        const char* aid = XuJStr(args, "action_id");
        const char* note = XuJStr(args, "note");
        char at[32];
        cJSON* row;
        if (!aid[0]) aid = XuJStr(args, "id");
        if (!aid[0]) return XuFail("缺少 action_id");
        row = XuQ1("SELECT * FROM brain_actions WHERE id=?", aid, NULL, NULL);
        if (!row) return XuFail("动作不存在");
        if (strcmp(XuJStr(row, "status"), "pending_confirm")) { cJSON_Delete(row); return XuFail("该动作不是待确认状态"); }
        NowStr(at, sizeof(at));
        DbRun("UPDATE brain_actions SET status='rejected',note=?,confirmed_by=?,confirmed_at=?,updated_at=? WHERE id=?",
              (const char*[]){ note, u, at, at, aid }, 5);
        Audit(u, "BRAIN_ACTION_REJECTED", "brain_action", aid, note);
        {
            cJSON* fresh = XuQ1("SELECT * FROM brain_actions WHERE id=?", aid, NULL, NULL);
            cJSON* o = cJSON_CreateObject();
            cJSON_AddBoolToObject(o, "ok", 1);
            cJSON_AddStringToObject(o, "message", "已驳回该待确认动作");
            if (fresh) { cJSON_AddItemToObject(o, "action", BActionRowJson(fresh)); cJSON_Delete(fresh); }
            cJSON_Delete(row);
            return XuPrint(o);
        }
    }
    if (!strcmp(name, "case.brain.action.rollback")) {
        const char* aid = XuJStr(args, "action_id");
        if (!aid[0]) aid = XuJStr(args, "id");
        if (!aid[0]) return XuFail("缺少 action_id");
        {
            cJSON* row = XuQ1("SELECT * FROM brain_actions WHERE id=?", aid, NULL, NULL);
            char at[32];
            const char* cid;
            const char* atype;
            cJSON* undo;
            const char* kind;
            const char* tid;
            int ok = 0;
            char msg[300] = "";
            if (!row) return XuFail("动作不存在");
            if (!atoi(XuJStr(row, "reversible"))) { cJSON_Delete(row); return XuFail("该动作不可回滚（仅安全可撤销动作支持回滚）"); }
            if (strcmp(XuJStr(row, "status"), "done")) { cJSON_Delete(row); return XuFail("仅已执行(done)的动作可回滚"); }
            NowStr(at, sizeof(at));
            undo = BParseField(row, "undo_json", 0);
            kind = XuJStr(undo, "kind");
            tid = XuJStr(undo, "id");
            cid = XuJStr(row, "case_id");
            atype = XuJStr(row, "action_type");
            if (!strcmp(kind, "todo") && tid[0]) {
                char* meta = DbScalar2("SELECT COALESCE(meta_json,'') FROM agent_todos WHERE id=?", tid, NULL);
                if (meta && strstr(meta, "\"brain\"")) {
                    int ch = 0;
                    if (DbRunEx("DELETE FROM agent_todos WHERE id=?", (const char*[]){ tid }, 1, &ch) && ch > 0) {
                        ok = 1;
                        snprintf(msg, sizeof(msg), "已回滚：删除自主大脑创建的待办 %s", tid);
                    } else snprintf(msg, sizeof(msg), "待办不存在或删除失败");
                } else snprintf(msg, sizeof(msg), "待办已被修改或非本模块创建，拒绝回滚");
                free(meta);
            } else if (!strcmp(kind, "document") && tid[0]) {
                char* stt = DbScalar2("SELECT COALESCE(status,'') FROM documents WHERE id=?", tid, NULL);
                if (stt && !strcmp(stt, "DRAFT")) {
                    int ch = 0;
                    DbRun("DELETE FROM document_versions WHERE document_id=?", (const char*[]){ tid }, 1);
                    if (DbRunEx("DELETE FROM documents WHERE id=? AND status='DRAFT'", (const char*[]){ tid }, 1, &ch) && ch > 0) {
                        ok = 1;
                        snprintf(msg, sizeof(msg), "已回滚：删除自主起草的草稿文书 %s", tid);
                    } else snprintf(msg, sizeof(msg), "文书删除失败");
                } else if (stt && stt[0]) snprintf(msg, sizeof(msg), "文书已流转出草稿状态，拒绝回滚（当前状态 %s）", stt);
                else snprintf(msg, sizeof(msg), "文书不存在");
                free(stt);
            } else if (!strcmp(kind, "swarm_run") && tid[0]) {
                cJSON* a = cJSON_CreateObject();
                char* rj;
                cJSON_AddStringToObject(a, "run_id", tid);
                rj = XzDataAction("case.swarm.delete", a);
                cJSON_Delete(a);
                if (rj) {
                    cJSON* r = cJSON_Parse(rj);
                    if (r) {
                        ok = XuJBool(r, "ok", 0);
                        XuCopy(msg, sizeof(msg), ok ? "已回滚：删除自主发起的蜂群研判任务" : XuJStr(r, "message"));
                        cJSON_Delete(r);
                    }
                    free(rj);
                }
                if (!msg[0]) XuCopy(msg, sizeof(msg), "蜂群任务回滚失败");
            } else if (!strcmp(kind, "inbox") && tid[0]) {
                int ch = 0;
                if (DbRunEx("UPDATE proactive_inbox SET status='reverted' WHERE id=?", (const char*[]){ tid }, 1, &ch) && ch > 0) {
                    ok = 1;
                    snprintf(msg, sizeof(msg), "已回滚：撤销主动推送 %s", tid);
                } else snprintf(msg, sizeof(msg), "推送记录不存在");
            } else {
                XuCopy(msg, sizeof(msg), "缺少可回滚的目标信息");
            }
            if (ok) {
                DbRun("UPDATE brain_actions SET status='reverted',reverted_by=?,reverted_at=?,updated_at=?,note=? WHERE id=?",
                      (const char*[]){ u, at, at, msg, aid }, 5);
                XuCaseEvent(cid, u, "自主动作回滚", XuJStr(row, "title"));
                Audit(u, "BRAIN_ACTION_ROLLBACK", "brain_action", aid, XuJStr(row, "title"));
            }
            {
                cJSON* fresh = XuQ1("SELECT * FROM brain_actions WHERE id=?", aid, NULL, NULL);
                cJSON* o = cJSON_CreateObject();
                cJSON_AddBoolToObject(o, "ok", ok ? 1 : 0);
                cJSON_AddStringToObject(o, "message", msg[0] ? msg : (ok ? "已回滚" : "回滚失败"));
                cJSON_AddStringToObject(o, "action_type", atype);
                if (fresh) { cJSON_AddItemToObject(o, "action", BActionRowJson(fresh)); cJSON_Delete(fresh); }
                cJSON_Delete(undo);
                cJSON_Delete(row);
                return XuPrint(o);
            }
        }
    }
    if (!strcmp(name, "case.brain.export")) {
        const char* did = XuJStr(args, "decision_id");
        const char* cin = XuJStr(args, "case_id");
        char* cid = NULL;
        cJSON* row = NULL;
        char fn[128], stamp[32], at[32], absPath[512] = "", relPath[256] = "", hash[65] = "";
        char didBuf[64] = "";
        XuBuf b;
        time_t tt; struct tm tmv;
        if (!did[0]) {
            if (!cin[0]) return XuFail("缺少 decision_id 或 case_id");
            cid = XuResolveCaseId(cin);
            if (!cid) return XuFail("案件不存在");
            row = XuQ1("SELECT * FROM brain_decisions WHERE case_id=? ORDER BY created_at DESC, rowid DESC LIMIT 1", cid, NULL, NULL);
            free(cid);
            if (!row) return XuFail("尚无自主决策记录");
            XuCopy(didBuf, sizeof(didBuf), XuJStr(row, "id"));
            did = didBuf;
        } else {
            row = XuQ1("SELECT * FROM brain_decisions WHERE id=?", did, NULL, NULL);
            if (!row) return XuFail("决策记录不存在");
        }
        NowStr(at, sizeof(at));
        tt = time(NULL); localtime_s(&tmv, &tt);
        strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &tmv);
        snprintf(fn, sizeof(fn), "brain_%s.md", stamp);
        XuBufInit(&b);
        XuBufAddF(&b, "<!-- 自主侦查大脑决策导出 · 决策 %s · 生成 %s -->\n\n", did, at);
        XuBufAdd(&b, XuJStr(row, "brief_text"));
        XuBufAdd(&b, "\n\n## 附：自主动作清单（含可追溯/回滚信息）\n\n");
        {
            cJSON* acts = XuQ("SELECT * FROM brain_actions WHERE decision_id=? ORDER BY created_at, rowid", did, NULL, NULL, 0);
            cJSON* a;
            cJSON_ArrayForEach(a, acts) {
                XuBufAddF(&b, "- `%s` **%s**（%s，%s）目标 %s/%s\n", XuJStr(a, "id"), XuJStr(a, "title"), XuJStr(a, "action_type"),
                          XuJStr(a, "status"), XuJStr(a, "target_type"), XuJStr(a, "target_id"));
            }
            cJSON_Delete(acts);
        }
        Sha256Hex(b.p ? b.p : "", hash);
        XuWriteExport("brain", fn, b.p ? b.p : "", absPath, sizeof(absPath), relPath, sizeof(relPath));
        Audit(u, "BRAIN_EXPORT", "case", XuJStr(row, "case_id"), fn);
        {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddBoolToObject(o, "ok", 1);
            cJSON_AddStringToObject(o, "decision_id", XuJStr(row, "id"));
            cJSON_AddStringToObject(o, "case_id", XuJStr(row, "case_id"));
            cJSON_AddStringToObject(o, "format", "md");
            cJSON_AddStringToObject(o, "filename", fn);
            cJSON_AddStringToObject(o, "path", relPath);
            cJSON_AddStringToObject(o, "abs_path", absPath);
            cJSON_AddStringToObject(o, "sha256", hash);
            cJSON_AddStringToObject(o, "content", b.p ? b.p : "");
            XuBufFree(&b);
            cJSON_Delete(row);
            return XuPrint(o);
        }
    }
    if (!strcmp(name, "case.brain.delete")) {
        const char* did = XuJStr(args, "decision_id");
        if (!did[0]) did = XuJStr(args, "id");
        if (!did[0]) return XuFail("缺少 decision_id");
        {
            char* cid = DbScalar2("SELECT COALESCE(case_id,'') FROM brain_decisions WHERE id=?", did, NULL);
            int ch = 0;
            if (!cid || !cid[0]) { free(cid); return XuFail("决策记录不存在"); }
            DbRun("DELETE FROM brain_briefs WHERE decision_id=?", (const char*[]){ did }, 1);
            DbRun("DELETE FROM brain_actions WHERE decision_id=?", (const char*[]){ did }, 1);
            if (!DbRunEx("DELETE FROM brain_decisions WHERE id=?", (const char*[]){ did }, 1, &ch) || ch <= 0) {
                free(cid); return XuFail("删除失败");
            }
            DbRun("UPDATE brain_state SET last_decision_id='' WHERE case_id=? AND last_decision_id=?", (const char*[]){ cid, did }, 2);
            Audit(u, "BRAIN_DELETE", "case", cid, did);
            {
                cJSON* o = cJSON_CreateObject();
                cJSON_AddBoolToObject(o, "ok", 1);
                cJSON_AddStringToObject(o, "decision_id", did);
                cJSON_AddStringToObject(o, "case_id", cid);
                cJSON_AddStringToObject(o, "message", "决策记录及其派生动作/简报已删除（审计日志保留）");
                free(cid);
                return XuPrint(o);
            }
        }
    }
    return NULL;
}

/* ================= 事件钩子 + 后台自主巡检线程 ================= */

static CRITICAL_SECTION g_brain_cs;
static volatile LONG g_brain_cs_once = 0;
static volatile LONG g_brain_bg_started = 0;
static char g_brain_dirty[32][128];
static int g_brain_dirty_n = 0;

static void BInitCs(void) {
    if (InterlockedCompareExchange(&g_brain_cs_once, 1, 0) == 0) {
        InitializeCriticalSection(&g_brain_cs);
    }
}

static void BMarkDirty(const char* cid) {
    int i;
    if (!cid || !cid[0]) return;
    BInitCs();
    EnterCriticalSection(&g_brain_cs);
    for (i = 0; i < g_brain_dirty_n; i++) {
        if (!strcmp(g_brain_dirty[i], cid)) { LeaveCriticalSection(&g_brain_cs); return; }
    }
    if (g_brain_dirty_n < 32) {
        XuCopy(g_brain_dirty[g_brain_dirty_n], sizeof(g_brain_dirty[0]), cid);
        g_brain_dirty_n++;
    }
    LeaveCriticalSection(&g_brain_cs);
}

static int BActionInteresting(const char* n) {
    static const char* prefs[] = {
        "evidence.", "document.", "deadline.", "measure.", "property.", "person.link",
        "meeting.", "minutes.", "scene.", "surveil.", "photo3d.", "kg.resolve",
        "case.transition", "case.update"
    };
    int i;
    if (!n || !n[0]) return 0;
    if (strncmp(n, "case.brain.", 11) == 0 || strncmp(n, "case.health.", 12) == 0 ||
        strncmp(n, "case.link.", 10) == 0 || strncmp(n, "case.sandbox.", 13) == 0) return 0;
    for (i = 0; i < (int)(sizeof(prefs) / sizeof(prefs[0])); i++) {
        size_t l = strlen(prefs[i]);
        if (!strncmp(n, prefs[i], l)) return 1;
    }
    return 0;
}

static void BResolveCaseFromAction(const char* action, cJSON* args, char* out, int cap) {
    const char* cid = XuJStr(args, "case_id");
    out[0] = 0;
    if (!cid[0]) cid = XuJStr(args, "caseId");
    if (!cid[0]) cid = XuJStr(args, "case");
    if (cid[0]) {
        char* r = XuResolveCaseId(cid);
        if (r && r[0]) XuCopy(out, (size_t)cap, r);
        free(r);
        return;
    }
    {
        const char* id = XuJStr(args, "id");
        char sql[128] = "";
        if (!id[0] && (!strncmp(action, "meeting.", 8) || !strncmp(action, "minutes.", 8))) id = XuJStr(args, "meeting_id");
        if (!id[0]) return;
        if (!strncmp(action, "evidence.", 9)) XuCopy(sql, sizeof(sql), "SELECT COALESCE(case_id,'') FROM evidence WHERE id=?");
        else if (!strncmp(action, "document.", 9)) XuCopy(sql, sizeof(sql), "SELECT COALESCE(case_id,'') FROM documents WHERE id=?");
        else if (!strncmp(action, "deadline.", 9)) XuCopy(sql, sizeof(sql), "SELECT COALESCE(case_id,'') FROM deadlines WHERE id=?");
        else if (!strncmp(action, "measure.", 8)) XuCopy(sql, sizeof(sql), "SELECT COALESCE(case_id,'') FROM measures WHERE id=?");
        else if (!strncmp(action, "property.", 9)) XuCopy(sql, sizeof(sql), "SELECT COALESCE(case_id,'') FROM properties WHERE id=?");
        else if (!strncmp(action, "meeting.", 8) || !strncmp(action, "minutes.", 8)) XuCopy(sql, sizeof(sql), "SELECT COALESCE(case_id,'') FROM meetings WHERE id=?");
        else if (!strncmp(action, "scene.annotation", 15)) XuCopy(sql, sizeof(sql), "SELECT COALESCE(case_id,'') FROM scene_annotations WHERE id=?");
        if (!sql[0]) return;
        {
            char* r = DbScalar2(sql, id, NULL);
            if (r && r[0]) XuCopy(out, (size_t)cap, r);
            free(r);
        }
    }
}

void XzBrainOnAction(const char* action_name, cJSON* args) {
    char cid[128];
    if (!action_name || !args || !g_db) return;
    if (!BActionInteresting(action_name)) return;
    BResolveCaseFromAction(action_name, args, cid, sizeof(cid));
    if (!cid[0]) return;
    BMarkDirty(cid);
    XzBrainEnsureInit();
}

static void BDrainDirty(void) {
    char list[32][128];
    int n = 0, i;
    BInitCs();
    EnterCriticalSection(&g_brain_cs);
    n = g_brain_dirty_n;
    for (i = 0; i < n; i++) XuCopy(list[i], sizeof(list[i]), g_brain_dirty[i]);
    g_brain_dirty_n = 0;
    LeaveCriticalSection(&g_brain_cs);
    for (i = 0; i < n; i++) {
        char* r = BBrainTick(list[i], "event", 0, 1, "system");
        if (r) free(r);
    }
}

static void BScanAll(void) {
    cJSON* cases;
    cJSON* r;
    char today[24];
    NowStr(today, sizeof(today));
    /* 仅对已建立自主大脑状态（用户在界面/接口启用或交互过）的案件做定时巡检，避免影响未启用案件 */
    cases = XuQ("SELECT s.case_id id FROM brain_state s JOIN cases c ON c.id=s.case_id WHERE s.enabled=1 AND s.paused=0 ORDER BY s.updated_at DESC LIMIT 40", NULL, NULL, NULL, 0);
    cJSON_ArrayForEach(r, cases) {
        const char* cid = XuJStr(r, "id");
        BState st;
        char fp[65];
        int need = 0;
        const char* trigger = "auto";
        if (!cid[0]) continue;
        BLoadState(cid, &st, 1);
        if (!st.enabled || st.paused) continue;
        BFingerprint(cid, fp, NULL, 0);
        if (strcmp(fp, st.last_fp)) {
            need = 1;
            trigger = "auto";
        } else {
            char ld[11] = "";
            int hour = atoi(today + 11);
            if (st.last_brief_at[0]) { XuCopy(ld, sizeof(ld), st.last_brief_at); if (strlen(ld) > 10) ld[10] = 0; }
            if (strncmp(today, ld, 10) != 0 && hour >= st.brief_hour) {
                need = 1;
                trigger = "daily";
            }
        }
        if (need) {
            char* res = BBrainTick(cid, trigger, 0, 1, "system");
            if (res) free(res);
        }
    }
    if (cases) cJSON_Delete(cases);
}

static DWORD WINAPI BBgThreadProc(LPVOID p) {
    int cnt = 0;
    (void)p;
    Sleep(12000);
    for (;;) {
        BDrainDirty();
        if (cnt % 6 == 0) BScanAll();
        cnt++;
        Sleep(5000);
    }
    return 0;
}

void XzBrainEnsureInit(void) {
    if (!g_db) return;
    BInitCs();
    if (InterlockedCompareExchange(&g_brain_bg_started, 1, 0) == 0) {
        HANDLE h;
        BEnsureTables();
        h = CreateThread(NULL, 0, BBgThreadProc, NULL, 0, NULL);
        if (h) CloseHandle(h);
    }
}
