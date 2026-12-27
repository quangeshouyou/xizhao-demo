/* xz_omni.c - 犀照「全能自主中枢」（双端同源：Windows 桌面 / 鸿蒙电脑）
 *
 * 组成：
 *  1) 统一事件总线（omni_events）：聚合案件/证据/文书/期限/监控/记忆/蜂群/大脑/宿主/照片重建/
 *     扫描/会议/用户对话/页面上下文等事件，统一指纹/类型/案件/载荷/时间/操作者；
 *  2) 统一案件全景上下文（omni_context）：按预算组装事实/统计/时间线/证据/记忆/最新状态/页面目标，
 *     带可追溯引用 ref（case:/ev:/doc:/dl:/mem:/swarm:/issue:/...）；大案件自动截断不超长；
 *  3) 全能语义路由器（omni.turn / omni.intent）：中文自然语言/语音 → 意图分类/实体抽取/指代消解/
 *     多轮继承/跨模块链式任务/权限与风险判定/可解释计划 → 自动执行安全步骤、写与危险操作确认、
 *     逐步验证/失败重试/撤销/转待办/导出报告；
 *  4) 自主蜂群协同（omni.swarm.run）：安全/感知/检索/分析/推演/执行/验证专家并发接力，
 *     任务图依赖、共享工作记忆、冲突裁决、结果聚合、引用验证；
 *  5) 自主触发（后台线程 + omni.proactive.tick）：事件/空闲触发预计算今日简报/建议并
 *     写入 proactive_inbox 去重推送；支持开关/暂停/急停/策略配置/回滚；
 *  6) 一问全知（omni.ask）：综合案件/证据/记忆/蜂群/监控最新结果回答并带来源与置信度，
 *     大模型失败/未配置时如实降级为本地规则汇总（不编造）。
 *
 * 所有返回值为 malloc 的 UTF-8 JSON；所有写操作写审计链与案件时间线。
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
#include "ai.h"
#include "xz_innov_util.h"
#include "proactive_brain.h"
#include "xz_health.h"
#include "xz_memory.h"
#include "xz_host.h"
#include "xz_omni.h"

#ifdef XIZHAO_OHOS
#define OMNI_PLATFORM "harmony"
/* 鸿蒙端 C 层 host.* 已通过 xz_host_ohos.c 桥接到 ArkTS HostBridge（同步等待+超时，失败如实返回），
 * 感知专家可直接真实调用 host.sense，不再恒标记不可用。 */
#define OMNI_HOST_C_AVAILABLE 1
#else
#define OMNI_PLATFORM "windows"
#define OMNI_HOST_C_AVAILABLE 1
#endif

extern char* XzDataAction(const char* name, cJSON* args);
static void OmniDbg(const char* fmt, ...);

/* ================================================================== */
/* 基础工具 / 并发锁                                                   */
/* ================================================================== */

static CRITICAL_SECTION g_omni_cs;
static volatile LONG g_omni_cs_state = 0;
static volatile LONG g_omni_tables_ready = 0;
static volatile LONG g_omni_bg_started = 0;
static volatile LONG g_omni_estop = 0;
static volatile LONG g_omni_paused = 0;

static void OmniCsInit(void) {
    if (InterlockedCompareExchange(&g_omni_cs_state, 1, 0) == 0) {
        InitializeCriticalSection(&g_omni_cs);
        InterlockedExchange(&g_omni_cs_state, 2);
        return;
    }
    while (InterlockedCompareExchange(&g_omni_cs_state, 2, 2) != 2) Sleep(1);
}

static void OmniCopy(char* dst, size_t cap, const char* src) {
    if (!dst || cap == 0) return;
    if (!src) src = "";
    _snprintf(dst, cap, "%s", src);
    dst[cap - 1] = 0;
}

static void OmniJsonSetStr(cJSON* o, const char* k, const char* v) {
    if (!o || !k) return;
    if (cJSON_HasObjectItem(o, k)) cJSON_ReplaceItemInObjectCaseSensitive(o, k, cJSON_CreateString(v ? v : ""));
    else cJSON_AddStringToObject(o, k, v ? v : "");
}

static void OmniJsonSetVal(cJSON* o, const char* k, cJSON* v) {
    if (!o || !k || !v) return;
    if (cJSON_HasObjectItem(o, k)) cJSON_ReplaceItemInObjectCaseSensitive(o, k, v);
    else cJSON_AddItemToObject(o, k, v);
}
static void OmniJsonSetBool(cJSON* o, const char* k, int v) {
    if (!o || !k) return;
    if (cJSON_HasObjectItem(o, k)) cJSON_ReplaceItemInObjectCaseSensitive(o, k, cJSON_CreateBool(v ? 1 : 0));
    else cJSON_AddBoolToObject(o, k, v ? 1 : 0);
}
static void OmniJsonSetNum(cJSON* o, const char* k, double v) {
    if (!o || !k) return;
    if (cJSON_HasObjectItem(o, k)) cJSON_ReplaceItemInObjectCaseSensitive(o, k, cJSON_CreateNumber(v));
    else cJSON_AddNumberToObject(o, k, v);
}

static void OmniClip(char* dst, size_t cap, const char* src, size_t maxBytes) {
    XuClipUtf8(dst, cap, src ? src : "", maxBytes < cap - 1 ? maxBytes : cap - 1);
}

static int OmniContains(const char* hay, const char* needle) {
    if (!hay || !needle || !needle[0]) return 0;
    return strstr(hay, needle) != NULL;
}

static int OmniContainsAny(const char* hay, const char* const* toks, int n) {
    int i;
    for (i = 0; i < n; i++) if (OmniContains(hay, toks[i])) return 1;
    return 0;
}

static int OmniStarts(const char* s, const char* pre) {
    if (!s || !pre) return 0;
    return strncmp(s, pre, strlen(pre)) == 0;
}

static long long OmniNowMs(void) {
    LARGE_INTEGER li, fq;
    if (!QueryPerformanceCounter(&li)) return 0;
    QueryPerformanceFrequency(&fq);
    if (fq.QuadPart <= 0) return 0;
    return (long long)((double)li.QuadPart * 1000.0 / (double)fq.QuadPart);
}

static int OmniRoleNorm(const char* in, char out[16]) {
    char r[16];
    OmniCopy(r, sizeof(r), in);
    if (!_stricmp(r, "admin") || !strcmp(r, "管理员")) { OmniCopy(out, 16, "admin"); return 1; }
    if (!_stricmp(r, "operator") || !strcmp(r, "办案员")) { OmniCopy(out, 16, "operator"); return 1; }
    if (!_stricmp(r, "viewer") || !strcmp(r, "只读员") || !strcmp(r, "只读")) { OmniCopy(out, 16, "viewer"); return 1; }
    if (r[0]) {
        /* 传入的是账号：从 users 表读取真实角色 */
        char rr[16] = "", dn[64] = "";
        int dis = 0;
        if (UserGet(r, rr, (int)sizeof(rr), dn, (int)sizeof(dn), &dis) && rr[0]) {
            if (!_stricmp(rr, "viewer")) { OmniCopy(out, 16, "viewer"); return 1; }
            if (!_stricmp(rr, "operator")) { OmniCopy(out, 16, "operator"); return 1; }
            OmniCopy(out, 16, "admin"); return 1;
        }
    }
    OmniCopy(out, 16, "admin");
    return 0;
}

static int OmniIsViewer(const char* role) { return role && !strcmp(role, "viewer"); }

static char* OmniCaseTitle(const char* case_id) {
    if (!case_id || !case_id[0]) return _strdup("");
    {
        char* t = DbScalar("SELECT COALESCE(title,'') FROM cases WHERE id=?", (const char*[]){ case_id }, 1);
        return t ? t : _strdup("");
    }
}

static int OmniIsAllDigits(const char* s) {
    if (!s || !s[0]) return 0;
    while (*s) { if (*s < '0' || *s > '9') return 0; s++; }
    return 1;
}

/* ================================================================== */
/* 表结构 / 默认设置 / 专家注册                                        */
/* ================================================================== */

static void OmniSeedExpert(const char* key, const char* name, const char* role, const char* cap) {
    const char* ps[4] = { key, name, role, cap };
    DbRun("INSERT OR IGNORE INTO omni_experts(key,name,role,capabilities,enabled,status,runs,failures,avg_ms) VALUES(?,?,?,?,1,'idle',0,0,0)", ps, 4);
}

static void OmniTablesCreate(void) {
    DbRun("CREATE TABLE IF NOT EXISTS omni_events(id TEXT PRIMARY KEY, at TEXT DEFAULT '', ts INTEGER DEFAULT 0, "
          "type TEXT DEFAULT '', category TEXT DEFAULT '', case_id TEXT DEFAULT '', actor TEXT DEFAULT '', "
          "source TEXT DEFAULT '', ref_id TEXT DEFAULT '', action TEXT DEFAULT '', payload_json TEXT DEFAULT '{}', "
          "fingerprint TEXT DEFAULT '', processed INTEGER DEFAULT 0, processed_at TEXT DEFAULT '')", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_omni_events_case ON omni_events(case_id, ts)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_omni_events_type ON omni_events(type, ts)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_omni_events_proc ON omni_events(processed, ts)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_omni_events_fp ON omni_events(fingerprint)", NULL, 0);

    DbRun("CREATE TABLE IF NOT EXISTS omni_context(case_id TEXT PRIMARY KEY, updated_at TEXT DEFAULT '', "
          "version INTEGER DEFAULT 1, fingerprint TEXT DEFAULT '', budget_chars INTEGER DEFAULT 0, chars INTEGER DEFAULT 0, "
          "context_json TEXT DEFAULT '{}', refs_json TEXT DEFAULT '[]')", NULL, 0);

    DbRun("CREATE TABLE IF NOT EXISTS omni_intents(id TEXT PRIMARY KEY, at TEXT DEFAULT '', actor TEXT DEFAULT '', "
          "session_id TEXT DEFAULT '', source TEXT DEFAULT 'text', text TEXT DEFAULT '', case_id TEXT DEFAULT '', "
          "intent TEXT DEFAULT '', confidence REAL DEFAULT 0, risk TEXT DEFAULT 'read', plan_json TEXT DEFAULT '{}', "
          "entities_json TEXT DEFAULT '{}', status TEXT DEFAULT '', run_id TEXT DEFAULT '', reply TEXT DEFAULT '')", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_omni_intents_case ON omni_intents(case_id, at)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_omni_intents_sess ON omni_intents(session_id, at)", NULL, 0);

    DbRun("CREATE TABLE IF NOT EXISTS omni_runs(id TEXT PRIMARY KEY, at TEXT DEFAULT '', started_at TEXT DEFAULT '', "
          "finished_at TEXT DEFAULT '', actor TEXT DEFAULT '', role TEXT DEFAULT '', session_id TEXT DEFAULT '', "
          "case_id TEXT DEFAULT '', kind TEXT DEFAULT 'route', source TEXT DEFAULT 'text', utterance TEXT DEFAULT '', "
          "intent TEXT DEFAULT '', status TEXT DEFAULT 'planned', risk TEXT DEFAULT 'read', requires_confirm INTEGER DEFAULT 0, "
          "plan_json TEXT DEFAULT '[]', steps_json TEXT DEFAULT '[]', result_json TEXT DEFAULT '{}', answer TEXT DEFAULT '', "
          "reply TEXT DEFAULT '', confidence_json TEXT DEFAULT '{}', citations_json TEXT DEFAULT '[]', refs_json TEXT DEFAULT '[]', "
          "undo_json TEXT DEFAULT '{}', error TEXT DEFAULT '', elapsed_ms INTEGER DEFAULT 0, fingerprint TEXT DEFAULT '', "
          "prev_run_id TEXT DEFAULT '', meta_json TEXT DEFAULT '{}')", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_omni_runs_case ON omni_runs(case_id, at)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_omni_runs_sess ON omni_runs(session_id, at)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_omni_runs_status ON omni_runs(status)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_omni_runs_kind ON omni_runs(kind, at)", NULL, 0);

    DbRun("CREATE TABLE IF NOT EXISTS omni_tasks(id TEXT PRIMARY KEY, run_id TEXT DEFAULT '', seq INTEGER DEFAULT 0, "
          "role TEXT DEFAULT '', expert TEXT DEFAULT '', title TEXT DEFAULT '', action TEXT DEFAULT '', args_json TEXT DEFAULT '{}', "
          "depends_on TEXT DEFAULT '', status TEXT DEFAULT 'pending', risk TEXT DEFAULT 'read', requires_confirm INTEGER DEFAULT 0, "
          "result_json TEXT DEFAULT '{}', result_text TEXT DEFAULT '', error TEXT DEFAULT '', retry_count INTEGER DEFAULT 0, "
          "undo_json TEXT DEFAULT '{}', started_at TEXT DEFAULT '', finished_at TEXT DEFAULT '', elapsed_ms INTEGER DEFAULT 0, "
          "verified INTEGER DEFAULT 0, meta_json TEXT DEFAULT '{}')", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_omni_tasks_run ON omni_tasks(run_id, seq)", NULL, 0);

    DbRun("CREATE TABLE IF NOT EXISTS omni_shared_memory(run_id TEXT, key TEXT, value_json TEXT DEFAULT '{}', "
          "updated_at TEXT DEFAULT '', PRIMARY KEY(run_id, key))", NULL, 0);

    DbRun("CREATE TABLE IF NOT EXISTS omni_experts(key TEXT PRIMARY KEY, name TEXT DEFAULT '', role TEXT DEFAULT '', "
          "capabilities TEXT DEFAULT '', enabled INTEGER DEFAULT 1, status TEXT DEFAULT 'idle', last_run_at TEXT DEFAULT '', "
          "runs INTEGER DEFAULT 0, failures INTEGER DEFAULT 0, avg_ms REAL DEFAULT 0)", NULL, 0);

    DbRun("CREATE TABLE IF NOT EXISTS omni_settings(k TEXT PRIMARY KEY, v TEXT DEFAULT '', updated_at TEXT DEFAULT '')", NULL, 0);

    DbRun("CREATE TABLE IF NOT EXISTS omni_briefs(id TEXT PRIMARY KEY, at TEXT DEFAULT '', case_id TEXT DEFAULT '', "
          "title TEXT DEFAULT '', content_md TEXT DEFAULT '', refs_json TEXT DEFAULT '[]', hash TEXT DEFAULT '', "
          "pushed INTEGER DEFAULT 0, run_id TEXT DEFAULT '', trigger_type TEXT DEFAULT 'manual', chars INTEGER DEFAULT 0)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_omni_briefs_case ON omni_briefs(case_id, at)", NULL, 0);

    /* 默认专家注册（角色：安全/感知/检索/分析/推演/执行/验证） */
    OmniSeedExpert("security", "安全校验专家", "safety", "权限/风险/急停/审计策略");
    OmniSeedExpert("host", "宿主感知专家", "perception", "桌面/窗口/文件/系统状态（host.*）");
    OmniSeedExpert("surveil", "监控感知专家", "perception", "监控视频/分析/事件/监控时间线（surveil.*）");
    OmniSeedExpert("memory", "记忆检索专家", "retrieval", "长期记忆检索与冲突（memory.*）");
    OmniSeedExpert("case", "案件事实专家", "retrieval", "案件/证据/文书/期限/人员/财物事实汇总");
    OmniSeedExpert("health", "健康分析专家", "analysis", "案件健康度 10 维评估与整改建议（case.health.*）");
    OmniSeedExpert("swarm", "蜂群研判专家", "analysis", "8 专家全路径研判与发现聚合（case.swarm.*）");
    OmniSeedExpert("linker", "串并分析专家", "analysis", "跨案件串并/并案候选（case.link.*）");
    OmniSeedExpert("contradiction", "矛盾研判专家", "analysis", "口供/文书/时间线/证据矛盾比对");
    OmniSeedExpert("sandbox", "假设推演专家", "reasoning", "假设沙盘/时空推演（case.sandbox.*）");
    OmniSeedExpert("brain", "自主大脑专家", "reasoning", "自主决策/计划/简报/回滚（case.brain.*）");
    OmniSeedExpert("photo3d", "照片重建专家", "execution", "端侧照片 3D 重建/实景世界（scene.photo3d.*）");
    OmniSeedExpert("executor", "动作执行专家", "execution", "转待办/报告导出/设置/宿主任务");
    OmniSeedExpert("verifier", "引用验证专家", "verification", "引用存在性/写入校验/置信度评估");

    /* 默认策略设置 */
    {
        static const char* defs[][2] = {
            { "enabled", "1" }, { "paused", "0" }, { "auto_brief", "0" }, { "auto_push", "0" },
            { "auto_swarm", "0" }, { "auto_memory", "1" }, { "idle_seconds", "300" },
            { "budget_chars", "4000" }, { "dedup_window_min", "30" }, { "interval_sec", "15" },
            { "max_parallel", "4" }, { "auto_level", "safe" }, { "notify", "1" }, { "strategy", "{\"preset\":\"balanced\"}" }
        };
        int i;
        for (i = 0; i < (int)(sizeof(defs) / sizeof(defs[0])); i++) {
            const char* ps[3] = { defs[i][0], defs[i][1], "" };
            DbRun("INSERT OR IGNORE INTO omni_settings(k,v,updated_at) VALUES(?,?,datetime('now','localtime'))", ps, 3);
        }
        /* 主动简报默认改为“按需触发”：老库一次性关闭自动简报/自动推送/自动协同，避免每 5 秒扫描
         * 事件后自动生成并推送“今日案件简报”式的定时播报；用户仍可在设置中手动开启。 */
        if (DbInt("SELECT COUNT(*) FROM omni_settings WHERE k='auto_v2'", NULL, 0) == 0) {
            DbRun("INSERT OR REPLACE INTO omni_settings(k,v,updated_at) VALUES('auto_v2','1',datetime('now','localtime'))", NULL, 0);
            DbRun("UPDATE omni_settings SET v='0' WHERE k IN ('auto_brief','auto_push','auto_swarm')", NULL, 0);
        }
    }
}

static void OmniEnsureTables(void) {
    OmniCsInit();
    EnterCriticalSection(&g_omni_cs);
    if (!g_omni_tables_ready && g_db) {
        OmniTablesCreate();
        g_omni_tables_ready = 1;
    }
    LeaveCriticalSection(&g_omni_cs);
}

static char* OmniSettingGet(const char* key, const char* def) {
    char* v = DbScalar("SELECT COALESCE(v,'') FROM omni_settings WHERE k=?", (const char*[]){ key }, 1);
    if (v && v[0]) return v;
    free(v);
    return _strdup(def ? def : "");
}

static int OmniSettingInt(const char* key, int def) {
    char* v = OmniSettingGet(key, "");
    int r = def;
    if (v && v[0]) r = atoi(v);
    free(v);
    return r;
}

static void OmniSettingSet(const char* key, const char* val) {
    char at[32];
    const char* ps[3];
    NowStr(at, sizeof(at));
    ps[0] = key; ps[1] = val ? val : ""; ps[2] = at;
    DbRun("INSERT INTO omni_settings(k,v,updated_at) VALUES(?,?,?) ON CONFLICT(k) DO UPDATE SET v=excluded.v,updated_at=excluded.updated_at", ps, 3);
}

static int OmniIsStopped(void) {
    return InterlockedCompareExchange(&g_omni_estop, 0, 0) != 0;
}
static int OmniIsPaused(void) {
    return InterlockedCompareExchange(&g_omni_paused, 0, 0) != 0 || OmniSettingInt("paused", 0) != 0;
}

static int OmniEstopActive(void) {
    if (OmniIsStopped()) return 1;
    return OmniSettingInt("estop", 0) != 0;
}

/* ================================================================== */
/* 统一事件总线                                                        */
/* ================================================================== */

typedef struct OmniEvtMap { const char* action; const char* type; const char* category; } OmniEvtMap;

static const OmniEvtMap g_evt_map[] = {
    { "case.create", "case.created", "case" },
    { "case.update", "case.updated", "case" },
    { "case.transition", "case.transitioned", "case" },
    { "evidence.create", "evidence.created", "evidence" },
    { "evidence.transition", "evidence.updated", "evidence" },
    { "evidence.update", "evidence.updated", "evidence" },
    { "evidence.delete", "evidence.deleted", "evidence" },
    { "document.draft", "document.created", "document" },
    { "document.transition", "document.updated", "document" },
    { "document.update", "document.updated", "document" },
    { "document.delete", "document.deleted", "document" },
    { "measure.create", "deadline.created", "deadline" },
    { "deadline.done", "deadline.done", "deadline" },
    { "deadline.extend", "deadline.extended", "deadline" },
    { "deadline.update", "deadline.updated", "deadline" },
    { "deadline.delete", "deadline.deleted", "deadline" },
    { "property.create", "property.created", "property" },
    { "property.transition", "property.updated", "property" },
    { "person.create", "person.created", "person" },
    { "person.link", "person.linked", "person" },
    { "meeting.create", "meeting.created", "meeting" },
    { "meeting.addUtterance", "meeting.utterance", "meeting" },
    { "meeting.minutes", "meeting.minutes", "meeting" },
    { "minutes.save", "meeting.minutes", "meeting" },
    { "interrogation.analyze", "interrogation.analyzed", "meeting" },
    { "surveil.import", "surveil.uploaded", "surveil" },
    { "surveil.upload.end", "surveil.uploaded", "surveil" },
    { "surveil.analyze", "surveil.analyzed", "surveil" },
    { "surveil.event.update", "surveil.updated", "surveil" },
    { "surveil.evidence.attach", "surveil.evidence", "surveil" },
    { "surveil.export", "surveil.exported", "surveil" },
    { "surveil.delete", "surveil.deleted", "surveil" },
    { "scene.photo3d.train", "photo3d.job", "photo3d" },
    { "scene.photo3d.reconstruct", "photo3d.job", "photo3d" },
    { "scene.photo3d.retry", "photo3d.updated", "photo3d" },
    { "scene.photo3d.rerun", "photo3d.updated", "photo3d" },
    { "scene.photo3d.apply", "photo3d.applied", "photo3d" },
    { "scene.photo3d.delete", "photo3d.deleted", "photo3d" },
    { "scene.photo3d.rename", "photo3d.updated", "photo3d" },
    { "scene.world.save", "world.saved", "world" },
    { "scene.world.generate", "world.saved", "world" },
    { "scene.world.delete", "world.deleted", "world" },
    { "scene.deictic.commit", "world.deictic", "world" },
    { "scan.create", "scan.created", "scan" },
    { "scan.merge", "scan.merged", "scan" },
    { "scan.close", "scan.closed", "scan" },
    { "capture.save", "capture.saved", "capture" },
    { "capture.seal.verify", "capture.verified", "capture" },
    { "memory.sync", "memory.synced", "memory" },
    { "memory.rebuild", "memory.synced", "memory" },
    { "memory.conflict.resolve", "memory.conflict_resolved", "memory" },
    { "case.swarm.analyze", "swarm.analyzed", "swarm" },
    { "case.swarm.apply_actions", "swarm.actions", "swarm" },
    { "case.health.compute", "health.computed", "health" },
    { "case.link.scan", "link.scanned", "link" },
    { "case.sandbox.evaluate", "sandbox.evaluated", "sandbox" },
    { "case.brain.tick", "brain.tick", "brain" },
    { "case.brain.run", "brain.tick", "brain" },
    { "case.brain.action.confirm", "brain.action", "brain" },
    { "case.brain.action.rollback", "brain.rollback", "brain" },
    { "case.brain.pause", "brain.status", "brain" },
    { "case.brain.resume", "brain.status", "brain" },
    { "assist.turn", "dialogue.user", "dialogue" },
    { "assist.voice.turn", "dialogue.voice", "dialogue" },
    { "assist.ctx.report", "ui.context", "ui" },
    { "host.sense", "host.sense", "host" },
    { "host.snapshot", "host.sense", "host" },
    { "host.act", "host.action", "host" },
    { "host.run", "host.run", "host" },
    { "host.task.run", "host.run", "host" },
    { "host.task.confirm", "host.task", "host" },
    { "host.task.pause", "host.task", "host" },
    { "host.task.cancel", "host.task", "host" },
    { "host.watch.set", "host.watch", "host" },
    { "host.watch.events", "host.watch_event", "host" },
    { "kg.rebuild", "kg.updated", "knowledge" },
    { "kg.resolve", "kg.updated", "knowledge" },
    { NULL, NULL, NULL }
};

static void OmniMapAction(const char* action, const char** typeOut, const char** catOut, const char** srcOut) {
    int i;
    if (typeOut) *typeOut = "";
    if (catOut) *catOut = "system";
    if (srcOut) *srcOut = "core";
    if (!action) return;
    for (i = 0; g_evt_map[i].action; i++) {
        if (!strcmp(action, g_evt_map[i].action)) {
            if (typeOut) *typeOut = g_evt_map[i].type;
            if (catOut) *catOut = g_evt_map[i].category;
            if (srcOut) *srcOut = g_evt_map[i].category;
            return;
        }
    }
    if (OmniStarts(action, "host.")) {
        if (typeOut) *typeOut = "host.status";
        if (catOut) *catOut = "host";
        if (srcOut) *srcOut = "host";
    } else if (OmniStarts(action, "surveil.")) {
        if (typeOut) *typeOut = "surveil.updated";
        if (catOut) *catOut = "surveil";
        if (srcOut) *srcOut = "surveil";
    } else if (OmniStarts(action, "scene.photo3d.")) {
        if (typeOut) *typeOut = "photo3d.updated";
        if (catOut) *catOut = "photo3d";
        if (srcOut) *srcOut = "photo3d";
    } else if (OmniStarts(action, "scene.world.")) {
        if (typeOut) *typeOut = "world.updated";
        if (catOut) *catOut = "world";
        if (srcOut) *srcOut = "world";
    } else if (OmniStarts(action, "memory.")) {
        if (typeOut) *typeOut = "memory.updated";
        if (catOut) *catOut = "memory";
        if (srcOut) *srcOut = "memory";
    } else if (OmniStarts(action, "case.swarm.")) {
        if (typeOut) *typeOut = "swarm.updated";
        if (catOut) *catOut = "swarm";
        if (srcOut) *srcOut = "swarm";
    } else if (OmniStarts(action, "case.brain.")) {
        if (typeOut) *typeOut = "brain.updated";
        if (catOut) *catOut = "brain";
        if (srcOut) *srcOut = "brain";
    } else if (OmniStarts(action, "case.health.")) {
        if (typeOut) *typeOut = "health.updated";
        if (catOut) *catOut = "health";
        if (srcOut) *srcOut = "health";
    } else if (OmniStarts(action, "case.link.")) {
        if (typeOut) *typeOut = "link.updated";
        if (catOut) *catOut = "link";
        if (srcOut) *srcOut = "link";
    } else if (OmniStarts(action, "case.sandbox.")) {
        if (typeOut) *typeOut = "sandbox.updated";
        if (catOut) *catOut = "sandbox";
        if (srcOut) *srcOut = "sandbox";
    } else if (OmniStarts(action, "assist.")) {
        if (typeOut) *typeOut = "dialogue.assist";
        if (catOut) *catOut = "dialogue";
        if (srcOut) *srcOut = "assist";
    }
}

/* 仅对业务/事件相关动作记事件，忽略高频只读查询 */
static int OmniShouldRecord(const char* action, const char** typeOut, const char** catOut, const char** srcOut) {
    int i;
    if (!action || !action[0]) return 0;
    if (OmniStarts(action, "omni.")) return 0;
    if (OmniStarts(action, "audit.") || OmniStarts(action, "system.") || OmniStarts(action, "app.") ||
        OmniStarts(action, "settings.") || OmniStarts(action, "login.") || OmniStarts(action, "account."))
        return 0;
    for (i = 0; g_evt_map[i].action; i++) {
        if (!strcmp(action, g_evt_map[i].action)) {
            if (typeOut) *typeOut = g_evt_map[i].type;
            if (catOut) *catOut = g_evt_map[i].category;
            if (srcOut) *srcOut = g_evt_map[i].category;
            return 1;
        }
    }
    if (OmniStarts(action, "host.")) {
        /* host.task.status/audit 等纯查询不记 */
        if (OmniContains(action, ".status") || OmniContains(action, ".audit") || OmniContains(action, ".config") ||
            OmniContains(action, ".export") || OmniContains(action, ".shot"))
            return 0;
        if (typeOut) *typeOut = "host.status";
        if (catOut) *catOut = "host";
        if (srcOut) *srcOut = "host";
        return 1;
    }
    if (OmniStarts(action, "scene.photo3d.")) {
        if (OmniContains(action, ".list") || OmniContains(action, ".get") || OmniContains(action, ".job_status") ||
            OmniContains(action, ".engines") || OmniContains(action, ".export") || OmniContains(action, ".config"))
            return 0;
        if (typeOut) *typeOut = "photo3d.updated";
        if (catOut) *catOut = "photo3d";
        if (srcOut) *srcOut = "photo3d";
        return 1;
    }
    if (OmniStarts(action, "surveil.")) {
        if (OmniContains(action, ".list") || OmniContains(action, ".get") || OmniContains(action, ".capabilities") ||
            OmniContains(action, ".frame") || OmniContains(action, ".suggestions") || OmniContains(action, ".case_context") ||
            OmniContains(action, ".config"))
            return 0;
        if (typeOut) *typeOut = "surveil.updated";
        if (catOut) *catOut = "surveil";
        if (srcOut) *srcOut = "surveil";
        return 1;
    }
    if (OmniStarts(action, "scene.world.")) {
        if (OmniContains(action, ".list") || OmniContains(action, ".get") || OmniContains(action, ".asset_list") ||
            OmniContains(action, ".asset_get"))
            return 0;
        if (typeOut) *typeOut = "world.updated";
        if (catOut) *catOut = "world";
        if (srcOut) *srcOut = "world";
        return 1;
    }
    return 0;
}

static int OmniExtractCaseId(cJSON* args, char* out, size_t cap) {
    const char* c = "";
    if (out && cap) out[0] = 0;
    if (!args || !cJSON_IsObject(args)) return 0;
    c = XuJStr(args, "case_id");
    if (!c[0]) c = XuJStr(args, "caseId");
    if (!c[0]) c = XuJStr(args, "case");
    if (!c[0]) {
        /* ui_context 可能是 JSON 字符串 */
        const char* uc = XuJStr(args, "ui_context");
        if (uc && uc[0] == '{') {
            cJSON* uj = cJSON_Parse(uc);
            if (uj) {
                c = XuJStr(uj, "case_id");
                if (c && c[0] && out && cap) { OmniCopy(out, cap, c); cJSON_Delete(uj); return 1; }
                cJSON_Delete(uj);
            }
        }
        c = "";
    }
    if (c && c[0] && out && cap) {
        char* r = DbScalar("SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", (const char*[]){ c, c }, 2);
        if (r && r[0]) { OmniCopy(out, cap, r); free(r); return 1; }
        free(r);
        OmniCopy(out, cap, c);
        return 1;
    }
    /* 部分动作只给对象 id：按表反查案件 */
    {
        const char* id = XuJStr(args, "id");
        const char* tbl = NULL;
        if (!id[0]) id = XuJStr(args, "evidence_id");
        if (!id[0]) id = XuJStr(args, "document_id");
        if (!id[0]) id = XuJStr(args, "deadline_id");
        if (!id[0]) id = XuJStr(args, "meeting_id");
        if (!id[0]) id = XuJStr(args, "video_id");
        if (!id[0]) id = XuJStr(args, "job_id");
        if (!id[0]) return 0;
        {
            char* c2 = DbScalar("SELECT COALESCE(case_id,'') FROM evidence WHERE id=? LIMIT 1", (const char*[]){ id }, 1);
            if (c2 && c2[0]) { if (out) OmniCopy(out, cap, c2); free(c2); return 1; }
            free(c2);
            c2 = DbScalar("SELECT COALESCE(case_id,'') FROM documents WHERE id=? LIMIT 1", (const char*[]){ id }, 1);
            if (c2 && c2[0]) { if (out) OmniCopy(out, cap, c2); free(c2); return 1; }
            free(c2);
            c2 = DbScalar("SELECT COALESCE(case_id,'') FROM deadlines WHERE id=? LIMIT 1", (const char*[]){ id }, 1);
            if (c2 && c2[0]) { if (out) OmniCopy(out, cap, c2); free(c2); return 1; }
            free(c2);
            c2 = DbScalar("SELECT COALESCE(case_id,'') FROM meetings WHERE id=? LIMIT 1", (const char*[]){ id }, 1);
            if (c2 && c2[0]) { if (out) OmniCopy(out, cap, c2); free(c2); return 1; }
            free(c2);
            c2 = DbScalar("SELECT COALESCE(case_id,'') FROM photo3d_jobs WHERE id=? LIMIT 1", (const char*[]){ id }, 1);
            if (c2 && c2[0]) { if (out) OmniCopy(out, cap, c2); free(c2); return 1; }
            free(c2);
            c2 = DbScalar("SELECT COALESCE(case_id,'') FROM case_events WHERE id=? LIMIT 1", NULL, 0);
            (void)tbl; (void)c2;
        }
    }
    return 0;
}

static char* OmniPayloadClip(cJSON* args) {
    char* js;
    char buf[2200];
    cJSON* cp;
    if (!args) return _strdup("{}");
    cp = cJSON_Duplicate(args, 1);
    if (!cp) return _strdup("{}");
    /* 去掉可能很大的二进制/上下文载荷，保持事件可追溯且轻量 */
    cJSON_DeleteItemFromObjectCaseSensitive(cp, "audio");
    cJSON_DeleteItemFromObjectCaseSensitive(cp, "ui_context");
    cJSON_DeleteItemFromObjectCaseSensitive(cp, "photos");
    cJSON_DeleteItemFromObjectCaseSensitive(cp, "image");
    js = cJSON_PrintUnformatted(cp);
    cJSON_Delete(cp);
    if (!js) return _strdup("{}");
    OmniClip(buf, sizeof(buf), js, 1900);
    free(js);
    return _strdup(buf);
}

void XzOmniPublish(const char* type, const char* category, const char* case_id,
                   const char* actor, const char* source, const char* ref_id,
                   cJSON* payload) {
    char id[80], at[32], hashIn[4096], fp[65], *pjs = NULL;
    char cid[160] = "";
    long long ts;
    if (!g_db || !type || !type[0]) return;
    OmniEnsureTables();
    if (case_id && case_id[0]) {
        char* r = DbScalar("SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", (const char*[]){ case_id, case_id }, 2);
        if (r && r[0]) { OmniCopy(cid, sizeof(cid), r); }
        else OmniCopy(cid, sizeof(cid), case_id);
        free(r);
    }
    pjs = OmniPayloadClip(payload);
    NewId("oevt", id, sizeof(id));
    NowStr(at, sizeof(at));
    ts = (long long)time(NULL);
    _snprintf(hashIn, sizeof(hashIn), "%s|%s|%s|%s|%s|%s|%s", type, cid, actor ? actor : "", source ? source : "",
              ref_id ? ref_id : "", payload ? pjs : "{}", at);
    hashIn[sizeof(hashIn) - 1] = 0;
    /* 指纹不含时间，便于相同业务事实去重/聚合 */
    {
        char fpIn[4096];
        _snprintf(fpIn, sizeof(fpIn), "%s|%s|%s|%s|%s|%s", type, cid, actor ? actor : "", source ? source : "",
                  ref_id ? ref_id : "", payload ? pjs : "{}");
        fpIn[sizeof(fpIn) - 1] = 0;
        Sha256Hex(fpIn, fp);
    }
    {
        char tsb[32];
        _snprintf(tsb, sizeof(tsb), "%lld", ts);
        const char* ps[13];
        ps[0] = id; ps[1] = at; ps[2] = tsb; ps[3] = type; ps[4] = category ? category : "";
        ps[5] = cid; ps[6] = actor ? actor : ""; ps[7] = source ? source : ""; ps[8] = ref_id ? ref_id : "";
        ps[9] = type; ps[10] = pjs ? pjs : "{}"; ps[11] = fp; ps[12] = NULL;
        DbRun("INSERT INTO omni_events(id,at,ts,type,category,case_id,actor,source,ref_id,action,payload_json,fingerprint,processed) "
              "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,0)", ps, 12);
    }
    if (pjs) free(pjs);
}

void XzOmniOnAction(const char* action_name, cJSON* args, const char* user) {
    const char* type = NULL, *cat = NULL, *src = NULL;
    char cid[160] = "";
    if (!g_db || !action_name || !action_name[0]) return;
    if (!OmniShouldRecord(action_name, &type, &cat, &src)) return;
    OmniEnsureTables();
    OmniExtractCaseId(args, cid, sizeof(cid));
    if (!cid[0]) {
        /* 对页面上下文与对话类事件，尝试从当前 assist_context 取案件 */
        if (!strcmp(action_name, "assist.ctx.report") || !strcmp(action_name, "assist.turn") || !strcmp(action_name, "assist.voice.turn")) {
            char* cur = DbScalar("SELECT COALESCE(value_json,'') FROM assist_context WHERE k='current' LIMIT 1", NULL, 0);
            if (cur && cur[0] == '{') {
                cJSON* cj = cJSON_Parse(cur);
                if (cj) {
                    const char* cc = XuJStr(cj, "case_id");
                    if (cc && cc[0]) OmniCopy(cid, sizeof(cid), cc);
                    cJSON_Delete(cj);
                }
            }
            free(cur);
        }
    }
    {
        cJSON* pay = args ? cJSON_Duplicate(args, 1) : cJSON_CreateObject();
        if (pay && !cJSON_IsObject(pay)) { cJSON_Delete(pay); pay = cJSON_CreateObject(); }
        /* 附加上下文案件信息 */
        if (pay && cid[0]) {
            if (!XuJStr(pay, "case_id")[0]) cJSON_AddStringToObject(pay, "case_id", cid);
        }
        XzOmniPublish(type ? type : "action.unknown", cat ? cat : "system", cid, user ? user : "admin",
                      src ? src : "core", XuJStr(args, "id"), pay);
        if (pay) cJSON_Delete(pay);
    }
}

static cJSON* OmniEventsListJson(cJSON* args) {
    const char* cid = XuJStr(args, "case_id");
    const char* type = XuJStr(args, "type");
    int limit = XuJInt(args, "limit", 50);
    long long since = (long long)XuJNum(args, "since_seq", 0);
    char sql[600];
    sqlite3_stmt* st = NULL;
    cJSON* arr = cJSON_CreateArray();
    cJSON* o = cJSON_CreateObject();
    if (limit < 1) limit = 1;
    if (limit > 300) limit = 300;
    _snprintf(sql, sizeof(sql),
              "SELECT id,at,type,category,case_id,actor,source,ref_id,action,payload_json,fingerprint,processed "
              "FROM omni_events WHERE (?='' OR case_id=?) AND (?='' OR type=?) AND rowid>? ORDER BY rowid DESC LIMIT %d", limit);
    sql[sizeof(sql) - 1] = 0;
    DbLock();
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        char sb[32];
        _snprintf(sb, sizeof(sb), "%lld", since);
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, cid, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 3, type, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 4, type, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 5, sb, -1, SQLITE_TRANSIENT);
        while (st && S.step(st) == SQLITE_ROW) {
            cJSON* e = cJSON_CreateObject();
            cJSON_AddStringToObject(e, "id", (const char*)S.column_text(st, 0));
            cJSON_AddStringToObject(e, "at", (const char*)S.column_text(st, 1));
            cJSON_AddStringToObject(e, "type", (const char*)S.column_text(st, 2));
            cJSON_AddStringToObject(e, "category", (const char*)S.column_text(st, 3));
            cJSON_AddStringToObject(e, "case_id", (const char*)S.column_text(st, 4));
            cJSON_AddStringToObject(e, "actor", (const char*)S.column_text(st, 5));
            cJSON_AddStringToObject(e, "source", (const char*)S.column_text(st, 6));
            cJSON_AddStringToObject(e, "ref_id", (const char*)S.column_text(st, 7));
            cJSON_AddStringToObject(e, "action", (const char*)S.column_text(st, 8));
            {
                cJSON* pj = cJSON_Parse((const char*)S.column_text(st, 9));
                cJSON_AddItemToObject(e, "payload", pj ? pj : cJSON_CreateObject());
            }
            cJSON_AddStringToObject(e, "fingerprint", (const char*)S.column_text(st, 10));
            cJSON_AddNumberToObject(e, "processed", S.column_int(st, 11));
            cJSON_AddItemToArray(arr, e);
        }
        S.finalize(st);
    }
    DbUnlock();
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddItemToObject(o, "events", arr);
    cJSON_AddNumberToObject(o, "count", cJSON_GetArraySize(arr));
    return o;
}

static cJSON* OmniEventsStats(void) {
    cJSON* o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddNumberToObject(o, "total", DbInt("SELECT COUNT(*) FROM omni_events", NULL, 0));
    cJSON_AddNumberToObject(o, "unprocessed", DbInt("SELECT COUNT(*) FROM omni_events WHERE processed=0", NULL, 0));
    {
        cJSON* cats = XuQ("SELECT COALESCE(category,'') AS category, COUNT(*) AS n FROM omni_events GROUP BY category ORDER BY n DESC", NULL, NULL, NULL, 20);
        cJSON* types = XuQ("SELECT COALESCE(type,'') AS type, COUNT(*) AS n FROM omni_events GROUP BY type ORDER BY n DESC", NULL, NULL, NULL, 20);
        cJSON_AddItemToObject(o, "by_category", cats ? cats : cJSON_CreateArray());
        cJSON_AddItemToObject(o, "by_type", types ? types : cJSON_CreateArray());
    }
    return o;
}

/* ================================================================== */
/* 引用/字符串缓冲小工具                                               */
/* ================================================================== */

static void OmniAddUiUnique(cJSON* ui, cJSON* item) {
    char* key;
    cJSON* it;
    if (!ui || !item) return;
    key = cJSON_PrintUnformatted(item);
    if (!key) return;
    cJSON_ArrayForEach(it, ui) {
        char* k2 = cJSON_PrintUnformatted(it);
        if (k2 && !strcmp(k2, key)) { free(k2); free(key); return; }
        if (k2) free(k2);
    }
    cJSON_AddItemToArray(ui, cJSON_Duplicate(item, 1));
    free(key);
}

static void OmniAddRef(cJSON* refs, const char* ref, const char* kind, const char* id, const char* label) {
    cJSON* it;
    if (!refs || !ref || !ref[0]) return;
    cJSON_ArrayForEach(it, refs) {
        if (cJSON_IsString(it) && !strcmp(it->valuestring, ref)) return;
        if (cJSON_IsObject(it)) {
            const char* r = XuJStr(it, "ref");
            if (r[0] && !strcmp(r, ref)) return;
        }
    }
    cJSON_AddItemToArray(refs, cJSON_CreateString(ref));
    (void)kind; (void)id; (void)label;
}

static void OmniAddCite(cJSON* cites, const char* ref, const char* kind, const char* id, const char* label, const char* detail) {
    cJSON* it;
    cJSON* c;
    if (!cites || !ref || !ref[0]) return;
    cJSON_ArrayForEach(it, cites) {
        const char* r = cJSON_IsObject(it) ? XuJStr(it, "ref") : (cJSON_IsString(it) ? it->valuestring : "");
        if (r[0] && !strcmp(r, ref)) return;
    }
    c = cJSON_CreateObject();
    cJSON_AddStringToObject(c, "ref", ref);
    cJSON_AddStringToObject(c, "kind", kind ? kind : "");
    cJSON_AddStringToObject(c, "id", id ? id : "");
    cJSON_AddStringToObject(c, "label", label ? label : "");
    cJSON_AddStringToObject(c, "detail", detail ? detail : "");
    cJSON_AddItemToArray(cites, c);
}

static int OmniTableExists(const char* name) {
    int ok = 0;
    DbLock();
    ok = XuHasTableLocked(name);
    DbUnlock();
    return ok;
}

static int OmniTableHasColumn(const char* table, const char* col) {
    sqlite3_stmt* st = NULL;
    int found = 0;
    char sql[200];
    if (!table || !col) return 0;
    _snprintf(sql, sizeof(sql), "PRAGMA table_info(%s)", table);
    DbLock();
    if (g_db && S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        while (S.step(st) == SQLITE_ROW) {
            const char* n = (const char*)S.column_text(st, 1);
            if (n && !strcmp(n, col)) { found = 1; break; }
        }
        S.finalize(st);
    }
    DbUnlock();
    return found;
}

/* 解析案件：支持 id/案号/标题关键词；hint 优先；均无返回 NULL */
static char* OmniResolveCaseInput(const char* in, const char* textHint) {
    if (in && in[0]) {
        char* r = DbScalar("SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", (const char*[]){ in, in }, 2);
        if (r && r[0]) return r;
        free(r);
        /* 标题包含匹配 */
        {
            char pat[260];
            _snprintf(pat, sizeof(pat), "%%%s%%", in);
            r = DbScalar("SELECT id FROM cases WHERE title LIKE ? ORDER BY COALESCE(created_at,'') DESC LIMIT 1", (const char*[]){ pat }, 1);
            if (r && r[0]) return r;
            free(r);
        }
    }
    /* 从文本中匹配案号或标题关键词 */
    if (textHint && textHint[0]) {
        cJSON* cases = XuQ("SELECT id,COALESCE(case_no,'') AS case_no,COALESCE(title,'') AS title FROM cases ORDER BY COALESCE(created_at,'') DESC LIMIT 80", NULL, NULL, NULL, 0);
        cJSON* it;
        int bestScore = 0;
        char bestId[160] = "";
        if (cases) {
            cJSON_ArrayForEach(it, cases) {
                const char* id = XuJStr(it, "id");
                const char* no = XuJStr(it, "case_no");
                const char* title = XuJStr(it, "title");
                int score = 0;
                if (no[0] && strstr(textHint, no)) score = 1000;
                else if (title[0] && strstr(textHint, title)) score = 900 + (int)strlen(title);
                else if (title[0]) {
                    int tl = (int)strlen(title), i;
                    for (i = 0; i + 3 <= tl; i += 3) {
                        char tok[16];
                        int len = 0;
                        /* 按 UTF-8 取 2 个汉字=6字节 */
                        int seg = (i + 6 <= tl) ? 6 : tl - i;
                        if (seg < 6) break;
                        memcpy(tok, title + i, seg);
                        tok[seg] = 0;
                        if (strstr(tok, "案件") || strstr(tok, "测试") || strstr(tok, "临时") ||
                            strstr(tok, "演练") || strstr(tok, "交互") || strstr(tok, "语义") ||
                            strstr(tok, "审查") || strstr(tok, "验证")) continue;
                        if (strstr(textHint, tok)) { score = 100 + seg + i; break; }
                        (void)len;
                    }
                }
                if (score > bestScore && id[0]) {
                    bestScore = score;
                    OmniCopy(bestId, sizeof(bestId), id);
                }
            }
            cJSON_Delete(cases);
        }
        if (bestScore > 0 && bestId[0]) return _strdup(bestId);
    }
    /* 当前界面上下文 */
    {
        char* cur = DbScalar("SELECT COALESCE(value_json,'') FROM assist_context WHERE k='current' LIMIT 1", NULL, 0);
        if (cur && cur[0] == '{') {
            cJSON* cj = cJSON_Parse(cur);
            const char* cc = cj ? XuJStr(cj, "case_id") : "";
            if (cc && cc[0]) {
                char* r = DbScalar("SELECT id FROM cases WHERE id=? LIMIT 1", (const char*[]){ cc }, 1);
                if (r && r[0]) { free(cur); cJSON_Delete(cj); return r; }
                free(r);
            }
            if (cj) cJSON_Delete(cj);
        }
        free(cur);
    }
    /* 最近案件 */
    {
        char* r = DbScalar("SELECT id FROM cases ORDER BY COALESCE(created_at,'') DESC LIMIT 1", NULL, 0);
        if (r && r[0]) return r;
        free(r);
    }
    return NULL;
}

/* ================================================================== */
/* 统一案件全景上下文（按预算组装 + 可追溯引用）                       */
/* ================================================================== */

static int OmniAppendSection(cJSON* sections, cJSON* refs, cJSON* cites, XuBuf* text,
                             const char* key, const char* title, const char* body,
                             int* remaining, int* truncatedFlag) {
    int len = body ? (int)strlen(body) : 0;
    cJSON* sec;
    char clipped[4096];
    int used;
    if (len <= 0) return 0;
    if (*remaining < 80) { *truncatedFlag = 1; return 0; }
    if (len > *remaining - 60) {
        OmniClip(clipped, sizeof(clipped), body, (size_t)(*remaining - 60 > 200 ? *remaining - 60 : 200));
        body = clipped;
        len = (int)strlen(body);
        *truncatedFlag = 1;
    }
    sec = cJSON_CreateObject();
    cJSON_AddStringToObject(sec, "key", key);
    cJSON_AddStringToObject(sec, "title", title);
    cJSON_AddStringToObject(sec, "text", body);
    cJSON_AddNumberToObject(sec, "chars", len);
    cJSON_AddItemToArray(sections, sec);
    XuBufAddF(text, "## %s\n%s\n\n", title, body);
    used = len + (int)strlen(title) + 8;
    *remaining -= used;
    (void)refs; (void)cites;
    return 1;
}

static void OmniAddSectionRefInfo(cJSON* sec, cJSON* refs, cJSON* cites, const char* ref, const char* kind, const char* id, const char* label, const char* detail) {
    cJSON* arr;
    if (!sec) return;
    arr = cJSON_GetObjectItemCaseSensitive(sec, "refs");
    if (!arr) { arr = cJSON_CreateArray(); cJSON_AddItemToObject(sec, "refs", arr); }
    OmniAddRef(arr, ref, kind, id, label);
    OmniAddRef(refs, ref, kind, id, label);
    OmniAddCite(cites, ref, kind, id, label, detail);
}

static char* OmniSectionRaw(cJSON* sec) {
    cJSON* t = sec ? cJSON_GetObjectItemCaseSensitive(sec, "text") : NULL;
    return (t && cJSON_IsString(t) && t->valuestring) ? t->valuestring : "";
}
static void OmniSectionSetText(cJSON* sec, const char* text) {
    cJSON* t;
    char* cp;
    if (!sec) return;
    t = cJSON_GetObjectItemCaseSensitive(sec, "text");
    if (text) {
        cJSON_ReplaceItemInObjectCaseSensitive(sec, "text", cJSON_CreateString(text));
        cJSON_ReplaceItemInObjectCaseSensitive(sec, "chars", cJSON_CreateNumber((double)strlen(text)));
    } else if (t) {
        cp = _strdup(t->valuestring ? t->valuestring : "");
        (void)cp;
    }
}

/* 组装案件全景上下文；persist != 0 时写入 omni_context。返回 cJSON*（调用方删除） */
static cJSON* OmniBuildContext(const char* case_id, const char* query, int budget,
                               const char* session_id, const char* page, const char* goal, int persist) {
    cJSON* root = cJSON_CreateObject();
    cJSON* sections = cJSON_CreateArray();
    cJSON* refs = cJSON_CreateArray();
    cJSON* cites = cJSON_CreateArray();
    XuBuf text;
    int remaining, truncated = 0;
    char caseTitle[260] = "", caseNo[80] = "", caseStatus[40] = "", caseType[40] = "", caseSev[40] = "", caseOwner[80] = "", caseSummary[600] = "";
    char generatedAt[32], fp[65];
    char* cid = NULL;
    if (!root) return NULL;
    if (budget < 800) budget = 800;
    if (budget > 20000) budget = 20000;
    remaining = budget;
    XuBufInit(&text);
    NowStr(generatedAt, sizeof(generatedAt));
    cid = OmniResolveCaseInput(case_id, query && query[0] ? query : (goal ? goal : ""));
    if (!cid) {
        cJSON_AddBoolToObject(root, "ok", 0);
        cJSON_AddStringToObject(root, "message", "未找到案件（请指定案件或先打开案件详情）");
        cJSON_Delete(sections); cJSON_Delete(refs); cJSON_Delete(cites); XuBufFree(&text);
        return root;
    }
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddStringToObject(root, "case_id", cid);
    cJSON_AddStringToObject(root, "generated_at", generatedAt);
    cJSON_AddNumberToObject(root, "budget_chars", budget);

    /* 1. 案件摘要 */
    {
        cJSON* crow = XuQ1("SELECT id,COALESCE(case_no,'') AS case_no,COALESCE(title,'') AS title,COALESCE(type,'') AS type,"
                           "COALESCE(status,'') AS status,COALESCE(severity,'') AS severity,COALESCE(owner,'') AS owner,"
                           "COALESCE(summary,'') AS summary,COALESCE(occurred_at,'') AS occurred_at,COALESCE(created_at,'') AS created_at "
                           "FROM cases WHERE id=?", cid, NULL, NULL);
        XuBuf b;
        cJSON* sec;
        XuBufInit(&b);
        if (crow) {
            OmniCopy(caseNo, sizeof(caseNo), XuJStr(crow, "case_no"));
            OmniCopy(caseTitle, sizeof(caseTitle), XuJStr(crow, "title"));
            OmniCopy(caseType, sizeof(caseType), XuJStr(crow, "type"));
            OmniCopy(caseStatus, sizeof(caseStatus), XuJStr(crow, "status"));
            OmniCopy(caseSev, sizeof(caseSev), XuJStr(crow, "severity"));
            OmniCopy(caseOwner, sizeof(caseOwner), XuJStr(crow, "owner"));
            OmniCopy(caseSummary, sizeof(caseSummary), XuJStr(crow, "summary"));
        }
        XuBufAddF(&b, "案号：%s｜标题：%s｜类型：%s｜状态：%s｜等级：%s｜承办：%s｜立案时间：%s\n摘要：%s",
                  caseNo[0] ? caseNo : "—", caseTitle[0] ? caseTitle : cid, caseType[0] ? caseType : "—",
                  caseStatus[0] ? caseStatus : "—", caseSev[0] ? caseSev : "—", caseOwner[0] ? caseOwner : "—",
                  crow ? XuJStr(crow, "created_at") : "—", caseSummary[0] ? caseSummary : "（未填写）");
        sec = cJSON_CreateObject();
        cJSON_AddStringToObject(sec, "key", "case_summary");
        cJSON_AddStringToObject(sec, "title", "案件摘要");
        cJSON_AddStringToObject(sec, "text", b.p ? b.p : "");
        cJSON_AddNumberToObject(sec, "chars", b.len);
        cJSON_AddItemToArray(sections, sec);
        XuBufAddF(&text, "## 案件摘要\n%s\n\n", b.p ? b.p : "");
        { char r[200]; _snprintf(r, sizeof(r), "case:%s", cid); r[sizeof(r) - 1] = 0;
          OmniAddSectionRefInfo(sec, refs, cites, r, "case", cid, caseTitle[0] ? caseTitle : caseNo, "案件主数据"); }
        remaining -= b.len + 8;
        XuBufFree(&b);
        if (crow) cJSON_Delete(crow);
    }

    /* 2. 统计概览 */
    {
        XuBuf b;
        cJSON* sec;
        int evN = DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=?", (const char*[]){ cid }, 1);
        int docN = DbInt("SELECT COUNT(*) FROM documents WHERE case_id=?", (const char*[]){ cid }, 1);
        int docDraft = DbInt("SELECT COUNT(*) FROM documents WHERE case_id=? AND status='DRAFT'", (const char*[]){ cid }, 1);
        int dlP = DbInt("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE'", (const char*[]){ cid }, 1);
        int dlO = DbInt("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE' AND due_at < datetime('now','localtime')", (const char*[]){ cid }, 1);
        int dlS = DbInt("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE' AND due_at>=datetime('now','localtime') AND due_at<=datetime('now','localtime','+7 day')", (const char*[]){ cid }, 1);
        int perN = DbInt("SELECT COUNT(*) FROM case_persons WHERE case_id=?", (const char*[]){ cid }, 1);
        int propN = DbInt("SELECT COUNT(*) FROM properties WHERE case_id=?", (const char*[]){ cid }, 1);
        int evtN = DbInt("SELECT COUNT(*) FROM case_events WHERE case_id=?", (const char*[]){ cid }, 1);
        int todoO = DbInt("SELECT COUNT(*) FROM agent_todos WHERE case_id=? AND status NOT IN ('done','completed','cancelled','canceled')", (const char*[]){ cid }, 1);
        int svN = OmniTableExists("surveil_analyses") ? DbInt("SELECT COUNT(*) FROM surveil_analyses WHERE case_id=?", (const char*[]){ cid }, 1) : 0;
        int swN = OmniTableExists("swarm_runs") ? DbInt("SELECT COUNT(*) FROM swarm_runs WHERE case_id=?", (const char*[]){ cid }, 1) : 0;
        int memN = OmniTableExists("memory_items") ? DbInt("SELECT COUNT(*) FROM memory_items WHERE case_id=?", (const char*[]){ cid }, 1) : 0;
        int p3N = OmniTableExists("photo3d_jobs") ? DbInt("SELECT COUNT(*) FROM photo3d_jobs WHERE case_id=?", (const char*[]){ cid }, 1) : 0;
        int ptN = OmniTableExists("portrait_sketches") ? DbInt("SELECT COUNT(*) FROM portrait_sketches WHERE case_id=?", (const char*[]){ cid }, 1) : 0;
        XuBufInit(&b);
        XuBufAddF(&b, "证据 %d｜文书 %d（草稿 %d）｜期限未结 %d（超期 %d，7日内 %d）｜人员关联 %d｜财物 %d\n"
                      "时间线事件 %d｜待办未完成 %d｜监控分析 %d｜蜂群研判 %d｜记忆材料 %d｜照片3D任务 %d｜模拟画像 %d",
                  evN, docN, docDraft, dlP, dlO, dlS, perN, propN, evtN, todoO, svN, swN, memN, p3N, ptN);
        sec = cJSON_CreateObject();
        cJSON_AddStringToObject(sec, "key", "stats");
        cJSON_AddStringToObject(sec, "title", "态势统计");
        cJSON_AddStringToObject(sec, "text", b.p ? b.p : "");
        cJSON_AddNumberToObject(sec, "chars", b.len);
        cJSON_AddItemToArray(sections, sec);
        XuBufAddF(&text, "## 态势统计\n%s\n\n", b.p ? b.p : "");
        remaining -= b.len + 8;
        XuBufFree(&b);
        cJSON_AddItemToObject(root, "metrics", cJSON_CreateObject());
        {
            cJSON* m = cJSON_GetObjectItemCaseSensitive(root, "metrics");
            cJSON_AddNumberToObject(m, "evidence", evN); cJSON_AddNumberToObject(m, "documents", docN);
            cJSON_AddNumberToObject(m, "documents_draft", docDraft); cJSON_AddNumberToObject(m, "deadlines_pending", dlP);
            cJSON_AddNumberToObject(m, "deadlines_overdue", dlO); cJSON_AddNumberToObject(m, "deadlines_soon", dlS);
            cJSON_AddNumberToObject(m, "persons", perN); cJSON_AddNumberToObject(m, "properties", propN);
            cJSON_AddNumberToObject(m, "events", evtN); cJSON_AddNumberToObject(m, "todos_open", todoO);
            cJSON_AddNumberToObject(m, "surveil_analyses", svN); cJSON_AddNumberToObject(m, "swarm_runs", swN);
            cJSON_AddNumberToObject(m, "memory_items", memN); cJSON_AddNumberToObject(m, "photo3d_jobs", p3N);
            cJSON_AddNumberToObject(m, "portraits", ptN);
        }
    }

    /* 3. 期限与提醒 */
    if (OmniTableExists("deadlines") && remaining > 120) {
        cJSON* rows = XuQ("SELECT id,COALESCE(node_type,'') AS node_type,COALESCE(due_at,'') AS due_at,COALESCE(status,'') AS status,"
                          "COALESCE(legal_basis,'') AS legal_basis, "
                          "CASE WHEN status<>'DONE' AND due_at<datetime('now','localtime') THEN 1 ELSE 0 END AS overdue "
                          "FROM deadlines WHERE case_id=? ORDER BY overdue DESC, due_at ASC LIMIT 8", cid, NULL, NULL, 0);
        cJSON* it;
        XuBuf b;
        cJSON* sec = cJSON_CreateObject();
        XuBufInit(&b);
        cJSON_ArrayForEach(it, rows) {
            char ref[200];
            _snprintf(ref, sizeof(ref), "dl:%s", XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0;
            XuBufAddF(&b, "- %s｜到期 %s｜状态 %s%s\n", XuJStr(it, "node_type"), XuJStr(it, "due_at"), XuJStr(it, "status"),
                      XuJInt(it, "overdue", 0) ? "（已超期）" : "");
            OmniAddSectionRefInfo(sec, refs, cites, ref, "deadline", XuJStr(it, "id"), XuJStr(it, "node_type"), XuJStr(it, "due_at"));
        }
        if (b.len == 0) XuBufAdd(&b, "无期限记录");
        cJSON_AddStringToObject(sec, "key", "deadlines");
        cJSON_AddStringToObject(sec, "title", "期限与强制措施");
        cJSON_AddStringToObject(sec, "text", b.p ? b.p : "");
        cJSON_AddNumberToObject(sec, "chars", b.len);
        cJSON_AddItemToArray(sections, sec);
        XuBufAddF(&text, "## 期限与强制措施\n%s\n\n", b.p ? b.p : "");
        remaining -= b.len + 8;
        XuBufFree(&b);
        if (rows) cJSON_Delete(rows);
    }

    /* 4. 健康度与缺口（最新快照/问题） */
    if (OmniTableExists("health_snapshots") && remaining > 140) {
        cJSON* hs = XuQ1("SELECT id,COALESCE(score,0) AS score,COALESCE(grade,'') AS grade,COALESCE(created_at,'') AS created_at "
                         "FROM health_snapshots WHERE case_id=? ORDER BY created_at DESC, rowid DESC LIMIT 1", cid, NULL, NULL);
        cJSON* issues = OmniTableExists("health_issues") ? XuQ("SELECT id,COALESCE(code,'') AS code,COALESCE(severity,'') AS severity,"
                                                               "COALESCE(title,'') AS title,COALESCE(detail,'') AS detail,COALESCE(suggestion,'') AS suggestion,"
                                                               "COALESCE(status,'') AS status,COALESCE(refs_json,'[]') AS refs_json "
                                                               "FROM health_issues WHERE case_id=? AND status='open' ORDER BY CASE severity WHEN 'critical' THEN 0 WHEN 'high' THEN 1 WHEN 'medium' THEN 2 ELSE 3 END, code LIMIT 6",
                                                               cid, NULL, NULL, 0) : NULL;
        cJSON* it;
        XuBuf b;
        cJSON* sec = cJSON_CreateObject();
        XuBufInit(&b);
        if (hs) {
            XuBufAddF(&b, "最新健康度：%.1f 分（%s 级）｜快照 %s\n", XuJNum(hs, "score", 0), XuJStr(hs, "grade"), XuJStr(hs, "created_at"));
            {
                char ref[200];
                _snprintf(ref, sizeof(ref), "health:%s", XuJStr(hs, "id")); ref[sizeof(ref) - 1] = 0;
                OmniAddSectionRefInfo(sec, refs, cites, ref, "health", XuJStr(hs, "id"), "健康度快照", XuJStr(hs, "grade"));
            }
        } else XuBufAdd(&b, "尚未进行健康度体检\n");
        if (issues) {
            cJSON_ArrayForEach(it, issues) {
                char ref[200];
                _snprintf(ref, sizeof(ref), "issue:%s", XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0;
                XuBufAddF(&b, "- [%s] %s：%s（建议：%s）\n", XuJStr(it, "severity"), XuJStr(it, "title"), XuJStr(it, "detail"), XuJStr(it, "suggestion"));
                OmniAddSectionRefInfo(sec, refs, cites, ref, "issue", XuJStr(it, "id"), XuJStr(it, "title"), XuJStr(it, "suggestion"));
            }
            cJSON_Delete(issues);
        }
        cJSON_AddStringToObject(sec, "key", "health_gaps");
        cJSON_AddStringToObject(sec, "title", "健康度与未解决缺口");
        cJSON_AddStringToObject(sec, "text", b.p ? b.p : "");
        cJSON_AddNumberToObject(sec, "chars", b.len);
        cJSON_AddItemToArray(sections, sec);
        XuBufAddF(&text, "## 健康度与未解决缺口\n%s\n\n", b.p ? b.p : "");
        remaining -= b.len + 8;
        XuBufFree(&b);
        if (hs) cJSON_Delete(hs);
    }

    /* 5. 证据清单 */
    if (remaining > 120) {
        cJSON* rows = XuQ("SELECT id,COALESCE(code,'') AS code,COALESCE(type,'') AS type,COALESCE(status,'') AS status,"
                          "COALESCE(description,'') AS description,COALESCE(collected_at,'') AS collected_at "
                          "FROM evidence WHERE case_id=? ORDER BY collected_at DESC LIMIT 8", cid, NULL, NULL, 0);
        cJSON* it;
        XuBuf b;
        cJSON* sec = cJSON_CreateObject();
        XuBufInit(&b);
        cJSON_ArrayForEach(it, rows) {
            char ref[200];
            _snprintf(ref, sizeof(ref), "ev:%s", XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0;
            XuBufAddF(&b, "- %s｜%s｜%s｜%s｜%s\n", XuJStr(it, "code"), XuJStr(it, "type"), XuJStr(it, "status"),
                      XuJStr(it, "collected_at"), XuJStr(it, "description"));
            OmniAddSectionRefInfo(sec, refs, cites, ref, "evidence", XuJStr(it, "id"), XuJStr(it, "code"), XuJStr(it, "description"));
        }
        if (b.len == 0) XuBufAdd(&b, "暂无证据");
        cJSON_AddStringToObject(sec, "key", "evidence");
        cJSON_AddStringToObject(sec, "title", "证据清单（最近）");
        cJSON_AddStringToObject(sec, "text", b.p ? b.p : "");
        cJSON_AddNumberToObject(sec, "chars", b.len);
        cJSON_AddItemToArray(sections, sec);
        XuBufAddF(&text, "## 证据清单（最近）\n%s\n\n", b.p ? b.p : "");
        remaining -= b.len + 8;
        XuBufFree(&b);
        if (rows) cJSON_Delete(rows);
    }

    /* 6. 近期时间线 */
    if (remaining > 140) {
        cJSON* rows = XuQ("SELECT seq,COALESCE(actor,'') AS actor,COALESCE(kind,'') AS kind,COALESCE(detail,'') AS detail,"
                          "COALESCE(at,'') AS at FROM case_events WHERE case_id=? ORDER BY seq DESC LIMIT 10", cid, NULL, NULL, 0);
        cJSON* it;
        XuBuf b;
        cJSON* sec = cJSON_CreateObject();
        XuBufInit(&b);
        cJSON_ArrayForEach(it, rows) {
            char ref[80];
            _snprintf(ref, sizeof(ref), "event:%s", XuJStr(it, "seq")); ref[sizeof(ref) - 1] = 0;
            XuBufAddF(&b, "- %s｜%s｜%s｜%s\n", XuJStr(it, "at"), XuJStr(it, "kind"), XuJStr(it, "actor"), XuJStr(it, "detail"));
            OmniAddSectionRefInfo(sec, refs, cites, ref, "event", XuJStr(it, "seq"), XuJStr(it, "kind"), XuJStr(it, "detail"));
        }
        if (b.len == 0) XuBufAdd(&b, "暂无时间线事件");
        cJSON_AddStringToObject(sec, "key", "timeline");
        cJSON_AddStringToObject(sec, "title", "近期时间线");
        cJSON_AddStringToObject(sec, "text", b.p ? b.p : "");
        cJSON_AddNumberToObject(sec, "chars", b.len);
        cJSON_AddItemToArray(sections, sec);
        XuBufAddF(&text, "## 近期时间线\n%s\n\n", b.p ? b.p : "");
        remaining -= b.len + 8;
        XuBufFree(&b);
        if (rows) cJSON_Delete(rows);
    }

    /* 7. 记忆摘要与冲突 */
    if (OmniTableExists("memory_items") && remaining > 120) {
        cJSON* conflicts = OmniTableExists("memory_conflicts") ? XuQ("SELECT id,COALESCE(key,'') AS key,COALESCE(field,'') AS field,"
                                                                    "COALESCE(value_a,'') AS value_a,COALESCE(value_b,'') AS value_b,"
                                                                    "COALESCE(status,'') AS status,COALESCE(item_a,'') AS item_a,COALESCE(item_b,'') AS item_b "
                                                                    "FROM memory_conflicts WHERE case_id=? AND status='open' ORDER BY created_at DESC LIMIT 5", cid, NULL, NULL, 0) : NULL;
        cJSON* items = XuQ("SELECT id,COALESCE(type,'') AS type,COALESCE(title,'') AS title,COALESCE(substr(summary,1,120),'') AS summary,"
                           "COALESCE(observed_at,'') AS observed_at FROM memory_items WHERE case_id=? ORDER BY COALESCE(updated_at,created_at) DESC LIMIT 5", cid, NULL, NULL, 0);
        cJSON* it;
        XuBuf b;
        cJSON* sec = cJSON_CreateObject();
        XuBufInit(&b);
        if (conflicts) {
            cJSON_ArrayForEach(it, conflicts) {
                char ref[200];
                _snprintf(ref, sizeof(ref), "mem:%s", XuJStr(it, "item_a")[0] ? XuJStr(it, "item_a") : XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0;
                XuBufAddF(&b, "- 【待核实矛盾】%s.%s：%s ≠ %s\n", XuJStr(it, "key"), XuJStr(it, "field"), XuJStr(it, "value_a"), XuJStr(it, "value_b"));
                OmniAddSectionRefInfo(sec, refs, cites, ref, "memory", XuJStr(it, "item_a"), "记忆冲突", XuJStr(it, "key"));
            }
            cJSON_Delete(conflicts);
        }
        if (items) {
            cJSON_ArrayForEach(it, items) {
                char ref[200];
                _snprintf(ref, sizeof(ref), "mem:%s", XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0;
                XuBufAddF(&b, "- [%s] %s（%s）：%s\n", XuJStr(it, "type"), XuJStr(it, "title"), XuJStr(it, "observed_at"), XuJStr(it, "summary"));
                OmniAddSectionRefInfo(sec, refs, cites, ref, "memory", XuJStr(it, "id"), XuJStr(it, "title"), XuJStr(it, "summary"));
            }
            cJSON_Delete(items);
        }
        if (b.len > 0) {
            cJSON_AddStringToObject(sec, "key", "memory");
            cJSON_AddStringToObject(sec, "title", "长期记忆与冲突");
            cJSON_AddStringToObject(sec, "text", b.p ? b.p : "");
            cJSON_AddNumberToObject(sec, "chars", b.len);
            cJSON_AddItemToArray(sections, sec);
            XuBufAddF(&text, "## 长期记忆与冲突\n%s\n\n", b.p ? b.p : "");
            remaining -= b.len + 8;
        } else cJSON_Delete(sec);
        XuBufFree(&b);
    }

    /* 8. 蜂群最新结果 */
    if (OmniTableExists("swarm_runs") && remaining > 140) {
        cJSON* sr = XuQ1("SELECT id,COALESCE(status,'') AS status,COALESCE(trigger_type,'') AS trigger_type,COALESCE(created_at,'') AS created_at,"
                         "COALESCE(summary_json,'{}') AS summary_json FROM swarm_runs WHERE case_id=? ORDER BY created_at DESC, rowid DESC LIMIT 1", cid, NULL, NULL);
        if (sr) {
            cJSON* sum = cJSON_Parse(XuJStr(sr, "summary_json"));
            const char* headline = sum ? XuJStr(sum, "headline") : "";
            XuBuf b;
            cJSON* sec = cJSON_CreateObject();
            char ref[200];
            XuBufInit(&b);
            XuBufAddF(&b, "最近蜂群研判：%s｜状态 %s｜触发 %s｜时间 %s\n结论：%s\n", XuJStr(sr, "id"), XuJStr(sr, "status"),
                      XuJStr(sr, "trigger_type"), XuJStr(sr, "created_at"), headline[0] ? headline : "（无摘要）");
            _snprintf(ref, sizeof(ref), "swarm:%s", XuJStr(sr, "id")); ref[sizeof(ref) - 1] = 0;
            OmniAddSectionRefInfo(sec, refs, cites, ref, "swarm", XuJStr(sr, "id"), "蜂群研判", headline);
            cJSON_AddStringToObject(sec, "key", "swarm");
            cJSON_AddStringToObject(sec, "title", "蜂群最新研判");
            cJSON_AddStringToObject(sec, "text", b.p ? b.p : "");
            cJSON_AddNumberToObject(sec, "chars", b.len);
            cJSON_AddItemToArray(sections, sec);
            XuBufAddF(&text, "## 蜂群最新研判\n%s\n\n", b.p ? b.p : "");
            remaining -= b.len + 8;
            XuBufFree(&b);
            if (sum) cJSON_Delete(sum);
            cJSON_Delete(sr);
        }
    }

    /* 9. 监控最新 */
    if (OmniTableExists("surveil_analyses") && remaining > 100) {
        cJSON* rows = XuQ("SELECT id,COALESCE(video_name,'') AS video_name,COALESCE(status,'') AS status,COALESCE(summary,'') AS summary,"
                          "COALESCE(risk_level,'') AS risk_level,COALESCE(created_at,'') AS created_at "
                          "FROM surveil_analyses WHERE case_id=? ORDER BY created_at DESC LIMIT 4", cid, NULL, NULL, 0);
        cJSON* it;
        XuBuf b;
        cJSON* sec = cJSON_CreateObject();
        XuBufInit(&b);
        cJSON_ArrayForEach(it, rows) {
            char ref[200];
            _snprintf(ref, sizeof(ref), "surveil:%s", XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0;
            XuBufAddF(&b, "- %s｜%s｜风险 %s｜%s\n", XuJStr(it, "video_name"), XuJStr(it, "status"), XuJStr(it, "risk_level"), XuJStr(it, "summary"));
            OmniAddSectionRefInfo(sec, refs, cites, ref, "surveil", XuJStr(it, "id"), XuJStr(it, "video_name"), XuJStr(it, "summary"));
        }
        if (b.len == 0) XuBufAdd(&b, "尚未导入/分析监控视频");
        cJSON_AddStringToObject(sec, "key", "surveil");
        cJSON_AddStringToObject(sec, "title", "监控分析最新");
        cJSON_AddStringToObject(sec, "text", b.p ? b.p : "");
        cJSON_AddNumberToObject(sec, "chars", b.len);
        cJSON_AddItemToArray(sections, sec);
        XuBufAddF(&text, "## 监控分析最新\n%s\n\n", b.p ? b.p : "");
        remaining -= b.len + 8;
        XuBufFree(&b);
        if (rows) cJSON_Delete(rows);
    }

    /* 10. 照片3D/实景世界最新 */
    if (OmniTableExists("photo3d_jobs") && remaining > 100) {
        cJSON* rows = XuQ("SELECT id,COALESCE(title,'') AS title,COALESCE(status,'') AS status,COALESCE(stage,'') AS stage,"
                          "COALESCE(message,'') AS message,COALESCE(created_at,'') AS created_at "
                          "FROM photo3d_jobs WHERE case_id=? ORDER BY created_at DESC LIMIT 4", cid, NULL, NULL, 0);
        cJSON* it;
        XuBuf b;
        cJSON* sec = cJSON_CreateObject();
        XuBufInit(&b);
        cJSON_ArrayForEach(it, rows) {
            char ref[200];
            _snprintf(ref, sizeof(ref), "photo3d:%s", XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0;
            XuBufAddF(&b, "- %s｜%s｜%s｜%s\n", XuJStr(it, "title"), XuJStr(it, "status"), XuJStr(it, "stage"), XuJStr(it, "message"));
            OmniAddSectionRefInfo(sec, refs, cites, ref, "photo3d", XuJStr(it, "id"), XuJStr(it, "title"), XuJStr(it, "message"));
        }
        if (b.len > 0) {
            cJSON_AddStringToObject(sec, "key", "photo3d");
            cJSON_AddStringToObject(sec, "title", "照片重建与实景世界");
            cJSON_AddStringToObject(sec, "text", b.p ? b.p : "");
            cJSON_AddNumberToObject(sec, "chars", b.len);
            cJSON_AddItemToArray(sections, sec);
            XuBufAddF(&text, "## 照片重建与实景世界\n%s\n\n", b.p ? b.p : "");
            remaining -= b.len + 8;
        } else cJSON_Delete(sec);
        XuBufFree(&b);
        if (rows) cJSON_Delete(rows);
    }

    /* 10b. 模拟画像与现场还原图（不含 png_b64） */
    if (OmniTableExists("portrait_sketches") && remaining > 100) {
        cJSON* rows = XuQ("SELECT id,COALESCE(target_type,'') AS target_type,COALESCE(name,'') AS name,"
                          "COALESCE(substr(features,1,220),'') AS features,COALESCE(substr(note,1,160),'') AS note,"
                          "COALESCE(updated_at,created_at,'') AS updated_at "
                          "FROM portrait_sketches WHERE case_id=? ORDER BY COALESCE(updated_at,created_at,'') DESC, rowid DESC LIMIT 5",
                          cid, NULL, NULL, 0);
        cJSON* it;
        XuBuf b;
        cJSON* sec = cJSON_CreateObject();
        XuBufInit(&b);
        cJSON_ArrayForEach(it, rows) {
            char ref[200];
            _snprintf(ref, sizeof(ref), "portrait:%s", XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0;
            XuBufAddF(&b, "- [%s] %s｜特征 %s｜备注 %s\n", XuJStr(it, "target_type"), XuJStr(it, "name"), XuJStr(it, "features"), XuJStr(it, "note"));
            OmniAddSectionRefInfo(sec, refs, cites, ref, "portrait", XuJStr(it, "id"), XuJStr(it, "name"), XuJStr(it, "features"));
        }
        if (b.len > 0) {
            cJSON_AddStringToObject(sec, "key", "portraits");
            cJSON_AddStringToObject(sec, "title", "模拟画像与现场还原图");
            cJSON_AddStringToObject(sec, "text", b.p ? b.p : "");
            cJSON_AddNumberToObject(sec, "chars", b.len);
            cJSON_AddItemToArray(sections, sec);
            XuBufAddF(&text, "## 模拟画像与现场还原图\n%s\n\n", b.p ? b.p : "");
            remaining -= b.len + 8;
        } else cJSON_Delete(sec);
        XuBufFree(&b);
        if (rows) cJSON_Delete(rows);
    }

    /* 11. 最近中枢事件与页面上下文 */
    if (remaining > 90) {
        cJSON* rows = XuQ("SELECT at,type,COALESCE(ref_id,'') AS ref_id,COALESCE(payload_json,'{}') AS payload_json "
                          "FROM omni_events WHERE case_id=? ORDER BY rowid DESC LIMIT 6", cid, NULL, NULL, 0);
        cJSON* it;
        XuBuf b;
        cJSON* sec = cJSON_CreateObject();
        XuBufInit(&b);
        cJSON_ArrayForEach(it, rows) {
            char ref[200];
            _snprintf(ref, sizeof(ref), "event:%s", XuJStr(it, "at")); ref[sizeof(ref) - 1] = 0;
            XuBufAddF(&b, "- %s｜%s｜%s\n", XuJStr(it, "at"), XuJStr(it, "type"), XuJStr(it, "ref_id"));
        }
        if (b.len == 0) XuBufAdd(&b, "暂无中枢事件");
        if (page && page[0]) XuBufAddF(&b, "用户当前页面：%s\n", page);
        if (goal && goal[0]) XuBufAddF(&b, "用户当前目标：%s\n", goal);
        cJSON_AddStringToObject(sec, "key", "recent_context");
        cJSON_AddStringToObject(sec, "title", "最近事件与界面上下文");
        cJSON_AddStringToObject(sec, "text", b.p ? b.p : "");
        cJSON_AddNumberToObject(sec, "chars", b.len);
        cJSON_AddItemToArray(sections, sec);
        XuBufAddF(&text, "## 最近事件与界面上下文\n%s\n\n", b.p ? b.p : "");
        remaining -= b.len + 8;
        XuBufFree(&b);
        if (rows) cJSON_Delete(rows);
    }

    /* 用户当前页面与最近动作（来自 assist_context / omni_runs） */
    {
        char* cur = DbScalar("SELECT COALESCE(value_json,'') FROM assist_context WHERE k='current' LIMIT 1", NULL, 0);
        cJSON* us = cJSON_CreateObject();
        cJSON* uj = cur && cur[0] == '{' ? cJSON_Parse(cur) : NULL;
        cJSON* lasts = XuQ("SELECT id,utterance,status,intent,at FROM omni_runs WHERE case_id=? ORDER BY at DESC, rowid DESC LIMIT 5", cid, NULL, NULL, 0);
        if (uj) {
            const char* p = XuJStr(uj, "page"); const char* o = XuJStr(uj, "object_label"); const char* g = XuJStr(uj, "goal");
            if (p[0]) cJSON_AddStringToObject(us, "page", p);
            if (o[0]) cJSON_AddStringToObject(us, "object_label", o);
            if (g[0]) cJSON_AddStringToObject(us, "goal", g);
            cJSON_Delete(uj);
        }
        if (page && page[0]) cJSON_AddStringToObject(us, "page", page);
        if (goal && goal[0]) cJSON_AddStringToObject(us, "goal", goal);
        if (session_id && session_id[0]) cJSON_AddStringToObject(us, "session_id", session_id);
        cJSON_AddItemToObject(us, "recent_runs", lasts ? lasts : cJSON_CreateArray());
        cJSON_AddItemToObject(root, "user_state", us);
        free(cur);
    }

    cJSON_AddNumberToObject(root, "chars_used", text.len);
    cJSON_AddBoolToObject(root, "truncated", truncated ? 1 : 0);
    cJSON_AddStringToObject(root, "context_text", text.p ? text.p : "");
    cJSON_AddItemToObject(root, "sections", sections);
    cJSON_AddItemToObject(root, "refs", refs);
    cJSON_AddItemToObject(root, "citations", cites);
    cJSON_AddStringToObject(root, "case_title", caseTitle);
    cJSON_AddStringToObject(root, "case_no", caseNo);
    Sha256Hex(text.p ? text.p : "", fp);
    cJSON_AddStringToObject(root, "fingerprint", fp);

    if (persist) {
        char* js = cJSON_PrintUnformatted(root);
        char* rjs = cJSON_PrintUnformatted(refs);
        const char* ps[8];
        ps[0] = cid; ps[1] = generatedAt; ps[2] = fp;
        {
            char bb[24];
            _snprintf(bb, sizeof(bb), "%d", budget);
            ps[3] = bb;
            {
                char cb[24];
                _snprintf(cb, sizeof(cb), "%d", text.len);
                ps[4] = cb;
                ps[5] = js ? js : "{}"; ps[6] = rjs ? rjs : "[]";
                DbRun("INSERT INTO omni_context(case_id,updated_at,version,fingerprint,budget_chars,chars,context_json,refs_json) "
                      "VALUES(?,?,1,?,?,?,?,?) ON CONFLICT(case_id) DO UPDATE SET updated_at=excluded.updated_at, "
                      "version=COALESCE(omni_context.version,1)+1, fingerprint=excluded.fingerprint, budget_chars=excluded.budget_chars, "
                      "chars=excluded.chars, context_json=excluded.context_json, refs_json=excluded.refs_json", ps, 7);
            }
        }
        if (js) free(js);
        if (rjs) free(rjs);
    }
    XuBufFree(&text);
    free(cid);
    return root;
}

/* 把上下文 JSON 保存到 omni_runs 与其它流程共用的小工具 */
static char* OmniContextTextOf(cJSON* ctx) {
    cJSON* t = ctx ? cJSON_GetObjectItemCaseSensitive(ctx, "context_text") : NULL;
    return (t && cJSON_IsString(t) && t->valuestring) ? _strdup(t->valuestring) : _strdup("");
}

/* ================================================================== */
/* 今日简报 / 我该做什么                                               */
/* ================================================================== */

static int OmniPushInbox(const char* case_id, const char* title, const char* message, const char* kind,
                         int priority, const char* action, const char* reason, const char* hash) {
    int dup = 0;
    char dupPat[300];
    const char* psv[12];
    char id[80], at[32], pr[8], conf[16];
    if (!case_id || !case_id[0] || !title || !title[0]) return 0;
    ProactiveEnsureTables();
    _snprintf(dupPat, sizeof(dupPat), "%%\"case_id\":\"%s\"%%", case_id);
    dupPat[sizeof(dupPat) - 1] = 0;
    dup = DbInt("SELECT COUNT(*) FROM proactive_inbox WHERE hash=? AND (status='new' OR ts>=datetime('now','localtime','-30 minutes'))",
                (const char*[]){ hash ? hash : "" }, 1);
    if (!dup && !strcmp(kind, "omni_brief")) {
        dup = DbInt("SELECT COUNT(*) FROM proactive_inbox WHERE kind=? AND status='new' AND action LIKE ?",
                    (const char*[]){ kind, dupPat }, 2);
    }
    if (dup) return 0;
    NewId("pmsg", id, sizeof(id));
    NowStr(at, sizeof(at));
    _snprintf(pr, sizeof(pr), "%d", priority < 1 ? 1 : (priority > 9 ? 9 : priority));
    _snprintf(conf, sizeof(conf), "%.2f", 0.86);
    psv[0] = id; psv[1] = at; psv[2] = "omni_proactive"; psv[3] = title; psv[4] = message;
    psv[5] = kind; psv[6] = pr; psv[7] = conf; psv[8] = action ? action : "";
    psv[9] = reason ? reason : ""; psv[10] = hash ? hash : ""; psv[11] = "new";
    return DbRun("INSERT INTO proactive_inbox(id,ts,trigger,title,message,kind,priority,confidence,action,reason,hash,status) "
                 "VALUES(?,?,?,?,?,?,?,?,?,?,?,?)", psv, 12) ? 1 : 0;
}

static cJSON* OmniBuildBrief(const char* case_id, const char* actor, const char* trigger, const char* query,
                             int persist, int push, const char* run_id) {
    cJSON* ctx;
    cJSON* out = cJSON_CreateObject();
    cJSON* metrics = NULL;
    cJSON* cites = NULL;
    char* cid = NULL;
    char title[420], at[32], id[80], hash[65], reply[600];
    char content[16384];
    XuBuf b;
    int pushed = 0, priority = 2;
    int overdue = 0, crit = 0;
    const char* ctitle = "";
    const char* cno = "";
    NowStr(at, sizeof(at));
    cid = OmniResolveCaseInput(case_id, query && query[0] ? query : NULL);
    if (!cid) {
        cJSON_AddBoolToObject(out, "ok", 0);
        cJSON_AddStringToObject(out, "message", "未找到案件");
        return out;
    }
    ctx = OmniBuildContext(cid, query ? query : "", 3400, NULL, NULL, "今日案件简报", 1);
    metrics = ctx ? cJSON_GetObjectItemCaseSensitive(ctx, "metrics") : NULL;
    cites = ctx ? cJSON_GetObjectItemCaseSensitive(ctx, "citations") : NULL;
    if (ctx) {
        const char* ct = XuJStr(ctx, "case_title");
        const char* cn = XuJStr(ctx, "case_no");
        if (ct[0]) ctitle = ct;
        if (cn[0]) cno = cn;
    }
    if (metrics) {
        overdue = XuJInt(metrics, "deadlines_overdue", 0);
        crit = DbInt("SELECT COUNT(*) FROM health_issues WHERE case_id=? AND status='open' AND severity IN ('critical','high')", (const char*[]){ cid }, 1);
        if (overdue > 0) priority = 8;
        else if (crit > 0) priority = 6;
        else priority = 3;
    }
    _snprintf(title, sizeof(title), "今日案件简报 · %s%s", cno[0] ? cno : "", cno[0] ? " " : "");
    if (strlen(title) + strlen(ctitle) < sizeof(title) - 4) strncat(title, ctitle, sizeof(title) - strlen(title) - 1);
    title[sizeof(title) - 1] = 0;

    XuBufInit(&b);
    XuBufAddF(&b, "# %s\n\n- 生成时间：%s\n- 触发方式：%s（自主中枢本地规则聚合，真实数据可追溯）\n- 案件：%s（%s）\n\n",
              title, at, trigger && trigger[0] ? trigger : "manual", ctitle[0] ? ctitle : cid, cno[0] ? cno : cid);
    XuBufAdd(&b, "## 一、态势概览\n\n");
    if (metrics) {
        XuBufAddF(&b, "- 健康度最新：%s\n", "见下方缺口清单");
        XuBufAddF(&b, "- 证据 %.0f 件｜文书 %.0f 份（草稿 %.0f）｜期限未结 %.0f（超期 %.0f，7日内 %.0f）\n",
                  XuJNum(metrics, "evidence", 0), XuJNum(metrics, "documents", 0), XuJNum(metrics, "documents_draft", 0),
                  XuJNum(metrics, "deadlines_pending", 0), XuJNum(metrics, "deadlines_overdue", 0), XuJNum(metrics, "deadlines_soon", 0));
        XuBufAddF(&b, "- 人员 %.0f｜财物 %.0f｜时间线事件 %.0f｜待办未完成 %.0f｜监控分析 %.0f｜蜂群研判 %.0f｜记忆材料 %.0f｜照片3D %.0f\n\n",
                  XuJNum(metrics, "persons", 0), XuJNum(metrics, "properties", 0), XuJNum(metrics, "events", 0),
                  XuJNum(metrics, "todos_open", 0), XuJNum(metrics, "surveil_analyses", 0), XuJNum(metrics, "swarm_runs", 0),
                  XuJNum(metrics, "memory_items", 0), XuJNum(metrics, "photo3d_jobs", 0));
    }
    XuBufAdd(&b, "## 二、风险与缺口（未解决，Top 6）\n\n");
    {
        cJSON* issues = OmniTableExists("health_issues") ? XuQ("SELECT id,COALESCE(severity,'') AS severity,COALESCE(title,'') AS title,"
                                                               "COALESCE(detail,'') AS detail,COALESCE(suggestion,'') AS suggestion,COALESCE(refs_json,'[]') AS refs_json "
                                                               "FROM health_issues WHERE case_id=? AND status='open' ORDER BY CASE severity WHEN 'critical' THEN 0 WHEN 'high' THEN 1 WHEN 'medium' THEN 2 ELSE 3 END, code LIMIT 6",
                                                               cid, NULL, NULL, 0) : NULL;
        cJSON* it;
        int n = 0;
        cJSON_ArrayForEach(it, issues) {
            XuBufAddF(&b, "- **[%s] %s**：%s（建议：%s）\n", XuJStr(it, "severity"), XuJStr(it, "title"), XuJStr(it, "detail"), XuJStr(it, "suggestion"));
            if (cites) {
                char ref[200];
                _snprintf(ref, sizeof(ref), "issue:%s", XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0;
                OmniAddCite(cites, ref, "issue", XuJStr(it, "id"), XuJStr(it, "title"), XuJStr(it, "suggestion"));
                OmniAddRef(cJSON_GetObjectItemCaseSensitive(ctx, "refs"), ref, "issue", XuJStr(it, "id"), XuJStr(it, "title"));
            }
            n++;
        }
        if (n == 0) XuBufAdd(&b, "- 暂无未解决的体检缺口（可执行健康度体检刷新）\n");
        if (issues) cJSON_Delete(issues);
    }
    XuBufAdd(&b, "\n## 三、期限与待办提醒\n\n");
    {
        cJSON* dls = XuQ("SELECT id,COALESCE(node_type,'') AS node_type,COALESCE(due_at,'') AS due_at,COALESCE(status,'') AS status, "
                         "CASE WHEN due_at<datetime('now','localtime') THEN 1 ELSE 0 END AS overdue FROM deadlines WHERE case_id=? AND status<>'DONE' ORDER BY due_at LIMIT 5", cid, NULL, NULL, 0);
        cJSON* todos = XuQ("SELECT id,COALESCE(title,'') AS title,COALESCE(status,'') AS status,COALESCE(priority,2) AS priority "
                           "FROM agent_todos WHERE case_id=? AND status NOT IN ('done','completed','cancelled','canceled') ORDER BY priority, created_at DESC LIMIT 5", cid, NULL, NULL, 0);
        cJSON* it;
        int n = 0;
        cJSON_ArrayForEach(it, dls) {
            char ref[200];
            _snprintf(ref, sizeof(ref), "dl:%s", XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0;
            XuBufAddF(&b, "- 期限：%s｜到期 %s%s\n", XuJStr(it, "node_type"), XuJStr(it, "due_at"), XuJInt(it, "overdue", 0) ? "（已超期）" : "");
            if (cites) OmniAddCite(cites, ref, "deadline", XuJStr(it, "id"), XuJStr(it, "node_type"), XuJStr(it, "due_at"));
            OmniAddRef(cJSON_GetObjectItemCaseSensitive(ctx, "refs"), ref, "deadline", XuJStr(it, "id"), XuJStr(it, "node_type"));
            n++;
        }
        cJSON_ArrayForEach(it, todos) {
            char ref[200];
            _snprintf(ref, sizeof(ref), "todo:%s", XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0;
            XuBufAddF(&b, "- 待办：%s（%s，优先级 %s）\n", XuJStr(it, "title"), XuJStr(it, "status"), XuJStr(it, "priority"));
            if (cites) OmniAddCite(cites, ref, "todo", XuJStr(it, "id"), XuJStr(it, "title"), XuJStr(it, "status"));
            OmniAddRef(cJSON_GetObjectItemCaseSensitive(ctx, "refs"), ref, "todo", XuJStr(it, "id"), XuJStr(it, "title"));
            n++;
        }
        if (n == 0) XuBufAdd(&b, "- 暂无未结期限与待办\n");
        if (dls) cJSON_Delete(dls);
        if (todos) cJSON_Delete(todos);
    }
    XuBufAdd(&b, "\n## 四、最新动态\n\n");
    {
        cJSON* evs = XuQ("SELECT at,type,COALESCE(case_id,'') AS case_id,COALESCE(ref_id,'') AS ref_id,COALESCE(payload_json,'{}') AS payload_json "
                         "FROM omni_events WHERE case_id=? ORDER BY rowid DESC LIMIT 8", cid, NULL, NULL, 0);
        cJSON* it;
        int n = 0;
        cJSON_ArrayForEach(it, evs) {
            XuBufAddF(&b, "- %s｜%s%s%s\n", XuJStr(it, "at"), XuJStr(it, "type"),
                      XuJStr(it, "ref_id")[0] ? "｜" : "", XuJStr(it, "ref_id"));
            n++;
        }
        if (n == 0) XuBufAdd(&b, "- 暂无中枢事件记录\n");
        if (evs) cJSON_Delete(evs);
    }
    XuBufAdd(&b, "\n## 五、最新专家结论\n\n");
    {
        cJSON* sr = OmniTableExists("swarm_runs") ? XuQ1("SELECT id,COALESCE(status,'') AS status,COALESCE(summary_json,'{}') AS summary_json FROM swarm_runs WHERE case_id=? ORDER BY created_at DESC LIMIT 1", cid, NULL, NULL) : NULL;
        if (sr) {
            cJSON* sj = cJSON_Parse(XuJStr(sr, "summary_json"));
            const char* hl = sj ? XuJStr(sj, "headline") : "";
            XuBufAddF(&b, "- 蜂群研判（%s）：%s\n", XuJStr(sr, "status"), hl[0] ? hl : "无摘要");
            if (cites) {
                char ref[200];
                _snprintf(ref, sizeof(ref), "swarm:%s", XuJStr(sr, "id")); ref[sizeof(ref) - 1] = 0;
                OmniAddCite(cites, ref, "swarm", XuJStr(sr, "id"), "蜂群研判", hl);
            }
            if (sj) cJSON_Delete(sj);
            cJSON_Delete(sr);
        }
        {
            cJSON* sv = OmniTableExists("surveil_analyses") ? XuQ("SELECT id,COALESCE(video_name,'') AS video_name,COALESCE(status,'') AS status,COALESCE(summary,'') AS summary FROM surveil_analyses WHERE case_id=? ORDER BY created_at DESC LIMIT 3", cid, NULL, NULL, 0) : NULL;
            cJSON* it;
            int n = 0;
            cJSON_ArrayForEach(it, sv) { XuBufAddF(&b, "- 监控 %s（%s）：%s\n", XuJStr(it, "video_name"), XuJStr(it, "status"), XuJStr(it, "summary")); n++; }
            if (n == 0) XuBufAdd(&b, "- 监控：尚未有分析结果\n");
            if (sv) cJSON_Delete(sv);
        }
        {
            cJSON* mc = OmniTableExists("memory_conflicts") ? XuQ("SELECT id,COALESCE(key,'') AS key,COALESCE(value_a,'') AS value_a,COALESCE(value_b,'') AS value_b FROM memory_conflicts WHERE case_id=? AND status='open' ORDER BY created_at DESC LIMIT 3", cid, NULL, NULL, 0) : NULL;
            cJSON* it;
            int n = 0;
            cJSON_ArrayForEach(it, mc) { XuBufAddF(&b, "- 记忆待核实矛盾：%s（%s ≠ %s）\n", XuJStr(it, "key"), XuJStr(it, "value_a"), XuJStr(it, "value_b")); n++; }
            if (mc) cJSON_Delete(mc);
            (void)n;
        }
        {
            cJSON* br = OmniTableExists("brain_briefs") ? XuQ1("SELECT id,COALESCE(title,'') AS title,COALESCE(created_at,'') AS created_at FROM brain_briefs WHERE case_id=? ORDER BY created_at DESC LIMIT 1", cid, NULL, NULL) : NULL;
            if (br) {
                XuBufAddF(&b, "- 自主大脑最近简报：%s（%s）\n", XuJStr(br, "title"), XuJStr(br, "created_at"));
                if (cites) {
                    char ref[200]; _snprintf(ref, sizeof(ref), "brief:%s", XuJStr(br, "id")); ref[sizeof(ref) - 1] = 0;
                    OmniAddCite(cites, ref, "brief", XuJStr(br, "id"), XuJStr(br, "title"), "");
                }
                cJSON_Delete(br);
            }
        }
    }
    XuBufAdd(&b, "\n## 六、建议下一步\n\n");
    {
        int shown = 0;
        if (overdue > 0) { XuBufAddF(&b, "- 立即处置 %d 项超期期限（延期/办结并补录文书）\n", overdue); shown++; }
        if (crit > 0) { XuBufAddF(&b, "- 优先整改 %d 项高/严重体检缺口（可在健康度面板一键转待办）\n", crit); shown++; }
        if (metrics && XuJInt(metrics, "surveil_analyses", 0) == 0) { XuBufAdd(&b, "- 导入案发时段监控并分析，补全监控时间线\n"); shown++; }
        if (metrics && XuJInt(metrics, "swarm_runs", 0) == 0) { XuBufAdd(&b, "- 运行一次蜂群研判，获取多专家缺口与突破口\n"); shown++; }
        if (!shown) XuBufAdd(&b, "- 当前态势平稳，保持证据保管链与文书流转闭环\n");
    }
    XuBufAdd(&b, "\n## 引用\n\n");
    {
        cJSON* rf = ctx ? cJSON_GetObjectItemCaseSensitive(ctx, "refs") : NULL;
        cJSON* it;
        int n = 0;
        cJSON_ArrayForEach(it, rf) {
            if (cJSON_IsString(it) && it->valuestring && n < 20) { XuBufAddF(&b, "- `%s`\n", it->valuestring); n++; }
        }
        if (n == 0) XuBufAdd(&b, "- 无\n");
    }
    OmniCopy(content, sizeof(content), b.p ? b.p : "");
    Sha256Hex(content, hash);
    NewId("obrf", id, sizeof(id));
    _snprintf(reply, sizeof(reply), "已生成《%s》：未结期限 %d 项（超期 %d），未解决缺口 %d 项（高/严重 %d）；详情见简报与引用。",
              title, metrics ? XuJInt(metrics, "deadlines_pending", 0) : 0, overdue,
              DbInt("SELECT COUNT(*) FROM health_issues WHERE case_id=? AND status='open'", (const char*[]){ cid }, 1), crit);
    reply[sizeof(reply) - 1] = 0;

    if (persist) {
        cJSON* refsArr = ctx ? cJSON_GetObjectItemCaseSensitive(ctx, "refs") : NULL;
        char* rjs = refsArr ? cJSON_PrintUnformatted(refsArr) : _strdup("[]");
        char charsBuf[24], pushBuf[8];
        _snprintf(charsBuf, sizeof(charsBuf), "%d", (int)strlen(content));
        _snprintf(pushBuf, sizeof(pushBuf), "%d", push ? 1 : 0);
        const char* ps[11];
        ps[0] = id; ps[1] = at; ps[2] = cid; ps[3] = title; ps[4] = content; ps[5] = rjs ? rjs : "[]";
        ps[6] = hash; ps[7] = push ? "1" : "0"; ps[8] = run_id ? run_id : ""; ps[9] = trigger ? trigger : "manual";
        ps[10] = charsBuf;
        DbRun("INSERT INTO omni_briefs(id,at,case_id,title,content_md,refs_json,hash,pushed,run_id,trigger_type,chars) "
              "VALUES(?,?,?,?,?,?,?,?,?,?,?)", ps, 11);
        if (rjs) free(rjs);
        (void)pushBuf;
    }
    if (push) {
        char pmsg[900], action[400];
        _snprintf(pmsg, sizeof(pmsg), "%s：未结期限 %d（超期 %d），未解决缺口 %d（高/严重 %d）。点击查看简报与引用。",
                  title, metrics ? XuJInt(metrics, "deadlines_pending", 0) : 0, overdue,
                  DbInt("SELECT COUNT(*) FROM health_issues WHERE case_id=? AND status='open'", (const char*[]){ cid }, 1), crit);
        pmsg[sizeof(pmsg) - 1] = 0;
        _snprintf(action, sizeof(action), "{\"case_id\":\"%s\",\"brief_id\":\"%s\",\"type\":\"omni_brief\"}", cid, id);
        action[sizeof(action) - 1] = 0;
        pushed = OmniPushInbox(cid, title, pmsg, "omni_brief", priority, action,
                               "自主中枢按事件/策略聚合健康度/期限/证据/记忆/蜂群/监控生成，按指纹去重", hash);
        if (pushed) DbRun("UPDATE omni_briefs SET pushed=1 WHERE id=?", (const char*[]){ id }, 1);
    }
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "brief_id", id);
    cJSON_AddStringToObject(out, "case_id", cid);
    cJSON_AddStringToObject(out, "case_title", ctitle);
    cJSON_AddStringToObject(out, "title", title);
    cJSON_AddStringToObject(out, "content_md", content);
    cJSON_AddStringToObject(out, "message", reply);
    cJSON_AddStringToObject(out, "reply", reply);
    cJSON_AddStringToObject(out, "hash", hash);
    cJSON_AddStringToObject(out, "generated_at", at);
    cJSON_AddStringToObject(out, "trigger", trigger ? trigger : "manual");
    cJSON_AddBoolToObject(out, "pushed", pushed ? 1 : 0);
    cJSON_AddBoolToObject(out, "ai_used", 0);
    cJSON_AddBoolToObject(out, "degraded", 1);
    cJSON_AddStringToObject(out, "method", "local-rule");
    cJSON_AddStringToObject(out, "confidence_note", "本地规则聚合自真实业务表，未使用大模型推断");
    cJSON_AddNumberToObject(out, "chars", (double)strlen(content));
    if (cites) cJSON_AddItemToObject(out, "citations", cJSON_Duplicate(cites, 1));
    else cJSON_AddItemToObject(out, "citations", cJSON_CreateArray());
    if (ctx) {
        cJSON* rf = cJSON_GetObjectItemCaseSensitive(ctx, "refs");
        cJSON_AddItemToObject(out, "refs", rf ? cJSON_Duplicate(rf, 1) : cJSON_CreateArray());
    } else cJSON_AddItemToObject(out, "refs", cJSON_CreateArray());
    if (ctx) cJSON_Delete(ctx);
    XuBufFree(&b);
    free(cid);
    return out;
}

/* 我该做什么：按紧急度输出下一步行动清单（真实数据 + 引用） */
static cJSON* OmniWhatToDo(const char* case_id, const char* actor, const char* query) {
    cJSON* out = cJSON_CreateObject();
    cJSON* items = cJSON_CreateArray();
    cJSON* cites = cJSON_CreateArray();
    cJSON* refs = cJSON_CreateArray();
    char* cid = OmniResolveCaseInput(case_id, query && query[0] ? query : NULL);
    if (!cid) {
        cJSON_AddBoolToObject(out, "ok", 0);
        cJSON_AddStringToObject(out, "message", "未找到案件");
        cJSON_Delete(items); cJSON_Delete(cites); cJSON_Delete(refs);
        return out;
    }
    /* 1) 超期/临近期限 */
    {
        cJSON* rows = XuQ("SELECT id,node_type,due_at, "
                          "CASE WHEN due_at<datetime('now','localtime') THEN 1 ELSE 0 END AS overdue "
                          "FROM deadlines WHERE case_id=? AND status<>'DONE' ORDER BY overdue DESC, due_at ASC LIMIT 4", cid, NULL, NULL, 0);
        cJSON* it;
        cJSON_ArrayForEach(it, rows) {
            cJSON* o = cJSON_CreateObject();
            char ref[200];
            _snprintf(ref, sizeof(ref), "dl:%s", XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0;
            cJSON_AddStringToObject(o, "title", XuJInt(it, "overdue", 0) ? "处置超期期限" : "跟进临近期限");
            {
                char d[300];
                _snprintf(d, sizeof(d), "%s（到期 %s）", XuJStr(it, "node_type"), XuJStr(it, "due_at"));
                cJSON_AddStringToObject(o, "detail", d);
            }
            cJSON_AddStringToObject(o, "source", "deadline");
            cJSON_AddNumberToObject(o, "priority", XuJInt(it, "overdue", 0) ? 1 : 2);
            cJSON_AddStringToObject(o, "ref", ref);
            cJSON_AddItemToArray(items, o);
            OmniAddCite(cites, ref, "deadline", XuJStr(it, "id"), XuJStr(it, "node_type"), XuJStr(it, "due_at"));
            OmniAddRef(refs, ref, "deadline", XuJStr(it, "id"), XuJStr(it, "node_type"));
        }
        if (rows) cJSON_Delete(rows);
    }
    /* 2) 未解决健康缺口 */
    if (OmniTableExists("health_issues")) {
        cJSON* rows = XuQ("SELECT id,severity,title,suggestion FROM health_issues WHERE case_id=? AND status='open' "
                          "ORDER BY CASE severity WHEN 'critical' THEN 0 WHEN 'high' THEN 1 WHEN 'medium' THEN 2 ELSE 3 END, code LIMIT 5", cid, NULL, NULL, 0);
        cJSON* it;
        cJSON_ArrayForEach(it, rows) {
            cJSON* o = cJSON_CreateObject();
            char ref[200];
            _snprintf(ref, sizeof(ref), "issue:%s", XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0;
            cJSON_AddStringToObject(o, "title", XuJStr(it, "title"));
            cJSON_AddStringToObject(o, "detail", XuJStr(it, "suggestion"));
            cJSON_AddStringToObject(o, "source", "health");
            cJSON_AddStringToObject(o, "severity", XuJStr(it, "severity"));
            cJSON_AddNumberToObject(o, "priority", !strcmp(XuJStr(it, "severity"), "critical") ? 1 : (!strcmp(XuJStr(it, "severity"), "high") ? 2 : 3));
            cJSON_AddStringToObject(o, "ref", ref);
            cJSON_AddItemToArray(items, o);
            OmniAddCite(cites, ref, "issue", XuJStr(it, "id"), XuJStr(it, "title"), XuJStr(it, "suggestion"));
            OmniAddRef(refs, ref, "issue", XuJStr(it, "id"), XuJStr(it, "title"));
        }
        if (rows) cJSON_Delete(rows);
    }
    /* 3) 未完成待办 */
    {
        cJSON* rows = XuQ("SELECT id,title,status,priority FROM agent_todos WHERE case_id=? AND status NOT IN ('done','completed','cancelled','canceled') ORDER BY priority, created_at DESC LIMIT 4", cid, NULL, NULL, 0);
        cJSON* it;
        cJSON_ArrayForEach(it, rows) {
            cJSON* o = cJSON_CreateObject();
            char ref[200];
            _snprintf(ref, sizeof(ref), "todo:%s", XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0;
            cJSON_AddStringToObject(o, "title", "推进待办");
            cJSON_AddStringToObject(o, "detail", XuJStr(it, "title"));
            cJSON_AddStringToObject(o, "source", "todo");
            cJSON_AddNumberToObject(o, "priority", XuJInt(it, "priority", 3));
            cJSON_AddStringToObject(o, "ref", ref);
            cJSON_AddItemToArray(items, o);
            OmniAddCite(cites, ref, "todo", XuJStr(it, "id"), XuJStr(it, "title"), XuJStr(it, "status"));
            OmniAddRef(refs, ref, "todo", XuJStr(it, "id"), XuJStr(it, "title"));
        }
        if (rows) cJSON_Delete(rows);
    }
    /* 4) 监控/蜂群/记忆空缺提示 */
    {
        int svN = OmniTableExists("surveil_analyses") ? DbInt("SELECT COUNT(*) FROM surveil_analyses WHERE case_id=?", (const char*[]){ cid }, 1) : 0;
        int swN = OmniTableExists("swarm_runs") ? DbInt("SELECT COUNT(*) FROM swarm_runs WHERE case_id=?", (const char*[]){ cid }, 1) : 0;
        if (svN == 0) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "title", "补全监控分析");
            cJSON_AddStringToObject(o, "detail", "尚未分析监控视频，建议导入案发时段视频并执行分析以补全时间线。");
            cJSON_AddStringToObject(o, "source", "surveil");
            cJSON_AddNumberToObject(o, "priority", 4);
            cJSON_AddItemToArray(items, o);
        }
        if (swN == 0) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "title", "运行蜂群研判");
            cJSON_AddStringToObject(o, "detail", "尚未发起蜂群研判，可多专家并行识别缺口与突破口。");
            cJSON_AddStringToObject(o, "source", "swarm");
            cJSON_AddNumberToObject(o, "priority", 4);
            cJSON_AddItemToArray(items, o);
        }
    }
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "case_id", cid);
    {
        char* ct = DbScalar("SELECT COALESCE(title,'') FROM cases WHERE id=?", (const char*[]){ cid }, 1);
        cJSON_AddStringToObject(out, "case_title", ct ? ct : "");
        free(ct);
    }
    cJSON_AddItemToObject(out, "items", items);
    cJSON_AddNumberToObject(out, "count", cJSON_GetArraySize(items));
    cJSON_AddItemToObject(out, "citations", cites);
    cJSON_AddItemToObject(out, "refs", refs);
    {
        char reply[500];
        _snprintf(reply, sizeof(reply), "当前建议优先处理 %d 项：%s%s", cJSON_GetArraySize(items),
                  cJSON_GetArraySize(items) > 0 ? XuJStr(cJSON_GetArrayItem(items, 0), "title") : "暂无紧急事项",
                  cJSON_GetArraySize(items) > 0 ? "等（详见行动清单）" : "");
        reply[sizeof(reply) - 1] = 0;
        cJSON_AddStringToObject(out, "reply", reply);
    }
    free(cid);
    return out;
}

/* ================================================================== */
/* 一问全知：综合案件/证据/记忆/蜂群/监控回答（带来源与置信度）        */
/* ================================================================== */

static void OmniCollectStructured(cJSON* root) {
    /* 给问答/大模型准备真实事实（证据/文书/期限/矛盾/监控/蜂群/记忆冲突） */
    cJSON_AddItemToObject(root, "evidence", XuQ("SELECT id,code,type,status,substr(COALESCE(description,''),1,200) AS description,collected_at FROM evidence WHERE case_id=? ORDER BY collected_at DESC LIMIT 10", XuJStr(root, "case_id"), NULL, NULL, 0));
    cJSON_AddItemToObject(root, "documents", XuQ("SELECT id,type,title,status,created_at FROM documents WHERE case_id=? ORDER BY created_at DESC LIMIT 10", XuJStr(root, "case_id"), NULL, NULL, 0));
    cJSON_AddItemToObject(root, "deadlines", XuQ("SELECT id,node_type,due_at,status FROM deadlines WHERE case_id=? ORDER BY due_at LIMIT 10", XuJStr(root, "case_id"), NULL, NULL, 0));
    cJSON_AddItemToObject(root, "persons", XuQ("SELECT p.id,p.name,p.gender,cp.role FROM case_persons cp JOIN persons p ON p.id=cp.person_id WHERE cp.case_id=? LIMIT 10", XuJStr(root, "case_id"), NULL, NULL, 0));
    cJSON_AddItemToObject(root, "properties", XuQ("SELECT id,code,name,status,value FROM properties WHERE case_id=? ORDER BY created_at DESC LIMIT 10", XuJStr(root, "case_id"), NULL, NULL, 0));
    cJSON_AddItemToObject(root, "health_issues", OmniTableExists("health_issues") ? XuQ("SELECT id,severity,title,detail,suggestion,status FROM health_issues WHERE case_id=? AND status='open' ORDER BY CASE severity WHEN 'critical' THEN 0 WHEN 'high' THEN 1 ELSE 2 END LIMIT 8", XuJStr(root, "case_id"), NULL, NULL, 0) : cJSON_CreateArray());
    cJSON_AddItemToObject(root, "memory_conflicts", OmniTableExists("memory_conflicts") ? XuQ("SELECT id,key,field,value_a,value_b,status,item_a,item_b FROM memory_conflicts WHERE case_id=? AND status='open' LIMIT 8", XuJStr(root, "case_id"), NULL, NULL, 0) : cJSON_CreateArray());
    cJSON_AddItemToObject(root, "surveil", OmniTableExists("surveil_analyses") ? XuQ("SELECT id,video_name,status,summary,risk_level,created_at FROM surveil_analyses WHERE case_id=? ORDER BY created_at DESC LIMIT 6", XuJStr(root, "case_id"), NULL, NULL, 0) : cJSON_CreateArray());
    cJSON_AddItemToObject(root, "surveil_events", OmniTableExists("surveil_events") ? XuQ("SELECT id,occurred_at,location,COALESCE(description,'') AS description,anomaly,risk_level,confidence FROM surveil_events WHERE case_id=? ORDER BY created_at DESC LIMIT 8", XuJStr(root, "case_id"), NULL, NULL, 0) : cJSON_CreateArray());
    cJSON_AddItemToObject(root, "swarm_findings", OmniTableExists("swarm_findings") ? XuQ("SELECT id,run_id,source_expert,category,severity,title,detail,COALESCE(suggestion,'') AS suggestion,status FROM swarm_findings WHERE case_id=? ORDER BY CASE severity WHEN 'critical' THEN 0 WHEN 'high' THEN 1 WHEN 'medium' THEN 2 ELSE 3 END LIMIT 8", XuJStr(root, "case_id"), NULL, NULL, 0) : cJSON_CreateArray());
    cJSON_AddItemToObject(root, "brain_briefs", OmniTableExists("brain_briefs") ? XuQ("SELECT id,title,substr(content_md,1,400) AS preview,created_at FROM brain_briefs WHERE case_id=? ORDER BY created_at DESC LIMIT 2", XuJStr(root, "case_id"), NULL, NULL, 0) : cJSON_CreateArray());
    cJSON_AddItemToObject(root, "recent_events", XuQ("SELECT seq,actor,kind,detail,at FROM case_events WHERE case_id=? ORDER BY seq DESC LIMIT 12", XuJStr(root, "case_id"), NULL, NULL, 0));
    cJSON_AddItemToObject(root, "timeline_utterances", (OmniTableExists("utterances") && OmniTableExists("meetings")) ? XuQ("SELECT u.id,u.speaker,substr(u.text,1,220) AS text,m.title AS meeting_title FROM utterances u JOIN meetings m ON m.id=u.meeting_id WHERE m.case_id=? ORDER BY u.rowid DESC LIMIT 10", XuJStr(root, "case_id"), NULL, NULL, 0) : cJSON_CreateArray());
    cJSON_AddItemToObject(root, "interrogation_reports", OmniTableExists("interrogation_reports") ? XuQ("SELECT id,meeting_id,focus,substr(COALESCE(overview,''),1,300) AS overview,substr(COALESCE(contradictions,''),1,400) AS contradictions,created_at FROM interrogation_reports WHERE case_id=? ORDER BY created_at DESC LIMIT 4", XuJStr(root, "case_id"), NULL, NULL, 0) : cJSON_CreateArray());
}

/* 本地规则回答（不调用大模型、不编造）：按问题聚焦返回真实数据 + 引用 */
static char* OmniLocalAnswer(cJSON* facts, const char* case_id, const char* q, const char* case_title,
                             cJSON* cites, cJSON* refs, cJSON* confOut) {
    XuBuf b;
    int n;
    int asked_ev = (OmniContains(q, "证据") || OmniContains(q, "物证") || OmniContains(q, "书证"));
    int asked_doc = (OmniContains(q, "文书") || OmniContains(q, "卷宗") || OmniContains(q, "起诉意见书"));
    int asked_dl = (OmniContains(q, "期限") || OmniContains(q, "超期") || OmniContains(q, "到期") || OmniContains(q, "强制措施"));
    int asked_per = (OmniContains(q, "人员") || OmniContains(q, "嫌疑人") || OmniContains(q, "被害人") || OmniContains(q, "证人"));
    int asked_prop = (OmniContains(q, "财物") || OmniContains(q, "金额") || OmniContains(q, "赃物"));
    int asked_conf = (OmniContains(q, "矛盾") || OmniContains(q, "冲突") || OmniContains(q, "不符") || OmniContains(q, "口供"));
    int asked_sv = (OmniContains(q, "监控") || OmniContains(q, "视频") || OmniContains(q, "录像"));
    int asked_gap = (OmniContains(q, "缺什么") || OmniContains(q, "缺口") || OmniContains(q, "风险") || OmniContains(q, "建议") || OmniContains(q, "下一步"));
    int asked_sum = (OmniContains(q, "总结") || OmniContains(q, "进展") || OmniContains(q, "概况") || OmniContains(q, "情况") || OmniContains(q, "全案") || OmniContains(q, "怎么样"));
    XuBufInit(&b);
    XuBufAddF(&b, "【%s｜本地规则汇总】\n", case_title && case_title[0] ? case_title : case_id);
    if (asked_ev || (!asked_doc && !asked_dl && !asked_per && !asked_prop && !asked_conf && !asked_sv && !asked_gap && !asked_sum)) {
        cJSON* arr = cJSON_GetObjectItemCaseSensitive(facts, "evidence");
        n = cJSON_GetArraySize(arr);
        XuBufAddF(&b, "\n## 证据（%d 件）\n", n);
        if (n == 0) XuBufAdd(&b, "- 该案件暂无证据登记。\n");
        else {
            int i;
            for (i = 0; i < n && i < 8; i++) {
                cJSON* it = cJSON_GetArrayItem(arr, i);
                char ref[200];
                _snprintf(ref, sizeof(ref), "ev:%s", XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0;
                XuBufAddF(&b, "- %s（%s，%s）%s [%s]\n", XuJStr(it, "code"), XuJStr(it, "type"), XuJStr(it, "status"), XuJStr(it, "description"), ref);
                OmniAddCite(cites, ref, "evidence", XuJStr(it, "id"), XuJStr(it, "code"), XuJStr(it, "description"));
                OmniAddRef(refs, ref, "evidence", XuJStr(it, "id"), XuJStr(it, "code"));
            }
        }
    }
    if (asked_doc || asked_sum) {
        cJSON* arr = cJSON_GetObjectItemCaseSensitive(facts, "documents");
        n = cJSON_GetArraySize(arr);
        XuBufAddF(&b, "\n## 文书（%d 份）\n", n);
        if (n == 0) XuBufAdd(&b, "- 暂无文书。\n");
        else {
            int i;
            for (i = 0; i < n && i < 8; i++) {
                cJSON* it = cJSON_GetArrayItem(arr, i);
                char ref[200];
                _snprintf(ref, sizeof(ref), "doc:%s", XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0;
                XuBufAddF(&b, "- %s｜%s｜%s [%s]\n", XuJStr(it, "title"), XuJStr(it, "type"), XuJStr(it, "status"), ref);
                OmniAddCite(cites, ref, "document", XuJStr(it, "id"), XuJStr(it, "title"), XuJStr(it, "status"));
                OmniAddRef(refs, ref, "document", XuJStr(it, "id"), XuJStr(it, "title"));
            }
        }
    }
    if (asked_dl || asked_sum) {
        cJSON* arr = cJSON_GetObjectItemCaseSensitive(facts, "deadlines");
        n = cJSON_GetArraySize(arr);
        XuBufAddF(&b, "\n## 期限（%d 项）\n", n);
        if (n == 0) XuBufAdd(&b, "- 暂无期限记录。\n");
        else {
            int i;
            for (i = 0; i < n && i < 8; i++) {
                cJSON* it = cJSON_GetArrayItem(arr, i);
                char ref[200];
                _snprintf(ref, sizeof(ref), "dl:%s", XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0;
                XuBufAddF(&b, "- %s｜到期 %s｜%s [%s]\n", XuJStr(it, "node_type"), XuJStr(it, "due_at"), XuJStr(it, "status"), ref);
                OmniAddCite(cites, ref, "deadline", XuJStr(it, "id"), XuJStr(it, "node_type"), XuJStr(it, "due_at"));
                OmniAddRef(refs, ref, "deadline", XuJStr(it, "id"), XuJStr(it, "node_type"));
            }
        }
    }
    if (asked_per || asked_sum) {
        cJSON* arr = cJSON_GetObjectItemCaseSensitive(facts, "persons");
        n = cJSON_GetArraySize(arr);
        XuBufAddF(&b, "\n## 涉案人员（%d 人）\n", n);
        if (n == 0) XuBufAdd(&b, "- 尚未关联任何人员（case_persons 为空）。\n");
        else {
            int i;
            for (i = 0; i < n && i < 8; i++) {
                cJSON* it = cJSON_GetArrayItem(arr, i);
                char ref[200];
                _snprintf(ref, sizeof(ref), "person:%s", XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0;
                XuBufAddF(&b, "- %s（%s）[%s]\n", XuJStr(it, "name"), XuJStr(it, "role"), ref);
                OmniAddCite(cites, ref, "person", XuJStr(it, "id"), XuJStr(it, "name"), XuJStr(it, "role"));
                OmniAddRef(refs, ref, "person", XuJStr(it, "id"), XuJStr(it, "name"));
            }
        }
    }
    if (asked_prop || asked_sum) {
        cJSON* arr = cJSON_GetObjectItemCaseSensitive(facts, "properties");
        n = cJSON_GetArraySize(arr);
        if (n > 0) {
            int i;
            XuBufAddF(&b, "\n## 涉案财物（%d 项）\n", n);
            for (i = 0; i < n && i < 6; i++) {
                cJSON* it = cJSON_GetArrayItem(arr, i);
                char ref[200];
                _snprintf(ref, sizeof(ref), "prop:%s", XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0;
                XuBufAddF(&b, "- %s %s｜%s｜%s [%s]\n", XuJStr(it, "code"), XuJStr(it, "name"), XuJStr(it, "status"), XuJStr(it, "value"), ref);
                OmniAddCite(cites, ref, "property", XuJStr(it, "id"), XuJStr(it, "name"), XuJStr(it, "status"));
                OmniAddRef(refs, ref, "property", XuJStr(it, "id"), XuJStr(it, "name"));
            }
        }
    }
    if (asked_conf || asked_sum) {
        cJSON* mc = cJSON_GetObjectItemCaseSensitive(facts, "memory_conflicts");
        cJSON* ir = cJSON_GetObjectItemCaseSensitive(facts, "interrogation_reports");
        int nm = cJSON_GetArraySize(mc), ni = cJSON_GetArraySize(ir), shown = 0, i;
        XuBufAdd(&b, "\n## 矛盾与待核实\n");
        for (i = 0; i < nm; i++) {
            cJSON* it = cJSON_GetArrayItem(mc, i);
            char ref[200];
            _snprintf(ref, sizeof(ref), "mem:%s", XuJStr(it, "item_a")[0] ? XuJStr(it, "item_a") : XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0;
            XuBufAddF(&b, "- 记忆冲突：%s.%s：%s ≠ %s [%s]\n", XuJStr(it, "key"), XuJStr(it, "field"), XuJStr(it, "value_a"), XuJStr(it, "value_b"), ref);
            OmniAddCite(cites, ref, "memory", XuJStr(it, "item_a"), "记忆冲突", XuJStr(it, "key"));
            OmniAddRef(refs, ref, "memory", XuJStr(it, "item_a"), "记忆冲突");
            shown++;
        }
        for (i = 0; i < ni; i++) {
            cJSON* it = cJSON_GetArrayItem(ir, i);
            const char* c = XuJStr(it, "contradictions");
            if (c[0] && strcmp(c, "[]") && strcmp(c, "无") && strcmp(c, "null")) {
                char ref[200];
                _snprintf(ref, sizeof(ref), "report:%s", XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0;
                XuBufAddF(&b, "- 讯问分析矛盾（%s）：%s [%s]\n", XuJStr(it, "focus"), c, ref);
                OmniAddCite(cites, ref, "report", XuJStr(it, "id"), "讯问分析", XuJStr(it, "overview"));
                OmniAddRef(refs, ref, "report", XuJStr(it, "id"), "讯问分析");
                shown++;
            }
        }
        if (shown == 0) XuBufAdd(&b, "- 未发现已登记的矛盾（记忆冲突/讯问分析均为空；口供与文书时间线可由“矛盾比对”进一步核查）。\n");
    }
    if (asked_sv) {
        cJSON* sv = cJSON_GetObjectItemCaseSensitive(facts, "surveil");
        cJSON* se = cJSON_GetObjectItemCaseSensitive(facts, "surveil_events");
        int ns = cJSON_GetArraySize(sv), ne = cJSON_GetArraySize(se), i;
        XuBufAddF(&b, "\n## 监控（分析 %d 个，事件 %d 条）\n", ns, ne);
        if (ns == 0) XuBufAdd(&b, "- 该案件尚未导入/分析监控视频。\n");
        for (i = 0; i < ns && i < 5; i++) {
            cJSON* it = cJSON_GetArrayItem(sv, i);
            char ref[200];
            _snprintf(ref, sizeof(ref), "surveil:%s", XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0;
            XuBufAddF(&b, "- %s（%s，风险 %s）：%s [%s]\n", XuJStr(it, "video_name"), XuJStr(it, "status"), XuJStr(it, "risk_level"), XuJStr(it, "summary"), ref);
            OmniAddCite(cites, ref, "surveil", XuJStr(it, "id"), XuJStr(it, "video_name"), XuJStr(it, "summary"));
            OmniAddRef(refs, ref, "surveil", XuJStr(it, "id"), XuJStr(it, "video_name"));
        }
        for (i = 0; i < ne && i < 5; i++) {
            cJSON* it = cJSON_GetArrayItem(se, i);
            char ref[200];
            _snprintf(ref, sizeof(ref), "sevt:%s", XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0;
            XuBufAddF(&b, "- 事件 %s %s：%s [%s]\n", XuJStr(it, "occurred_at"), XuJStr(it, "location"), XuJStr(it, "description"), ref);
            OmniAddCite(cites, ref, "surveil_event", XuJStr(it, "id"), XuJStr(it, "location"), XuJStr(it, "description"));
            OmniAddRef(refs, ref, "surveil_event", XuJStr(it, "id"), XuJStr(it, "location"));
        }
    }
    if (asked_gap) {
        cJSON* arr = cJSON_GetObjectItemCaseSensitive(facts, "health_issues");
        n = cJSON_GetArraySize(arr);
        XuBufAddF(&b, "\n## 缺口与风险（未解决 %d 项）\n", n);
        if (n == 0) XuBufAdd(&b, "- 暂无未解决的体检缺口。\n");
        else {
            int i;
            for (i = 0; i < n && i < 6; i++) {
                cJSON* it = cJSON_GetArrayItem(arr, i);
                char ref[200];
                _snprintf(ref, sizeof(ref), "issue:%s", XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0;
                XuBufAddF(&b, "- [%s] %s：%s（建议：%s）[%s]\n", XuJStr(it, "severity"), XuJStr(it, "title"), XuJStr(it, "detail"), XuJStr(it, "suggestion"), ref);
                OmniAddCite(cites, ref, "issue", XuJStr(it, "id"), XuJStr(it, "title"), XuJStr(it, "suggestion"));
                OmniAddRef(refs, ref, "issue", XuJStr(it, "id"), XuJStr(it, "title"));
            }
        }
    }
    if (!asked_ev && !asked_doc && !asked_dl && !asked_per && !asked_prop && !asked_conf && !asked_sv && !asked_gap && !asked_sum) {
        /* 通用问题：摘要 + 最近事件 */
        cJSON* evs = cJSON_GetObjectItemCaseSensitive(facts, "recent_events");
        n = cJSON_GetArraySize(evs);
        XuBufAdd(&b, "\n## 最近动态\n");
        if (n == 0) XuBufAdd(&b, "- 暂无时间线事件。\n");
        else {
            int i;
            for (i = 0; i < n && i < 6; i++) {
                cJSON* it = cJSON_GetArrayItem(evs, i);
                XuBufAddF(&b, "- %s｜%s｜%s\n", XuJStr(it, "at"), XuJStr(it, "kind"), XuJStr(it, "detail"));
            }
        }
        XuBufAdd(&b, "\n说明：未命中特定维度，已返回案件最近真实动态；可尝试询问证据/文书/期限/监控/矛盾/缺什么。\n");
    }
    XuBufAdd(&b, "\n【说明】以上为本地规则从本机真实业务表汇总，未使用大模型语义推断；引用标记可在界面点击溯源，未检索到的内容不编造。");
    if (confOut) {
        int refCount = cJSON_GetArraySize(refs);
        cJSON_AddStringToObject(confOut, "level", refCount >= 4 ? "high" : (refCount >= 1 ? "medium" : "low"));
        cJSON_AddNumberToObject(confOut, "score", refCount >= 4 ? 0.82 : (refCount >= 1 ? 0.68 : 0.4));
        cJSON_AddStringToObject(confOut, "reason", "本地规则汇总，引用自真实表记录；未做语义推断");
        cJSON_AddStringToObject(confOut, "method", "local-rule");
    }
    {
        char* out = _strdup(b.p ? b.p : "");
        XuBufFree(&b);
        return out;
    }
}

static cJSON* OmniAnswer(const char* case_id, const char* question, const char* actor, const char* mode) {
    cJSON* out = cJSON_CreateObject();
    cJSON* ctx = NULL;
    cJSON* facts = NULL;
    cJSON* cites = cJSON_CreateArray();
    cJSON* refs = cJSON_CreateArray();
    cJSON* conf = cJSON_CreateObject();
    char* cid = NULL;
    char* ctitle = NULL;
    char* localAns = NULL;
    const char* finalAns = NULL;
    int aiUsed = 0, degraded = 1;
    char aiErr[256] = "";
    char model[80] = "";
    char* ctxText = NULL;
    int useAi = 0;
    if (!question || !question[0]) {
        cJSON_AddBoolToObject(out, "ok", 0);
        cJSON_AddStringToObject(out, "message", "缺少问题文本");
        cJSON_Delete(cites); cJSON_Delete(refs); cJSON_Delete(conf);
        return out;
    }
    cid = OmniResolveCaseInput(case_id, question);
    if (!cid) {
        cJSON_AddBoolToObject(out, "ok", 0);
        cJSON_AddStringToObject(out, "message", "未找到案件");
        cJSON_AddStringToObject(out, "reply", "未找到案件，无法回答。请先指定案件或打开案件详情。");
        cJSON_Delete(cites); cJSON_Delete(refs); cJSON_Delete(conf);
        return out;
    }
    ctitle = OmniCaseTitle(cid);
    ctx = OmniBuildContext(cid, question, 4200, NULL, NULL, question, 1);
    ctxText = ctx ? OmniContextTextOf(ctx) : _strdup("");
    facts = cJSON_CreateObject();
    cJSON_AddStringToObject(facts, "case_id", cid);
    OmniCollectStructured(facts);
    /* 记忆检索（带引用） */
    if (OmniTableExists("memory_items")) {
        cJSON* ma = cJSON_CreateObject();
        cJSON_AddStringToObject(ma, "case_id", cid);
        cJSON_AddStringToObject(ma, "q", question);
        cJSON_AddNumberToObject(ma, "limit", 5);
        {
            char* mj = XzDataAction("memory.search", ma);
            if (mj) {
                cJSON* mr = cJSON_Parse(mj);
                if (mr) {
                    cJSON* hits = cJSON_GetObjectItemCaseSensitive(mr, "hits");
                    if (hits) cJSON_AddItemToObject(facts, "memory_hits", cJSON_Duplicate(hits, 1));
                    else cJSON_AddItemToObject(facts, "memory_hits", cJSON_CreateArray());
                    cJSON_Delete(mr);
                } else cJSON_AddItemToObject(facts, "memory_hits", cJSON_CreateArray());
                free(mj);
            } else cJSON_AddItemToObject(facts, "memory_hits", cJSON_CreateArray());
        }
    }
    localAns = OmniLocalAnswer(facts, cid, question, ctitle, cites, refs, conf);
    finalAns = localAns;
    if (!mode || strcmp(mode, "local") != 0) {
        if (strcmp(mode ? mode : "", "no_ai") != 0 && AiHasDeepSeek()) useAi = 1;
    }
    if (useAi) {
        char sys[1600];
        char user[12000];
        char answer[6000];
        char* cjs = cJSON_PrintUnformatted(facts);
        if (!cjs) cjs = _strdup("{}");
        _snprintf(sys, sizeof(sys),
                  "你是刑侦办案全案问答助手。只能依据给定【真实案件材料】回答，严禁编造；材料不足时明确说明“材料未记载”。"
                  "回答用简体中文，分点简洁。每条事实后以内联方式标注来源引用，引用只能使用材料中已有的 ref（例如 [ev:xxx] [doc:xxx] [issue:xxx] [surveil:xxx] [mem:xxx]）。"
                  "最后单列“置信度与局限”一句。");
        _snprintf(user, sizeof(user), "问题：%s\n\n【案件上下文】\n%s\n\n【结构化事实 JSON】\n%s", question,
                  ctxText ? ctxText : "", cjs ? cjs : "{}");
        user[sizeof(user) - 1] = 0;
        if (cjs) free(cjs);
        if (AiChatSimpleRole("summary", cid, sys, user, answer, sizeof(answer), aiErr, sizeof(aiErr)) && answer[0]) {
            finalAns = answer;
            aiUsed = 1;
            degraded = 0;
        } else {
            degraded = 1;
            if (!aiErr[0]) OmniCopy(aiErr, sizeof(aiErr), "大模型不可用");
        }
        AiModelForRole("summary", model, (int)sizeof(model));
        if (!model[0]) AiGetSetting("ds_model", model, (int)sizeof(model));
    } else if (degraded) {
        OmniCopy(aiErr, sizeof(aiErr), mode && strcmp(mode, "local") == 0 ? "用户指定本地模式（no_ai/local）" : "未配置可用大模型，已本地规则降级");
    }
    if (aiUsed) {
        cJSON_AddStringToObject(conf, "level", "high");
        cJSON_AddNumberToObject(conf, "score", 0.88);
        cJSON_AddStringToObject(conf, "reason", "综合真实业务表上下文与大模型归纳，引用来自真实记录；请以原始材料为准");
        cJSON_AddStringToObject(conf, "method", "ai+local-context");
    } else {
        cJSON_AddBoolToObject(out, "degraded", 1);
    }
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "case_id", cid);
    cJSON_AddStringToObject(out, "case_title", ctitle);
    cJSON_AddStringToObject(out, "question", question);
    cJSON_AddStringToObject(out, "answer", finalAns ? finalAns : "");
    cJSON_AddStringToObject(out, "reply", finalAns ? finalAns : "");
    cJSON_AddItemToObject(out, "citations", cites);
    cJSON_AddItemToObject(out, "refs", refs);
    cJSON_AddItemToObject(out, "confidence", conf);
    cJSON_AddBoolToObject(out, "ai_used", aiUsed);
    cJSON_AddBoolToObject(out, "degraded", degraded);
    cJSON_AddStringToObject(out, "method", aiUsed ? "ai+local-context" : "local-rule");
    cJSON_AddStringToObject(out, "model", aiUsed ? model : "");
    cJSON_AddStringToObject(out, "degrade_reason", aiUsed ? "" : aiErr);
    cJSON_AddStringToObject(out, "note", aiUsed ? "已综合案件全景上下文与结构化事实，引用可点击溯源" :
                            "未调用大模型，已使用本地规则汇总真实业务数据（不编造）");
    if (localAns) free(localAns);
    if (ctxText) free(ctxText);
    if (facts) cJSON_Delete(facts);
    if (ctx) cJSON_Delete(ctx);
    free(ctitle);
    free(cid);
    return out;
}

/* ================================================================== */
/* 矛盾比对（口供/文书/时间线/证据/讯问报告）                          */
/* ================================================================== */

static void OmniExtractTimes(const char* text, char out[][8], int max, int* n) {
    const char* p = text ? text : "";
    *n = 0;
    while (*p && *n < max) {
        if (isdigit((unsigned char)p[0]) && isdigit((unsigned char)p[1]) && p[2] == ':') {
            int h = (p[0] - '0') * 10 + (p[1] - '0');
            int m = isdigit((unsigned char)p[3]) ? (p[3] - '0') * 10 + (isdigit((unsigned char)p[4]) ? (p[4] - '0') : 0) : 0;
            if (h >= 0 && h <= 23 && m >= 0 && m <= 59) {
                int dup = 0, i;
                char t[8];
                _snprintf(t, sizeof(t), "%02d:%02d", h, m);
                for (i = 0; i < *n; i++) if (!strcmp(out[i], t)) { dup = 1; break; }
                if (!dup) OmniCopy(out[(*n)++], 8, t);
                p += 3;
                while (*p >= '0' && *p <= '9') p++;
                continue;
            }
        }
        p++;
    }
}

/* 提取金额（元）近似：xxx元、x万、x万元 */
static void OmniExtractAmounts(const char* text, double out[], int max, int* n) {
    const char* p = text ? text : "";
    *n = 0;
    while (*p && *n < max) {
        if (isdigit((unsigned char)*p)) {
            char* endp = NULL;
            double v = strtod(p, &endp);
            if (endp && endp > p) {
                const char* q = endp;
                while (*q == ' ') q++;
                double mult = 0;
                if (strncmp(q, "万元", 6) == 0) { mult = 10000; q += 6; }
                else if (strncmp(q, "万", 3) == 0) { mult = 10000; q += 3; }
                else if (strncmp(q, "元", 3) == 0) { mult = 1; q += 3; }
                if (mult > 0) {
                    double val = v * mult;
                    int dup = 0, i;
                    for (i = 0; i < *n; i++) if (fabs(out[i] - val) < 0.01) { dup = 1; break; }
                    if (!dup) out[(*n)++] = val;
                    p = q;
                    continue;
                }
            }
        }
        p++;
    }
}

static cJSON* OmniAnalyzeContradictions(const char* case_id, const char* actor) {
    cJSON* out = cJSON_CreateObject();
    cJSON* items = cJSON_CreateArray();
    cJSON* cites = cJSON_CreateArray();
    cJSON* refs = cJSON_CreateArray();
    char* cid = OmniResolveCaseInput(case_id, NULL);
    int count = 0;
    if (!cid) { cJSON_AddBoolToObject(out, "ok", 0); cJSON_AddStringToObject(out, "message", "未找到案件"); cJSON_Delete(items); cJSON_Delete(cites); cJSON_Delete(refs); return out; }

    /* 1) 讯问分析报告中已有矛盾 */
    if (OmniTableExists("interrogation_reports")) {
        cJSON* rows = XuQ("SELECT id,meeting_id,COALESCE(focus,'') AS focus,COALESCE(overview,'') AS overview,"
                          "COALESCE(contradictions,'') AS contradictions,COALESCE(created_at,'') AS created_at "
                          "FROM interrogation_reports WHERE case_id=? ORDER BY created_at DESC LIMIT 8", cid, NULL, NULL, 0);
        cJSON* it;
        cJSON_ArrayForEach(it, rows) {
            const char* cs = XuJStr(it, "contradictions");
            if (cs[0] && strcmp(cs, "[]") && strcmp(cs, "null") && strcmp(cs, "无")) {
                cJSON* o = cJSON_CreateObject();
                char ref[200], ttl[260];
                _snprintf(ref, sizeof(ref), "report:%s", XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0;
                _snprintf(ttl, sizeof(ttl), "讯问分析发现矛盾（%s）", XuJStr(it, "focus")[0] ? XuJStr(it, "focus") : "讯问");
                ttl[sizeof(ttl) - 1] = 0;
                cJSON_AddStringToObject(o, "id", ref);
                cJSON_AddStringToObject(o, "title", ttl);
                cJSON_AddStringToObject(o, "detail", cs);
                cJSON_AddStringToObject(o, "suggestion", "核对讯问笔录与相关证据，形成补充侦查提纲并转待办跟进");
                cJSON_AddStringToObject(o, "kind", "testimony_contradiction");
                cJSON_AddStringToObject(o, "source", "interrogation_report");
                cJSON_AddStringToObject(o, "severity", "high");
                cJSON_AddNumberToObject(o, "confidence", 0.86);
                cJSON_AddStringToObject(o, "ref", ref);
                {
                    cJSON* ra = cJSON_CreateArray(); cJSON_AddItemToArray(ra, cJSON_CreateString(ref));
                    cJSON_AddItemToObject(o, "refs", ra);
                }
                cJSON_AddItemToArray(items, o);
                OmniAddCite(cites, ref, "report", XuJStr(it, "id"), "讯问分析", XuJStr(it, "overview"));
                OmniAddRef(refs, ref, "report", XuJStr(it, "id"), "讯问分析");
                count++;
            }
        }
        if (rows) cJSON_Delete(rows);
    }

    /* 2) 记忆未解决冲突 */
    if (OmniTableExists("memory_conflicts")) {
        cJSON* rows = XuQ("SELECT id,COALESCE(key,'') AS key,COALESCE(field,'') AS field,COALESCE(value_a,'') AS value_a,"
                          "COALESCE(value_b,'') AS value_b,COALESCE(item_a,'') AS item_a,COALESCE(item_b,'') AS item_b "
                          "FROM memory_conflicts WHERE case_id=? AND status='open' ORDER BY created_at DESC LIMIT 8", cid, NULL, NULL, 0);
        cJSON* it;
        cJSON_ArrayForEach(it, rows) {
            cJSON* o = cJSON_CreateObject();
            char ref[200], ttl[300], det[600];
            _snprintf(ref, sizeof(ref), "mem:%s", XuJStr(it, "item_a")[0] ? XuJStr(it, "item_a") : XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0;
            _snprintf(ttl, sizeof(ttl), "记忆记录不一致：%s.%s", XuJStr(it, "key"), XuJStr(it, "field"));
            ttl[sizeof(ttl) - 1] = 0;
            _snprintf(det, sizeof(det), "记录 A：%s；记录 B：%s", XuJStr(it, "value_a"), XuJStr(it, "value_b"));
            det[sizeof(det) - 1] = 0;
            cJSON_AddStringToObject(o, "id", ref);
            cJSON_AddStringToObject(o, "title", ttl);
            cJSON_AddStringToObject(o, "detail", det);
            cJSON_AddStringToObject(o, "suggestion", "核实原始材料并确认采用哪一版本，必要时更新记忆或制作说明");
            cJSON_AddStringToObject(o, "kind", "memory_conflict");
            cJSON_AddStringToObject(o, "source", "memory");
            cJSON_AddStringToObject(o, "severity", "medium");
            cJSON_AddNumberToObject(o, "confidence", 0.78);
            cJSON_AddStringToObject(o, "ref", ref);
            {
                cJSON* ra = cJSON_CreateArray(); cJSON_AddItemToArray(ra, cJSON_CreateString(ref));
                if (XuJStr(it, "item_b")[0]) { char r2[200]; _snprintf(r2, sizeof(r2), "mem:%s", XuJStr(it, "item_b")); r2[sizeof(r2) - 1] = 0; cJSON_AddItemToArray(ra, cJSON_CreateString(r2)); }
                cJSON_AddItemToObject(o, "refs", ra);
            }
            cJSON_AddItemToArray(items, o);
            OmniAddCite(cites, ref, "memory", XuJStr(it, "item_a"), ttl, det);
            OmniAddRef(refs, ref, "memory", XuJStr(it, "item_a"), ttl);
            count++;
        }
        if (rows) cJSON_Delete(rows);
    }

    /* 3) 文书/笔录/证据描述中的时间与金额冲突（本地规则） */
    {
        typedef struct OmniDocFact { char ref[180], type[32], title[220], content[1600]; char times[8][8]; int nt; double amts[8]; int na; } OmniDocFact;
        OmniDocFact* df = (OmniDocFact*)calloc(24, sizeof(OmniDocFact));
        int nd = 0;
        if (df) {
            if (OmniTableExists("documents")) {
                cJSON* rows = XuQ("SELECT id,COALESCE(type,'') AS type,COALESCE(title,'') AS title,substr(COALESCE(content,''),1,1400) AS content FROM documents WHERE case_id=? ORDER BY created_at DESC LIMIT 12", cid, NULL, NULL, 0);
                cJSON* it;
                cJSON_ArrayForEach(it, rows) {
                    if (nd >= 24) break;
                    _snprintf(df[nd].ref, sizeof(df[nd].ref), "doc:%s", XuJStr(it, "id"));
                    OmniCopy(df[nd].type, sizeof(df[nd].type), "document");
                    OmniCopy(df[nd].title, sizeof(df[nd].title), XuJStr(it, "title"));
                    OmniCopy(df[nd].content, sizeof(df[nd].content), XuJStr(it, "content"));
                    OmniExtractTimes(df[nd].content, df[nd].times, 8, &df[nd].nt);
                    OmniExtractAmounts(df[nd].content, df[nd].amts, 8, &df[nd].na);
                    nd++;
                }
                if (rows) cJSON_Delete(rows);
            }
            if (OmniTableExists("utterances") && OmniTableExists("meetings")) {
                cJSON* rows = XuQ("SELECT u.id,u.speaker,substr(u.text,1,800) AS text,m.title AS meeting_title FROM utterances u JOIN meetings m ON m.id=u.meeting_id WHERE m.case_id=? ORDER BY u.rowid DESC LIMIT 12", cid, NULL, NULL, 0);
                cJSON* it;
                cJSON_ArrayForEach(it, rows) {
                    if (nd >= 24) break;
                    _snprintf(df[nd].ref, sizeof(df[nd].ref), "utt:%s", XuJStr(it, "id"));
                    OmniCopy(df[nd].type, sizeof(df[nd].type), "utterance");
                    _snprintf(df[nd].title, sizeof(df[nd].title), "%s · %s", XuJStr(it, "meeting_title"), XuJStr(it, "speaker"));
                    OmniCopy(df[nd].content, sizeof(df[nd].content), XuJStr(it, "text"));
                    OmniExtractTimes(df[nd].content, df[nd].times, 8, &df[nd].nt);
                    OmniExtractAmounts(df[nd].content, df[nd].amts, 8, &df[nd].na);
                    nd++;
                }
                if (rows) cJSON_Delete(rows);
            }
            if (OmniTableExists("evidence")) {
                cJSON* rows = XuQ("SELECT id,code,substr(COALESCE(description,''),1,600) AS description FROM evidence WHERE case_id=? ORDER BY collected_at DESC LIMIT 8", cid, NULL, NULL, 0);
                cJSON* it;
                cJSON_ArrayForEach(it, rows) {
                    if (nd >= 24) break;
                    _snprintf(df[nd].ref, sizeof(df[nd].ref), "ev:%s", XuJStr(it, "id"));
                    OmniCopy(df[nd].type, sizeof(df[nd].type), "evidence");
                    OmniCopy(df[nd].title, sizeof(df[nd].title), XuJStr(it, "code"));
                    OmniCopy(df[nd].content, sizeof(df[nd].content), XuJStr(it, "description"));
                    OmniExtractTimes(df[nd].content, df[nd].times, 8, &df[nd].nt);
                    OmniExtractAmounts(df[nd].content, df[nd].amts, 8, &df[nd].na);
                    nd++;
                }
                if (rows) cJSON_Delete(rows);
            }
            {
                int i, j, k;
                int pairCount = 0;
                for (i = 0; i < nd && pairCount < 4; i++) {
                    for (j = i + 1; j < nd && pairCount < 4; j++) {
                        int fallback = OmniTableExists("memory_conflicts") ? 1 : 1;
                        (void)fallback;
                        /* 只有两份材料都含可比较且至少一个时间或金额不一致时报告 */
                        int timeConflict = 0, amtConflict = 0;
                        char tt[200] = "", aa[200] = "";
                        if (df[i].nt > 0 && df[j].nt > 0) {
                            int shared = 0;
                            for (k = 0; k < df[i].nt; k++) {
                                int m;
                                for (m = 0; m < df[j].nt; m++) if (!strcmp(df[i].times[k], df[j].times[m])) shared = 1;
                            }
                            if (!shared) { timeConflict = 1; _snprintf(tt, sizeof(tt), "%s vs %s", df[i].times[0], df[j].times[0]); }
                        }
                        if (df[i].na > 0 && df[j].na > 0) {
                            int sharedA = 0;
                            for (k = 0; k < df[i].na; k++) {
                                int m;
                                for (m = 0; m < df[j].na; m++) if (fabs(df[i].amts[k] - df[j].amts[m]) < 0.01) sharedA = 1;
                            }
                            if (!sharedA) {
                                /* 检查两份内容是否像在陈述同一事项（同含关键词） */
                                int sameTopic = 0;
                                static const char* topics[] = { "被盗", "金额", "现金", "电缆", "仓库", "现场", "案发", "时间", "地点", "嫌疑人", NULL };
                                for (k = 0; topics[k]; k++) if (OmniContains(df[i].content, topics[k]) && OmniContains(df[j].content, topics[k])) sameTopic = 1;
                                if (sameTopic) { amtConflict = 1; _snprintf(aa, sizeof(aa), "%.0f元 vs %.0f元", df[i].amts[0], df[j].amts[0]); }
                            }
                        }
                        if (timeConflict || amtConflict) {
                            cJSON* o = cJSON_CreateObject();
                            char ttl[420], det[900], sug[300];
                            if (timeConflict && amtConflict)
                                _snprintf(ttl, sizeof(ttl), "时间与金额不一致：%s ↔ %s", df[i].title, df[j].title);
                            else if (timeConflict)
                                _snprintf(ttl, sizeof(ttl), "时间不一致：%s 所述时间（%s）与 %s 不符", df[i].title, tt, df[j].title);
                            else
                                _snprintf(ttl, sizeof(ttl), "金额不一致：%s 所述金额（%s）与 %s 不符", df[i].title, aa, df[j].title);
                            ttl[sizeof(ttl) - 1] = 0;
                            _snprintf(det, sizeof(det), "材料 A「%s」：%s\n材料 B「%s」：%s\n比对结果：%s%s%s",
                                      df[i].title, df[i].content, df[j].title, df[j].content,
                                      timeConflict ? tt : "", (timeConflict && amtConflict) ? "；" : "", amtConflict ? aa : "");
                            det[sizeof(det) - 1] = 0;
                            _snprintf(sug, sizeof(sug), "调取原始笔录/书证核对%s，形成书面说明或将补充核查转待办", amtConflict ? "金额及资金流水" : "时间节点");
                            sug[sizeof(sug) - 1] = 0;
                            {
                                char cidbuf[128];
                                _snprintf(cidbuf, sizeof(cidbuf), "ctr_timeamt_%d_%d", i, j);
                                cidbuf[sizeof(cidbuf) - 1] = 0;
                                cJSON_AddStringToObject(o, "id", cidbuf);
                            }
                            cJSON_AddStringToObject(o, "title", ttl);
                            cJSON_AddStringToObject(o, "detail", det);
                            cJSON_AddStringToObject(o, "suggestion", sug);
                            cJSON_AddStringToObject(o, "kind", "document_contradiction");
                            cJSON_AddStringToObject(o, "source", "local-rule");
                            cJSON_AddStringToObject(o, "severity", "high");
                            cJSON_AddNumberToObject(o, "confidence", 0.74);
                            cJSON_AddStringToObject(o, "ref", df[i].ref);
                            {
                                cJSON* ra = cJSON_CreateArray();
                                cJSON_AddItemToArray(ra, cJSON_CreateString(df[i].ref));
                                cJSON_AddItemToArray(ra, cJSON_CreateString(df[j].ref));
                                cJSON_AddItemToObject(o, "refs", ra);
                            }
                            cJSON_AddItemToArray(items, o);
                            OmniAddCite(cites, df[i].ref, "document", df[i].ref, df[i].title, df[i].content);
                            OmniAddCite(cites, df[j].ref, "document", df[j].ref, df[j].title, df[j].content);
                            OmniAddRef(refs, df[i].ref, "document", df[i].ref, df[i].title);
                            OmniAddRef(refs, df[j].ref, "document", df[j].ref, df[j].title);
                            count++;
                            pairCount++;
                        }
                    }
                }
            }
            free(df);
        }
    }
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "case_id", cid);
    cJSON_AddStringToObject(out, "method", "local-rule");
    cJSON_AddStringToObject(out, "note", "基于讯问分析报告、记忆冲突及文书/笔录/证据描述中的时间与金额规则比对；未做语义推断");
    cJSON_AddItemToObject(out, "items", items);
    cJSON_AddNumberToObject(out, "count", count);
    cJSON_AddItemToObject(out, "citations", cites);
    cJSON_AddItemToObject(out, "refs", refs);
    {
        char reply[600];
        _snprintf(reply, sizeof(reply), count > 0 ? "发现 %d 处矛盾/不一致（来源：讯问分析/记忆冲突/时间金额规则比对），可转待办跟进。" :
                                                  "未发现已登记的矛盾或时间/金额冲突（已检查讯问分析、记忆冲突与文书/笔录/证据描述）。", count);
        cJSON_AddStringToObject(out, "reply", reply);
    }
    free(cid);
    return out;
}

/* ================================================================== */
/* 自主蜂群协同：专家并发/接力 + 任务图 + 共享工作记忆 + 冲突裁决 + 验证 */
/* ================================================================== */

typedef struct OmniExpertJob {
    char case_id[160];
    char actor[64];
    char role[16];
    char goal[600];
    char key[24];
    char name[64];
    char role_label[24];
    cJSON* result;
    char text[900];
    int ok;
    int unsupported;
    long long ms;
} OmniExpertJob;

static void OmniExpertSaveMemory(const char* run_id, const char* key, cJSON* value) {
    char* js;
    char at[32];
    if (!run_id || !run_id[0] || !key) return;
    NowStr(at, sizeof(at));
    js = value ? cJSON_PrintUnformatted(value) : _strdup("{}");
    if (!js) js = _strdup("{}");
    {
        const char* ps[4];
        ps[0] = run_id; ps[1] = key; ps[2] = js; ps[3] = at;
        DbRun("INSERT INTO omni_shared_memory(run_id,key,value_json,updated_at) VALUES(?,?,?,?) "
              "ON CONFLICT(run_id,key) DO UPDATE SET value_json=excluded.value_json,updated_at=excluded.updated_at", ps, 4);
    }
    free(js);
}

static void OmniExpertRecord(const char* run_id, const char* key, int ok, long long ms) {
    char at[32];
    if (!key) return;
    NowStr(at, sizeof(at));
    {
        const char* ps[4] = { key, at, NULL, NULL };
        char msb[32], okb[8];
        _snprintf(msb, sizeof(msb), "%lld", ms);
        _snprintf(okb, sizeof(okb), "%d", ok ? 1 : 0);
        (void)ps;
        DbRun("UPDATE omni_experts SET runs=runs+1, failures=failures+?, status=?, last_run_at=?, "
              "avg_ms=CASE WHEN runs<=1 THEN ? ELSE (avg_ms*(runs-1)+?)/runs END WHERE key=?",
              (const char*[]){ ok ? "0" : "1", ok ? "ok" : "failed", at, msb, msb, key }, 6);
    }
    (void)run_id;
}

/* 安全校验专家 */
static void OmniExpertSecurity(OmniExpertJob* j) {
    cJSON* r = cJSON_CreateObject();
    int caseExists = DbInt("SELECT COUNT(*) FROM cases WHERE id=?", (const char*[]){ j->case_id }, 1) > 0;
    int estop = OmniEstopActive();
    int paused = OmniIsPaused();
    cJSON_AddBoolToObject(r, "ok", caseExists && !estop);
    cJSON_AddBoolToObject(r, "case_exists", caseExists);
    cJSON_AddBoolToObject(r, "estop", estop);
    cJSON_AddBoolToObject(r, "paused", paused);
    cJSON_AddStringToObject(r, "role", j->role);
    j->result = r;
    j->ok = caseExists && !estop;
    if (!caseExists) _snprintf(j->text, sizeof(j->text), "案件不存在，终止专家调度");
    else if (estop) _snprintf(j->text, sizeof(j->text), "急停生效中，禁止后台自动执行");
    else _snprintf(j->text, sizeof(j->text), "权限与安全策略校验通过（role=%s，急停未触发）", j->role[0] ? j->role : "admin");
}

/* 感知专家：宿主 + 监控 + 证据/标注 */
static void OmniExpertPerception(OmniExpertJob* j) {
    cJSON* r = cJSON_CreateObject();
    cJSON* items = cJSON_CreateArray();
    int evN = DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=?", (const char*[]){ j->case_id }, 1);
    int svA = OmniTableExists("surveil_analyses") ? DbInt("SELECT COUNT(*) FROM surveil_analyses WHERE case_id=?", (const char*[]){ j->case_id }, 1) : 0;
    int svE = OmniTableExists("surveil_events") ? DbInt("SELECT COUNT(*) FROM surveil_events WHERE case_id=?", (const char*[]){ j->case_id }, 1) : 0;
    int annN = OmniTableExists("scene_annotations") ? DbInt("SELECT COUNT(*) FROM scene_annotations WHERE case_id=?", (const char*[]){ j->case_id }, 1) : 0;
    int hostOk = 0, winN = 0;
    char hostNote[200] = "";
    cJSON_AddNumberToObject(r, "evidence_count", evN);
    cJSON_AddNumberToObject(r, "surveil_analyses", svA);
    cJSON_AddNumberToObject(r, "surveil_events", svE);
    cJSON_AddNumberToObject(r, "annotations", annN);
    if (!svA) {
        cJSON* it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "title", "监控覆盖不足");
        cJSON_AddStringToObject(it, "detail", "案件尚未完成监控视频智能分析，案发时段可视化证据链缺失。");
        cJSON_AddStringToObject(it, "suggestion", "导入案发地及周边监控视频并分析，提取时间点与人员/车辆线索。");
        cJSON_AddStringToObject(it, "source", "perception");
        cJSON_AddStringToObject(it, "severity", "medium");
        cJSON_AddNumberToObject(it, "confidence", 0.82);
        cJSON_AddItemToArray(items, it);
    }
#if OMNI_HOST_C_AVAILABLE
    {
        cJSON* ha = cJSON_CreateObject();
        cJSON* hs;
        cJSON* hr;
        int wantWin = OmniContains(j->goal, "桌面") || OmniContains(j->goal, "电脑") || OmniContains(j->goal, "宿主") || OmniContains(j->goal, "窗口") || OmniContains(j->goal, "屏幕");
        cJSON_AddStringToObject(ha, "what", "system");
        if (wantWin) {
            cJSON* wa = cJSON_GetObjectItemCaseSensitive(ha, "what");
            (void)wa;
        }
        if (wantWin) {
            cJSON_Delete(ha);
            ha = cJSON_CreateObject();
            cJSON* wa = cJSON_CreateArray();
            cJSON_AddItemToArray(wa, cJSON_CreateString("system"));
            cJSON_AddItemToArray(wa, cJSON_CreateString("windows"));
            cJSON_AddItemToObject(ha, "what", wa);
        }
        cJSON_AddBoolToObject(ha, "force", 1);
        {
            char* hjs = XzHostActionEx("host.sense", ha, j->actor, j->role);
            if (hjs) {
                hs = cJSON_Parse(hjs);
                if (hs) {
                    hostOk = XuJBool(hs, "ok", 0);
                    hr = cJSON_GetObjectItemCaseSensitive(hs, "result");
                    if (hr && cJSON_IsObject(hr)) {
                        cJSON* wins = cJSON_GetObjectItemCaseSensitive(hr, "windows");
                        if (wins && cJSON_IsArray(wins)) winN = cJSON_GetArraySize(wins);
                        else if (wins && cJSON_IsObject(wins)) {
                            cJSON* wl = cJSON_GetObjectItemCaseSensitive(wins, "list");
                            if (wl && cJSON_IsArray(wl)) winN = cJSON_GetArraySize(wl);
                            else {
                                /* 鸿蒙 HostBridge 的 windows 结果用 items 承载窗口数组 */
                                wl = cJSON_GetObjectItemCaseSensitive(wins, "items");
                                if (wl && cJSON_IsArray(wl)) winN = cJSON_GetArraySize(wl);
                            }
                        }
                        cJSON_AddItemToObject(r, "host", cJSON_Duplicate(hr, 1));
                    }
                    if (!hostOk) OmniCopy(hostNote, sizeof(hostNote), XuJStr(hs, "message"));
                    cJSON_Delete(hs);
                }
                free(hjs);
            }
        }
        if (!hostNote[0]) _snprintf(hostNote, sizeof(hostNote), "宿主感知成功（窗口 %d 个）", winN);
        cJSON_Delete(ha);
    }
#else
    OmniCopy(hostNote, sizeof(hostNote), "鸿蒙端宿主感知由 ArkTS 原生桥提供，C 层宿主模块不可用（如实标注）");
    j->unsupported = 1;
#endif
    cJSON_AddBoolToObject(r, "host_ok", hostOk);
    cJSON_AddStringToObject(r, "host_note", hostNote);
    cJSON_AddItemToObject(r, "items", cJSON_Duplicate(items, 1));
    j->result = r;
    j->ok = 1;
    _snprintf(j->text, sizeof(j->text), "证据 %d 件｜监控分析 %d 个/事件 %d 条｜标注 %d 个；%s", evN, svA, svE, annN, hostNote);
    cJSON_Delete(items);
}

/* 检索专家：案件事实 + 记忆检索/冲突 */
static void OmniExpertRetrieval(OmniExpertJob* j) {
    cJSON* r = cJSON_CreateObject();
    cJSON* hits = NULL;
    int evN = DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=?", (const char*[]){ j->case_id }, 1);
    int docN = DbInt("SELECT COUNT(*) FROM documents WHERE case_id=?", (const char*[]){ j->case_id }, 1);
    int dlN = DbInt("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE'", (const char*[]){ j->case_id }, 1);
    int perN = DbInt("SELECT COUNT(*) FROM case_persons WHERE case_id=?", (const char*[]){ j->case_id }, 1);
    int confN = OmniTableExists("memory_conflicts") ? DbInt("SELECT COUNT(*) FROM memory_conflicts WHERE case_id=? AND status='open'", (const char*[]){ j->case_id }, 1) : 0;
    int memN = OmniTableExists("memory_items") ? DbInt("SELECT COUNT(*) FROM memory_items WHERE case_id=?", (const char*[]){ j->case_id }, 1) : 0;
    cJSON_AddNumberToObject(r, "evidence", evN);
    cJSON_AddNumberToObject(r, "documents", docN);
    cJSON_AddNumberToObject(r, "deadlines_pending", dlN);
    cJSON_AddNumberToObject(r, "persons", perN);
    cJSON_AddNumberToObject(r, "memory_items", memN);
    cJSON_AddNumberToObject(r, "memory_conflicts", confN);
    if (OmniTableExists("memory_items")) {
        cJSON* ma = cJSON_CreateObject();
        cJSON_AddStringToObject(ma, "case_id", j->case_id);
        cJSON_AddStringToObject(ma, "q", j->goal[0] ? j->goal : "缺什么 风险 证据 时间线");
        cJSON_AddNumberToObject(ma, "limit", 5);
        {
            char* mj = XzDataAction("memory.search", ma);
            if (mj) {
                cJSON* mr = cJSON_Parse(mj);
                if (mr) {
                    cJSON* h = cJSON_GetObjectItemCaseSensitive(mr, "hits");
                    hits = h ? cJSON_Duplicate(h, 1) : cJSON_CreateArray();
                    cJSON_Delete(mr);
                }
                free(mj);
            }
        }
        cJSON_Delete(ma);
    }
    if (!hits) hits = cJSON_CreateArray();
    cJSON_AddItemToObject(r, "memory_hits", hits);
    {
        cJSON* mc = OmniTableExists("memory_conflicts") ? XuQ("SELECT id,key,field,value_a,value_b,item_a,item_b FROM memory_conflicts WHERE case_id=? AND status='open' LIMIT 5", j->case_id, NULL, NULL, 0) : cJSON_CreateArray();
        cJSON_AddItemToObject(r, "conflicts", mc);
    }
    j->result = r;
    j->ok = 1;
    _snprintf(j->text, sizeof(j->text), "案件事实：证据 %d｜文书 %d｜未结期限 %d｜人员 %d；记忆 %d 条，命中 %d 条，待核实冲突 %d 项",
              evN, docN, dlN, perN, memN, cJSON_GetArraySize(hits), confN);
}

/* 分析专家：健康度（不落快照，避免并行写） */
static void OmniExpertHealth(OmniExpertJob* j) {
    cJSON* r = cJSON_CreateObject();
    cJSON* hj = NULL;
    cJSON* items = cJSON_CreateArray();
    char* hjs = XzHealthComputeJson(j->case_id, j->actor, 0);
    if (hjs) {
        hj = cJSON_Parse(hjs);
        free(hjs);
    }
    if (hj && cJSON_IsObject(hj)) {
        cJSON* issues = cJSON_GetObjectItemCaseSensitive(hj, "issues");
        cJSON* it;
        cJSON_AddNumberToObject(r, "score", XuJNum(hj, "score", 0));
        cJSON_AddStringToObject(r, "grade", XuJStr(hj, "grade"));
        cJSON_AddStringToObject(r, "grade_label", XuJStr(hj, "grade_label"));
        cJSON_ArrayForEach(it, issues) {
            cJSON* o = cJSON_CreateObject();
            char ref[200], ttl[260];
            if (strcmp(XuJStr(it, "status"), "open")) continue;
            _snprintf(ref, sizeof(ref), "issue:%s", XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0;
            _snprintf(ttl, sizeof(ttl), "%s", XuJStr(it, "title")); ttl[sizeof(ttl) - 1] = 0;
            cJSON_AddStringToObject(o, "id", ref);
            cJSON_AddStringToObject(o, "title", ttl);
            cJSON_AddStringToObject(o, "detail", XuJStr(it, "detail"));
            cJSON_AddStringToObject(o, "suggestion", XuJStr(it, "suggestion"));
            cJSON_AddStringToObject(o, "severity", XuJStr(it, "severity"));
            cJSON_AddStringToObject(o, "kind", "health_gap");
            cJSON_AddStringToObject(o, "source", "health");
            cJSON_AddNumberToObject(o, "confidence", 0.88);
            cJSON_AddStringToObject(o, "ref", ref);
            {
                cJSON* ra = cJSON_CreateArray(); cJSON_AddItemToArray(ra, cJSON_CreateString(ref));
                cJSON_AddItemToObject(o, "refs", ra);
            }
            cJSON_AddItemToArray(items, o);
        }
        cJSON_AddItemToObject(r, "issues", items);
        j->ok = 1;
        _snprintf(j->text, sizeof(j->text), "健康度 %.1f 分（%s 级），未解决缺口 %d 项", XuJNum(hj, "score", 0), XuJStr(hj, "grade"), cJSON_GetArraySize(items));
        cJSON_Delete(hj);
    } else {
        cJSON_AddItemToObject(r, "issues", items);
        j->ok = 0;
        _snprintf(j->text, sizeof(j->text), "健康度计算失败");
    }
    j->result = r;
}

typedef DWORD (WINAPI *OmniThreadFn)(LPVOID);
static DWORD WINAPI OmniExpertThreadProc(LPVOID pv) {
    OmniExpertJob* j = (OmniExpertJob*)pv;
    long long t0;
    if (!j) return 0;
    t0 = OmniNowMs();
    if (!strcmp(j->key, "security")) OmniExpertSecurity(j);
    else if (!strcmp(j->key, "host") || !strcmp(j->key, "surveil")) OmniExpertPerception(j);
    else if (!strcmp(j->key, "memory") || !strcmp(j->key, "case")) OmniExpertRetrieval(j);
    else if (!strcmp(j->key, "health")) OmniExpertHealth(j);
    else { j->result = cJSON_CreateObject(); j->ok = 0; OmniCopy(j->text, sizeof(j->text), "未知专家"); }
    j->ms = OmniNowMs() - t0;
    return 0;
}

static int OmniSevRank(const char* s) {
    if (!s) return 3;
    if (!strcmp(s, "critical")) return 0;
    if (!strcmp(s, "high")) return 1;
    if (!strcmp(s, "medium")) return 2;
    return 3;
}
static const char* OmniSevName(int r) { return r == 0 ? "critical" : (r == 1 ? "high" : (r == 2 ? "medium" : "low")); }
static int OmniSevMax(const char* a, const char* b) {
    int ra = OmniSevRank(a), rb = OmniSevRank(b);
    return ra < rb ? ra : rb;
}

static void OmniNormFinding(cJSON* src, const char* source, const char* kind, const char* refPrefix, cJSON* out) {
    cJSON* o = cJSON_CreateObject();
    const char* title = XuJStr(src, "title");
    const char* detail = XuJStr(src, "detail");
    const char* sug = XuJStr(src, "suggestion");
    const char* sev = XuJStr(src, "severity");
    const char* ref = XuJStr(src, "ref");
    char refb[200] = "";
    if (!title[0]) title = XuJStr(src, "headline");
    if (!title[0]) title = XuJStr(src, "action");
    if (!title[0]) title = XuJStr(src, "text");
    if (!detail[0]) detail = XuJStr(src, "reason");
    if (!detail[0]) detail = XuJStr(src, "summary");
    if (!sev[0] && cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(src, "score"))) {
        double sc = XuJNum(src, "score", 50);
        sev = sc >= 85 ? "high" : (sc >= 60 ? "medium" : "low");
    }
    if (!sev[0]) sev = "medium";
    if (!ref[0] && refPrefix && refPrefix[0]) {
        const char* id = XuJStr(src, "id");
        if (!id[0]) id = XuJStr(src, "item_id");
        if (id[0]) { _snprintf(refb, sizeof(refb), "%s:%s", refPrefix, id); ref = refb; }
    }
    cJSON_AddStringToObject(o, "id", ref[0] ? ref : "finding");
    cJSON_AddStringToObject(o, "title", title);
    cJSON_AddStringToObject(o, "detail", detail);
    cJSON_AddStringToObject(o, "suggestion", sug);
    cJSON_AddStringToObject(o, "severity", sev);
    cJSON_AddStringToObject(o, "source", source ? source : "");
    cJSON_AddStringToObject(o, "kind", kind ? kind : "finding");
    cJSON_AddNumberToObject(o, "confidence", XuJNum(src, "confidence", 0.75));
    cJSON_AddStringToObject(o, "ref", ref);
    {
        cJSON* ra = cJSON_CreateArray();
        cJSON* sr = cJSON_GetObjectItemCaseSensitive(src, "refs");
        if (sr && cJSON_IsArray(sr)) {
            cJSON* it;
            cJSON_ArrayForEach(it, sr) if (cJSON_IsString(it) && it->valuestring && it->valuestring[0]) cJSON_AddItemToArray(ra, cJSON_CreateString(it->valuestring));
        } else if (cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(src, "evidence_refs"))) {
            cJSON* it;
            cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(src, "evidence_refs")) if (cJSON_IsString(it) && it->valuestring && it->valuestring[0]) cJSON_AddItemToArray(ra, cJSON_CreateString(it->valuestring));
        }
        if (ref[0] && cJSON_GetArraySize(ra) == 0) cJSON_AddItemToArray(ra, cJSON_CreateString(ref));
        cJSON_AddItemToObject(o, "refs", ra);
    }
    cJSON_AddItemToArray(out, o);
}

/* 归一化并去重合并发现项 */
static void OmniMergeFinding(cJSON* all, cJSON* item, cJSON* conflictsOut) {
    cJSON* it;
    const char* title = XuJStr(item, "title");
    cJSON_ArrayForEach(it, all) {
        const char* t2 = XuJStr(it, "title");
        if (title[0] && t2[0] && (!strcmp(title, t2) || (strlen(title) >= 8 && strstr(t2, title)) || (strlen(t2) >= 8 && strstr(title, t2)))) {
            /* 合并：保留较高严重度与置信度，合并 refs 与来源 */
            char sevBuf[24];
            int r1 = OmniSevRank(XuJStr(it, "severity")), r2 = OmniSevRank(XuJStr(item, "severity"));
            OmniCopy(sevBuf, sizeof(sevBuf), OmniSevName(r1 < r2 ? r1 : r2));
            cJSON_ReplaceItemInObjectCaseSensitive(it, "severity", cJSON_CreateString(sevBuf));
            if (XuJNum(item, "confidence", 0) > XuJNum(it, "confidence", 0))
                cJSON_ReplaceItemInObjectCaseSensitive(it, "confidence", cJSON_CreateNumber(XuJNum(item, "confidence", 0)));
            {
                cJSON* ra = cJSON_GetObjectItemCaseSensitive(it, "refs");
                cJSON* rb = cJSON_GetObjectItemCaseSensitive(item, "refs");
                cJSON* rr;
                if (ra && cJSON_IsArray(ra) && rb && cJSON_IsArray(rb)) {
                    cJSON_ArrayForEach(rr, rb) if (cJSON_IsString(rr) && rr->valuestring && rr->valuestring[0]) {
                        int has = 0;
                        cJSON* x;
                        cJSON_ArrayForEach(x, ra) if (cJSON_IsString(x) && !strcmp(x->valuestring, rr->valuestring)) { has = 1; break; }
                        if (!has) cJSON_AddItemToArray(ra, cJSON_CreateString(rr->valuestring));
                    }
                }
            }
            if (conflictsOut && r1 != r2) {
                cJSON* c = cJSON_CreateObject();
                char d[400];
                _snprintf(d, sizeof(d), "同名发现「%s」严重度冲突（%s vs %s），裁决采用更高等级 %s", title,
                          XuJStr(it, "severity"), XuJStr(item, "severity"), OmniSevName(r1 < r2 ? r1 : r2));
                d[sizeof(d) - 1] = 0;
                cJSON_AddStringToObject(c, "type", "severity_merged");
                cJSON_AddStringToObject(c, "detail", d);
                cJSON_AddItemToArray(conflictsOut, c);
            }
            return;
        }
    }
    cJSON_AddItemToArray(all, cJSON_Duplicate(item, 1));
}

static int OmniFindingCmp(const void* a, const void* b) {
    const cJSON* x = *(const cJSON* const*)a;
    const cJSON* y = *(const cJSON* const*)b;
    int rx = OmniSevRank(XuJStr((cJSON*)x, "severity")), ry = OmniSevRank(XuJStr((cJSON*)y, "severity"));
    if (rx != ry) return rx - ry;
    {
        double cx = XuJNum((cJSON*)x, "confidence", 0), cy = XuJNum((cJSON*)y, "confidence", 0);
        if (cy > cx) return 1;
        if (cy < cx) return -1;
    }
    return 0;
}

static void OmniSortFindings(cJSON* arr) {
    int n = cJSON_GetArraySize(arr), i;
    cJSON** list;
    if (n <= 1) return;
    list = (cJSON**)malloc(sizeof(cJSON*) * (size_t)n);
    if (!list) return;
    for (i = 0; i < n; i++) list[i] = cJSON_GetArrayItem(arr, i);
    qsort(list, (size_t)n, sizeof(cJSON*), OmniFindingCmp);
    while (cJSON_GetArraySize(arr) > 0) cJSON_DetachItemFromArray(arr, 0);
    for (i = 0; i < n; i++) cJSON_AddItemToArray(arr, list[i]);
    free(list);
}

static int OmniRefIsValid(const char* ref) {
    char kind[32] = "", id[160] = "";
    const char* colon;
    if (!ref || !ref[0]) return 0;
    colon = strchr(ref, ':');
    if (!colon) return 0;
    {
        size_t kl = (size_t)(colon - ref);
        if (kl >= sizeof(kind)) kl = sizeof(kind) - 1;
        memcpy(kind, ref, kl); kind[kl] = 0;
        OmniCopy(id, sizeof(id), colon + 1);
    }
    if (!strcmp(kind, "case")) return DbInt("SELECT COUNT(*) FROM cases WHERE id=?", (const char*[]){ id }, 1) > 0;
    if (!strcmp(kind, "ev")) return DbInt("SELECT COUNT(*) FROM evidence WHERE id=?", (const char*[]){ id }, 1) > 0;
    if (!strcmp(kind, "doc")) return DbInt("SELECT COUNT(*) FROM documents WHERE id=?", (const char*[]){ id }, 1) > 0;
    if (!strcmp(kind, "dl")) return DbInt("SELECT COUNT(*) FROM deadlines WHERE id=?", (const char*[]){ id }, 1) > 0;
    if (!strcmp(kind, "issue")) return OmniTableExists("health_issues") && DbInt("SELECT COUNT(*) FROM health_issues WHERE id=?", (const char*[]){ id }, 1) > 0;
    if (!strcmp(kind, "mem")) return OmniTableExists("memory_items") && DbInt("SELECT COUNT(*) FROM memory_items WHERE id=?", (const char*[]){ id }, 1) > 0;
    if (!strcmp(kind, "swarm")) return OmniTableExists("swarm_runs") && DbInt("SELECT COUNT(*) FROM swarm_runs WHERE id=?", (const char*[]){ id }, 1) > 0;
    if (!strcmp(kind, "surveil")) return OmniTableExists("surveil_analyses") && DbInt("SELECT COUNT(*) FROM surveil_analyses WHERE id=?", (const char*[]){ id }, 1) > 0;
    if (!strcmp(kind, "todo")) return DbInt("SELECT COUNT(*) FROM agent_todos WHERE id=?", (const char*[]){ id }, 1) > 0;
    if (!strcmp(kind, "photo3d")) return OmniTableExists("photo3d_jobs") && DbInt("SELECT COUNT(*) FROM photo3d_jobs WHERE id=?", (const char*[]){ id }, 1) > 0;
    if (!strcmp(kind, "event")) return 1;
    if (!strcmp(kind, "utt") || !strcmp(kind, "report") || !strcmp(kind, "person") || !strcmp(kind, "prop")) return 1;
    return 0;
}

static void OmniSaveRunRow(const char* id, const char* kind, const char* case_id, const char* actor, const char* role,
                           const char* session_id, const char* source, const char* utterance, const char* intent,
                           const char* status, const char* risk, int requires_confirm, cJSON* plan, cJSON* steps,
                           cJSON* result, const char* answer, const char* reply, cJSON* confidence, cJSON* citations,
                           cJSON* refs, cJSON* undo, const char* error, long long elapsed_ms, const char* prev_run_id,
                           cJSON* meta, const char* fp, int is_insert) {
    char at[32], elb[32];
    char *pjs = NULL, *sjs = NULL, *rjs = NULL, *cjs = NULL, *ctjs = NULL, *rfjs = NULL, *ujs = NULL, *mjs = NULL;
    NowStr(at, sizeof(at));
    _snprintf(elb, sizeof(elb), "%lld", elapsed_ms);
    pjs = plan ? cJSON_PrintUnformatted(plan) : _strdup("[]");
    sjs = steps ? cJSON_PrintUnformatted(steps) : _strdup("[]");
    rjs = result ? cJSON_PrintUnformatted(result) : _strdup("{}");
    cjs = confidence ? cJSON_PrintUnformatted(confidence) : _strdup("{}");
    ctjs = citations ? cJSON_PrintUnformatted(citations) : _strdup("[]");
    rfjs = refs ? cJSON_PrintUnformatted(refs) : _strdup("[]");
    ujs = undo ? cJSON_PrintUnformatted(undo) : _strdup("{}");
    mjs = meta ? cJSON_PrintUnformatted(meta) : _strdup("{}");
    if (is_insert) {
        const char* ps[26];
        ps[0] = id; ps[1] = at; ps[2] = at; ps[3] = (status && (!strcmp(status, "done") || !strcmp(status, "failed") || !strcmp(status, "denied") || !strcmp(status, "cancelled"))) ? "" : "";
        ps[4] = actor ? actor : ""; ps[5] = role ? role : ""; ps[6] = session_id ? session_id : "";
        ps[7] = case_id ? case_id : ""; ps[8] = kind ? kind : "route"; ps[9] = source ? source : "text";
        ps[10] = utterance ? utterance : ""; ps[11] = intent ? intent : ""; ps[12] = status ? status : "planned";
        ps[13] = risk ? risk : "read"; ps[14] = requires_confirm ? "1" : "0"; ps[15] = pjs ? pjs : "[]";
        ps[16] = sjs ? sjs : "[]"; ps[17] = rjs ? rjs : "{}"; ps[18] = answer ? answer : ""; ps[19] = reply ? reply : "";
        ps[20] = cjs ? cjs : "{}"; ps[21] = ctjs ? ctjs : "[]"; ps[22] = rfjs ? rfjs : "[]";
        ps[23] = ujs ? ujs : "{}"; ps[24] = error ? error : ""; (void)ps[25];
        (void)elb;
        /* 分两步插入：先基础字段，再由 update 补齐 JSON 字段（避免参数超长？SQLite 支持 25 参） */
        DbRun("INSERT INTO omni_runs(id,at,started_at,finished_at,actor,role,session_id,case_id,kind,source,utterance,intent,"
              "status,risk,requires_confirm,plan_json,steps_json,result_json,answer,reply,confidence_json,citations_json,"
              "refs_json,undo_json,error,elapsed_ms,fingerprint,prev_run_id,meta_json) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
              (const char*[]){ id, at, at, "", actor ? actor : "", role ? role : "", session_id ? session_id : "",
                               case_id ? case_id : "", kind ? kind : "route", source ? source : "text",
                               utterance ? utterance : "", intent ? intent : "", status ? status : "planned",
                               risk ? risk : "read", requires_confirm ? "1" : "0", pjs ? pjs : "[]", sjs ? sjs : "[]",
                               rjs ? rjs : "{}", answer ? answer : "", reply ? reply : "", cjs ? cjs : "{}",
                               ctjs ? ctjs : "[]", rfjs ? rfjs : "[]", ujs ? ujs : "{}", error ? error : "", elb,
                               fp ? fp : "", prev_run_id ? prev_run_id : "", mjs ? mjs : "{}" }, 29);
    } else {
        DbRun("UPDATE omni_runs SET finished_at=?, status=?, requires_confirm=?, plan_json=?, steps_json=?, result_json=?, "
              "answer=?, reply=?, confidence_json=?, citations_json=?, refs_json=?, undo_json=?, error=?, elapsed_ms=?, "
              "meta_json=? WHERE id=?",
              (const char*[]){ (!strcmp(status ? status : "", "done") || !strcmp(status ? status : "", "failed") ||
                                !strcmp(status ? status : "", "denied") || !strcmp(status ? status : "", "cancelled") ||
                                !strcmp(status ? status : "", "awaiting_confirm")) ? at : "",
                               status ? status : "planned", requires_confirm ? "1" : "0", pjs ? pjs : "[]", sjs ? sjs : "[]",
                               rjs ? rjs : "{}", answer ? answer : "", reply ? reply : "", cjs ? cjs : "{}",
                               ctjs ? ctjs : "[]", rfjs ? rfjs : "[]", ujs ? ujs : "{}", error ? error : "", elb,
                               mjs ? mjs : "{}", id }, 16);
    }
    free(pjs); free(sjs); free(rjs); free(cjs); free(ctjs); free(rfjs); free(ujs); free(mjs);
}

static void OmniSaveTaskRow(const char* id, const char* run_id, int seq, const char* role, const char* expert,
                            const char* title, const char* action, cJSON* args, const char* depends_on,
                            const char* status, const char* risk, int requires_confirm, cJSON* result,
                            const char* result_text, const char* error, int retry_count, cJSON* undo,
                            const char* started_at, const char* finished_at, long long elapsed_ms, int verified,
                            cJSON* meta, int is_insert) {
    char *ajs = args ? cJSON_PrintUnformatted(args) : _strdup("{}");
    char *rjs = result ? cJSON_PrintUnformatted(result) : _strdup("{}");
    char *ujs = undo ? cJSON_PrintUnformatted(undo) : _strdup("{}");
    char *mjs = meta ? cJSON_PrintUnformatted(meta) : _strdup("{}");
    char seqb[16], elb[32], rcb[16], qcb[8], vf[8];
    _snprintf(seqb, sizeof(seqb), "%d", seq);
    _snprintf(elb, sizeof(elb), "%lld", elapsed_ms);
    _snprintf(rcb, sizeof(rcb), "%d", retry_count);
    _snprintf(qcb, sizeof(qcb), "%d", requires_confirm ? 1 : 0);
    _snprintf(vf, sizeof(vf), "%d", verified ? 1 : 0);
    (void)is_insert;
    DbRun("INSERT OR REPLACE INTO omni_tasks(id,run_id,seq,role,expert,title,action,args_json,depends_on,status,risk,"
          "requires_confirm,result_json,result_text,error,retry_count,undo_json,started_at,finished_at,elapsed_ms,verified,meta_json) "
          "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
          (const char*[]){ id, run_id, seqb, role ? role : "", expert ? expert : "", title ? title : "",
                           action ? action : "", ajs ? ajs : "{}", depends_on ? depends_on : "", status ? status : "pending",
                           risk ? risk : "read", qcb, rjs ? rjs : "{}", result_text ? result_text : "", error ? error : "",
                           rcb, ujs ? ujs : "{}", started_at ? started_at : "", finished_at ? finished_at : "", elb, vf,
                           mjs ? mjs : "{}" }, 22);
    free(ajs); free(rjs); free(ujs); free(mjs);
}

/* 运行自主蜂群协同（同步；返回 cJSON，并写入 omni_runs/omni_tasks/omni_shared_memory） */
static cJSON* OmniSwarmRunInternal(const char* case_id_in, const char* actor_in, const char* role_in,
                                   const char* goal, const char* mode, const char* source) {
    cJSON* out = cJSON_CreateObject();
    cJSON* tasks = cJSON_CreateArray();
    cJSON* result = cJSON_CreateObject();
    cJSON* cites = cJSON_CreateArray();
    cJSON* refs = cJSON_CreateArray();
    cJSON* all = cJSON_CreateArray();
    cJSON* conflicts = cJSON_CreateArray();
    cJSON* proposed = cJSON_CreateArray();
    cJSON* conf = cJSON_CreateObject();
    char* cid = NULL;
    char* ctitle = NULL;
    char run_id[80], at[32], actor[64], role[16], fp[65];
    long long t0 = OmniNowMs(), totalMs;
    int i, nExperts = 4;
    OmniExpertJob jobs[4];
    HANDLE threads[4];
    OmniExpertJob extra[4];
    int ok = 1, partial = 0;
    size_t goalLen = goal ? strlen(goal) : 0;
    char goalBuf[520];
    NowStr(at, sizeof(at));
    cid = OmniResolveCaseInput(case_id_in, goal);
    if (!cid) {
        cJSON_AddBoolToObject(out, "ok", 0);
        cJSON_AddStringToObject(out, "message", "未找到案件");
        cJSON_Delete(tasks); cJSON_Delete(result); cJSON_Delete(cites); cJSON_Delete(refs); cJSON_Delete(all);
        cJSON_Delete(conflicts); cJSON_Delete(proposed); cJSON_Delete(conf);
        return out;
    }
    ctitle = OmniCaseTitle(cid);
    OmniCopy(actor, sizeof(actor), actor_in && actor_in[0] ? actor_in : "admin");
    OmniRoleNorm(role_in && role_in[0] ? role_in : actor, role);
    OmniClip(goalBuf, sizeof(goalBuf), goal ? goal : "", 420);
    (void)goalLen;
    NewId("orun", run_id, sizeof(run_id));
    {
        char fpIn[1024];
        _snprintf(fpIn, sizeof(fpIn), "swarm|%s|%s|%s", cid, goalBuf, at);
        fpIn[sizeof(fpIn) - 1] = 0;
        Sha256Hex(fpIn, fp);
    }
    if (OmniEstopActive()) {
        cJSON_AddBoolToObject(out, "ok", 0);
        cJSON_AddStringToObject(out, "message", "急停生效中：禁止调度专家，请先恢复（omni.resume / omni.estop.clear）");
        cJSON_AddStringToObject(out, "status", "blocked");
        cJSON_AddStringToObject(out, "code", "E_OMNI_ESTOP");
        cJSON_Delete(tasks); cJSON_Delete(result); cJSON_Delete(cites); cJSON_Delete(refs); cJSON_Delete(all);
        cJSON_Delete(conflicts); cJSON_Delete(proposed); cJSON_Delete(conf);
        free(cid); free(ctitle);
        return out;
    }

    /* 预注册运行记录（running），供前端查询/中止 */
    {
        cJSON* planTmp = cJSON_CreateObject();
        cJSON_AddStringToObject(planTmp, "title", "自主蜂群协同");
        cJSON_AddStringToObject(planTmp, "goal", goalBuf);
        cJSON_AddStringToObject(planTmp, "mode", mode ? mode : "standard");
        OmniSaveRunRow(run_id, "swarm", cid, actor, role, "", source ? source : "manual", goalBuf, "swarm.cooperate",
                       "running", "compute", 0, planTmp, tasks, result, "", "自主蜂群专家调度中…", conf, cites, refs,
                       NULL, "", OmniNowMs() - t0, "", NULL, fp, 1);
        cJSON_Delete(planTmp);
    }

    /* 并行阶段：安全 / 感知(宿主+监控) / 检索(记忆+案件) / 分析(健康度) */
    memset(jobs, 0, sizeof(jobs));
    memset(threads, 0, sizeof(threads));
    {
        static const char* keys[4] = { "security", "surveil", "memory", "health" };
        static const char* names[4] = { "安全校验专家", "感知专家（宿主/监控）", "检索专家（记忆/案件）", "分析专家（健康度）" };
        static const char* roles[4] = { "安全", "感知", "检索", "分析" };
        for (i = 0; i < nExperts; i++) {
            OmniCopy(jobs[i].case_id, sizeof(jobs[i].case_id), cid);
            OmniCopy(jobs[i].actor, sizeof(jobs[i].actor), actor);
            OmniCopy(jobs[i].role, sizeof(jobs[i].role), role);
            OmniCopy(jobs[i].goal, sizeof(jobs[i].goal), goalBuf);
            OmniCopy(jobs[i].key, sizeof(jobs[i].key), keys[i]);
            OmniCopy(jobs[i].name, sizeof(jobs[i].name), names[i]);
            OmniCopy(jobs[i].role_label, sizeof(jobs[i].role_label), roles[i]);
        }
        for (i = 0; i < nExperts; i++) {
            threads[i] = CreateThread(NULL, 0, OmniExpertThreadProc, &jobs[i], 0, NULL);
            if (!threads[i]) OmniExpertThreadProc(&jobs[i]);
        }
        for (i = 0; i < nExperts; i++) {
            if (threads[i]) { WaitForSingleObject(threads[i], 30000); CloseHandle(threads[i]); }
        }
    }
    /* 写入并行专家任务 */
    for (i = 0; i < nExperts; i++) {
        cJSON* t = cJSON_CreateObject();
        char tid[80], st[24], sum[900];
        const char* expertKey = (i == 1) ? "host+surveil" : (i == 2 ? "memory+case" : (i == 3 ? "health" : "security"));
        _snprintf(tid, sizeof(tid), "%s_t%d", run_id, i + 1);
        OmniCopy(st, sizeof(st), jobs[i].unsupported ? "unsupported" : (jobs[i].ok ? "done" : "failed"));
        OmniCopy(sum, sizeof(sum), jobs[i].text);
        cJSON_AddStringToObject(t, "id", tid);
        cJSON_AddStringToObject(t, "run_id", run_id);
        cJSON_AddNumberToObject(t, "seq", i + 1);
        cJSON_AddStringToObject(t, "role", jobs[i].role_label);
        cJSON_AddStringToObject(t, "expert", expertKey);
        cJSON_AddStringToObject(t, "title", jobs[i].name);
        cJSON_AddStringToObject(t, "action", i == 1 ? "surveil.list,host.sense" : (i == 2 ? "memory.search,cases" : (i == 3 ? "case.health.compute(persist=0)" : "policy")));
        cJSON_AddStringToObject(t, "status", st);
        cJSON_AddStringToObject(t, "risk", "read");
        cJSON_AddStringToObject(t, "text", sum);
        cJSON_AddNumberToObject(t, "elapsed_ms", (double)jobs[i].ms);
        cJSON_AddItemToObject(t, "result", jobs[i].result ? cJSON_Duplicate(jobs[i].result, 1) : cJSON_CreateObject());
        cJSON_AddItemToArray(tasks, t);
        OmniSaveTaskRow(tid, run_id, i + 1, jobs[i].role_label, expertKey, jobs[i].name,
                        i == 1 ? "surveil.list+host.sense" : (i == 2 ? "memory.search+cases" : (i == 3 ? "case.health.compute" : "policy")),
                        NULL, "", st, "read", 0, jobs[i].result, sum, jobs[i].ok ? "" : "专家未通过", 0, NULL, at, at,
                        jobs[i].ms, jobs[i].ok ? 1 : 0, NULL, 1);
        OmniExpertRecord(run_id, i == 0 ? "security" : (i == 1 ? "host" : (i == 2 ? "memory" : "health")), jobs[i].ok, jobs[i].ms);
        OmniExpertSaveMemory(run_id, i == 0 ? "security" : (i == 1 ? "perception" : (i == 2 ? "retrieval" : "analysis")), jobs[i].result);
        if (!jobs[i].ok && i == 0) { ok = 0; }
        if (!jobs[i].ok && i > 0) partial = 1;
        if (jobs[i].unsupported) partial = 1;
    }
    if (!ok) {
        /* 安全校验失败：直接收尾 */
        cJSON_AddBoolToObject(result, "ok", 0);
        cJSON_AddStringToObject(result, "message", "安全校验未通过，终止专家调度");
        cJSON_AddStringToObject(result, "error", "security_check_failed");
    } else {
        cJSON* healthRes = jobs[3].result;
        cJSON* percepRes = jobs[1].result;
        cJSON* retrRes = jobs[2].result;
        cJSON* items = cJSON_CreateArray();
        cJSON* expertTasks = cJSON_CreateArray();
        cJSON* contradictions = NULL;
        cJSON* latestSwarm = NULL;
        int evN = percepRes ? XuJInt(percepRes, "evidence_count", 0) : 0;

        /* 健康度缺口 */
        if (healthRes) {
            cJSON* hi = cJSON_GetObjectItemCaseSensitive(healthRes, "issues");
            cJSON* it;
            cJSON_ArrayForEach(it, hi) OmniMergeFinding(all, it, conflicts);
        }
        /* 感知缺口 */
        if (percepRes) {
            cJSON* pi = cJSON_GetObjectItemCaseSensitive(percepRes, "items");
            cJSON* it;
            cJSON_ArrayForEach(it, pi) {
                cJSON* nf = cJSON_CreateObject();
                OmniNormFinding(it, "perception", "gap", "surveil", nf);
                OmniMergeFinding(all, nf, conflicts);
                cJSON_Delete(nf);
            }
        }
        /* 记忆冲突 */
        if (retrRes) {
            cJSON* mc = cJSON_GetObjectItemCaseSensitive(retrRes, "conflicts");
            cJSON* it;
            cJSON_ArrayForEach(it, mc) {
                cJSON* o = cJSON_CreateObject();
                char ttl[320], det[500], ref[200];
                _snprintf(ttl, sizeof(ttl), "记忆记录不一致：%s.%s", XuJStr(it, "key"), XuJStr(it, "field"));
                ttl[sizeof(ttl) - 1] = 0;
                _snprintf(det, sizeof(det), "记录A：%s；记录B：%s", XuJStr(it, "value_a"), XuJStr(it, "value_b"));
                det[sizeof(det) - 1] = 0;
                _snprintf(ref, sizeof(ref), "mem:%s", XuJStr(it, "item_a")[0] ? XuJStr(it, "item_a") : XuJStr(it, "id"));
                ref[sizeof(ref) - 1] = 0;
                cJSON_AddStringToObject(o, "id", ref);
                cJSON_AddStringToObject(o, "title", ttl);
                cJSON_AddStringToObject(o, "detail", det);
                cJSON_AddStringToObject(o, "suggestion", "核对原始材料并确认事实版本，必要时更新记忆/制作情况说明");
                cJSON_AddStringToObject(o, "severity", "medium");
                cJSON_AddStringToObject(o, "kind", "memory_conflict");
                cJSON_AddStringToObject(o, "source", "memory");
                cJSON_AddNumberToObject(o, "confidence", 0.78);
                cJSON_AddStringToObject(o, "ref", ref);
                {
                    cJSON* ra = cJSON_CreateArray(); cJSON_AddItemToArray(ra, cJSON_CreateString(ref));
                    cJSON_AddItemToObject(o, "refs", ra);
                }
                OmniMergeFinding(all, o, conflicts);
                cJSON_Delete(o);
            }
            /* 记忆命中高相关内容（如包含“矛盾/缺口/风险”提示）加入 citations */
            {
                cJSON* hits = cJSON_GetObjectItemCaseSensitive(retrRes, "memory_hits");
                cJSON* it;
                cJSON_ArrayForEach(it, hits) {
                    char ref[200];
                    _snprintf(ref, sizeof(ref), "mem:%s", XuJStr(it, "item_id")); ref[sizeof(ref) - 1] = 0;
                    OmniAddCite(cites, ref, "memory", XuJStr(it, "item_id"), XuJStr(it, "title"), XuJStr(it, "snippet"));
                    OmniAddRef(refs, ref, "memory", XuJStr(it, "item_id"), XuJStr(it, "title"));
                }
            }
        }
        /* 矛盾研判（接力） */
        contradictions = OmniAnalyzeContradictions(cid, actor);
        {
            cJSON* ci = contradictions ? cJSON_GetObjectItemCaseSensitive(contradictions, "items") : NULL;
            cJSON* it;
            cJSON_ArrayForEach(it, ci) OmniMergeFinding(all, it, conflicts);
            {
                cJSON* ct = cJSON_GetObjectItemCaseSensitive(contradictions, "citations");
                cJSON* x;
                cJSON_ArrayForEach(x, ct) {
                    const char* r = XuJStr(x, "ref");
                    OmniAddCite(cites, r, XuJStr(x, "kind"), XuJStr(x, "id"), XuJStr(x, "label"), XuJStr(x, "detail"));
                    OmniAddRef(refs, r, XuJStr(x, "kind"), XuJStr(x, "id"), XuJStr(x, "label"));
                }
            }
        }
        /* 已有蜂群研判结果（若存在） */
        if (OmniTableExists("swarm_runs")) {
            cJSON* sr = XuQ1("SELECT id,COALESCE(status,'') AS status,COALESCE(summary_json,'{}') AS summary_json FROM swarm_runs WHERE case_id=? ORDER BY created_at DESC, rowid DESC LIMIT 1", cid, NULL, NULL);
            if (sr) {
                char ref[200];
                cJSON* sj = cJSON_Parse(XuJStr(sr, "summary_json"));
                cJSON* fs = OmniTableExists("swarm_findings") ? XuQ("SELECT id,source_expert,category,severity,title,detail,COALESCE(suggestion,'') AS suggestion,confidence,COALESCE(evidence_refs_json,'[]') AS evidence_refs_json FROM swarm_findings WHERE case_id=? ORDER BY CASE severity WHEN 'critical' THEN 0 WHEN 'high' THEN 1 WHEN 'medium' THEN 2 ELSE 3 END LIMIT 8", cid, NULL, NULL, 0) : NULL;
                cJSON* it;
                _snprintf(ref, sizeof(ref), "swarm:%s", XuJStr(sr, "id")); ref[sizeof(ref) - 1] = 0;
                OmniAddCite(cites, ref, "swarm", XuJStr(sr, "id"), "蜂群研判", sj ? XuJStr(sj, "headline") : "");
                OmniAddRef(refs, ref, "swarm", XuJStr(sr, "id"), "蜂群研判");
                cJSON_ArrayForEach(it, fs) {
                    cJSON* nf = cJSON_CreateObject();
                    OmniNormFinding(it, "swarm", "swarm_finding", "swarm", nf);
                    OmniMergeFinding(all, nf, conflicts);
                    cJSON_Delete(nf);
                }
                if (fs) cJSON_Delete(fs);
                if (sj) cJSON_Delete(sj);
                cJSON_Delete(sr);
            }
        }
        /* 沙盘推演（接力） */
        {
            cJSON* sa = cJSON_CreateObject();
            cJSON_AddStringToObject(sa, "case_id", cid);
            {
                char* sjs = XzDataAction("case.sandbox.suggest", sa);
                cJSON* sbj = sjs ? cJSON_Parse(sjs) : NULL;
                if (sbj) {
                    cJSON* ex = cJSON_CreateObject();
                    cJSON* hyps = cJSON_GetObjectItemCaseSensitive(sbj, "hypotheses");
                    if (!hyps) hyps = cJSON_GetObjectItemCaseSensitive(sbj, "suggestions");
                    if (!hyps) hyps = cJSON_GetObjectItemCaseSensitive(sbj, "items");
                    if (hyps) cJSON_AddItemToObject(ex, "suggestions", cJSON_Duplicate(hyps, 1));
                    else cJSON_AddItemToObject(ex, "suggestions", cJSON_CreateArray());
                    cJSON_AddStringToObject(ex, "note", "案件沙盘假设推演（用于补查方向，不构成结论）");
                    OmniExpertSaveMemory(run_id, "reasoning", ex);
                    cJSON_AddItemToObject(result, "sandbox", cJSON_Duplicate(sbj, 1));
                    cJSON_Delete(ex);
                    cJSON_Delete(sbj);
                }
                if (sjs) free(sjs);
            }
            cJSON_Delete(sa);
        }
        /* 验证专家：引用存在性 + 冲突裁决 */
        {
            int nAll = cJSON_GetArraySize(all), ni, validRefs = 0, invalidRefs = 0, merged = 0;
            cJSON* sorted = cJSON_CreateArray();
            cJSON* it;
            int seenDup = 0;
            cJSON_ArrayForEach(it, all) {
                cJSON* ra = cJSON_GetObjectItemCaseSensitive(it, "refs");
                cJSON* r;
                if (ra && cJSON_IsArray(ra)) cJSON_ArrayForEach(r, ra) if (cJSON_IsString(r) && r->valuestring && r->valuestring[0]) {
                    if (OmniRefIsValid(r->valuestring)) { validRefs++; OmniAddRef(refs, r->valuestring, "", "", ""); OmniAddCite(cites, r->valuestring, "", "", "", ""); }
                    else invalidRefs++;
                }
                cJSON_AddItemToArray(sorted, cJSON_Duplicate(it, 1));
            }
            OmniSortFindings(sorted);
            cJSON_AddNumberToObject(conf, "ref_checked", validRefs);
            cJSON_AddNumberToObject(conf, "ref_invalid", invalidRefs);
            cJSON_AddNumberToObject(conf, "items_total", nAll);
            (void)seenDup;
            {
                double score = 0.55;
                if (nAll > 0) score += 0.15;
                if (validRefs > 0) score += 0.12;
                if (evN > 0) score += 0.05;
                if (invalidRefs > 0) score -= 0.1;
                if (score > 0.93) score = 0.93;
                if (score < 0.3) score = 0.3;
                cJSON_AddNumberToObject(conf, "score", score);
                cJSON_AddStringToObject(conf, "level", score >= 0.8 ? "high" : (score >= 0.6 ? "medium" : "low"));
                cJSON_AddStringToObject(conf, "reason", "本地多专家协同（安全/感知/检索/分析/矛盾/沙盘）+ 引用存在性验证；未做语义推断");
                cJSON_AddStringToObject(conf, "method", "local-experts");
            }
            cJSON_AddNumberToObject(result, "items_total", nAll);
            cJSON_AddItemToObject(result, "findings", sorted);
            {
                cJSON* gapsOnly = cJSON_CreateArray();
                int k = 0;
                cJSON_ArrayForEach(it, sorted) {
                    if (k < 12) cJSON_AddItemToArray(gapsOnly, cJSON_Duplicate(it, 1));
                    k++;
                }
                cJSON_AddItemToObject(result, "gaps", gapsOnly);
            }
            /* 冲突裁决：健康度提示“尚无证据”但实际有证据时裁决解除 */
            {
                int healthNoEv = 0;
                cJSON_ArrayForEach(it, all) {
                    if (OmniContains(XuJStr(it, "title"), "尚无任何证据")) healthNoEv = 1;
                }
                if (healthNoEv && evN > 0) {
                    cJSON* c = cJSON_CreateObject();
                    char d[260];
                    _snprintf(d, sizeof(d), "健康度缺口提示“尚无任何证据”，但感知专家查得证据 %d 件；依据实时表数据裁决以“已有证据”为准，建议重新体检刷新快照。", evN);
                    d[sizeof(d) - 1] = 0;
                    cJSON_AddStringToObject(c, "type", "evidence_presence");
                    cJSON_AddStringToObject(c, "detail", d);
                    cJSON_AddItemToArray(conflicts, c);
                    merged++;
                }
            }
            /* 执行专家：生成建议待办（不自动写入） */
            {
                int k = 0;
                cJSON_ArrayForEach(it, sorted) {
                    cJSON* o;
                    if (k >= 3) break;
                    o = cJSON_CreateObject();
                    {
                        char tt[320];
                        const char* sug = XuJStr(it, "suggestion");
                        _snprintf(tt, sizeof(tt), "%s", XuJStr(it, "title"));
                        tt[sizeof(tt) - 1] = 0;
                        cJSON_AddStringToObject(o, "title", tt);
                        cJSON_AddStringToObject(o, "detail", XuJStr(it, "detail"));
                        cJSON_AddStringToObject(o, "suggestion", sug[0] ? sug : "建议核对该项并落实整改");
                        cJSON_AddStringToObject(o, "severity", XuJStr(it, "severity"));
                        cJSON_AddStringToObject(o, "ref", XuJStr(it, "ref"));
                        cJSON_AddItemToObject(o, "refs", cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(it, "refs"), 1));
                        cJSON_AddNumberToObject(o, "priority", OmniSevRank(XuJStr(it, "severity")) + 1);
                        cJSON_AddBoolToObject(o, "requires_confirm", 1);
                        cJSON_AddStringToObject(o, "action", "agent.todos.save");
                    }
                    cJSON_AddItemToArray(proposed, o);
                    k++;
                }
            }
            cJSON_AddItemToObject(result, "contradictions", contradictions ? cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(contradictions, "items"), 1) : cJSON_CreateArray());
            cJSON_AddItemToObject(result, "citations", cJSON_Duplicate(cites, 1));
            cJSON_AddItemToObject(result, "refs", cJSON_Duplicate(refs, 1));
            cJSON_AddItemToObject(result, "confidence", cJSON_Duplicate(conf, 1));
            cJSON_AddItemToObject(result, "conflicts_resolved", cJSON_Duplicate(conflicts, 1));
            cJSON_AddItemToObject(result, "proposed_todos", cJSON_Duplicate(proposed, 1));
            cJSON_AddNumberToObject(result, "conflicts_count", cJSON_GetArraySize(conflicts));
            {
                char head[500], summary[1200];
                int nFind = cJSON_GetArraySize(sorted);
                int nHigh = 0;
                cJSON_ArrayForEach(it, sorted) if (OmniSevRank(XuJStr(it, "severity")) <= 1) nHigh++;
                _snprintf(head, sizeof(head), nFind > 0 ? "识别 %d 项缺口/发现（高/严重 %d 项）：%s" : "未发现明显缺口/风险（专家已检查健康度、矛盾、记忆、监控与证据）",
                          nFind, nHigh, nFind > 0 ? XuJStr(cJSON_GetArrayItem(sorted, 0), "title") : "");
                head[sizeof(head) - 1] = 0;
                _snprintf(summary, sizeof(summary), "%s。专家：安全/感知/检索/分析/矛盾/推演/验证；引用有效 %d 条，冲突裁决 %d 项。%s",
                          head, validRefs, cJSON_GetArraySize(conflicts),
                          partial ? "部分专家不可用或未完成（已如实标注）。" : "");
                summary[sizeof(summary) - 1] = 0;
                cJSON_AddStringToObject(result, "summary", summary);
                cJSON_AddStringToObject(result, "headline", head);
                cJSON_AddStringToObject(result, "reply", summary);
                cJSON_AddStringToObject(result, "message", summary);
            }
            cJSON_AddStringToObject(result, "status", partial ? "partial" : "done");
            cJSON_AddBoolToObject(result, "ai_used", 0);
            cJSON_AddBoolToObject(result, "degraded", 1);
            cJSON_AddStringToObject(result, "method", "local-experts");
            cJSON_AddStringToObject(result, "goal", goalBuf);
            cJSON_AddStringToObject(result, "case_title", ctitle);
            cJSON_AddItemToObject(result, "experts", cJSON_Duplicate(tasks, 1));
        }
        cJSON_AddStringToObject(result, "case_id", cid);
        cJSON_AddStringToObject(result, "run_id", run_id);
        cJSON_AddBoolToObject(result, "ok", 1);
        /* 追加接力专家任务行（矛盾/推演/验证/执行） */
        {
            static const char* keys2[4] = { "contradiction", "sandbox", "verifier", "executor" };
            static const char* names2[4] = { "矛盾研判专家", "假设推演专家", "引用验证专家", "执行建议专家" };
            static const char* roles2[4] = { "分析", "推演", "验证", "执行" };
            int k;
            (void)expertTasks;
            for (k = 0; k < 4; k++) {
                cJSON* t = cJSON_CreateObject();
                char tid[80];
                const char* txt = "";
                int ok2 = 1;
                _snprintf(tid, sizeof(tid), "%s_t%d", run_id, nExperts + k + 1);
                if (k == 0) txt = contradictions ? XuJStr(contradictions, "reply") : "";
                else if (k == 1) txt = "已调用案件沙盘推演，输出补查方向";
                else if (k == 2) txt = "完成引用存在性校验与冲突裁决";
                else txt = "已根据发现生成建议待办（待确认后写入）";
                cJSON_AddStringToObject(t, "id", tid);
                cJSON_AddStringToObject(t, "run_id", run_id);
                cJSON_AddNumberToObject(t, "seq", nExperts + k + 1);
                cJSON_AddStringToObject(t, "role", roles2[k]);
                cJSON_AddStringToObject(t, "expert", keys2[k]);
                cJSON_AddStringToObject(t, "title", names2[k]);
                cJSON_AddStringToObject(t, "action", k == 0 ? "omni.internal.contradiction" : (k == 1 ? "case.sandbox.suggest" : (k == 2 ? "verify_refs" : "propose_todos")));
                cJSON_AddStringToObject(t, "status", ok2 ? "done" : "failed");
                cJSON_AddStringToObject(t, "risk", "read");
                cJSON_AddStringToObject(t, "text", txt ? txt : "");
                cJSON_AddNumberToObject(t, "elapsed_ms", 0);
                cJSON_AddItemToArray(tasks, t);
                OmniSaveTaskRow(tid, run_id, nExperts + k + 1, roles2[k], keys2[k], names2[k],
                                k == 0 ? "omni.internal.contradiction" : (k == 1 ? "case.sandbox.suggest" : (k == 2 ? "verify_refs" : "propose_todos")),
                                NULL, "", "done", "read", 0, NULL, txt ? txt : "", "", 0, NULL, at, at, 0, 1, NULL, 1);
                OmniExpertRecord(run_id, keys2[k], 1, 0);
            }
            cJSON_ReplaceItemInObjectCaseSensitive(result, "experts", cJSON_Duplicate(tasks, 1));
        }
        cJSON_AddItemToObject(result, "tasks", cJSON_Duplicate(tasks, 1));
        /* 结论补充到 result 顶层便于前端/后续引用 */
        cJSON_AddStringToObject(result, "reply", XuJStr(result, "summary"));
        if (contradictions) cJSON_Delete(contradictions);
        cJSON_Delete(items);
        cJSON_Delete(expertTasks);
    }
    totalMs = OmniNowMs() - t0;
    /* 保存运行记录与对外响应 */
    {
        cJSON* plan = cJSON_CreateObject();
        cJSON_AddStringToObject(plan, "title", "自主蜂群协同");
        cJSON_AddStringToObject(plan, "goal", goalBuf);
        cJSON_AddStringToObject(plan, "mode", mode ? mode : "standard");
        OmniSaveRunRow(run_id, "swarm", cid, actor, role, "", source ? source : "manual", goalBuf, "swarm.cooperate",
                       ok ? (partial ? "done" : "done") : "failed", "compute", 0, plan, tasks, result,
                       XuJStr(result, "summary"), XuJStr(result, "reply"), conf, cites, refs, NULL,
                       ok ? "" : "安全校验未通过", totalMs, "", NULL, fp, 0);
        cJSON_Delete(plan);
    }
    if (!ok) {
        Audit(actor, "OMNI_SWARM_BLOCKED", "case", cid, "安全校验失败或急停");
    } else {
        Audit(actor, "OMNI_SWARM_RUN", "case", cid, run_id);
        XuCaseEvent(cid, actor, "OMNI_SWARM", "自主蜂群协同完成：多专家并发/接力 + 引用验证（见 omni_runs）");
    }
    cJSON_AddBoolToObject(out, "ok", ok ? 1 : 0);
    cJSON_AddStringToObject(out, "run_id", run_id);
    cJSON_AddStringToObject(out, "case_id", cid);
    cJSON_AddStringToObject(out, "case_title", ctitle);
    cJSON_AddStringToObject(out, "kind", "swarm");
    cJSON_AddStringToObject(out, "status", ok ? (partial ? "partial" : "done") : "failed");
    cJSON_AddStringToObject(out, "goal", goalBuf);
    cJSON_AddStringToObject(out, "summary", XuJStr(result, "summary"));
    cJSON_AddStringToObject(out, "headline", XuJStr(result, "headline"));
    cJSON_AddStringToObject(out, "reply", XuJStr(result, "reply"));
    cJSON_AddItemToObject(out, "findings", cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(result, "findings"), 1));
    cJSON_AddItemToObject(out, "gaps", cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(result, "gaps"), 1));
    cJSON_AddItemToObject(out, "contradictions", cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(result, "contradictions"), 1));
    cJSON_AddItemToObject(out, "proposed_todos", cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(result, "proposed_todos"), 1));
    cJSON_AddItemToObject(out, "conflicts_resolved", cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(result, "conflicts_resolved"), 1));
    cJSON_AddItemToObject(out, "experts", cJSON_Duplicate(tasks, 1));
    cJSON_AddItemToObject(out, "citations", cJSON_Duplicate(cites, 1));
    cJSON_AddItemToObject(out, "refs", cJSON_Duplicate(refs, 1));
    cJSON_AddItemToObject(out, "confidence", cJSON_Duplicate(conf, 1));
    cJSON_AddItemToObject(out, "result", cJSON_Duplicate(result, 1));
    cJSON_AddNumberToObject(out, "elapsed_ms", (double)totalMs);
    cJSON_AddBoolToObject(out, "ai_used", 0);
    cJSON_AddBoolToObject(out, "degraded", 1);
    cJSON_AddStringToObject(out, "method", "local-experts");
    cJSON_AddStringToObject(out, "created_at", at);
    for (i = 0; i < nExperts; i++) if (jobs[i].result) cJSON_Delete(jobs[i].result);
    cJSON_Delete(tasks); cJSON_Delete(result); cJSON_Delete(cites); cJSON_Delete(refs); cJSON_Delete(all);
    cJSON_Delete(conflicts); cJSON_Delete(proposed); cJSON_Delete(conf);
    free(cid); free(ctitle);
    return out;
}

/* ================================================================== */
/* 通用 JSON/步骤辅助                                                  */
/* ================================================================== */

static char* OmniB64Encode(const unsigned char* data, int len) {
    static const char* tab = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int olen = ((len + 2) / 3) * 4;
    char* out = (char*)malloc((size_t)olen + 1);
    int i, j = 0;
    if (!out) return NULL;
    for (i = 0; i < len; i += 3) {
        unsigned int a = data[i];
        unsigned int b = (i + 1 < len) ? data[i + 1] : 0;
        unsigned int c = (i + 2 < len) ? data[i + 2] : 0;
        unsigned int v = (a << 16) | (b << 8) | c;
        out[j++] = tab[(v >> 18) & 63];
        out[j++] = tab[(v >> 12) & 63];
        out[j++] = (i + 1 < len) ? tab[(v >> 6) & 63] : '=';
        out[j++] = (i + 2 < len) ? tab[v & 63] : '=';
    }
    out[j] = 0;
    return out;
}

static unsigned char* OmniReadFileAll(const char* path, int* outLen, int maxBytes) {
    wchar_t* wp;
    FILE* f;
    long sz;
    unsigned char* buf;
    size_t got;
    if (outLen) *outLen = 0;
    if (!path || !path[0]) return NULL;
    wp = (wchar_t*)U82W_Alloc(path);
    if (!wp) return NULL;
    f = _wfopen(wp, L"rb");
    free(wp);
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    sz = ftell(f);
    if (sz <= 0 || (maxBytes > 0 && sz > maxBytes)) { fclose(f); return NULL; }
    fseek(f, 0, SEEK_SET);
    buf = (unsigned char*)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (got == 0) { free(buf); return NULL; }
    buf[got] = 0;
    if (outLen) *outLen = (int)got;
    return buf;
}

static void OmniDbg(const char* fmt, ...) {
    static int on = -1;
    FILE* f;
    va_list ap;
    if (on < 0) on = getenv("XZ_OMNI_DBG") ? 1 : 0;
    if (!on) return;
    f = fopen("data/omni_dbg.log", "ab");
    if (!f) return;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc(10, f);
    fclose(f);
}

static int OmniRiskRank(const char* r) {
    if (!r) return 0;
    if (!strcmp(r, "danger")) return 3;
    if (!strcmp(r, "write")) return 2;
    if (!strcmp(r, "compute")) return 1;
    return 0;
}
static const char* OmniRiskName(int r) { return r >= 3 ? "danger" : (r == 2 ? "write" : (r == 1 ? "compute" : "read")); }

static cJSON* OmniNewStep(cJSON* steps, int* seq, const char* title, const char* role, const char* expert,
                          const char* action, cJSON* args, const char* risk, int reqConfirm, const char* dependsOn) {
    cJSON* s = cJSON_CreateObject();
    char id[24];
    (*seq)++;
    _snprintf(id, sizeof(id), "s%d", *seq);
    cJSON_AddStringToObject(s, "id", id);
    cJSON_AddNumberToObject(s, "seq", *seq);
    cJSON_AddStringToObject(s, "title", title ? title : "");
    cJSON_AddStringToObject(s, "role", role ? role : "分析");
    cJSON_AddStringToObject(s, "expert", expert ? expert : "omni");
    cJSON_AddStringToObject(s, "action", action ? action : "");
    cJSON_AddItemToObject(s, "args", args ? args : cJSON_CreateObject());
    cJSON_AddStringToObject(s, "risk", risk ? risk : "read");
    cJSON_AddBoolToObject(s, "requires_confirm", reqConfirm ? 1 : 0);
    {
        cJSON* dep = cJSON_CreateArray();
        if (dependsOn && dependsOn[0]) cJSON_AddItemToArray(dep, cJSON_CreateString(dependsOn));
        cJSON_AddItemToObject(s, "depends_on", dep);
    }
    cJSON_AddStringToObject(s, "status", "pending");
    cJSON_AddStringToObject(s, "result_text", "");
    cJSON_AddStringToObject(s, "error", "");
    cJSON_AddNumberToObject(s, "retry_count", 0);
    cJSON_AddBoolToObject(s, "verified", 0);
    cJSON_AddItemToObject(s, "citations", cJSON_CreateArray());
    cJSON_AddItemToObject(s, "refs", cJSON_CreateArray());
    cJSON_AddItemToObject(s, "ui", cJSON_CreateArray());
    cJSON_AddItemToObject(s, "undo", cJSON_CreateObject());
    cJSON_AddItemToObject(s, "result", cJSON_CreateObject());
    cJSON_AddItemToArray(steps, s);
    return s;
}

static cJSON* OmniStepsFind(cJSON* steps, const char* id) {
    cJSON* it;
    if (!steps || !id || !id[0]) return NULL;
    cJSON_ArrayForEach(it, steps) if (!strcmp(XuJStr(it, "id"), id)) return it;
    return NULL;
}

static void OmniStepSetResult(cJSON* step, cJSON* result) {
    cJSON* old;
    if (!step) return;
    old = cJSON_DetachItemFromObjectCaseSensitive(step, "result");
    if (old) cJSON_Delete(old);
    cJSON_AddItemToObject(step, "result", result ? result : cJSON_CreateObject());
}

static void OmniStepSetStatus(cJSON* step, const char* status, const char* text, const char* err) {
    if (!step) return;
    cJSON_ReplaceItemInObjectCaseSensitive(step, "status", cJSON_CreateString(status ? status : "pending"));
    if (text) cJSON_ReplaceItemInObjectCaseSensitive(step, "result_text", cJSON_CreateString(text));
    if (err) cJSON_ReplaceItemInObjectCaseSensitive(step, "error", cJSON_CreateString(err));
}

static void OmniAddStepUndo(cJSON* step, cJSON* undo) {
    if (!step) return;
    cJSON_ReplaceItemInObjectCaseSensitive(step, "undo", undo ? undo : cJSON_CreateObject());
}

/* 从任意 JSON 对象中深度查找 first string value for key */
static const char* OmniFindStrDeep(cJSON* o, const char* key, int depth) {
    cJSON* it;
    if (!o || !key || depth > 6) return NULL;
    if (cJSON_IsObject(o)) {
        cJSON* v = cJSON_GetObjectItemCaseSensitive(o, key);
        if (v && cJSON_IsString(v) && v->valuestring && v->valuestring[0]) return v->valuestring;
        for (it = o->child; it; it = it->next) {
            const char* r = OmniFindStrDeep(it, key, depth + 1);
            if (r) return r;
        }
    } else if (cJSON_IsArray(o)) {
        cJSON_ArrayForEach(it, o) {
            const char* r = OmniFindStrDeep(it, key, depth + 1);
            if (r) return r;
        }
    }
    return NULL;
}

static cJSON* OmniFindObjDeep(cJSON* o, const char* key, int depth) {
    cJSON* it;
    if (!o || !key || depth > 6) return NULL;
    if (cJSON_IsObject(o)) {
        cJSON* v = cJSON_GetObjectItemCaseSensitive(o, key);
        if (v) return v;
        for (it = o->child; it; it = it->next) {
            cJSON* r = OmniFindObjDeep(it, key, depth + 1);
            if (r) return r;
        }
    } else if (cJSON_IsArray(o)) {
        cJSON_ArrayForEach(it, o) {
            cJSON* r = OmniFindObjDeep(it, key, depth + 1);
            if (r) return r;
        }
    }
    return NULL;
}

/* 从步骤结果提取可执行条目（发现/矛盾/缺口/待办建议/记忆命中） */
static void OmniExtractItems(cJSON* res, cJSON* out, int depth) {
    static const char* keys[] = { "items", "findings", "contradictions", "issues", "gaps", "proposed_todos", "hits", "suggestions", "missing", "candidates", NULL };
    int i;
    if (!res || !out || depth > 3) return;
    if (cJSON_IsObject(res)) {
        for (i = 0; keys[i]; i++) {
            cJSON* arr = cJSON_GetObjectItemCaseSensitive(res, keys[i]);
            if (arr && cJSON_IsArray(arr)) {
                cJSON* it;
                cJSON_ArrayForEach(it, arr) {
                    cJSON* o;
                    char title[420] = "", detail[900] = "", sug[400] = "", ref[200] = "", refsBuf[200] = "";
                    if (!cJSON_IsObject(it)) continue;
                    OmniClip(title, sizeof(title), XuJStr(it, "title")[0] ? XuJStr(it, "title") : (XuJStr(it, "snippet")[0] ? XuJStr(it, "snippet") : XuJStr(it, "text")), 260);
                    if (!title[0]) continue;
                    OmniClip(detail, sizeof(detail), XuJStr(it, "detail")[0] ? XuJStr(it, "detail") : (XuJStr(it, "summary")[0] ? XuJStr(it, "summary") : XuJStr(it, "description")), 500);
                    OmniClip(sug, sizeof(sug), XuJStr(it, "suggestion"), 240);
                    OmniCopy(ref, sizeof(ref), XuJStr(it, "ref"));
                    if (!ref[0] && XuJStr(it, "item_id")[0]) { _snprintf(ref, sizeof(ref), "mem:%s", XuJStr(it, "item_id")); ref[sizeof(ref) - 1] = 0; }
                    if (!ref[0] && XuJStr(it, "id")[0]) { _snprintf(ref, sizeof(ref), "%s", XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0; }
                    OmniCopy(refsBuf, sizeof(refsBuf), ref);
                    o = cJSON_CreateObject();
                    cJSON_AddStringToObject(o, "title", title);
                    cJSON_AddStringToObject(o, "detail", detail);
                    cJSON_AddStringToObject(o, "suggestion", sug);
                    cJSON_AddStringToObject(o, "severity", XuJStr(it, "severity")[0] ? XuJStr(it, "severity") : "medium");
                    cJSON_AddStringToObject(o, "source", XuJStr(it, "source"));
                    cJSON_AddStringToObject(o, "kind", XuJStr(it, "kind"));
                    cJSON_AddStringToObject(o, "ref", ref);
                    cJSON_AddNumberToObject(o, "confidence", XuJNum(it, "confidence", 0.75));
                    {
                        cJSON* ra = cJSON_CreateArray();
                        cJSON* sr = cJSON_GetObjectItemCaseSensitive(it, "refs");
                        if (sr && cJSON_IsArray(sr)) {
                            cJSON* r;
                            cJSON_ArrayForEach(r, sr) if (cJSON_IsString(r) && r->valuestring && r->valuestring[0]) cJSON_AddItemToArray(ra, cJSON_CreateString(r->valuestring));
                        } else if (refsBuf[0]) cJSON_AddItemToArray(ra, cJSON_CreateString(refsBuf));
                        cJSON_AddItemToObject(o, "refs", ra);
                    }
                    cJSON_AddItemToArray(out, o);
                }
            }
        }
        {
            cJSON* nest = cJSON_GetObjectItemCaseSensitive(res, "result");
            if (nest && cJSON_IsObject(nest)) OmniExtractItems(nest, out, depth + 1);
        }
    }
}

static char* OmniStepResultText(const char* action, cJSON* res) {
    char buf[900];
    buf[0] = 0;
    if (!res) return _strdup("");
    if (!strcmp(action, "omni.internal.ask")) {
        const char* a = XuJStr(res, "answer");
        if (!a[0]) a = XuJStr(res, "reply");
        OmniClip(buf, sizeof(buf), a, 600);
    } else if (!strcmp(action, "omni.internal.brief")) {
        const char* m = XuJStr(res, "reply");
        if (!m[0]) m = XuJStr(res, "message");
        OmniClip(buf, sizeof(buf), m, 500);
    } else if (!strcmp(action, "omni.internal.contradiction")) {
        OmniClip(buf, sizeof(buf), XuJStr(res, "reply"), 500);
    } else if (!strcmp(action, "omni.internal.todo_batch")) {
        OmniClip(buf, sizeof(buf), XuJStr(res, "reply"), 500);
    } else if (!strcmp(action, "omni.internal.report_export")) {
        _snprintf(buf, sizeof(buf), "已导出报告：%s（%d 字）", XuJStr(res, "path"), XuJInt(res, "chars", 0));
    } else if (!strcmp(action, "omni.internal.swarm_run")) {
        const char* m = XuJStr(res, "summary");
        if (!m[0]) m = XuJStr(res, "reply");
        OmniClip(buf, sizeof(buf), m, 600);
    } else if (!strcmp(action, "omni.internal.photo3d_start")) {
        OmniClip(buf, sizeof(buf), XuJStr(res, "message"), 500);
    } else if (!strcmp(action, "omni.internal.photo3d_wait")) {
        _snprintf(buf, sizeof(buf), "%s", XuJStr(res, "message"));
        if (XuJStr(res, "world_id")[0]) {
            size_t l = strlen(buf);
            _snprintf(buf + l, sizeof(buf) - l, "（实景世界 %s）", XuJStr(res, "world_id"));
        }
    } else if (!strcmp(action, "omni.internal.surveil_recent")) {
        OmniClip(buf, sizeof(buf), XuJStr(res, "message"), 500);
    } else if (!strcmp(action, "omni.internal.open_result")) {
        _snprintf(buf, sizeof(buf), "已打开结果页面");
    } else if (!strcmp(action, "omni.internal.settings_save") || !strcmp(action, "omni.internal.pause") || !strcmp(action, "omni.internal.resume") || !strcmp(action, "omni.internal.estop")) {
        OmniClip(buf, sizeof(buf), XuJStr(res, "message"), 400);
    } else if (!strcmp(action, "omni.internal.undo")) {
        OmniClip(buf, sizeof(buf), XuJStr(res, "message"), 400);
    } else if (!strcmp(action, "case.health.compute")) {
        _snprintf(buf, sizeof(buf), "健康度 %.1f 分（%s 级 · %s），未解决缺口 %d 项",
                  XuJNum(res, "score", 0), XuJStr(res, "grade"), XuJStr(res, "grade_label"),
                  cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(res, "issues")));
        (void)0;
    } else if (!strcmp(action, "memory.search")) {
        cJSON* hits = cJSON_GetObjectItemCaseSensitive(res, "hits");
        _snprintf(buf, sizeof(buf), "记忆检索命中 %d 条", hits && cJSON_IsArray(hits) ? cJSON_GetArraySize(hits) : 0);
    } else if (!strcmp(action, "case.link.scan")) {
        _snprintf(buf, sizeof(buf), "跨案串并扫描完成：候选 %d 条", XuJInt(res, "candidates_count", 0));
    } else if (!strcmp(action, "case.sandbox.evaluate")) {
        _snprintf(buf, sizeof(buf), "假设推演完成：一致性 %.1f（%s）", XuJNum(res, "consistency", 0),
                  XuJStr(res, "verdict_label")[0] ? XuJStr(res, "verdict_label") : XuJStr(res, "verdict"));
    } else if (!strcmp(action, "case.brain.tick") || !strcmp(action, "case.brain.run")) {
        OmniClip(buf, sizeof(buf), XuJStr(res, "message")[0] ? XuJStr(res, "message") : XuJStr(res, "reply"), 400);
    } else if (OmniStarts(action, "host.")) {
        const char* msg = XuJStr(res, "message");
        const char* found = OmniFindStrDeep(res, "path", 5);
        if (!strcmp(action, "host.act") && found && found[0] && XuJBool(OmniFindObjDeep(res, "result", 2), "found", 0)) {
            _snprintf(buf, sizeof(buf), "已找到：%s", found);
        } else OmniClip(buf, sizeof(buf), msg, 400);
    } else if (!strcmp(action, "scene.photo3d.train") || !strcmp(action, "scene.photo3d.reconstruct")) {
        _snprintf(buf, sizeof(buf), "已发起重建任务 %s（%s）", XuJStr(res, "job_id"), XuJStr(res, "status"));
    } else {
        const char* m = XuJStr(res, "reply");
        if (!m[0]) m = XuJStr(res, "message");
        if (!m[0]) m = XuJStr(res, "summary");
        if (!m[0]) m = XuJStr(res, "answer");
        if (!m[0]) m = XuJStr(res, "headline");
        if (m && m[0]) OmniClip(buf, sizeof(buf), m, 320);
        else {
            char* js = cJSON_PrintUnformatted(res);
            if (js) { OmniClip(buf, sizeof(buf), js, 200); free(js); }
        }
    }
    return _strdup(buf);
}

/* 递归替换参数中的 "$<stepid>.<path>" / "$run.id" / "$case.id" / "$case.title" */
static void OmniSubstitute(cJSON* node, cJSON* steps, const char* run_id, const char* case_id, const char* case_title, const char* prev_run_id);

static cJSON* OmniResolveRefValue(const char* token, cJSON* steps, const char* run_id, const char* case_id, const char* case_title, const char* prev_run_id) {
    const char* dot;
    char head[40], path[120];
    const char* p;
    if (!token || token[0] != '$') return NULL;
    token++;
    dot = strchr(token, '.');
    if (!dot) return NULL;
    {
        size_t hl = (size_t)(dot - token);
        if (hl >= sizeof(head)) hl = sizeof(head) - 1;
        memcpy(head, token, hl); head[hl] = 0;
        OmniCopy(path, sizeof(path), dot + 1);
    }
    if (!strcmp(head, "run")) {
        if (run_id) return cJSON_CreateString(run_id);
        return NULL;
    }
    if (!strcmp(head, "case")) {
        if (!strcmp(path, "id") && case_id) return cJSON_CreateString(case_id);
        if (!strcmp(path, "title") && case_title) return cJSON_CreateString(case_title);
        return NULL;
    }
    if (!strcmp(head, "prev") || !strcmp(head, "prev_run")) {
        if (prev_run_id) {
            char* rjs = DbScalar("SELECT COALESCE(result_json,'{}') FROM omni_runs WHERE id=?", (const char*[]){ prev_run_id }, 1);
            cJSON* r = rjs ? cJSON_Parse(rjs) : NULL;
            free(rjs);
            if (r) {
                cJSON* v = cJSON_GetObjectItemCaseSensitive(r, path);
                if (!v) v = OmniFindObjDeep(r, path, 0);
                if (v) {
                    cJSON* out = cJSON_Duplicate(v, 1);
                    cJSON_Delete(r);
                    return out;
                }
                cJSON_Delete(r);
            }
        }
        return NULL;
    }
    {
        cJSON* st = OmniStepsFind(steps, head);
        cJSON* res;
        if (!st) return NULL;
        res = cJSON_GetObjectItemCaseSensitive(st, "result");
        if (!res) return NULL;
        /* 支持 path 顶层或嵌套 result/result */
        p = path;
        {
            cJSON* cur = res;
            char seg[64];
            while (p && *p && cur) {
                const char* d = strchr(p, '.');
                size_t sl = d ? (size_t)(d - p) : strlen(p);
                if (sl >= sizeof(seg)) sl = sizeof(seg) - 1;
                memcpy(seg, p, sl); seg[sl] = 0;
                if (cJSON_IsObject(cur)) {
                    cJSON* nxt = cJSON_GetObjectItemCaseSensitive(cur, seg);
                    if (!nxt) {
                        /* 回退到深度查找 */
                        nxt = OmniFindObjDeep(cur, seg, 0);
                        if (!nxt) return NULL;
                        return cJSON_Duplicate(nxt, 1);
                    }
                    cur = nxt;
                } else if (cJSON_IsArray(cur) && OmniIsAllDigits(seg)) {
                    cur = cJSON_GetArrayItem(cur, atoi(seg));
                } else {
                    return NULL;
                }
                if (!d) break;
                p = d + 1;
            }
            if (cur) return cJSON_Duplicate(cur, 1);
        }
    }
    return NULL;
}

static void OmniSubstitute(cJSON* node, cJSON* steps, const char* run_id, const char* case_id, const char* case_title, const char* prev_run_id) {
    cJSON* it;
    if (!node) return;
    if (cJSON_IsObject(node)) {
        for (it = node->child; it; it = it->next) {
            if (cJSON_IsString(it) && it->valuestring && it->valuestring[0] == '$' && strchr(it->valuestring, '.')) {
                cJSON* rv = OmniResolveRefValue(it->valuestring, steps, run_id, case_id, case_title, prev_run_id);
                if (rv) {
                    char* tmp = NULL;
                    if (cJSON_IsString(rv)) tmp = _strdup(rv->valuestring ? rv->valuestring : "");
                    else if (cJSON_IsNumber(rv)) { char nb[48]; _snprintf(nb, sizeof(nb), "%.0f", rv->valuedouble); tmp = _strdup(nb); }
                    else if (cJSON_IsBool(rv)) tmp = _strdup(cJSON_IsTrue(rv) ? "1" : "0");
                    else tmp = cJSON_PrintUnformatted(rv);
                    cJSON_Delete(rv);
                    if (tmp) {
                        char keyName[128];
                        OmniCopy(keyName, sizeof(keyName), it->string ? it->string : "");
                        cJSON_ReplaceItemInObjectCaseSensitive(node, keyName, cJSON_CreateString(tmp));
                        free(tmp);
                        OmniSubstitute(node, steps, run_id, case_id, case_title, prev_run_id);
                        return;
                    }
                }
            } else if (cJSON_IsObject(it) || cJSON_IsArray(it)) {
                OmniSubstitute(it, steps, run_id, case_id, case_title, prev_run_id);
            }
        }
    } else if (cJSON_IsArray(node)) {
        int n = cJSON_GetArraySize(node), i;
        for (i = 0; i < n; i++) {
            cJSON* it2 = cJSON_GetArrayItem(node, i);
            if (cJSON_IsString(it2) && it2->valuestring && it2->valuestring[0] == '$' && strchr(it2->valuestring, '.')) {
                cJSON* rv = OmniResolveRefValue(it2->valuestring, steps, run_id, case_id, case_title, prev_run_id);
                if (rv) {
                    char* tmp = NULL;
                    if (cJSON_IsString(rv)) tmp = _strdup(rv->valuestring ? rv->valuestring : "");
                    else if (cJSON_IsNumber(rv)) { char nb[48]; _snprintf(nb, sizeof(nb), "%.0f", rv->valuedouble); tmp = _strdup(nb); }
                    else if (cJSON_IsBool(rv)) tmp = _strdup(cJSON_IsTrue(rv) ? "1" : "0");
                    else tmp = cJSON_PrintUnformatted(rv);
                    cJSON_Delete(rv);
                    if (tmp) {
                        cJSON_ReplaceItemInArray(node, i, cJSON_CreateString(tmp));
                        free(tmp);
                    }
                }
            } else if (cJSON_IsObject(it2) || cJSON_IsArray(it2)) {
                OmniSubstitute(it2, steps, run_id, case_id, case_title, prev_run_id);
            }
        }
    }
}

static void OmniDeepCloneWithSubst(cJSON* dst, cJSON* src, cJSON* steps, const char* run_id, const char* case_id, const char* case_title, const char* prev_run_id) {
    /* dst 为复制后的对象，直接在 dst 中替换 $ 引用；src 已复制 */
    (void)src;
    OmniSubstitute(dst, steps, run_id, case_id, case_title, prev_run_id);
}

/* 步骤依赖/引用提取 */
static void OmniHarvestStepCitations(cJSON* step, cJSON* cites, cJSON* refs, const char* case_id) {
    cJSON* res = cJSON_GetObjectItemCaseSensitive(step, "result");
    cJSON* act = cJSON_GetObjectItemCaseSensitive(step, "action");
    const char* action = act && cJSON_IsString(act) ? act->valuestring : "";
    cJSON* stepC = cJSON_GetObjectItemCaseSensitive(step, "citations");
    cJSON* stepR = cJSON_GetObjectItemCaseSensitive(step, "refs");
    if (res && cJSON_IsObject(res)) {
        cJSON* srcC = cJSON_GetObjectItemCaseSensitive(res, "citations");
        cJSON* srcR = cJSON_GetObjectItemCaseSensitive(res, "refs");
        cJSON* it;
        if (srcC && cJSON_IsArray(srcC)) {
            cJSON_ArrayForEach(it, srcC) {
                if (cJSON_IsObject(it)) OmniAddCite(cites, XuJStr(it, "ref"), XuJStr(it, "kind"), XuJStr(it, "id"), XuJStr(it, "label"), XuJStr(it, "detail"));
                else if (cJSON_IsString(it)) OmniAddCite(cites, it->valuestring, "", "", "", "");
            }
        }
        if (srcR && cJSON_IsArray(srcR)) {
            cJSON_ArrayForEach(it, srcR) if (cJSON_IsString(it)) OmniAddRef(refs, it->valuestring, "", "", "");
        }
        if (!strcmp(action, "case.health.compute")) {
            cJSON* iss = cJSON_GetObjectItemCaseSensitive(res, "issues");
            cJSON_ArrayForEach(it, iss) {
                char ref[200];
                _snprintf(ref, sizeof(ref), "issue:%s", XuJStr(it, "id")); ref[sizeof(ref) - 1] = 0;
                OmniAddCite(cites, ref, "issue", XuJStr(it, "id"), XuJStr(it, "title"), XuJStr(it, "suggestion"));
                OmniAddRef(refs, ref, "issue", XuJStr(it, "id"), XuJStr(it, "title"));
            }
        } else if (!strcmp(action, "memory.search")) {
            cJSON* hits = cJSON_GetObjectItemCaseSensitive(res, "hits");
            cJSON_ArrayForEach(it, hits) {
                char ref[200];
                _snprintf(ref, sizeof(ref), "mem:%s", XuJStr(it, "item_id")); ref[sizeof(ref) - 1] = 0;
                OmniAddCite(cites, ref, "memory", XuJStr(it, "item_id"), XuJStr(it, "title"), XuJStr(it, "snippet"));
                OmniAddRef(refs, ref, "memory", XuJStr(it, "item_id"), XuJStr(it, "title"));
            }
        } else if (!strcmp(action, "case.sandbox.evaluate")) {
            const char* id = XuJStr(res, "run_id");
            if (!id[0]) id = XuJStr(res, "id");
            if (id[0]) {
                char ref[200]; _snprintf(ref, sizeof(ref), "sandbox:%s", id); ref[sizeof(ref) - 1] = 0;
                OmniAddCite(cites, ref, "sandbox", id, "假设推演", XuJStr(res, "verdict_label"));
                OmniAddRef(refs, ref, "sandbox", id, "假设推演");
            }
        } else if (!strcmp(action, "case.link.scan")) {
            const char* id = XuJStr(res, "scan_id");
            if (id[0]) {
                char ref[200]; _snprintf(ref, sizeof(ref), "link:%s", id); ref[sizeof(ref) - 1] = 0;
                OmniAddCite(cites, ref, "link", id, "跨案串并扫描", XuJStr(res, "message"));
                OmniAddRef(refs, ref, "link", id, "跨案串并扫描");
            }
        } else if (OmniStarts(action, "scene.photo3d.") || !strcmp(action, "omni.internal.photo3d_start") || !strcmp(action, "omni.internal.photo3d_wait")) {
            const char* jid = XuJStr(res, "job_id");
            if (!jid[0]) jid = XuJStr(res, "id");
            if (jid[0]) {
                char ref[200]; _snprintf(ref, sizeof(ref), "photo3d:%s", jid); ref[sizeof(ref) - 1] = 0;
                OmniAddCite(cites, ref, "photo3d", jid, "照片重建任务", XuJStr(res, "message"));
                OmniAddRef(refs, ref, "photo3d", jid, "照片重建任务");
            }
            {
                const char* wid = XuJStr(res, "world_id");
                if (!wid[0]) { const char* x = OmniFindStrDeep(res, "applied_world_id", 4); if (x) wid = x; }
                if (!wid[0]) { const char* x = OmniFindStrDeep(res, "created_world_id", 4); if (x) wid = x; }
                if (wid && wid[0]) {
                    char ref[200]; _snprintf(ref, sizeof(ref), "world:%s", wid); ref[sizeof(ref) - 1] = 0;
                    OmniAddCite(cites, ref, "world", wid, "实景世界", "");
                    OmniAddRef(refs, ref, "world", wid, "实景世界");
                }
            }
        } else if (OmniStarts(action, "host.")) {
            const char* path = OmniFindStrDeep(res, "path", 5);
            if (path && path[0]) {
                char ref[400]; _snprintf(ref, sizeof(ref), "hostfile:%s", path); ref[sizeof(ref) - 1] = 0;
                OmniAddCite(cites, ref, "hostfile", path, "宿主文件", "");
                OmniAddRef(refs, ref, "hostfile", path, "宿主文件");
            }
        } else if (!strcmp(action, "omni.internal.swarm_run")) {
            cJSON* ex = cJSON_GetObjectItemCaseSensitive(res, "experts");
            (void)ex;
        }
    }
    {
        cJSON* it;
        cJSON_ArrayForEach(it, stepC) if (cJSON_IsString(it)) OmniAddCite(cites, it->valuestring, "", "", "", "");
        cJSON_ArrayForEach(it, stepR) if (cJSON_IsString(it)) OmniAddRef(refs, it->valuestring, "", "", "");
    }
    (void)case_id;
}

/* ================================================================== */
/* 运行上下文与执行器                                                  */
/* ================================================================== */

typedef struct OmniRunCtx {
    char id[80];
    char case_id[160];
    char case_title[260];
    char actor[64];
    char role[16];
    char session_id[96];
    char source[16];
    char utterance[2048];
    char intent[80];
    char prev_run_id[80];
    char reply[1600];
    char answer[3000];
    char error[400];
    cJSON* plan;
    cJSON* steps;
    cJSON* result;
    cJSON* confidence;
    cJSON* citations;
    cJSON* refs;
    cJSON* undo;
    cJSON* meta;
} OmniRunCtx;

static void OmniCtxInit(OmniRunCtx* c) {
    memset(c, 0, sizeof(*c));
    c->plan = cJSON_CreateObject();
    c->steps = cJSON_CreateArray();
    c->result = cJSON_CreateObject();
    c->confidence = cJSON_CreateObject();
    c->citations = cJSON_CreateArray();
    c->refs = cJSON_CreateArray();
    c->undo = cJSON_CreateObject();
    c->meta = cJSON_CreateObject();
}
static void OmniCtxFree(OmniRunCtx* c) {
    if (!c) return;
    OmniDbg("ctxfree begin %p", (void*)c);
    if (c->plan) cJSON_Delete(c->plan);
    OmniDbg("ctxfree plan ok");
    if (c->steps) cJSON_Delete(c->steps);
    OmniDbg("ctxfree steps ok");
    if (c->result) cJSON_Delete(c->result);
    OmniDbg("ctxfree result ok");
    if (c->confidence) cJSON_Delete(c->confidence);
    if (c->citations) cJSON_Delete(c->citations);
    if (c->refs) cJSON_Delete(c->refs);
    if (c->undo) cJSON_Delete(c->undo);
    OmniDbg("ctxfree undo ok");
    if (c->meta) cJSON_Delete(c->meta);
    OmniDbg("ctxfree meta ok");
    memset(c, 0, sizeof(*c));
}

static int OmniRunLoad(const char* run_id, OmniRunCtx* c) {
    cJSON* row;
    OmniCtxInit(c);
    if (!run_id || !run_id[0]) return 0;
    row = XuQ1("SELECT * FROM omni_runs WHERE id=?", run_id, NULL, NULL);
    if (!row) return 0;
    OmniCopy(c->id, sizeof(c->id), XuJStr(row, "id"));
    OmniCopy(c->case_id, sizeof(c->case_id), XuJStr(row, "case_id"));
    OmniCopy(c->actor, sizeof(c->actor), XuJStr(row, "actor"));
    OmniCopy(c->role, sizeof(c->role), XuJStr(row, "role"));
    OmniCopy(c->session_id, sizeof(c->session_id), XuJStr(row, "session_id"));
    OmniCopy(c->source, sizeof(c->source), XuJStr(row, "source"));
    OmniCopy(c->utterance, sizeof(c->utterance), XuJStr(row, "utterance"));
    OmniCopy(c->intent, sizeof(c->intent), XuJStr(row, "intent"));
    OmniCopy(c->prev_run_id, sizeof(c->prev_run_id), XuJStr(row, "prev_run_id"));
    OmniCopy(c->reply, sizeof(c->reply), XuJStr(row, "reply"));
    OmniCopy(c->answer, sizeof(c->answer), XuJStr(row, "answer"));
    OmniCopy(c->error, sizeof(c->error), XuJStr(row, "error"));
    {
        char* ct = DbScalar("SELECT COALESCE(title,'') FROM cases WHERE id=?", (const char*[]){ c->case_id }, 1);
        OmniCopy(c->case_title, sizeof(c->case_title), ct ? ct : "");
        free(ct);
    }
    {
        cJSON* p = cJSON_Parse(XuJStr(row, "plan_json"));
        if (p && cJSON_IsObject(p)) { cJSON_Delete(c->plan); c->plan = p; }
        else if (p) cJSON_Delete(p);
        p = cJSON_Parse(XuJStr(row, "steps_json"));
        if (p && cJSON_IsArray(p)) { cJSON_Delete(c->steps); c->steps = p; }
        else if (p) cJSON_Delete(p);
        p = cJSON_Parse(XuJStr(row, "result_json"));
        if (p && cJSON_IsObject(p)) { cJSON_Delete(c->result); c->result = p; }
        else if (p) cJSON_Delete(p);
        p = cJSON_Parse(XuJStr(row, "confidence_json"));
        if (p && cJSON_IsObject(p)) { cJSON_Delete(c->confidence); c->confidence = p; }
        else if (p) cJSON_Delete(p);
        p = cJSON_Parse(XuJStr(row, "citations_json"));
        if (p && cJSON_IsArray(p)) { cJSON_Delete(c->citations); c->citations = p; }
        else if (p) cJSON_Delete(p);
        p = cJSON_Parse(XuJStr(row, "refs_json"));
        if (p && cJSON_IsArray(p)) { cJSON_Delete(c->refs); c->refs = p; }
        else if (p) cJSON_Delete(p);
        p = cJSON_Parse(XuJStr(row, "undo_json"));
        if (p && cJSON_IsObject(p)) { cJSON_Delete(c->undo); c->undo = p; }
        else if (p) cJSON_Delete(p);
        p = cJSON_Parse(XuJStr(row, "meta_json"));
        if (p && cJSON_IsObject(p)) { cJSON_Delete(c->meta); c->meta = p; }
        else if (p) cJSON_Delete(p);
    }
    cJSON_Delete(row);
    return 1;
}

static void OmniRunPersist(OmniRunCtx* c, const char* status, int isInsert, long long elapsed_ms) {
    OmniSaveRunRow(c->id, cJSON_GetObjectItemCaseSensitive(c->meta, "kind") ? XuJStr(c->meta, "kind") : "route",
                   c->case_id, c->actor, c->role, c->session_id, c->source, c->utterance, c->intent,
                   status, XuJStr(c->plan, "risk"), XuJInt(c->plan, "requires_confirm", 0) ? 1 : 0,
                   c->plan, c->steps, c->result, c->answer, c->reply, c->confidence, c->citations, c->refs,
                   c->undo, c->error, elapsed_ms, c->prev_run_id, c->meta,
                   XuJStr(c->plan, "fingerprint"), isInsert);
    if (c->case_id[0]) {
        DbRun("INSERT INTO omni_context(case_id,updated_at,version,fingerprint,budget_chars,chars,context_json,refs_json) "
              "SELECT ?, datetime('now','localtime'), 1, '', 0, 0, '{}', '[]' WHERE NOT EXISTS (SELECT 1 FROM omni_context WHERE case_id=?)",
              (const char*[]){ c->case_id, c->case_id }, 2);
    }
}

/* 解析自然语言数量（前三条 / 前3条 / 第一条） */
static int OmniChineseNum(const char* p) {
    static const struct { const char* s; int v; } map[] = {
        { "十", 10 }, { "九", 9 }, { "八", 8 }, { "七", 7 }, { "六", 6 }, { "五", 5 },
        { "四", 4 }, { "三", 3 }, { "两", 2 }, { "二", 2 }, { "一", 1 }, { NULL, 0 }
    };
    int i;
    if (!p || !*p) return 0;
    for (i = 0; map[i].s; i++) if (!strncmp(p, map[i].s, strlen(map[i].s))) return map[i].v;
    return 0;
}

static int OmniParseCountInText(const char* text, int def) {
    const char* p;
    if (!text) return def;
    p = strstr(text, "前");
    if (!p) p = strstr(text, "第");
    if (!p) return def;
    p += strlen("前");
    while (*p == ' ') p++;
    if (*p >= '0' && *p <= '9') {
        int v = 0;
        while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; if (v > 99) break; }
        if (v > 0) return v;
    }
    {
        int v = OmniChineseNum(p);
        if (v > 0) return v;
    }
    return def;
}

/* 最近上传监控分析 */
static cJSON* OmniSurveilRecent(cJSON* args, OmniRunCtx* ctx) {
    cJSON* out = cJSON_CreateObject();
    char* cid = NULL;
    char* ajs = NULL;
    cJSON* a = cJSON_Duplicate(args, 1);
    if (!a) a = cJSON_CreateObject();
    cid = OmniResolveCaseInput(XuJStr(a, "case_id"), XuJStr(a, "focus"));
    if (!cid) { cJSON_AddBoolToObject(out, "ok", 0); cJSON_AddStringToObject(out, "message", "未找到案件"); cJSON_Delete(a); return out; }
    cJSON_DeleteItemFromObjectCaseSensitive(a, "case_id");
    cJSON_AddStringToObject(a, "case_id", cid);
    cJSON_AddNumberToObject(a, "limit", 30);
    {
        char* ljs = XzDataAction("surveil.list", a);
        cJSON* lr = ljs ? cJSON_Parse(ljs) : NULL;
        if (ljs) free(ljs);
        if (!lr || !XuJBool(lr, "ok", 0)) {
            cJSON_AddBoolToObject(out, "ok", 0);
            cJSON_AddStringToObject(out, "message", "监控列表读取失败");
            if (lr) cJSON_Delete(lr);
            cJSON_Delete(a); free(cid);
            return out;
        }
        {
            cJSON* videos = cJSON_GetObjectItemCaseSensitive(lr, "videos");
            cJSON* analyses = cJSON_GetObjectItemCaseSensitive(lr, "analyses");
            int nv = videos && cJSON_IsArray(videos) ? cJSON_GetArraySize(videos) : 0;
            int na = analyses && cJSON_IsArray(analyses) ? cJSON_GetArraySize(analyses) : 0;
            cJSON_AddNumberToObject(out, "videos", nv);
            cJSON_AddNumberToObject(out, "analyses", na);
            cJSON_AddBoolToObject(out, "ok", 1);
            if (nv == 0) {
                char msg[300];
                _snprintf(msg, sizeof(msg), "未发现该案件已上传的监控视频（监控分析 %d 个）；无法执行监控分析。", na);
                msg[sizeof(msg) - 1] = 0;
                cJSON_AddStringToObject(out, "message", msg);
                cJSON_AddStringToObject(out, "reply", msg);
                cJSON_AddBoolToObject(out, "analyzed", 0);
                cJSON_AddItemToObject(out, "latest_analysis", analyses ? cJSON_Duplicate(analyses, 1) : cJSON_CreateArray());
            } else {
                cJSON* v0 = cJSON_GetArrayItem(videos, 0);
                const char* vid = XuJStr(v0, "id");
                const char* vname = XuJStr(v0, "name");
                cJSON* found = NULL;
                cJSON* it;
                cJSON_ArrayForEach(it, analyses) {
                    if (!strcmp(XuJStr(it, "video_id"), vid)) { found = it; break; }
                }
                if (found && (!strcmp(XuJStr(found, "status"), "done") || !strcmp(XuJStr(found, "status"), "completed"))) {
                    char msg[600], ref[200];
                    _snprintf(msg, sizeof(msg), "最近上传监控《%s》已分析（%s，事件 %d 条，风险 %s）：%s", vname,
                              XuJStr(found, "status"), XuJInt(found, "event_count", 0), XuJStr(found, "risk_level"),
                              XuJStr(found, "summary"));
                    msg[sizeof(msg) - 1] = 0;
                    cJSON_AddStringToObject(out, "message", msg);
                    cJSON_AddStringToObject(out, "reply", msg);
                    cJSON_AddStringToObject(out, "analysis_id", XuJStr(found, "id"));
                    cJSON_AddStringToObject(out, "video_name", vname);
                    cJSON_AddStringToObject(out, "analysis_status", XuJStr(found, "status"));
                    cJSON_AddBoolToObject(out, "analyzed", 1);
                    cJSON_AddBoolToObject(out, "started", 0);
                    _snprintf(ref, sizeof(ref), "surveil:%s", XuJStr(found, "id")); ref[sizeof(ref) - 1] = 0;
                    if (ctx) OmniAddRef(ctx->refs, ref, "surveil", XuJStr(found, "id"), vname);
                    {
                        cJSON* ra = cJSON_CreateArray(); cJSON_AddItemToArray(ra, cJSON_CreateString(ref));
                        cJSON_AddItemToObject(out, "refs", ra);
                    }
                    cJSON_AddItemToObject(out, "latest_analysis", cJSON_Duplicate(found, 1));
                    cJSON_AddItemToObject(out, "latest_video", cJSON_Duplicate(v0, 1));
                } else {
                    cJSON* aa = cJSON_CreateObject();
                    cJSON* ar = NULL;
                    char* rjs = NULL;
                    cJSON_AddStringToObject(aa, "case_id", cid);
                    cJSON_AddStringToObject(aa, "video_id", vid);
                    cJSON_AddStringToObject(aa, "focus", XuJStr(a, "focus"));
                    rjs = XzDataAction("surveil.analyze", aa);
                    ar = rjs ? cJSON_Parse(rjs) : NULL;
                    if (rjs) free(rjs);
                    if (ar && XuJBool(ar, "ok", 0)) {
                        char msg[500], ref[200];
                        _snprintf(msg, sizeof(msg), "已启动对最近上传监控《%s》的智能分析（后台执行，任务 %s）。", vname,
                                  XuJStr(ar, "analysis_id")[0] ? XuJStr(ar, "analysis_id") : XuJStr(ar, "id"));
                        msg[sizeof(msg) - 1] = 0;
                        cJSON_AddStringToObject(out, "message", msg);
                        cJSON_AddStringToObject(out, "reply", msg);
                        cJSON_AddBoolToObject(out, "started", 1);
                        cJSON_AddBoolToObject(out, "analyzed", 0);
                        cJSON_AddStringToObject(out, "analysis_id", XuJStr(ar, "analysis_id")[0] ? XuJStr(ar, "analysis_id") : XuJStr(ar, "id"));
                        cJSON_AddStringToObject(out, "video_name", vname);
                        cJSON_AddStringToObject(out, "analysis_status", "running");
                        _snprintf(ref, sizeof(ref), "surveil:%s", XuJStr(out, "analysis_id")); ref[sizeof(ref) - 1] = 0;
                        if (ctx) OmniAddRef(ctx->refs, ref, "surveil", XuJStr(out, "analysis_id"), vname);
                    } else {
                        char msg[400];
                        _snprintf(msg, sizeof(msg), "监控《%s》分析启动失败：%s", vname, ar ? XuJStr(ar, "message") : "未知错误");
                        msg[sizeof(msg) - 1] = 0;
                        cJSON_AddBoolToObject(out, "ok", 0);
                        cJSON_AddStringToObject(out, "message", msg);
                        cJSON_AddStringToObject(out, "reply", msg);
                    }
                    if (ar) cJSON_Delete(ar);
                    cJSON_Delete(aa);
                    cJSON_AddItemToObject(out, "latest_video", cJSON_Duplicate(v0, 1));
                }
            }
        }
        if (lr) cJSON_Delete(lr);
    }
    cJSON_Delete(a);
    (void)ajs;
    free(cid);
    return out;
}

/* 将条目/发现转待办（写操作，计划确认后执行；支持撤销） */
static cJSON* OmniTodoBatch(cJSON* args, OmniRunCtx* ctx, cJSON* steps) {
    cJSON* out = cJSON_CreateObject();
    cJSON* items = cJSON_CreateArray();
    cJSON* created = cJSON_CreateArray();
    cJSON* skipped = cJSON_CreateArray();
    cJSON* ids = cJSON_CreateArray();
    char* cid = NULL;
    const char* caseIn = XuJStr(args, "case_id");
    int count = XuJInt(args, "count", 3);
    const char* prefix = XuJStr(args, "title_prefix");
    int createdN = 0, existedN = 0, i;
    if (!prefix[0]) prefix = "【中枢】";
    if (count <= 0) count = 3;
    if (count > 20) count = 20;
    cid = OmniResolveCaseInput(caseIn[0] ? caseIn : ctx->case_id, NULL);
    if (!cid) { cJSON_AddBoolToObject(out, "ok", 0); cJSON_AddStringToObject(out, "message", "未找到案件"); cJSON_Delete(items); cJSON_Delete(created); cJSON_Delete(skipped); cJSON_Delete(ids); return out; }
    /* 1) 显式 items */
    {
        cJSON* ai = cJSON_GetObjectItemCaseSensitive(args, "items");
        if (ai && cJSON_IsArray(ai) && cJSON_GetArraySize(ai) > 0) {
            cJSON* wrap = cJSON_CreateObject();
            cJSON_AddItemToObject(wrap, "items", cJSON_Duplicate(ai, 1));
            OmniExtractItems(wrap, items, 0);
            cJSON_Delete(wrap);
        }
    }
    /* 2) 指定 source_step */
    if (cJSON_GetArraySize(items) == 0) {
        const char* sid = XuJStr(args, "source_step");
        if (sid[0]) {
            cJSON* st = OmniStepsFind(steps, sid);
            if (st) {
                cJSON* res = cJSON_GetObjectItemCaseSensitive(st, "result");
                if (res) OmniExtractItems(res, items, 0);
            }
        }
    }
    /* 3) 最近的含结果步骤 */
    if (cJSON_GetArraySize(items) == 0) {
        int k;
        for (k = cJSON_GetArraySize(steps) - 1; k >= 0 && cJSON_GetArraySize(items) == 0; k--) {
            cJSON* st = cJSON_GetArrayItem(steps, k);
            cJSON* res = st ? cJSON_GetObjectItemCaseSensitive(st, "result") : NULL;
            if (res) OmniExtractItems(res, items, 0);
        }
    }
    /* 4) 上一个运行结果 / 指定 source_run */
    if (cJSON_GetArraySize(items) == 0) {
        const char* srid = XuJStr(args, "source_run");
        char prid[80] = "";
        if (!srid[0]) {
            if (ctx->prev_run_id[0]) srid = ctx->prev_run_id;
            else {
                char* r = DbScalar("SELECT id FROM omni_runs WHERE (session_id=? AND session_id<>'') OR actor=? ORDER BY rowid DESC LIMIT 1",
                                   (const char*[]){ ctx->session_id, ctx->actor }, 2);
                if (r) { OmniCopy(prid, sizeof(prid), r); free(r); }
                if (prid[0]) srid = prid;
            }
        }
        if (srid && srid[0]) {
            char* rjs = DbScalar("SELECT COALESCE(result_json,'{}') FROM omni_runs WHERE id=?", (const char*[]){ srid }, 1);
            cJSON* rj = rjs ? cJSON_Parse(rjs) : NULL;
            if (rj) {
                OmniExtractItems(rj, items, 0);
                cJSON_Delete(rj);
            }
            free(rjs);
        }
    }
    if (cJSON_GetArraySize(items) == 0) {
        cJSON_AddBoolToObject(out, "ok", 0);
        cJSON_AddStringToObject(out, "code", "E_NO_ITEMS");
        cJSON_AddStringToObject(out, "message", "没有可转待办的发现/矛盾/缺口；请先完成蜂群研判、矛盾比对或健康度体检。");
        cJSON_AddStringToObject(out, "reply", "没有可转待办的发现/矛盾/缺口；请先完成蜂群研判、矛盾比对或健康度体检。");
        cJSON_Delete(created);
        cJSON_Delete(skipped);
        cJSON_Delete(ids);
    } else {
        for (i = 0; i < cJSON_GetArraySize(items) && createdN < count; i++) {
            cJSON* it = cJSON_GetArrayItem(items, i);
            const char* title = XuJStr(it, "title");
            char title2[360], meta[2000], id[80], at[32], pri[8];
            int pr = XuJInt(it, "priority", 3);
            int dup;
            if (!title[0]) continue;
            if (!strncmp(title, prefix, strlen(prefix))) OmniClip(title2, sizeof(title2), title, 250);
            else {
                _snprintf(title2, sizeof(title2), "%s%s", prefix, title);
                title2[sizeof(title2) - 1] = 0;
                OmniClip(title2, sizeof(title2), title2, 280);
            }
            dup = DbInt("SELECT COUNT(*) FROM agent_todos WHERE case_id=? AND title=? AND status NOT IN ('done','completed','cancelled','canceled')",
                        (const char*[]){ cid, title2 }, 2);
            if (dup) {
                cJSON* sk = cJSON_CreateObject();
                cJSON_AddStringToObject(sk, "title", title2);
                cJSON_AddStringToObject(sk, "reason", "存在同名未完成待办，跳过重复创建");
                cJSON_AddItemToArray(skipped, sk);
                existedN++;
                continue;
            }
            NewId("todo", id, sizeof(id));
            NowStr(at, sizeof(at));
            {
                cJSON* mj = cJSON_CreateObject();
                char* mjs;
                cJSON_AddStringToObject(mj, "source", "omni");
                cJSON_AddStringToObject(mj, "run_id", ctx->id);
                cJSON_AddStringToObject(mj, "intent", ctx->intent);
                cJSON_AddStringToObject(mj, "detail", XuJStr(it, "detail"));
                cJSON_AddStringToObject(mj, "suggestion", XuJStr(it, "suggestion"));
                cJSON_AddStringToObject(mj, "severity", XuJStr(it, "severity"));
                cJSON_AddStringToObject(mj, "ref", XuJStr(it, "ref"));
                cJSON_AddItemToObject(mj, "refs", cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(it, "refs"), 1));
                cJSON_AddBoolToObject(mj, "reversible", 1);
                mjs = cJSON_PrintUnformatted(mj);
                OmniCopy(meta, sizeof(meta), mjs ? mjs : "{}");
                if (mjs) free(mjs);
                cJSON_Delete(mj);
            }
            _snprintf(pri, sizeof(pri), "%d", pr < 0 ? 0 : (pr > 9 ? 9 : pr));
            {
                const char* ps[10] = { id, cid, ctx->id, "omni", title2, "pending", pri, at, at, meta };
                if (DbRun("INSERT INTO agent_todos(id,case_id,run_id,agent,title,status,priority,created_at,updated_at,meta_json) VALUES(?,?,?,?,?,?,?,?,?,?)", ps, 10)) {
                    cJSON* co = cJSON_CreateObject();
                    cJSON_AddStringToObject(co, "id", id);
                    cJSON_AddStringToObject(co, "title", title2);
                    cJSON_AddNumberToObject(co, "priority", pr);
                    cJSON_AddStringToObject(co, "case_id", cid);
                    cJSON_AddItemToArray(created, co);
                    cJSON_AddItemToArray(ids, cJSON_CreateString(id));
                    createdN++;
                    Audit(ctx->actor, "OMNI_TODO_CREATE", "agent_todo", id, title2);
                    if (ctx->case_id[0]) XuCaseEvent(ctx->case_id, ctx->actor, "OMNI_TODO", title2);
                    {
                        cJSON* pay = cJSON_CreateObject();
                        cJSON_AddStringToObject(pay, "todo_id", id);
                        cJSON_AddStringToObject(pay, "title", title2);
                        XzOmniPublish("todo.created", "execution", ctx->case_id, ctx->actor, "omni", id, pay);
                        cJSON_Delete(pay);
                    }
                }
            }
        }
        {
            int verifyN = 0;
            cJSON* idit;
            cJSON_ArrayForEach(idit, ids) if (cJSON_IsString(idit)) verifyN += DbInt("SELECT COUNT(*) FROM agent_todos WHERE id=? AND case_id=?", (const char*[]){ idit->valuestring, cid }, 2);
            cJSON_AddBoolToObject(out, "ok", (createdN > 0 || existedN > 0) ? 1 : 0);
            cJSON_AddNumberToObject(out, "created_count", createdN);
            cJSON_AddNumberToObject(out, "existed_count", existedN);
            cJSON_AddNumberToObject(out, "verified_count", verifyN);
            cJSON_AddBoolToObject(out, "verified", verifyN == createdN);
            cJSON_AddItemToObject(out, "created", created);
            cJSON_AddItemToObject(out, "skipped", skipped);
            cJSON_AddItemToObject(out, "todos", cJSON_Duplicate(created, 1));
            cJSON_AddNumberToObject(out, "source_items", cJSON_GetArraySize(items));
            {
                char reply[800];
                if (verifyN == createdN)
                    _snprintf(reply, sizeof(reply), "已转待办 %d 条（已存在跳过 %d 条），写入并校验通过；可在待办面板查看，或一键撤销。", createdN, existedN);
                else
                    _snprintf(reply, sizeof(reply), "已尝试转待办 %d 条（已存在跳过 %d 条），但写入后校验仅 %d 条可读，请到待办面板核实。", createdN, existedN, verifyN);
                reply[sizeof(reply) - 1] = 0;
                cJSON_AddStringToObject(out, "reply", reply);
                cJSON_AddStringToObject(out, "message", reply);
            }
            {
                cJSON* undo = cJSON_CreateObject();
                cJSON_AddStringToObject(undo, "kind", "todos");
                cJSON_AddItemToObject(undo, "ids", cJSON_Duplicate(ids, 1));
                cJSON_AddStringToObject(undo, "run_id", ctx->id);
                cJSON_AddItemToObject(out, "undo", undo);
            }
            cJSON_Delete(ids);
        }
    }
    free(cid);
    cJSON_Delete(items);
    return out;
}

/* Markdown 报告导出 */
static cJSON* OmniReportExport(cJSON* args, OmniRunCtx* ctx, cJSON* steps) {
    cJSON* out = cJSON_CreateObject();
    cJSON* cites = cJSON_CreateArray();
    cJSON* refs = cJSON_CreateArray();
    XuBuf b;
    char* cid = NULL;
    char title[300], at[32], fn[160], absPath[1200] = "", relPath[500] = "", hash[65];
    time_t tt;
    struct tm tmv;
    char stamp[40];
    int i;
    NowStr(at, sizeof(at));
    cid = OmniResolveCaseInput(XuJStr(args, "case_id")[0] ? XuJStr(args, "case_id") : ctx->case_id, NULL);
    if (!cid) { cJSON_AddBoolToObject(out, "ok", 0); cJSON_AddStringToObject(out, "message", "未找到案件"); cJSON_Delete(cites); cJSON_Delete(refs); return out; }
    {
        char* ct = OmniCaseTitle(cid);
        const char* t = XuJStr(args, "title");
        if (!t[0]) t = "全能中枢报告";
        _snprintf(title, sizeof(title), "%s · %s", t, ct ? ct : cid);
        title[sizeof(title) - 1] = 0;
        free(ct);
    }
    XuBufInit(&b);
    XuBufAddF(&b, "# %s\n\n- 生成时间：%s\n- 案件：%s（%s）\n- 关联运行：%s\n- 生成方式：犀照全能自主中枢（本地真实数据聚合，可追溯）\n\n",
              title, at, ctx->case_title, cid, ctx->id);
    XuBufAddF(&b, "## 一、指令与意图\n\n- 用户指令：%s\n- 意图：%s｜风险：%s｜状态：%s\n\n", ctx->utterance, ctx->intent,
              XuJStr(ctx->plan, "risk"), XuJStr(ctx->meta, "status"));
    XuBufAdd(&b, "## 二、执行步骤（可追溯）\n\n");
    {
        cJSON* st;
        cJSON_ArrayForEach(st, steps) {
            XuBufAddF(&b, "- [%s] %s（%s / %s）→ %s%s%s\n", XuJStr(st, "status"), XuJStr(st, "title"), XuJStr(st, "role"),
                      XuJStr(st, "action"), XuJStr(st, "result_text"),
                      XuJStr(st, "error")[0] ? "｜错误：" : "", XuJStr(st, "error"));
        }
    }
    XuBufAdd(&b, "\n## 三、关键发现与矛盾\n\n");
    {
        cJSON* items = cJSON_CreateArray();
        cJSON* st;
        int n = 0;
        cJSON_ArrayForEach(st, steps) {
            cJSON* res = cJSON_GetObjectItemCaseSensitive(st, "result");
            if (res) OmniExtractItems(res, items, 0);
        }
        if (ctx->prev_run_id[0]) {
            char* prjs = DbScalar("SELECT COALESCE(result_json,'{}') FROM omni_runs WHERE id=?", (const char*[]){ ctx->prev_run_id }, 1);
            cJSON* pr = prjs ? cJSON_Parse(prjs) : NULL;
            if (pr) { OmniExtractItems(pr, items, 0); cJSON_Delete(pr); }
            free(prjs);
            {
                char* put = DbScalar("SELECT COALESCE(utterance,'') FROM omni_runs WHERE id=?", (const char*[]){ ctx->prev_run_id }, 1);
                if (put && put[0]) XuBufAddF(&b, "> 关联上一条指令：%s（运行 `%s`）\n\n", put, ctx->prev_run_id);
                free(put);
            }
        }
        /* 去重展示标题（记录已展示标题，避免重复项占位导致漏判） */
        {
            cJSON* it;
            char seen[12][200];
            int shown = 0;
            memset(seen, 0, sizeof(seen));
            cJSON_ArrayForEach(it, items) {
                int dup = 0, j;
                const char* ttl = XuJStr(it, "title");
                for (j = 0; j < shown; j++) {
                    if (!strcmp(seen[j], ttl)) { dup = 1; break; }
                }
                if (dup) continue;
                XuBufAddF(&b, "- **[%s] %s**：%s%s%s%s\n", XuJStr(it, "severity"), XuJStr(it, "title"), XuJStr(it, "detail"),
                          XuJStr(it, "suggestion")[0] ? "（建议：" : "", XuJStr(it, "suggestion")[0] ? XuJStr(it, "suggestion") : "",
                          XuJStr(it, "suggestion")[0] ? "）" : "");
                {
                    cJSON* ra = cJSON_GetObjectItemCaseSensitive(it, "refs");
                    cJSON* r;
                    cJSON_ArrayForEach(r, ra) if (cJSON_IsString(r)) OmniAddRef(refs, r->valuestring, "", "", "");
                }
                OmniCopy(seen[shown], sizeof(seen[0]), ttl);
                n++;
                shown++;
                if (shown >= 12) break;
            }
        }
        if (n == 0) XuBufAdd(&b, "- 本次运行未产生结构化发现/矛盾条目。\n");
        cJSON_Delete(items);
    }
    XuBufAdd(&b, "\n## 四、步骤详情摘要\n\n");
    {
        cJSON* st;
        cJSON_ArrayForEach(st, steps) {
            cJSON* res = cJSON_GetObjectItemCaseSensitive(st, "result");
            if (!res) continue;
            if (!strcmp(XuJStr(st, "action"), "omni.internal.brief")) {
                XuBufAddF(&b, "### %s\n\n%s\n\n", XuJStr(st, "title"), XuJStr(res, "content_md"));
            } else if (!strcmp(XuJStr(st, "action"), "omni.internal.ask")) {
                XuBufAddF(&b, "### %s\n\n%s\n\n", XuJStr(st, "title"), XuJStr(res, "answer"));
            } else if (!strcmp(XuJStr(st, "action"), "omni.internal.swarm_run")) {
                cJSON* fs = cJSON_GetObjectItemCaseSensitive(res, "findings");
                cJSON* it;
                XuBufAddF(&b, "### %s\n\n%s\n\n", XuJStr(st, "title"), XuJStr(res, "summary"));
                cJSON_ArrayForEach(it, fs) {
                    XuBufAddF(&b, "- [%s] %s：%s\n", XuJStr(it, "severity"), XuJStr(it, "title"), XuJStr(it, "detail"));
                }
                XuBufAdd(&b, "\n");
            }
        }
    }
    /* 收集引用 */
    {
        cJSON* st;
        cJSON_ArrayForEach(st, steps) OmniHarvestStepCitations(st, cites, refs, cid);
    }
    {
        cJSON* it;
        cJSON_ArrayForEach(it, ctx->citations) if (cJSON_IsObject(it)) OmniAddCite(cites, XuJStr(it, "ref"), XuJStr(it, "kind"), XuJStr(it, "id"), XuJStr(it, "label"), XuJStr(it, "detail"));
        cJSON_ArrayForEach(it, ctx->refs) if (cJSON_IsString(it)) OmniAddRef(refs, it->valuestring, "", "", "");
    }
    XuBufAdd(&b, "## 五、引用清单\n\n");
    {
        cJSON* it;
        int n = 0;
        cJSON_ArrayForEach(it, refs) if (cJSON_IsString(it) && it->valuestring && n < 40) { XuBufAddF(&b, "- `%s`\n", it->valuestring); n++; }
        if (n == 0) XuBufAdd(&b, "- 无\n");
    }
    XuBufAdd(&b, "\n---\n本报告由犀照全能中枢自动汇总；AI 未参与或已如实标注降级，所有事实以本机业务表为准，结论需办案人员复核。\n");
    Sha256Hex(b.p ? b.p : "", hash);
    tt = time(NULL); localtime_s(&tmv, &tt);
    strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &tmv);
    {
        char rnd[17];
        RandomHex(4, rnd, sizeof(rnd));
        _snprintf(fn, sizeof(fn), "omni_report_%s_%s.md", stamp, rnd);
    }
    {
        int ok = XuWriteExport("exports", fn, b.p ? b.p : "", absPath, sizeof(absPath), relPath, sizeof(relPath));
        cJSON_AddBoolToObject(out, "ok", ok ? 1 : 0);
        if (!ok) {
            cJSON_AddStringToObject(out, "message", "报告文件写入失败");
            cJSON_AddStringToObject(out, "reply", "报告文件写入失败");
        } else {
            char reply[400];
            _snprintf(reply, sizeof(reply), "已导出报告：%s（%d 字，SHA-256 %s…），包含执行步骤、关键发现与引用清单。", relPath, b.len, hash);
            reply[sizeof(reply) - 1] = 0;
            cJSON_AddStringToObject(out, "filename", fn);
            cJSON_AddStringToObject(out, "path", relPath);
            cJSON_AddStringToObject(out, "abs_path", absPath);
            cJSON_AddStringToObject(out, "sha256", hash);
            cJSON_AddNumberToObject(out, "chars", b.len);
            cJSON_AddStringToObject(out, "title", title);
            cJSON_AddStringToObject(out, "case_id", cid);
            cJSON_AddStringToObject(out, "created_at", at);
            cJSON_AddStringToObject(out, "content", b.p ? b.p : "");
            cJSON_AddStringToObject(out, "message", reply);
            cJSON_AddStringToObject(out, "reply", reply);
            cJSON_AddItemToObject(out, "citations", cJSON_Duplicate(cites, 1));
            cJSON_AddItemToObject(out, "refs", cJSON_Duplicate(refs, 1));
            {
                cJSON* undo = cJSON_CreateObject();
                cJSON_AddStringToObject(undo, "kind", "file");
                cJSON_AddStringToObject(undo, "path", absPath);
                cJSON_AddItemToObject(out, "undo", undo);
            }
            Audit(ctx->actor, "OMNI_EXPORT", "omni_run", ctx->id, fn);
            if (ctx->case_id[0]) XuCaseEvent(ctx->case_id, ctx->actor, "OMNI_EXPORT", fn);
            {
                cJSON* pay = cJSON_CreateObject();
                cJSON_AddStringToObject(pay, "path", relPath);
                cJSON_AddStringToObject(pay, "sha256", hash);
                XzOmniPublish("report.exported", "report", ctx->case_id, ctx->actor, "omni", ctx->id, pay);
                cJSON_Delete(pay);
            }
        }
    }
    cJSON_Delete(cites);
    cJSON_Delete(refs);
    XuBufFree(&b);
    free(cid);
    return out;
}

/* 照片重建启动（从宿主找到的照片/候选同目录照片） */
static cJSON* OmniPhoto3dStart(cJSON* args, OmniRunCtx* ctx, cJSON* steps) {
    cJSON* out = cJSON_CreateObject();
    cJSON* photos = cJSON_CreateArray();
    const char* sourceStep = XuJStr(args, "source_step");
    char path[1200] = "", parent[1100] = "", title[260];
    char* cid = OmniResolveCaseInput(XuJStr(args, "case_id")[0] ? XuJStr(args, "case_id") : ctx->case_id, NULL);
    int nSame = 0;
    if (!cid) { cJSON_AddBoolToObject(out, "ok", 0); cJSON_AddStringToObject(out, "message", "未找到案件"); cJSON_Delete(photos); return out; }
    if (!sourceStep[0]) sourceStep = XuJStr(args, "photos_from_step");
    if (sourceStep[0]) {
        cJSON* st = OmniStepsFind(steps, sourceStep);
        cJSON* res = st ? cJSON_GetObjectItemCaseSensitive(st, "result") : NULL;
        if (res) {
            const char* p = OmniFindStrDeep(res, "path", 5);
            if (p && p[0]) OmniCopy(path, sizeof(path), p);
            {
                const char* slash = strrchr(path, '\\');
                const char* slash2 = strrchr(path, '/');
                const char* last = (slash && slash2) ? (slash > slash2 ? slash : slash2) : (slash ? slash : slash2);
                if (last) {
                    size_t l = (size_t)(last - path);
                    if (l >= sizeof(parent)) l = sizeof(parent) - 1;
                    memcpy(parent, path, l); parent[l] = 0;
                }
            }
            {
                cJSON* cands = OmniFindObjDeep(res, "candidates", 0);
                cJSON* it;
                if (cands && cJSON_IsArray(cands) && parent[0]) {
                    cJSON_ArrayForEach(it, cands) {
                        const char* cp = XuJStr(it, "path");
                        char low[1300];
                        int blen = 0;
                        unsigned char* bytes;
                        char* b64;
                        cJSON* po;
                        if (!cp[0] || strncmp(cp, parent, strlen(parent)) != 0) continue;
                        OmniCopy(low, sizeof(low), cp);
                        if (!(OmniContains(low, ".jpg") || OmniContains(low, ".jpeg") || OmniContains(low, ".png") ||
                              OmniContains(low, ".JPG") || OmniContains(low, ".JPEG") || OmniContains(low, ".PNG") || OmniContains(low, ".webp"))) continue;
                        bytes = OmniReadFileAll(cp, &blen, 16 * 1024 * 1024);
                        if (!bytes) continue;
                        b64 = OmniB64Encode(bytes, blen);
                        free(bytes);
                        if (!b64) continue;
                        po = cJSON_CreateObject();
                        cJSON_AddStringToObject(po, "name", XuJStr(it, "name")[0] ? XuJStr(it, "name") : "photo.jpg");
                        cJSON_AddStringToObject(po, "mime", OmniContains(low, ".png") || OmniContains(low, ".PNG") ? "image/png" : "image/jpeg");
                        cJSON_AddStringToObject(po, "b64", b64);
                        free(b64);
                        cJSON_AddItemToArray(photos, po);
                        nSame++;
                        if (nSame >= 8) break;
                    }
                }
                if (nSame < 3 && path[0]) {
                    int blen = 0;
                    unsigned char* bytes = OmniReadFileAll(path, &blen, 16 * 1024 * 1024);
                    if (bytes) {
                        char* b64 = OmniB64Encode(bytes, blen);
                        free(bytes);
                        if (b64) {
                            cJSON* po = cJSON_CreateObject();
                            cJSON_AddStringToObject(po, "name", "latest_photo.jpg");
                            cJSON_AddStringToObject(po, "mime", OmniContains(path, ".png") || OmniContains(path, ".PNG") ? "image/png" : "image/jpeg");
                            cJSON_AddStringToObject(po, "b64", b64);
                            free(b64);
                            cJSON_AddItemToArray(photos, po);
                        }
                    }
                }
            }
        }
    }
    if (cJSON_GetArraySize(photos) == 0) {
        cJSON* ap = cJSON_GetObjectItemCaseSensitive(args, "photos");
        if (ap && cJSON_IsArray(ap)) { cJSON_Delete(photos); photos = cJSON_Duplicate(ap, 1); }
    }
    if (cJSON_GetArraySize(photos) == 0) {
        cJSON_AddBoolToObject(out, "ok", 0);
        cJSON_AddStringToObject(out, "message", "未找到可用于重建的照片（宿主未返回图片路径，或本端宿主不可用）");
        cJSON_AddStringToObject(out, "reply", "未找到可用于重建的照片（宿主未返回图片路径，或本端宿主不可用）");
        cJSON_Delete(photos);
        free(cid);
        return out;
    }
    {
        char* ct = OmniCaseTitle(cid);
        const char* t = XuJStr(args, "title");
        if (t[0]) OmniCopy(title, sizeof(title), t);
        else {
            _snprintf(title, sizeof(title), "照片重建 · %s", ct ? ct : "");
            title[sizeof(title) - 1] = 0;
        }
        free(ct);
    }
    {
        cJSON* ta = cJSON_CreateObject();
        const char* quality = XuJStr(args, "quality");
        char* js;
        cJSON* r;
        if (!quality[0]) quality = "fast";
        cJSON_AddStringToObject(ta, "case_id", cid);
        cJSON_AddStringToObject(ta, "title", title);
        cJSON_AddStringToObject(ta, "mode", "native");
        cJSON_AddStringToObject(ta, "quality", quality);
        cJSON_AddBoolToObject(ta, "apply", 1);
        cJSON_AddBoolToObject(ta, "create_world", 1);
        cJSON_AddNumberToObject(ta, "max_images", 8);
        cJSON_AddItemToObject(ta, "photos", cJSON_Duplicate(photos, 1));
        js = XzDataAction("scene.photo3d.train", ta);
        r = js ? cJSON_Parse(js) : NULL;
        if (js) free(js);
        if (r) {
            if (!XuJBool(r, "ok", 0)) {
                cJSON_AddBoolToObject(out, "ok", 0);
                cJSON_AddStringToObject(out, "message", XuJStr(r, "message")[0] ? XuJStr(r, "message") : "照片重建启动失败");
                cJSON_AddStringToObject(out, "reply", XuJStr(out, "message"));
            } else {
                cJSON_AddBoolToObject(out, "ok", 1);
                cJSON_AddStringToObject(out, "job_id", XuJStr(r, "job_id"));
                cJSON_AddStringToObject(out, "status", XuJStr(r, "status"));
                cJSON_AddStringToObject(out, "mode", XuJStr(r, "mode"));
                cJSON_AddStringToObject(out, "message", XuJStr(r, "message"));
                cJSON_AddStringToObject(out, "reply", XuJStr(r, "message"));
                cJSON_AddNumberToObject(out, "photos_used", cJSON_GetArraySize(photos));
                if (path[0]) cJSON_AddStringToObject(out, "source_path", path);
                cJSON_AddItemToObject(out, "photos", cJSON_Duplicate(photos, 1));
                {
                    cJSON* uo = cJSON_CreateObject();
                    cJSON_AddStringToObject(uo, "kind", "photo3d");
                    cJSON_AddStringToObject(uo, "job_id", XuJStr(r, "job_id"));
                    cJSON_AddItemToObject(out, "undo", uo);
                }
            }
            cJSON_Delete(r);
        } else {
            cJSON_AddBoolToObject(out, "ok", 0);
            cJSON_AddStringToObject(out, "message", "照片重建模块不可用");
        }
        cJSON_Delete(ta);
    }
    cJSON_Delete(photos);
    free(cid);
    OmniDbg("photo3d_start returning ok=%d", XuJBool(out,"ok",0));
    return out;
}

/* 等待照片重建任务完成 */
static cJSON* OmniPhoto3dWait(cJSON* args) {
    cJSON* out = cJSON_CreateObject();
    const char* job_id = XuJStr(args, "job_id");
    int timeout = XuJInt(args, "timeout_ms", 90000);
    long long t0 = OmniNowMs();
    if (!job_id[0]) { cJSON_AddBoolToObject(out, "ok", 0); cJSON_AddStringToObject(out, "message", "缺少 job_id"); return out; }
    if (timeout < 2000) timeout = 2000;
    if (timeout > 180000) timeout = 180000;
    for (;;) {
        cJSON* ga = cJSON_CreateObject();
        char* gjs;
        cJSON* gr;
        const char* status;
        cJSON_AddStringToObject(ga, "job_id", job_id);
        gjs = XzDataAction("scene.photo3d.get", ga);
        cJSON_Delete(ga);
        gr = gjs ? cJSON_Parse(gjs) : NULL;
        if (gjs) free(gjs);
        if (!gr) { cJSON_AddBoolToObject(out, "ok", 0); cJSON_AddStringToObject(out, "message", "读取重建任务失败"); return out; }
        status = XuJStr(gr, "status");
        OmniDbg("photo3d_wait job=%s status=%s", job_id, status);
        if (!strcmp(status, "done")) {
            cJSON* resObj = cJSON_GetObjectItemCaseSensitive(gr, "result");
            const char* world = NULL;
            const char* model = NULL;
            if (resObj && cJSON_IsObject(resObj)) {
                world = XuJStr(resObj, "applied_world_id");
                if (!world[0]) world = XuJStr(resObj, "created_world_id");
                if (!world[0]) { const char* x = OmniFindStrDeep(resObj, "world_id", 3); if (x) world = x; }
                model = XuJStr(resObj, "model_id");
            }
            cJSON_AddBoolToObject(out, "ok", 1);
            cJSON_AddStringToObject(out, "job_id", job_id);
            cJSON_AddStringToObject(out, "status", "done");
            cJSON_AddStringToObject(out, "message", XuJStr(gr, "message")[0] ? XuJStr(gr, "message") : "照片重建完成");
            cJSON_AddStringToObject(out, "reply", XuJStr(gr, "message"));
            if (world && world[0]) cJSON_AddStringToObject(out, "world_id", world);
            if (model && model[0]) cJSON_AddStringToObject(out, "model_id", model);
            cJSON_AddNumberToObject(out, "progress", XuJNum(gr, "progress", 1));
            if (resObj) cJSON_AddItemToObject(out, "result", cJSON_Duplicate(resObj, 1));
            cJSON_Delete(gr);
            return out;
        }
        if (!strcmp(status, "failed") || !strcmp(status, "cancelled") || !strcmp(status, "error")) {
            const char* err = XuJStr(gr, "error");
            const char* msg = XuJStr(gr, "message");
            cJSON_AddBoolToObject(out, "ok", 0);
            cJSON_AddStringToObject(out, "job_id", job_id);
            cJSON_AddStringToObject(out, "status", status);
            cJSON_AddStringToObject(out, "error", err[0] ? err : (msg[0] ? msg : "照片重建失败"));
            cJSON_AddStringToObject(out, "message", msg[0] ? msg : (err[0] ? err : "照片重建失败"));
            cJSON_AddStringToObject(out, "reply", msg[0] ? msg : (err[0] ? err : "照片重建失败"));
            cJSON_AddBoolToObject(out, "retryable", 0);
            cJSON_Delete(gr);
            return out;
        }
        cJSON_Delete(gr);
        if (OmniNowMs() - t0 > timeout) {
            cJSON_AddBoolToObject(out, "ok", 0);
            cJSON_AddStringToObject(out, "job_id", job_id);
            cJSON_AddStringToObject(out, "status", "running");
            cJSON_AddStringToObject(out, "code", "E_TIMEOUT");
            cJSON_AddStringToObject(out, "error", "等待照片重建超时，任务仍在后台运行");
            cJSON_AddStringToObject(out, "message", "等待照片重建超时，任务仍在后台运行；稍后可在实景世界/照片重建面板查看结果或重试。");
            cJSON_AddStringToObject(out, "reply", XuJStr(out, "message"));
            cJSON_AddBoolToObject(out, "retryable", 1);
            return out;
        }
        Sleep(350);
    }
}

/* 等待既有蜂群研判完成 */
static cJSON* OmniSwarmWait(cJSON* args) {
    cJSON* out = cJSON_CreateObject();
    const char* rid = XuJStr(args, "run_id");
    int timeout = XuJInt(args, "timeout_ms", 6000);
    long long t0 = OmniNowMs();
    char lastStatus[32] = "queued";
    if (!rid[0]) { cJSON_AddBoolToObject(out, "ok", 0); cJSON_AddStringToObject(out, "message", "缺少 run_id"); return out; }
    if (timeout < 1000) timeout = 1000;
    for (;;) {
        cJSON* sa = cJSON_CreateObject();
        char* sjs;
        cJSON* sr;
        cJSON_AddStringToObject(sa, "run_id", rid);
        sjs = XzDataAction("case.swarm.status", sa);
        cJSON_Delete(sa);
        sr = sjs ? cJSON_Parse(sjs) : NULL;
        if (sjs) free(sjs);
        if (sr) {
            const char* st = XuJStr(sr, "status");
            if (st[0]) OmniCopy(lastStatus, sizeof(lastStatus), st);
            cJSON_Delete(sr);
        }
        if (!strcmp(lastStatus, "done") || !strcmp(lastStatus, "done-ai") || !strcmp(lastStatus, "done-local") ||
            !strcmp(lastStatus, "ai-failed-local")) {
            cJSON* ga = cJSON_CreateObject();
            char* gjs;
            cJSON* gr;
            cJSON_AddStringToObject(ga, "run_id", rid);
            gjs = XzDataAction("case.swarm.get", ga);
            cJSON_Delete(ga);
            gr = gjs ? cJSON_Parse(gjs) : NULL;
            if (gjs) free(gjs);
            cJSON_AddBoolToObject(out, "ok", 1);
            cJSON_AddStringToObject(out, "run_id", rid);
            cJSON_AddStringToObject(out, "status", lastStatus);
            cJSON_AddBoolToObject(out, "partial", 0);
            if (gr) {
                cJSON* fs = cJSON_GetObjectItemCaseSensitive(gr, "findings");
                cJSON* gs = cJSON_GetObjectItemCaseSensitive(gr, "gaps");
                cJSON* cs = cJSON_GetObjectItemCaseSensitive(gr, "contradictions");
                cJSON* ex = cJSON_GetObjectItemCaseSensitive(gr, "experts");
                int nf = fs && cJSON_IsArray(fs) ? cJSON_GetArraySize(fs) : 0;
                int ng = gs && cJSON_IsArray(gs) ? cJSON_GetArraySize(gs) : 0;
                char msg[400];
                cJSON_AddItemToObject(out, "findings", fs ? cJSON_Duplicate(fs, 1) : cJSON_CreateArray());
                cJSON_AddItemToObject(out, "gaps", gs ? cJSON_Duplicate(gs, 1) : cJSON_CreateArray());
                cJSON_AddItemToObject(out, "contradictions", cs ? cJSON_Duplicate(cs, 1) : cJSON_CreateArray());
                cJSON_AddItemToObject(out, "experts", ex ? cJSON_Duplicate(ex, 1) : cJSON_CreateArray());
                {
                    cJSON* sm = cJSON_GetObjectItemCaseSensitive(gr, "summary");
                    if (sm) cJSON_AddItemToObject(out, "summary", cJSON_Duplicate(sm, 1));
                    cJSON_AddStringToObject(out, "headline", sm ? XuJStr(sm, "headline") : "");
                }
                _snprintf(msg, sizeof(msg), "蜂群研判完成（%s）：发现 %d 项、缺口 %d 项。", lastStatus, nf, ng);
                msg[sizeof(msg) - 1] = 0;
                cJSON_AddStringToObject(out, "message", msg);
                cJSON_AddStringToObject(out, "reply", msg);
                cJSON_AddItemToObject(out, "swarm_run", cJSON_Duplicate(gr, 1));
                cJSON_Delete(gr);
            } else {
                cJSON_AddStringToObject(out, "message", "蜂群研判完成，但结果读取失败");
                cJSON_AddItemToObject(out, "findings", cJSON_CreateArray());
            }
            return out;
        }
        if (!strcmp(lastStatus, "failed") || !strcmp(lastStatus, "cancelled") || !strcmp(lastStatus, "ai-failed")) {
            cJSON_AddBoolToObject(out, "ok", 0);
            cJSON_AddStringToObject(out, "run_id", rid);
            cJSON_AddStringToObject(out, "status", lastStatus);
            cJSON_AddStringToObject(out, "message", "蜂群研判未成功完成");
            cJSON_AddBoolToObject(out, "retryable", 0);
            return out;
        }
        if (OmniNowMs() - t0 > timeout) {
            cJSON_AddBoolToObject(out, "ok", 0);
            cJSON_AddStringToObject(out, "run_id", rid);
            cJSON_AddStringToObject(out, "status", lastStatus);
            cJSON_AddStringToObject(out, "code", "E_TIMEOUT");
            cJSON_AddStringToObject(out, "message", "蜂群研判仍在后台运行（已等待超时）；将使用已有结果继续。");
            cJSON_AddStringToObject(out, "reply", XuJStr(out, "message"));
            cJSON_AddBoolToObject(out, "retryable", 0);
            return out;
        }
        Sleep(400);
    }
}

/* ================================================================== */
/* 内部动作：设置/暂停/急停/打开结果/撤销                              */
/* ================================================================== */

static cJSON* OmniSettingsSaveInternal(cJSON* args, OmniRunCtx* ctx, cJSON* undoOut) {
    cJSON* out = cJSON_CreateObject();
    cJSON* prev = cJSON_CreateObject();
    static const char* keys[] = { "auto_brief", "auto_push", "auto_swarm", "auto_memory", "enabled", "paused", "idle_seconds",
                                  "budget_chars", "dedup_window_min", "notify", "auto_level", "max_parallel", "interval_sec", NULL };
    int i, changed = 0;
    for (i = 0; keys[i]; i++) {
        cJSON* v = cJSON_GetObjectItemCaseSensitive(args, keys[i]);
        if (!v) continue;
        {
            char oldv[64] = "", newv[64] = "";
            char* ov = OmniSettingGet(keys[i], "");
            OmniCopy(oldv, sizeof(oldv), ov);
            free(ov);
            if (cJSON_IsBool(v)) OmniCopy(newv, sizeof(newv), cJSON_IsTrue(v) ? "1" : "0");
            else if (cJSON_IsNumber(v)) _snprintf(newv, sizeof(newv), "%d", (int)v->valuedouble);
            else if (cJSON_IsString(v) && v->valuestring) OmniCopy(newv, sizeof(newv), v->valuestring);
            else continue;
            cJSON_AddStringToObject(prev, keys[i], oldv);
            OmniSettingSet(keys[i], newv);
            if (!strcmp(keys[i], "paused")) InterlockedExchange(&g_omni_paused, atoi(newv) ? 1 : 0);
            changed++;
        }
    }
    if (changed > 0) {
        Audit(ctx->actor, "OMNI_SETTINGS", "omni_settings", "save", "策略配置更新");
        if (ctx->case_id[0]) XuCaseEvent(ctx->case_id, ctx->actor, "OMNI_SETTINGS", "策略配置更新");
        {
            cJSON* pay = cJSON_Duplicate(args, 1);
            XzOmniPublish("settings.updated", "system", ctx->case_id, ctx->actor, "omni", "", pay);
            if (pay) cJSON_Delete(pay);
        }
    }
    cJSON_AddBoolToObject(out, "ok", changed > 0 ? 1 : 0);
    cJSON_AddNumberToObject(out, "changed", changed);
    cJSON_AddStringToObject(out, "message", changed > 0 ? "策略配置已更新（已写审计/时间线，可撤销）" : "没有可更新的策略项");
    cJSON_AddStringToObject(out, "reply", XuJStr(out, "message"));
    if (undoOut) {
        cJSON_AddStringToObject(undoOut, "kind", "settings");
        cJSON_AddItemToObject(undoOut, "prev", cJSON_Duplicate(prev, 1));
    }
    cJSON_Delete(prev);
    return out;
}

static cJSON* OmniPauseResumeInternal(int pause, OmniRunCtx* ctx) {
    cJSON* out = cJSON_CreateObject();
    char msg[200];
    OmniSettingSet("paused", pause ? "1" : "0");
    InterlockedExchange(&g_omni_paused, pause ? 1 : 0);
    if (!pause) {
        OmniSettingSet("estop", "0");
        InterlockedExchange(&g_omni_estop, 0);
    }
    _snprintf(msg, sizeof(msg), "%s", pause ? "自主中枢已暂停：后台主动预计算与自动调度停止，手动查询仍可用。" : "自主中枢已恢复运行（急停状态同时解除）。");
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddBoolToObject(out, "paused", pause ? 1 : 0);
    cJSON_AddStringToObject(out, "message", msg);
    cJSON_AddStringToObject(out, "reply", msg);
    Audit(ctx->actor, pause ? "OMNI_PAUSE" : "OMNI_RESUME", "omni", "", msg);
    if (ctx->case_id[0]) XuCaseEvent(ctx->case_id, ctx->actor, pause ? "OMNI_PAUSE" : "OMNI_RESUME", msg);
    XzOmniPublish(pause ? "omni.paused" : "omni.resumed", "system", ctx->case_id, ctx->actor, "omni", "", NULL);
    return out;
}

static cJSON* OmniEstopInternal(OmniRunCtx* ctx) {
    cJSON* out = cJSON_CreateObject();
    OmniSettingSet("estop", "1");
    OmniSettingSet("paused", "1");
    InterlockedExchange(&g_omni_estop, 1);
    InterlockedExchange(&g_omni_paused, 1);
    Audit(ctx->actor, "OMNI_ESTOP", "omni", "", "用户触发急停");
    if (ctx->case_id[0]) XuCaseEvent(ctx->case_id, ctx->actor, "OMNI_ESTOP", "用户触发急停：停止后台专家调度与自动推送");
    XzOmniPublish("omni.estop", "system", ctx->case_id, ctx->actor, "omni", "", NULL);
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddBoolToObject(out, "estop", 1);
    cJSON_AddStringToObject(out, "message", "急停已生效：后台主动预计算/自动调度/专家蜂群已停止；使用「恢复」或 omni.resume 解除。");
    cJSON_AddStringToObject(out, "reply", XuJStr(out, "message"));
    return out;
}

static cJSON* OmniOpenEquipHubInternal(void) {
    cJSON* out = cJSON_CreateObject();
    cJSON* ui = cJSON_CreateArray();
    cJSON* u = cJSON_CreateObject();
    cJSON_AddStringToObject(u, "type", "open_page");
    cJSON_AddStringToObject(u, "page", "equip");
    cJSON_AddStringToObject(u, "page_label", "警用装备");
    cJSON_AddItemToArray(ui, u);
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "page", "equip");
    cJSON_AddStringToObject(out, "page_label", "警用装备");
    cJSON_AddItemToObject(out, "ui", cJSON_Duplicate(ui, 1));
    cJSON_AddStringToObject(out, "message", "已打开警用装备智能中枢");
    cJSON_AddStringToObject(out, "reply", "已打开警用装备智能中枢（21 类装备 · 语义调度 · 蜂群任务 · 健康巡检）。");
    cJSON_Delete(ui);
    return out;
}
static cJSON* OmniOpenResultInternal(cJSON* args, OmniRunCtx* ctx, cJSON* steps) {
    cJSON* out = cJSON_CreateObject();
    cJSON* ui = cJSON_CreateArray();
    cJSON* u = cJSON_CreateObject();
    const char* page = XuJStr(args, "page");
    const char* case_id = XuJStr(args, "case_id");
    const char* world_id = XuJStr(args, "world_id");
    const char* from = XuJStr(args, "world_from_step");
    if (!page[0]) page = "world";
    if (!case_id[0]) case_id = ctx->case_id;
    if (!world_id[0]) world_id = XuJStr(args, "worldId");
    if (!world_id[0] && from[0]) {
        cJSON* st = OmniStepsFind(steps, from);
        cJSON* res = st ? cJSON_GetObjectItemCaseSensitive(st, "result") : NULL;
        if (res) {
            world_id = XuJStr(res, "world_id");
            if (!world_id[0]) { const char* x = OmniFindStrDeep(res, "applied_world_id", 4); if (x) world_id = x; }
            if (!world_id[0]) { const char* x = OmniFindStrDeep(res, "created_world_id", 4); if (x) world_id = x; }
        }
    }
    if (!world_id[0]) {
        int k;
        for (k = cJSON_GetArraySize(steps) - 1; k >= 0 && !world_id[0]; k--) {
            cJSON* st = cJSON_GetArrayItem(steps, k);
            cJSON* res = st ? cJSON_GetObjectItemCaseSensitive(st, "result") : NULL;
            if (res) {
                const char* w2 = OmniFindStrDeep(res, "applied_world_id", 4);
                if (!w2) w2 = OmniFindStrDeep(res, "created_world_id", 4);
                if (!w2) { const char* w3 = OmniFindStrDeep(res, "world_id", 4); if (w3) w2 = w3; }
                if (!w2) w2 = XuJStr(res, "world_id");
                if (w2 && w2[0]) world_id = w2;
            }
        }
    }
    cJSON_AddStringToObject(u, "type", "open_page");
    cJSON_AddStringToObject(u, "page", page);
    cJSON_AddStringToObject(u, "case_id", case_id);
    cJSON_AddStringToObject(u, "case_title", ctx->case_title);
    if (world_id[0]) cJSON_AddStringToObject(u, "world_id", world_id);
    cJSON_AddItemToArray(ui, u);
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddItemToObject(out, "ui", cJSON_Duplicate(ui, 1));
    cJSON_AddStringToObject(out, "page", page);
    cJSON_AddStringToObject(out, "world_id", world_id);
    cJSON_AddStringToObject(out, "message", !strcmp(page, "world") ? "已定位实景世界结果（请点击/自动打开）" : "已定位结果页面");
    cJSON_AddStringToObject(out, "reply", XuJStr(out, "message"));
    cJSON_Delete(ui);
    return out;
}

static int OmniUndoApply(cJSON* undo, const char* actor, int* undoneN, char* msg, int mcap) {
    const char* kind = XuJStr(undo, "kind");
    int n = 0;
    if (!undo || !cJSON_IsObject(undo) || !kind[0]) return 0;
    if (!strcmp(kind, "todos")) {
        cJSON* ids = cJSON_GetObjectItemCaseSensitive(undo, "ids");
        cJSON* it;
        cJSON_ArrayForEach(it, ids) {
            if (cJSON_IsString(it) && it->valuestring && it->valuestring[0]) {
                int ch = 0;
                DbRunEx("DELETE FROM agent_todos WHERE id=?", (const char*[]){ it->valuestring }, 1, &ch);
                if (ch > 0) {
                    n++;
                    Audit(actor, "OMNI_UNDO_TODO", "agent_todo", it->valuestring, "撤销中枢创建的待办");
                }
            }
        }
        if (msg) _snprintf(msg, (size_t)mcap, "已撤销 %d 条由中枢创建的待办", n);
    } else if (!strcmp(kind, "settings")) {
        cJSON* prev = cJSON_GetObjectItemCaseSensitive(undo, "prev");
        cJSON* it;
        if (prev && cJSON_IsObject(prev)) {
            for (it = prev->child; it; it = it->next) {
                if (it->string && cJSON_IsString(it)) {
                    OmniSettingSet(it->string, it->valuestring ? it->valuestring : "");
                    if (!strcmp(it->string, "paused")) InterlockedExchange(&g_omni_paused, atoi(it->valuestring ? it->valuestring : "0") ? 1 : 0);
                    n++;
                }
            }
        }
        if (n > 0) Audit(actor, "OMNI_UNDO_SETTINGS", "omni_settings", "", "恢复策略配置");
        if (msg) _snprintf(msg, (size_t)mcap, "已恢复 %d 项策略配置", n);
    } else if (!strcmp(kind, "file")) {
        const char* path = XuJStr(undo, "path");
        if (path[0] && strstr(path, "exports") && strstr(path, "omni_report_")) {
            wchar_t* wp = (wchar_t*)U82W_Alloc(path);
            if (wp) {
                if (DeleteFileW(wp)) n = 1;
                free(wp);
            }
        }
        if (n > 0) Audit(actor, "OMNI_UNDO_EXPORT", "file", path, "删除中枢导出的报告文件");
        if (msg) _snprintf(msg, (size_t)mcap, n ? "已删除导出的报告文件" : "未删除报告文件（不存在或非中枢导出）");
    } else if (!strcmp(kind, "photo3d")) {
        const char* jid = XuJStr(undo, "job_id");
        if (jid[0]) {
            cJSON* a = cJSON_CreateObject();
            char* js;
            cJSON* r;
            cJSON_AddStringToObject(a, "job_id", jid);
            cJSON_AddBoolToObject(a, "keep_model", 0);
            js = XzDataAction("scene.photo3d.delete", a);
            cJSON_Delete(a);
            r = js ? cJSON_Parse(js) : NULL;
            if (js) free(js);
            if (r && XuJBool(r, "ok", 0)) { n = 1; Audit(actor, "OMNI_UNDO_PHOTO3D", "photo3d", jid, "撤销照片重建任务"); }
            if (r) cJSON_Delete(r);
        }
        if (msg) _snprintf(msg, (size_t)mcap, n ? "已清理中枢发起的照片重建任务及其自动创建的世界/模型" : "照片重建任务清理失败或不存在");
    } else if (!strcmp(kind, "multi") || !strcmp(kind, "steps")) {
        cJSON* items = cJSON_GetObjectItemCaseSensitive(undo, "items");
        cJSON* it;
        int total = 0;
        cJSON_ArrayForEach(it, items) {
            char sub[200] = "";
            int sn = 0;
            if (OmniUndoApply(it, actor, &sn, sub, sizeof(sub))) total += sn;
        }
        n = total;
        if (msg) _snprintf(msg, (size_t)mcap, "已撤销 %d 项可逆操作", n);
    } else if (!strcmp(kind, "estop") || !strcmp(kind, "pause")) {
        OmniSettingSet("paused", "0");
        OmniSettingSet("estop", "0");
        InterlockedExchange(&g_omni_paused, 0);
        InterlockedExchange(&g_omni_estop, 0);
        n = 1;
        if (msg) _snprintf(msg, (size_t)mcap, "已解除暂停/急停");
    } else {
        if (msg) _snprintf(msg, (size_t)mcap, "该运行没有可撤销的写操作");
    }
    if (undoneN) *undoneN += n;
    return n > 0;
}

static cJSON* OmniUndoRunById(const char* prev_run_id, OmniRunCtx* curCtx) {
    cJSON* out = cJSON_CreateObject();
    OmniRunCtx prev;
    char msg[400] = "";
    int n = 0;
    if (!prev_run_id || !prev_run_id[0]) {
        cJSON_AddBoolToObject(out, "ok", 0);
        cJSON_AddStringToObject(out, "message", "没有可撤销的最近运行");
        cJSON_AddStringToObject(out, "reply", XuJStr(out, "message"));
        return out;
    }
    if (!OmniRunLoad(prev_run_id, &prev)) {
        cJSON_AddBoolToObject(out, "ok", 0);
        cJSON_AddStringToObject(out, "message", "未找到要撤销的运行记录");
        cJSON_AddStringToObject(out, "reply", XuJStr(out, "message"));
        return out;
    }
    if (cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(prev.undo, "items")) == 0 && !XuJStr(prev.undo, "kind")[0]) {
        /* 未汇总时从步骤中收集 undo */
        cJSON* stepsUndo = cJSON_CreateArray();
        cJSON* st;
        cJSON_ArrayForEach(st, prev.steps) {
            cJSON* u = cJSON_GetObjectItemCaseSensitive(st, "undo");
            if (u && cJSON_IsObject(u) && XuJStr(u, "kind")[0]) cJSON_AddItemToArray(stepsUndo, cJSON_Duplicate(u, 1));
        }
        cJSON_Delete(prev.undo);
        prev.undo = cJSON_CreateObject();
        cJSON_AddStringToObject(prev.undo, "kind", "multi");
        cJSON_AddItemToObject(prev.undo, "items", stepsUndo);
    }
    OmniUndoApply(prev.undo, curCtx ? curCtx->actor : prev.actor, &n, msg, sizeof(msg));
    {
        cJSON* undoRes = cJSON_CreateObject();
        cJSON_AddBoolToObject(out, "ok", n > 0 ? 1 : 0);
        cJSON_AddBoolToObject(out, "undone", n > 0 ? 1 : 0);
        cJSON_AddNumberToObject(out, "undone_count", n);
        cJSON_AddStringToObject(out, "prev_run_id", prev_run_id);
        cJSON_AddStringToObject(out, "message", msg[0] ? msg : "没有可撤销的写操作");
        cJSON_AddStringToObject(out, "reply", msg[0] ? msg : "没有可撤销的写操作");
        cJSON_AddItemToObject(out, "undo_result", undoRes);
    }
    Audit(curCtx ? curCtx->actor : prev.actor, "OMNI_UNDO", "omni_run", prev_run_id, msg);
    if (prev.case_id[0]) XuCaseEvent(prev.case_id, curCtx ? curCtx->actor : prev.actor, "OMNI_UNDO", msg);
    cJSON_AddStringToObject(prev.meta, "undone", "1");
    cJSON_AddStringToObject(prev.meta, "undone_at", "");
    {
        char* mjs = cJSON_PrintUnformatted(prev.meta);
        if (mjs) {
            DbRun("UPDATE omni_runs SET meta_json=? WHERE id=?", (const char*[]){ mjs, prev_run_id }, 2);
            free(mjs);
        }
    }
    XzOmniPublish("omni.undo", "execution", prev.case_id, curCtx ? curCtx->actor : prev.actor, "omni", prev_run_id, NULL);
    OmniCtxFree(&prev);
    return out;
}

/* ================================================================== */
/* 步骤执行                                                            */
/* ================================================================== */

static int OmniStepOkOf(cJSON* res) {
    cJSON* okv;
    if (!res || !cJSON_IsObject(res)) return 0;
    okv = cJSON_GetObjectItemCaseSensitive(res, "ok");
    if (okv) {
        if (cJSON_IsBool(okv)) return cJSON_IsTrue(okv) ? 1 : 0;
        if (cJSON_IsNumber(okv)) return okv->valuedouble != 0.0;
        if (cJSON_IsString(okv) && okv->valuestring) return (!strcmp(okv->valuestring, "true") || !strcmp(okv->valuestring, "1")) ? 1 : 0;
    }
    if (!XuJStr(res, "error")[0] && !XuJStr(res, "code")[0]) return 1;
    if (XuJStr(res, "message")[0] && !XuJStr(res, "error")[0]) return 1;
    return 0;
}

static int OmniStepExecOnce(OmniRunCtx* c, cJSON* step, cJSON* steps, cJSON** outResult,
                            char* errOut, int ecap, char* codeOut, int ccap, int* retryable) {
    const char* action = XuJStr(step, "action");
    cJSON* rawArgs = cJSON_GetObjectItemCaseSensitive(step, "args");
    cJSON* args = rawArgs ? cJSON_Duplicate(rawArgs, 1) : cJSON_CreateObject();
    cJSON* res = NULL;
    int ok = 0;
    *outResult = NULL;
    if (errOut && ecap) errOut[0] = 0;
    if (codeOut && ccap) codeOut[0] = 0;
    if (retryable) *retryable = 0;
    if (!args) args = cJSON_CreateObject();
    OmniSubstitute(args, steps, c->id, c->case_id, c->case_title, c->prev_run_id);
    if (!XuJStr(args, "case_id")[0] && c->case_id[0] && !OmniStarts(action, "host.")) {
        cJSON_AddStringToObject(args, "case_id", c->case_id);
    }
    if (!strcmp(action, "omni.internal.ask")) {
        const char* q = XuJStr(args, "question");
        if (!q[0]) q = XuJStr(args, "text");
        res = OmniAnswer(c->case_id[0] ? c->case_id : XuJStr(args, "case_id"), q, c->actor, XuJStr(args, "mode"));
        ok = OmniStepOkOf(res);
    } else if (!strcmp(action, "omni.internal.brief")) {
        res = OmniBuildBrief(c->case_id[0] ? c->case_id : XuJStr(args, "case_id"), c->actor, XuJStr(args, "trigger")[0] ? XuJStr(args, "trigger") : "omni",
                             XuJStr(args, "query"), 1, XuJInt(args, "push", 0), c->id);
        ok = OmniStepOkOf(res);
    } else if (!strcmp(action, "omni.internal.what_todo")) {
        res = OmniWhatToDo(c->case_id[0] ? c->case_id : XuJStr(args, "case_id"), c->actor, XuJStr(args, "query"));
        ok = OmniStepOkOf(res);
    } else if (!strcmp(action, "omni.internal.contradiction")) {
        res = OmniAnalyzeContradictions(c->case_id[0] ? c->case_id : XuJStr(args, "case_id"), c->actor);
        ok = OmniStepOkOf(res);
    } else if (!strcmp(action, "omni.internal.swarm_run")) {
        res = OmniSwarmRunInternal(c->case_id[0] ? c->case_id : XuJStr(args, "case_id"), c->actor, c->role, XuJStr(args, "goal"),
                                   XuJStr(args, "mode"), "omni");
        ok = OmniStepOkOf(res);
    } else if (!strcmp(action, "omni.internal.swarm_wait")) {
        res = OmniSwarmWait(args);
        ok = OmniStepOkOf(res);
        if (!ok && XuJStr(res, "code") && !strcmp(XuJStr(res, "code"), "E_TIMEOUT")) {
            /* 超时不阻断链路：标注为部分完成，继续后续专家 */
            cJSON_ReplaceItemInObjectCaseSensitive(res, "ok", cJSON_CreateTrue());
            cJSON_AddBoolToObject(res, "partial", 1);
            cJSON_AddStringToObject(res, "result_text_override", "蜂群研判仍在后台运行，已使用已有结果继续");
            ok = 1;
        }
    } else if (!strcmp(action, "omni.internal.surveil_recent")) {
        res = OmniSurveilRecent(args, c);
        ok = OmniStepOkOf(res);
    } else if (!strcmp(action, "omni.internal.todo_batch")) {
        res = OmniTodoBatch(args, c, steps);
        ok = OmniStepOkOf(res);
        if (!ok && !XuJStr(res, "code")[0]) { if (errOut) OmniCopy(errOut, (size_t)ecap, XuJStr(res, "message")); }
    } else if (!strcmp(action, "omni.internal.report_export")) {
        res = OmniReportExport(args, c, steps);
        ok = OmniStepOkOf(res);
    } else if (!strcmp(action, "omni.internal.photo3d_start")) {
        res = OmniPhoto3dStart(args, c, steps);
        ok = OmniStepOkOf(res);
    } else if (!strcmp(action, "omni.internal.photo3d_wait")) {
        res = OmniPhoto3dWait(args);
        ok = OmniStepOkOf(res);
        if (!ok && XuJStr(res, "code") && !strcmp(XuJStr(res, "code"), "E_TIMEOUT")) {
            if (retryable) *retryable = 0;
        }
    } else if (!strcmp(action, "omni.internal.open_result")) {
        res = OmniOpenResultInternal(args, c, steps);
        ok = OmniStepOkOf(res);
    } else if (!strcmp(action, "omni.internal.open_equip_hub")) {
        res = OmniOpenEquipHubInternal();
        ok = OmniStepOkOf(res);
    } else if (!strcmp(action, "omni.internal.settings_save")) {
        cJSON* undo = cJSON_CreateObject();
        res = OmniSettingsSaveInternal(args, c, undo);
        ok = OmniStepOkOf(res);
        if (ok) {
            /* 将 undo 暂存到 result 中由外层提取 */
            cJSON_AddItemToObject(res, "undo", cJSON_Duplicate(undo, 1));
        }
        cJSON_Delete(undo);
    } else if (!strcmp(action, "omni.internal.pause")) {
        res = OmniPauseResumeInternal(1, c);
        ok = OmniStepOkOf(res);
    } else if (!strcmp(action, "omni.internal.resume")) {
        res = OmniPauseResumeInternal(0, c);
        ok = OmniStepOkOf(res);
    } else if (!strcmp(action, "omni.internal.estop")) {
        res = OmniEstopInternal(c);
        ok = OmniStepOkOf(res);
    } else if (!strcmp(action, "omni.internal.undo")) {
        const char* prid = XuJStr(args, "prev_run_id");
        if (!prid[0]) prid = XuJStr(args, "run_id");
        if (!prid[0]) prid = c->prev_run_id;
        res = OmniUndoRunById(prid, c);
        ok = OmniStepOkOf(res);
    } else {
        char* js = XzDataAction(action, args);
        if (js) {
            res = cJSON_Parse(js);
            free(js);
            if (!res) { res = cJSON_CreateObject(); cJSON_AddBoolToObject(res, "ok", 0); cJSON_AddStringToObject(res, "message", "动作返回不是有效 JSON"); }
        } else {
            res = cJSON_CreateObject();
            cJSON_AddBoolToObject(res, "ok", 0);
            cJSON_AddStringToObject(res, "message", "未知或未实现的动作");
        }
        ok = OmniStepOkOf(res);
        if (ok && !strcmp(action, "host.act") && !strcmp(XuJStr(args, "op"), "find_file")) {
            cJSON* hres = OmniFindObjDeep(res, "result", 2);
            if (hres && cJSON_IsObject(hres) && !XuJBool(hres, "found", 1)) {
                ok = 0;
                OmniJsonSetBool(res, "ok", 0);
                OmniJsonSetStr(res, "code", "E_NOT_FOUND");
                OmniJsonSetStr(res, "message", "未找到匹配的文件/照片（宿主桌面扫描无结果；可创建/放入文件后重试）");
            }
        }
    }
    if (!res) { res = cJSON_CreateObject(); cJSON_AddBoolToObject(res, "ok", 0); cJSON_AddStringToObject(res, "message", "步骤执行失败（无返回）"); ok = 0; }
    if (!ok) {
        const char* msg = XuJStr(res, "message");
        if (!msg[0]) msg = XuJStr(res, "error");
        if (!msg[0]) msg = XuJStr(res, "reply");
        if (!msg[0]) msg = "执行失败";
        if (errOut) OmniClip(errOut, (size_t)ecap, msg, (size_t)(ecap > 1 ? ecap - 1 : 0));
        if (codeOut) OmniCopy(codeOut, (size_t)ccap, XuJStr(res, "code"));
        if (retryable && (XuJBool(res, "retryable", 0) || !strcmp(XuJStr(res, "code"), "E_THROTTLED") || !strcmp(XuJStr(res, "code"), "E_TIMEOUT")))
            *retryable = 1;
    }
    cJSON_Delete(args);
    *outResult = res;
    return ok;
}

static int OmniExecStep(OmniRunCtx* c, cJSON* step, cJSON* steps) {
    OmniDbg("step start id=%s action=%s", XuJStr(step,"id"), XuJStr(step,"action"));
    char started[32], finished[32], err[600] = "", code[64] = "";
    long long t0 = OmniNowMs();
    cJSON* res = NULL;
    cJSON* text;
    cJSON* undo;
    int ok = 0, attempt, retryCount = XuJInt(step, "retry_count", 0), retryable = 0;
    cJSON* oldUndo;
    NowStr(started, sizeof(started));
    cJSON_ReplaceItemInObjectCaseSensitive(step, "status", cJSON_CreateString("running"));
    cJSON_DeleteItemFromObjectCaseSensitive(step, "started_at");
    cJSON_AddStringToObject(step, "started_at", started);
    for (attempt = 0; attempt < 2; attempt++) {
        if (res) { cJSON_Delete(res); res = NULL; }
        err[0] = 0; code[0] = 0; retryable = 0;
        ok = OmniStepExecOnce(c, step, steps, &res, err, sizeof(err), code, sizeof(code), &retryable);
        OmniDbg("once returned ok=%d res=%p err=%s", ok, (void*)res, err);
        if (ok) break;
        if (retryable && attempt == 0 && retryCount < 1) {
            retryCount++;
            Sleep(450);
            continue;
        }
        break;
    }
    NowStr(finished, sizeof(finished));
    OmniJsonSetNum(step, "retry_count", retryCount);
    OmniJsonSetStr(step, "finished_at", finished);
    OmniJsonSetNum(step, "elapsed_ms", (double)(OmniNowMs() - t0));
    if (!ok) {
        cJSON_ReplaceItemInObjectCaseSensitive(step, "error", cJSON_CreateString(err[0] ? err : "执行失败"));
        if (code[0]) OmniJsonSetStr(step, "code", code);
        OmniStepSetResult(step, res);
        res = NULL;
        text = cJSON_CreateString(err[0] ? err : "执行失败");
        cJSON_ReplaceItemInObjectCaseSensitive(step, "result_text", text);
        cJSON_ReplaceItemInObjectCaseSensitive(step, "status", cJSON_CreateString(
            (!strcmp(code, "E_UNSUPPORTED") || !strcmp(code, "E_RBAC_FORBIDDEN") || !strcmp(code, "E_READONLY")) ? "unsupported" : "failed"));
        goto done;
    }
    {
        cJSON* override = cJSON_GetObjectItemCaseSensitive(res, "result_text_override");
        char* t = (override && cJSON_IsString(override) && override->valuestring[0]) ? _strdup(override->valuestring) : OmniStepResultText(XuJStr(step, "action"), res);
        cJSON_ReplaceItemInObjectCaseSensitive(step, "result_text", cJSON_CreateString(t ? t : ""));
        if (t) free(t);
    }
    OmniDbg("before setresult");
    OmniStepSetResult(step, res);
    res = NULL;
    OmniDbg("after setresult");
    /* 收集结果中的 ui / 引用 / 撤销 */
    OmniHarvestStepCitations(step, c->citations, c->refs, c->case_id);
    OmniDbg("after harvest");
    {
        cJSON* r = cJSON_GetObjectItemCaseSensitive(step, "result");
        cJSON* stepUi = cJSON_GetObjectItemCaseSensitive(step, "ui");
        cJSON* rui = r ? cJSON_GetObjectItemCaseSensitive(r, "ui") : NULL;
        if (rui && cJSON_IsArray(rui)) {
            cJSON* it;
            cJSON_ArrayForEach(it, rui) cJSON_AddItemToArray(stepUi, cJSON_Duplicate(it, 1));
        }
        oldUndo = cJSON_GetObjectItemCaseSensitive(step, "undo");
        if (oldUndo && cJSON_IsObject(oldUndo)) {
            cJSON* ru = r ? cJSON_GetObjectItemCaseSensitive(r, "undo") : NULL;
            if (ru && cJSON_IsObject(ru) && XuJStr(ru, "kind")[0]) {
                cJSON_ReplaceItemInObjectCaseSensitive(step, "undo", cJSON_Duplicate(ru, 1));
            }
        }
    }
    undo = cJSON_GetObjectItemCaseSensitive(step, "undo");
    if (!strcmp(XuJStr(step, "risk"), "write") || !strcmp(XuJStr(step, "risk"), "danger")) {
        cJSON* r = cJSON_GetObjectItemCaseSensitive(step, "result");
        int verified = 0;
        if (r) {
            if (cJSON_HasObjectItem(r, "verified")) verified = XuJBool(r, "verified", 0);
            else if (!strcmp(XuJStr(step, "action"), "omni.internal.todo_batch")) verified = XuJBool(r, "verified", 0);
            else if (!strcmp(XuJStr(step, "action"), "omni.internal.settings_save")) verified = XuJInt(r, "changed", 0) > 0;
            else if (!strcmp(XuJStr(step, "action"), "omni.internal.photo3d_start")) verified = XuJStr(r, "job_id")[0] != 0;
            else verified = 1;
        }
        cJSON_ReplaceItemInObjectCaseSensitive(step, "verified", cJSON_CreateBool(verified ? 1 : 0));
    } else {
        cJSON_ReplaceItemInObjectCaseSensitive(step, "verified", cJSON_CreateBool(1));
    }
    cJSON_ReplaceItemInObjectCaseSensitive(step, "error", cJSON_CreateString(""));
    cJSON_ReplaceItemInObjectCaseSensitive(step, "status", cJSON_CreateString("done"));
    (void)undo;
    OmniDbg("before done block");
done:
    {
        char tid[160];
        int seq = XuJInt(step, "seq", 0);
        const char* action = XuJStr(step, "action");
        cJSON* dep = cJSON_GetObjectItemCaseSensitive(step, "depends_on");
        char depbuf[160] = "";
        if (dep && cJSON_IsArray(dep) && cJSON_GetArraySize(dep) > 0) OmniCopy(depbuf, sizeof(depbuf), XuJStr(cJSON_GetArrayItem(dep, 0), ""));
        (void)depbuf;
        _snprintf(tid, sizeof(tid), "%s_%s", c->id, XuJStr(step, "id"));
        tid[sizeof(tid) - 1] = 0;
        cJSON_DeleteItemFromObjectCaseSensitive(step, "args_json");
        {
            cJSON* ta = cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(step, "args"), 1);
            cJSON* tr = cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(step, "result"), 1);
            cJSON* tu = cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(step, "undo"), 1);
            OmniSaveTaskRow(tid, c->id, seq, XuJStr(step, "role"), XuJStr(step, "expert"), XuJStr(step, "title"), action,
                            ta, depbuf, XuJStr(step, "status"), XuJStr(step, "risk"), XuJBool(step, "requires_confirm", 0),
                            tr, XuJStr(step, "result_text"), XuJStr(step, "error"), retryCount, tu,
                            started, finished, (long long)XuJNum(step, "elapsed_ms", 0), XuJBool(step, "verified", 0), NULL, 0);
            OmniDbg("task row saved");
            if (ta) cJSON_Delete(ta);
            if (tr) cJSON_Delete(tr);
            if (tu) cJSON_Delete(tu);
        }
    }
    OmniDbg("step end ok=%d", ok);
    if (res) cJSON_Delete(res);
    return ok;
}

/* 汇总运行结果与回复 */
static void OmniCompileResult(OmniRunCtx* c, const char* status) {
    cJSON* res;
    cJSON* items;
    cJSON* ui;
    cJSON* stepsUndo;
    int i, n = cJSON_GetArraySize(c->steps), pendingWrites = 0, failed = 0, writeN = 0, dangerN = 0, readN = 0;
    char reply[1600] = "";
    const char* answer = "";
    cJSON* brief = NULL, *report = NULL, *todos = NULL, *swarm = NULL, *contradictions = NULL, *health = NULL, *photo3d = NULL, *askConf = NULL;
    int refN;
    if (!c) return;
    if (c->result) cJSON_Delete(c->result);
    c->result = cJSON_CreateObject();
    res = c->result;
    items = cJSON_CreateArray();
    ui = cJSON_CreateArray();
    stepsUndo = cJSON_CreateArray();
    for (i = 0; i < n; i++) {
        cJSON* st = cJSON_GetArrayItem(c->steps, i);
        cJSON* stRes = cJSON_GetObjectItemCaseSensitive(st, "result");
        const char* stStatus = XuJStr(st, "status");
        const char* action = XuJStr(st, "action");
        const char* risk = XuJStr(st, "risk");
        cJSON* u = cJSON_GetObjectItemCaseSensitive(st, "undo");
        cJSON* stUi = cJSON_GetObjectItemCaseSensitive(st, "ui");
        if (!strcmp(risk, "danger")) dangerN++;
        else if (!strcmp(risk, "write")) writeN++;
        else readN++;
        if (!strcmp(stStatus, "awaiting_confirm")) pendingWrites++;
        if (!strcmp(stStatus, "failed") || !strcmp(stStatus, "unsupported")) failed++;
        if (stUi && cJSON_IsArray(stUi)) {
            cJSON* it2;
            cJSON_ArrayForEach(it2, stUi) OmniAddUiUnique(ui, it2);
        }
        if (u && cJSON_IsObject(u) && XuJStr(u, "kind")[0]) cJSON_AddItemToArray(stepsUndo, cJSON_Duplicate(u, 1));
        if (stRes) {
            cJSON* rui = cJSON_GetObjectItemCaseSensitive(stRes, "ui");
            if (rui && cJSON_IsArray(rui)) {
                cJSON* it2;
                cJSON_ArrayForEach(it2, rui) OmniAddUiUnique(ui, it2);
            }
            OmniExtractItems(stRes, items, 0);
        }
        if (!strcmp(action, "omni.internal.ask") && stRes) { answer = XuJStr(stRes, "answer"); askConf = cJSON_GetObjectItemCaseSensitive(stRes, "confidence"); }
        if (!strcmp(action, "omni.internal.brief") && stRes) brief = stRes;
        if (!strcmp(action, "omni.internal.report_export") && stRes) report = stRes;
        if (!strcmp(action, "omni.internal.todo_batch") && stRes) todos = stRes;
        if ((!strcmp(action, "omni.internal.swarm_run") || !strcmp(action, "omni.internal.swarm_wait")) && stRes) swarm = stRes;
        if (!strcmp(action, "omni.internal.contradiction") && stRes) contradictions = stRes;
        if (!strcmp(action, "case.health.compute") && stRes) health = stRes;
        if ((!strcmp(action, "omni.internal.photo3d_start") || !strcmp(action, "omni.internal.photo3d_wait")) && stRes) photo3d = stRes;
    }
    /* 去重 items（保持顺序） */
    {
        cJSON* uniq = cJSON_CreateArray();
        cJSON* it;
        cJSON_ArrayForEach(it, items) {
            const char* t = XuJStr(it, "title");
            int dup = 0;
            cJSON* x;
            if (!t[0]) continue;
            cJSON_ArrayForEach(x, uniq) if (!strcmp(XuJStr(x, "title"), t)) { dup = 1; break; }
            if (!dup) cJSON_AddItemToArray(uniq, cJSON_Duplicate(it, 1));
        }
        cJSON_Delete(items);
        items = uniq;
    }
    refN = cJSON_GetArraySize(c->refs);
    {
        double score = 0.5 + (refN > 0 ? 0.22 : 0) + (refN >= 4 ? 0.08 : 0) + (!strcmp(status, "done") ? 0.06 : 0.0);
        if (askConf && cJSON_IsObject(askConf)) {
            cJSON* lv = cJSON_GetObjectItemCaseSensitive(askConf, "level");
            cJSON* sc = cJSON_GetObjectItemCaseSensitive(askConf, "score");
            cJSON* rsn = cJSON_GetObjectItemCaseSensitive(askConf, "reason");
            if (lv) OmniJsonSetVal(c->confidence, "level", cJSON_Duplicate(lv, 1));
            if (sc) OmniJsonSetVal(c->confidence, "score", cJSON_Duplicate(sc, 1));
            if (rsn) OmniJsonSetVal(c->confidence, "reason", cJSON_Duplicate(rsn, 1));
        }
        if (!cJSON_HasObjectItem(c->confidence, "level")) {
            if (score > 0.9) score = 0.9;
            cJSON_AddStringToObject(c->confidence, "level", score >= 0.78 ? "high" : (score >= 0.6 ? "medium" : "low"));
            cJSON_AddNumberToObject(c->confidence, "score", score);
            cJSON_AddStringToObject(c->confidence, "reason", "本地规则/真实业务表结果，引用可追溯；确定性步骤为本地规则执行");
        }
    }
    cJSON_AddBoolToObject(res, "ok", (!strcmp(status, "done")) ? 1 : 0);
    cJSON_AddStringToObject(res, "run_id", c->id);
    cJSON_AddStringToObject(res, "case_id", c->case_id);
    cJSON_AddStringToObject(res, "case_title", c->case_title);
    cJSON_AddStringToObject(res, "intent", c->intent);
    cJSON_AddStringToObject(res, "status", status);
    cJSON_AddStringToObject(res, "utterance", c->utterance);
    cJSON_AddItemToObject(res, "items", cJSON_Duplicate(items, 1));
    cJSON_AddItemToObject(res, "findings", cJSON_Duplicate(items, 1));
    cJSON_AddItemToObject(res, "citations", cJSON_Duplicate(c->citations, 1));
    cJSON_AddItemToObject(res, "refs", cJSON_Duplicate(c->refs, 1));
    cJSON_AddItemToObject(res, "confidence", cJSON_Duplicate(c->confidence, 1));
    if (cJSON_GetArraySize(ui) > 0) cJSON_AddItemToObject(res, "ui", cJSON_Duplicate(ui, 1));
    else cJSON_AddItemToObject(res, "ui", cJSON_CreateArray());
    if (answer[0]) {
        cJSON_AddStringToObject(res, "answer", answer);
        cJSON_AddStringToObject(res, "method", XuJStr(cJSON_GetObjectItemCaseSensitive(res, "confidence"), "method"));
    }
    if (brief) {
        cJSON_AddItemToObject(res, "brief", cJSON_Duplicate(brief, 1));
        cJSON_AddStringToObject(res, "brief_id", XuJStr(brief, "brief_id"));
    }
    if (report) {
        cJSON_AddItemToObject(res, "report", cJSON_Duplicate(report, 1));
        cJSON_AddStringToObject(res, "report_path", XuJStr(report, "path"));
    }
    if (todos) {
        cJSON_AddItemToObject(res, "todos", cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(todos, "created"), 1));
        cJSON_AddNumberToObject(res, "todos_count", XuJInt(todos, "created_count", 0));
    }
    if (swarm) cJSON_AddItemToObject(res, "swarm", cJSON_Duplicate(swarm, 1));
    if (contradictions) {
        cJSON* ci = cJSON_GetObjectItemCaseSensitive(contradictions, "items");
        if (ci) cJSON_AddItemToObject(res, "contradictions", cJSON_Duplicate(ci, 1));
        cJSON_AddNumberToObject(res, "contradictions_count", cJSON_GetArraySize(ci));
    } else if (swarm) {
        cJSON* ci = cJSON_GetObjectItemCaseSensitive(swarm, "contradictions");
        if (ci && cJSON_IsArray(ci)) { cJSON_AddItemToObject(res, "contradictions", cJSON_Duplicate(ci, 1)); cJSON_AddNumberToObject(res, "contradictions_count", cJSON_GetArraySize(ci)); }
    }
    if (health) cJSON_AddItemToObject(res, "health", cJSON_Duplicate(health, 1));
    if (photo3d) cJSON_AddItemToObject(res, "photo3d", cJSON_Duplicate(photo3d, 1));
    if (swarm) {
        cJSON* ex = cJSON_GetObjectItemCaseSensitive(swarm, "experts");
        if (!ex) ex = OmniFindObjDeep(swarm, "experts", 2);
        if (ex) cJSON_AddItemToObject(res, "experts", cJSON_Duplicate(ex, 1));
    }
    if (cJSON_GetArraySize(stepsUndo) > 0) {
        cJSON* multi = cJSON_CreateObject();
        cJSON_AddStringToObject(multi, "kind", "multi");
        cJSON_AddItemToObject(multi, "items", cJSON_Duplicate(stepsUndo, 1));
        cJSON_Delete(c->undo);
        c->undo = multi;
    }
    cJSON_AddItemToObject(res, "undo", cJSON_Duplicate(c->undo, 1));
    cJSON_AddNumberToObject(res, "steps_total", n);
    cJSON_AddNumberToObject(res, "pending_confirm", pendingWrites);
    cJSON_AddNumberToObject(res, "failed_steps", failed);

    /* 回复文本 */
    if (!strcmp(status, "awaiting_confirm")) {
        XuBuf rb;
        int k;
        XuBufInit(&rb);
        XuBufAddF(&rb, "已生成可解释计划（共 %d 步：读/计算 %d，写 %d，危险 %d）。安全步骤已自动执行，以下写/危险操作等待确认：", n, readN, writeN, dangerN);
        for (k = 0; k < n; k++) {
            cJSON* st = cJSON_GetArrayItem(c->steps, k);
            if (!strcmp(XuJStr(st, "status"), "awaiting_confirm")) XuBufAddF(&rb, "「%s」", XuJStr(st, "title"));
        }
        XuBufAdd(&rb, "。");
        OmniCopy(reply, sizeof(reply), rb.p ? rb.p : "等待确认");
        XuBufFree(&rb);
    } else if (!strcmp(status, "denied")) {
        OmniCopy(reply, sizeof(reply), c->error[0] ? c->error : "权限不足：只读账号（viewer）不允许执行写操作");
    } else if (!strcmp(status, "failed")) {
        int k;
        char firstErr[400] = "";
        for (k = 0; k < n; k++) {
            cJSON* st = cJSON_GetArrayItem(c->steps, k);
            if (!strcmp(XuJStr(st, "status"), "failed") || !strcmp(XuJStr(st, "status"), "unsupported")) {
                _snprintf(firstErr, sizeof(firstErr), "「%s」%s", XuJStr(st, "title"),
                          XuJStr(st, "error")[0] ? XuJStr(st, "error") : "执行失败");
                break;
            }
        }
        _snprintf(reply, sizeof(reply), "执行失败：%s", firstErr[0] ? firstErr : (c->error[0] ? c->error : "未知错误"));
    } else if (!strcmp(status, "cancelled")) {
        OmniCopy(reply, sizeof(reply), "计划已取消，未执行的写操作不会生效。");
    } else {
        if (brief) {
            OmniCopy(reply, sizeof(reply), XuJStr(brief, "reply")[0] ? XuJStr(brief, "reply") : XuJStr(brief, "message"));
        } else if (report) {
            OmniCopy(reply, sizeof(reply), XuJStr(report, "reply")[0] ? XuJStr(report, "reply") : XuJStr(report, "message"));
        } else if (answer[0]) {
            OmniClip(reply, sizeof(reply), answer, 900);
        } else if (n == 1) {
            cJSON* st = cJSON_GetArrayItem(c->steps, 0);
            const char* t = XuJStr(st, "result_text");
            OmniCopy(reply, sizeof(reply), t[0] ? t : "已完成");
        } else {
            XuBuf rb;
            int k;
            XuBufInit(&rb);
            for (k = 0; k < n; k++) {
                cJSON* st = cJSON_GetArrayItem(c->steps, k);
                const char* t = XuJStr(st, "result_text");
                const char* s = XuJStr(st, "status");
                if (!strcmp(s, "skipped")) continue;
                XuBufAddF(&rb, "%s%s", rb.len ? "；" : "", t[0] ? t : XuJStr(st, "title"));
                if (rb.len > 900) break;
            }
            OmniClip(reply, sizeof(reply), rb.p ? rb.p : "已完成", 1000);
            XuBufFree(&rb);
        }
    }
    c->reply[0] = 0;
    OmniCopy(c->reply, sizeof(c->reply), reply[0] ? reply : "已完成");
    cJSON_AddStringToObject(res, "reply", c->reply);
    cJSON_AddStringToObject(res, "message", c->reply);
    cJSON_Delete(items);
    cJSON_Delete(ui);
    cJSON_Delete(stepsUndo);
}

/* 依赖是否满足：所有 depends_on 步骤必须 done */
static int OmniStepDepsSatisfied(cJSON* step, cJSON* steps, int* depFailed) {
    cJSON* deps = cJSON_GetObjectItemCaseSensitive(step, "depends_on");
    cJSON* it;
    if (depFailed) *depFailed = 0;
    if (!deps || !cJSON_IsArray(deps)) return 1;
    cJSON_ArrayForEach(it, deps) {
        cJSON* ds;
        if (!cJSON_IsString(it) || !it->valuestring[0]) continue;
        ds = OmniStepsFind(steps, it->valuestring);
        if (!ds) continue;
        {
            const char* s = XuJStr(ds, "status");
            if (!strcmp(s, "done")) continue;
            if (!strcmp(s, "failed") || !strcmp(s, "unsupported") || !strcmp(s, "denied") || !strcmp(s, "cancelled")) {
                if (depFailed) *depFailed = 1;
            }
            return 0;
        }
    }
    return 1;
}

/* 执行整条运行：安全步骤自动执行，写/危险步骤等待确认；支持 confirmAll */
static void OmniExecRun(OmniRunCtx* c, int confirmAll) {
    int i, n = cJSON_GetArraySize(c->steps);
    int awaiting = 0, failed = 0, pendingDep = 0;
    long long t0 = OmniNowMs();
    char status[32] = "done";
    if (OmniEstopActive()) {
        int allow = 0, si;
        for (si = 0; si < n; si++) {
            cJSON* st0 = cJSON_GetArrayItem(c->steps, si);
            if (!strcmp(XuJStr(st0, "action"), "omni.internal.resume") || !strcmp(XuJStr(st0, "action"), "omni.internal.estop_clear")) { allow = 1; break; }
        }
        if (!allow) {
            OmniCopy(c->error, sizeof(c->error), "急停生效中：禁止执行中枢计划，请先恢复（omni.resume）");
            OmniJsonSetStr(c->meta, "status", "blocked");
            OmniCompileResult(c, "denied");
            OmniRunPersist(c, "denied", 0, OmniNowMs() - t0);
            return;
        }
    }
    for (i = 0; i < n; i++) {
        cJSON* st = cJSON_GetArrayItem(c->steps, i);
        const char* s = XuJStr(st, "status");
        int depFailed = 0;
        if (!strcmp(s, "done") || !strcmp(s, "skipped") || !strcmp(s, "cancelled")) continue;
        if (!strcmp(s, "failed")) { failed = 1; continue; }
        if (!strcmp(s, "unsupported")) { failed = 1; continue; }
        if (!OmniStepDepsSatisfied(st, c->steps, &depFailed)) {
            if (depFailed) {
                if (XuJBool(st, "continue_on_error", 0)) { cJSON_ReplaceItemInObjectCaseSensitive(st, "status", cJSON_CreateString("skipped")); continue; }
                pendingDep++;
            } else {
                pendingDep++;
            }
            continue;
        }
        if (!strcmp(s, "awaiting_confirm") || !strcmp(s, "pending")) {
            int req = XuJBool(st, "requires_confirm", 0);
            if (req && !confirmAll) {
                cJSON_ReplaceItemInObjectCaseSensitive(st, "status", cJSON_CreateString("awaiting_confirm"));
                awaiting++;
                continue;
            }
            if (confirmAll) {
                /* 确认阶段不再重复询问 */
                if (req) cJSON_ReplaceItemInObjectCaseSensitive(st, "requires_confirm", cJSON_CreateBool(0));
            }
            if (!OmniExecStep(c, st, c->steps)) {
                if (XuJBool(st, "continue_on_error", 0)) {
                    cJSON_ReplaceItemInObjectCaseSensitive(st, "status", cJSON_CreateString("skipped"));
                    continue;
                }
                failed = 1;
                if (!confirmAll) break; /* 自动阶段遇失败立即停止，等待重试 */
            }
            continue;
        }
        /* running 等遗留状态重新尝试 */
        if (!OmniExecStep(c, st, c->steps)) {
            if (XuJBool(st, "continue_on_error", 0)) {
                cJSON_ReplaceItemInObjectCaseSensitive(st, "status", cJSON_CreateString("skipped"));
                continue;
            }
            failed = 1;
            if (!confirmAll) break;
        }
    }
    if (failed) OmniCopy(status, sizeof(status), "failed");
    else if (awaiting) OmniCopy(status, sizeof(status), "awaiting_confirm");
    else if (pendingDep) {
        /* 还有等待依赖的步骤但没有任何待确认/失败：若依赖因失败被跳过，则标 skipped */
        int k;
        for (k = 0; k < n; k++) {
            cJSON* st = cJSON_GetArrayItem(c->steps, k);
            if (!strcmp(XuJStr(st, "status"), "pending")) {
                int df = 0;
                if (!OmniStepDepsSatisfied(st, c->steps, &df) && df) cJSON_ReplaceItemInObjectCaseSensitive(st, "status", cJSON_CreateString("skipped"));
            }
        }
        OmniCopy(status, sizeof(status), "done");
    }
    else OmniCopy(status, sizeof(status), "done");
    OmniJsonSetStr(c->meta, "status", status);
    OmniDbg("compile begin status=%s", status);
    OmniCompileResult(c, status);
    OmniDbg("compile end reply_len=%d", (int)strlen(c->reply));
    OmniRunPersist(c, status, 0, OmniNowMs() - t0);
    OmniDbg("persist done status=%s", status);
    if (!strcmp(status, "done")) {
        Audit(c->actor, "OMNI_RUN_DONE", "omni_run", c->id, c->intent);
        if (c->case_id[0]) XuCaseEvent(c->case_id, c->actor, "OMNI_RUN", c->utterance[0] ? c->utterance : c->intent);
    } else if (!strcmp(status, "failed")) {
        Audit(c->actor, "OMNI_RUN_FAILED", "omni_run", c->id, c->error);
    }
}

/* ================================================================== */
/* 全能语义路由器                                                      */
/* ================================================================== */

static void OmniTrim(char* s) {
    char* p = s;
    size_t l;
    if (!s) return;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    l = strlen(s);
    while (l > 0 && (s[l - 1] == ' ' || s[l - 1] == '\t' || s[l - 1] == '\r' || s[l - 1] == '\n')) s[--l] = 0;
}

static int OmniSplitClauses(const char* text, char out[][512], int max) {
    static const char* seps[] = { "。", "；", ";", "，", ",", "\n", "\r", "然后", "接着", "并且",
                                  "再生成", "再导出", "再把", "再转", "再打开", "同时", NULL };
    static const char* andVerbs[] = { "导出", "生成", "转", "把", "打开", "分析", "创建", "保存", "同步", "发送", "记录", "通知", "继续", NULL };
    const char* p = text ? text : "";
    int n = 0;
    while (*p && n < max) {
        const char* best = NULL;
        const char* bestSep = NULL;
        int i;
        for (i = 0; seps[i]; i++) {
            const char* q = strstr(p, seps[i]);
            if (q && (!best || q < best)) { best = q; bestSep = seps[i]; }
        }
        /* “并+动词”也作为连接词切分（避免误切“并案/并且”） */
        {
            const char* qa = strstr(p, "并");
            while (qa) {
                const char* nx = qa + 3;
                int hit = 0;
                for (i = 0; andVerbs[i]; i++) if (!strncmp(nx, andVerbs[i], strlen(andVerbs[i]))) { hit = 1; break; }
                if (hit) {
                    if (!best || qa < best) { best = qa; bestSep = "并"; }
                    break;
                }
                qa = strstr(qa + 3, "并");
            }
        }
        {
            size_t len = best ? (size_t)(best - p) : strlen(p);
            if (len > 0) {
                char seg[512];
                size_t cl = len < sizeof(seg) - 1 ? len : sizeof(seg) - 1;
                memcpy(seg, p, cl); seg[cl] = 0;
                OmniTrim(seg);
                if (seg[0]) {
                    OmniCopy(out[n], 512, seg);
                    n++;
                }
            }
            if (!best) break;
            p = best + strlen(bestSep);
        }
    }
    return n;
}

static const char* OmniPrevRunIdFor(const char* session_id, const char* actor, char* out, size_t cap) {
    char* r;
    if (out && cap) out[0] = 0;
    if (session_id && session_id[0]) {
        r = DbScalar("SELECT id FROM omni_runs WHERE session_id=? AND kind IN ('route','swarm','brief') ORDER BY rowid DESC LIMIT 1",
                     (const char*[]){ session_id }, 1);
    } else {
        r = DbScalar("SELECT id FROM omni_runs WHERE actor=? AND kind IN ('route','swarm','brief') ORDER BY rowid DESC LIMIT 1",
                     (const char*[]){ actor ? actor : "admin" }, 1);
    }
    if (r && r[0]) {
        if (out) OmniCopy(out, cap, r);
        free(r);
        return out;
    }
    free(r);
    return "";
}

static void OmniRemoveToken(char* s, const char* tok) {
    size_t tl;
    char* p;
    if (!s || !tok || !tok[0]) return;
    tl = strlen(tok);
    while ((p = strstr(s, tok)) != NULL) {
        memmove(p, p + tl, strlen(p + tl) + 1);
    }
}

static char* OmniCleanQuery(const char* text, const char* const* tokens, int nt) {
    char buf[512];
    int i;
    OmniCopy(buf, sizeof(buf), text ? text : "");
    for (i = 0; i < nt; i++) OmniRemoveToken(buf, tokens[i]);
    OmniTrim(buf);
    /* 连续空格压缩 */
    {
        char out[512];
        size_t j = 0;
        const char* p = buf;
        int sp = 0;
        while (*p && j < sizeof(out) - 1) {
            if (*p == ' ' || *p == '	' || *p == ',' || ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBC && (unsigned char)p[2] == 0x8C)) { sp = 1; if (*p == ' ' || *p == '	' || *p == ',') p++; else p += 3; continue; }
            if (sp && j > 0) out[j++] = ' ';
            out[j++] = *p++;
            sp = 0;
        }
        out[j] = 0;
        OmniCopy(buf, sizeof(buf), out);
    }
    return _strdup(buf);
}

static void OmniRiskSummary(cJSON* steps, cJSON* plan) {
    cJSON* it;
    int reads = 0, writes = 0, dangers = 0, req = 0, maxR = 0;
    cJSON* rs = cJSON_CreateObject();
    cJSON_ArrayForEach(it, steps) {
        int r = OmniRiskRank(XuJStr(it, "risk"));
        if (r > maxR) maxR = r;
        if (r >= 3) dangers++;
        else if (r == 2) writes++;
        else reads++;
        if (XuJBool(it, "requires_confirm", 0)) req++;
    }
    cJSON_AddNumberToObject(rs, "reads", reads);
    cJSON_AddNumberToObject(rs, "writes", writes);
    cJSON_AddNumberToObject(rs, "dangers", dangers);
    cJSON_AddNumberToObject(rs, "requires_confirm", req);
    cJSON_AddItemToObject(plan, "risk_summary", rs);
    OmniJsonSetStr(plan, "risk", OmniRiskName(maxR));
    OmniJsonSetNum(plan, "requires_confirm", req > 0 ? 1 : 0);
}

static int OmniHasAny(const char* t, ...) {
    va_list ap;
    const char* s;
    va_start(ap, t);
    while ((s = va_arg(ap, const char*)) != NULL) {
        if (OmniContains(t, s)) { va_end(ap); return 1; }
    }
    va_end(ap);
    return 0;
}

static void OmniBuildClause(OmniRunCtx* c, const char* clause, const char* fulltext, cJSON* ent, const char* mode,
                            cJSON* steps, int* seq, char* lastStepId, char* lastProducerId, char* lastKind, char* lastPhotoWaitId) {
    char prevId[24] = "";
    const char* cid = c->case_id;
    const char* clauseT = clause ? clause : "";
    int isPhoto = (OmniContains(clauseT, "照片重建") || OmniContains(clauseT, "三维重建") || OmniContains(clauseT, "3D重建") ||
                   OmniContains(clauseT, "3d重建") || OmniContains(clauseT, "照片3D") || OmniContains(clauseT, "照片三维") ) &&
                  !OmniContains(clauseT, "世界生成");
    int isFindPhoto = ((OmniContains(clauseT, "照片") || OmniContains(clauseT, "图片")) &&
                      (OmniContains(clauseT, "桌面") || OmniContains(clauseT, "电脑") || OmniContains(clauseT, "最新") || OmniContains(clauseT, "找")) &&
                      !isPhoto && !OmniContains(clauseT, "重建")) ||
                      (OmniContains(clauseT, "文件") && (OmniContains(clauseT, "桌面") || OmniContains(clauseT, "电脑")) && OmniContains(clauseT, "找") && !isPhoto);
    int isOpenResult = OmniHasAny(clauseT, "打开结果", "打开世界", "打开重建", "打开3D", "打开三维", "打开实景", NULL);
    int isTodo = OmniHasAny(clauseT, "转待办", "转成待办", "转为待办", "新建待办", "创建待办", "加个待办", "加待办", "生成待办", "变成待办", NULL);
    int isExplicitTodo = OmniHasAny(clauseT, "新建待办", "创建待办", "添加待办", "加个待办", "加待办", NULL) && isTodo;
    int isReport = OmniHasAny(clauseT, "导出报告", "生成报告", "导出研判报告", "导出简报", NULL) || (OmniContains(clauseT, "导出") && OmniContains(clauseT, "报告"));
    int isBrief = OmniHasAny(clauseT, "今日简报", "今日案件简报", "案件简报", "生成简报", "每日简报", "今日要务", "晨会简报", NULL) ||
                  (OmniContains(clauseT, "简报") && !OmniContains(clauseT, "脑") && !OmniContains(clauseT, "自主大脑"));
    int isWhatTodo = OmniHasAny(clauseT, "我该做什么", "该做什么", "下一步做什么", "今天要做什么", "有什么要处理", "下一步干什么", NULL);
    int isSwarm = OmniContains(clauseT, "蜂群") || OmniContains(clauseT, "专家会诊");
    int isHealth = OmniHasAny(clauseT, "健康度", "体检", "风险体检", NULL);
    int isLink = OmniHasAny(clauseT, "串并", "并案", "跨案", "相似案件", NULL);
    int isSandbox = OmniHasAny(clauseT, "沙盘", "推演", NULL) || (OmniContains(clauseT, "假设") && OmniContains(clauseT, "如果")) || (OmniContains(clauseT, "如果") && OmniContains(clauseT, "会怎样"));
    int isMemory = OmniContains(clauseT, "记忆") || OmniContains(clauseT, "回忆") || OmniHasAny(clauseT, "检索", "搜索记忆", NULL);
    int isBrain = OmniContains(clauseT, "自主大脑") || OmniContains(clauseT, "侦查大脑") || (OmniContains(clauseT, "大脑") && (OmniContains(clauseT, "计划") || OmniContains(clauseT, "简报") || OmniContains(clauseT, "运行") || OmniContains(clauseT, "状态") || OmniContains(clauseT, "回滚")));
    int isSystem = OmniHasAny(clauseT, "急停", "暂停自主", "暂停中枢", "恢复自主", "恢复中枢", "自主中枢", "主动简报", "自动简报", "蜂群自动", "自动蜂群", "策略配置", "设置策略", NULL);
    int isSurveil = (OmniContains(clauseT, "监控") || (OmniContains(clauseT, "视频") && (OmniContains(clauseT, "分析") || OmniContains(clauseT, "上传"))) || OmniContains(clauseT, "录像")) && !isMemory;
    int isQAsk = OmniHasAny(clauseT, "有哪些", "有什么", "有没有", "是什么", "为什么", "多少", "是否", "怎么", "如何", NULL);
    int isContradiction = (OmniHasAny(clauseT, "时间线比对", "比对", "对比", "不一致", NULL) ||
                           ((OmniContains(clauseT, "矛盾") || OmniContains(clauseT, "口供")) && !isQAsk)) && !isTodo;
    int isHostCtl = OmniHasAny(clauseT, "桌面", "电脑", "屏幕", "窗口", "剪贴板", "音量", "截图", "截屏", "执行命令", "宿主", "打开应用", "打开软件", "打开网址", NULL);
    int isAsk = OmniHasAny(clauseT, "全案问答", "一问全知", "为什么", "有哪些", "有什么", "有没有", "是否", "多少", "什么时候", "如何", "怎么", "总结", "分析一下", "说说", "进展", "情况", "谁", "哪里", "在哪", "缺什么", "风险", "建议", "下一步", NULL);
    int isHelp = OmniHasAny(clauseT, "你能做什么", "帮助", "怎么用", "功能", NULL);
    int isEquipVerb = OmniHasAny(clauseT, "打开", "进入", "查看", "看看", "列出", "显示", "管理", "调度", "登记", "巡检", "界面", "中枢", "台账", "列表", "状态", "装备", "设备", NULL);
    int isEquipName = OmniHasAny(clauseT, "警用装备", "装备中枢", "装备智能中枢", "装备管理", "警用设备", "无人机", "机器狗", "无人船", "布控球", "执法记录仪", "生命探测仪", "热成像", "AR眼镜", "电子脚环", "对讲机", "警车", "移动指挥车", "酒精检测仪", "毒品检测", "爆炸物检测", "手机取证", "UWB", "警务通", "PDA", NULL);
    int isEquipHub = (isEquipName || (OmniContains(clauseT, "装备") && isEquipVerb) || (OmniContains(clauseT, "设备") && isEquipVerb)) &&
                     (isEquipVerb || OmniHasAny(clauseT, "警用装备", "装备中枢", "装备智能中枢", NULL)) &&
                     !isTodo && !isPhoto && !isFindPhoto && !isSurveil;
    cJSON* st;

    /* ---- 系统/策略控制（优先于宿主“关闭/打开”） ---- */
    if (isSystem) {
        if (OmniContains(clauseT, "急停") || OmniContains(clauseT, "停止所有") || OmniContains(clauseT, "全部停止")) {
            st = OmniNewStep(steps, seq, "急停：停止后台自主调度与专家协同", "安全", "security", "omni.internal.estop", cJSON_CreateObject(), "danger", 0, lastStepId);
            _snprintf(lastStepId, 24, "%s", XuJStr(st, "id")); OmniCopy(lastKind, 24, "system");
            return;
        }
        if ((OmniContains(clauseT, "暂停")) || (OmniContains(clauseT, "停止") && (OmniContains(clauseT, "自主") || OmniContains(clauseT, "中枢")))) {
            st = OmniNewStep(steps, seq, "暂停自主中枢（后台主动预计算停止，可恢复）", "执行", "omni", "omni.internal.pause", cJSON_CreateObject(), "write", 1, lastStepId);
            _snprintf(lastStepId, 24, "%s", XuJStr(st, "id")); OmniCopy(lastKind, 24, "system");
            return;
        }
        if (OmniContains(clauseT, "恢复") || (OmniContains(clauseT, "开启") && (OmniContains(clauseT, "自主") || OmniContains(clauseT, "中枢")))) {
            st = OmniNewStep(steps, seq, "恢复自主中枢（解除暂停/急停）", "执行", "omni", "omni.internal.resume", cJSON_CreateObject(), "write", 1, lastStepId);
            _snprintf(lastStepId, 24, "%s", XuJStr(st, "id")); OmniCopy(lastKind, 24, "system");
            return;
        }
        {
            int off = OmniContains(clauseT, "关闭") || OmniContains(clauseT, "停止") || OmniContains(clauseT, "禁用");
            cJSON* a = cJSON_CreateObject();
            char tt[200] = "更新自主中枢策略（需确认）";
            if (OmniContains(clauseT, "主动简报") || OmniContains(clauseT, "自动简报") || OmniContains(clauseT, "简报推送")) {
                cJSON_AddBoolToObject(a, "auto_brief", off ? 0 : 1);
                cJSON_AddBoolToObject(a, "auto_push", off ? 0 : 1);
                _snprintf(tt, sizeof(tt), "%s主动简报/推送策略", off ? "关闭" : "开启");
            } else if (OmniContains(clauseT, "蜂群自动") || OmniContains(clauseT, "自动蜂群")) {
                cJSON_AddBoolToObject(a, "auto_swarm", off ? 0 : 1);
                _snprintf(tt, sizeof(tt), "%s自动蜂群策略", off ? "关闭" : "开启");
            } else if (OmniContains(clauseT, "自动")) {
                cJSON_AddBoolToObject(a, "enabled", off ? 0 : 1);
                _snprintf(tt, sizeof(tt), "%s自主中枢", off ? "关闭" : "开启");
            } else {
                /* 只查询策略 */
                cJSON_Delete(a);
                st = OmniNewStep(steps, seq, "查看自主中枢策略", "感知", "omni", "omni.status", cJSON_CreateObject(), "read", 0, lastStepId);
                _snprintf(lastStepId, 24, "%s", XuJStr(st, "id")); OmniCopy(lastKind, 24, "system");
                return;
            }
            st = OmniNewStep(steps, seq, tt, "执行", "omni", "omni.internal.settings_save", a, "write", 1, lastStepId);
            _snprintf(lastStepId, 24, "%s", XuJStr(st, "id")); OmniCopy(lastKind, 24, "system");
            return;
        }
    }

    /* ---- 警用装备智能中枢（打开界面） ---- */
    if (isEquipHub) {
        st = OmniNewStep(steps, seq, "打开警用装备智能中枢（21 类装备 · 语义调度 · 蜂群任务 · 健康巡检）", "界面", "omni", "omni.internal.open_equip_hub", cJSON_CreateObject(), "read", 0, lastStepId);
        _snprintf(lastStepId, 24, "%s", XuJStr(st, "id")); OmniCopy(lastKind, 24, "equip");
        return;
    }

    /* ---- 待办 ---- */
    if (isTodo) {
        if (isExplicitTodo) {
            const char* title = clauseT;
            char ttl[360] = "";
            const char* colon = strstr(clauseT, "：");
            if (!colon) colon = strchr(clauseT, ':');
            if (colon) OmniClip(ttl, sizeof(ttl), colon + (colon[0] == ':' ? 1 : 3), 300);
            else {
                const char* p = clauseT;
                static const char* pre[] = { "帮我新建待办", "帮我创建待办", "新建待办", "创建待办", "添加待办", "加个待办", "加待办", NULL };
                int i;
                for (i = 0; pre[i]; i++) { const char* q = strstr(p, pre[i]); if (q) { p = q + strlen(pre[i]); break; } }
                OmniTrim((char*)p);
                OmniClip(ttl, sizeof(ttl), p, 300);
                if (!ttl[0]) OmniClip(ttl, sizeof(ttl), clauseT, 300);
            }
            OmniTrim(ttl);
            {
                cJSON* a = cJSON_CreateObject();
                cJSON* items = cJSON_CreateArray();
                cJSON* it = cJSON_CreateObject();
                cJSON_AddStringToObject(it, "title", ttl[0] ? ttl : "中枢待办");
                cJSON_AddStringToObject(it, "detail", "来自自然语言指令");
                cJSON_AddStringToObject(it, "severity", "medium");
                cJSON_AddItemToArray(items, it);
                cJSON_AddStringToObject(a, "case_id", cid);
                cJSON_AddNumberToObject(a, "count", 1);
                cJSON_AddItemToObject(a, "items", items);
                st = OmniNewStep(steps, seq, "新建待办（需确认写入）", "执行", "executor", "omni.internal.todo_batch", a, "write", 1, lastStepId);
                _snprintf(lastStepId, 24, "%s", XuJStr(st, "id")); OmniCopy(lastKind, 24, "todo");
            }
            return;
        }
        {
            int cnt = OmniParseCountInText(clauseT, 3);
            cJSON* a = cJSON_CreateObject();
            const char* prefix = "【中枢】";
            char stepTitle[220];
            if (OmniContains(clauseT, "第一条") || OmniContains(clauseT, "第1条") || OmniContains(clauseT, "第一个")) cnt = 1;
            if (!strcmp(lastKind, "contradiction")) prefix = "【中枢·矛盾】";
            else if (!strcmp(lastKind, "swarm")) prefix = "【中枢·蜂群】";
            else if (!strcmp(lastKind, "health")) prefix = "【中枢·缺口】";
            else if (!strcmp(lastKind, "system")) prefix = "【中枢】";
            cJSON_AddStringToObject(a, "case_id", cid);
            cJSON_AddNumberToObject(a, "count", cnt);
            cJSON_AddStringToObject(a, "title_prefix", prefix);
            if (lastProducerId[0]) cJSON_AddStringToObject(a, "source_step", lastProducerId);
            if (c->prev_run_id[0]) cJSON_AddStringToObject(a, "source_run", c->prev_run_id);
            _snprintf(stepTitle, sizeof(stepTitle), "将%s前 %d 条转成待办（需确认写入）",
                      lastProducerId[0] || c->prev_run_id[0] ? "结果中的" : "", cnt);
            stepTitle[sizeof(stepTitle) - 1] = 0;
            st = OmniNewStep(steps, seq, stepTitle, "执行", "executor", "omni.internal.todo_batch", a, "write", 1, lastStepId);
            _snprintf(lastStepId, 24, "%s", XuJStr(st, "id"));
            OmniCopy(lastKind, 24, "todo");
        }
        return;
    }

    /* ---- 报告导出 ---- */
    if (isReport) {
        cJSON* a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "case_id", cid);
        cJSON_AddStringToObject(a, "title", OmniContains(clauseT, "简报") ? "今日简报导出" : "全能中枢报告");
        if (lastProducerId[0]) cJSON_AddStringToObject(a, "source_step", lastProducerId);
        else if (lastStepId[0]) cJSON_AddStringToObject(a, "source_step", lastStepId);
        st = OmniNewStep(steps, seq, "导出 Markdown 报告（含步骤/发现/引用）", "执行", "executor", "omni.internal.report_export", a, "write", 0, lastStepId);
        _snprintf(lastStepId, 24, "%s", XuJStr(st, "id")); OmniCopy(lastKind, 24, "report");
        return;
    }

    /* ---- 今日简报 ---- */
    if (isBrief) {
        cJSON* a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "case_id", cid);
        cJSON_AddStringToObject(a, "query", fulltext);
        cJSON_AddStringToObject(a, "trigger", "omni");
        cJSON_AddNumberToObject(a, "push", 0);
        st = OmniNewStep(steps, seq, "生成今日案件简报（真实数据 + 引用，本地规则）", "检索", "omni", "omni.internal.brief", a, "compute", 0, lastStepId);
        _snprintf(lastStepId, 24, "%s", XuJStr(st, "id")); OmniCopy(lastKind, 24, "brief");
        return;
    }
    if (isWhatTodo) {
        cJSON* a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "case_id", cid);
        cJSON_AddStringToObject(a, "query", clauseT);
        st = OmniNewStep(steps, seq, "梳理「我该做什么」：超期期限/体检缺口/待办/监控蜂群空缺", "分析", "omni", "omni.internal.what_todo", a, "read", 0, lastStepId);
        _snprintf(lastStepId, 24, "%s", XuJStr(st, "id")); OmniCopy(lastKind, 24, "whattodo");
        /* what_todo 结果含 items 但非待办源时不应被自动用于转待办？可以允许 */
        OmniCopy(lastProducerId, 24, XuJStr(st, "id"));
        return;
    }

    /* ---- 蜂群 ---- */
    if (isSwarm) {
        char id1[24], id2[24], id3[24];
        cJSON* a1 = cJSON_CreateObject();
        cJSON_AddStringToObject(a1, "case_id", cid);
        cJSON_AddStringToObject(a1, "mode", "fast");
        cJSON_AddBoolToObject(a1, "no_ai", 1);
        cJSON_AddStringToObject(a1, "trigger", "omni");
        cJSON_AddStringToObject(a1, "focus", clauseT);
        st = OmniNewStep(steps, seq, "启动既有蜂群研判（case.swarm.analyze，后台并行）", "分析", "swarm", "case.swarm.analyze", a1, "compute", 0, lastStepId);
        cJSON_AddBoolToObject(st, "continue_on_error", 1);
        OmniCopy(id1, sizeof(id1), XuJStr(st, "id"));
        {
            cJSON* a2 = cJSON_CreateObject();
            char ref[64];
            _snprintf(ref, sizeof(ref), "$%s.run_id", id1); ref[sizeof(ref) - 1] = 0;
            cJSON_AddStringToObject(a2, "run_id", ref);
            cJSON_AddNumberToObject(a2, "timeout_ms", 6000);
            st = OmniNewStep(steps, seq, "等待蜂群研判结果（超时则用已有结果继续）", "分析", "swarm", "omni.internal.swarm_wait", a2, "read", 0, id1);
            cJSON_AddBoolToObject(st, "continue_on_error", 1);
            OmniCopy(id2, sizeof(id2), XuJStr(st, "id"));
        }
        {
            cJSON* a3 = cJSON_CreateObject();
            cJSON_AddStringToObject(a3, "case_id", cid);
            cJSON_AddStringToObject(a3, "goal", clauseT);
            cJSON_AddStringToObject(a3, "mode", "fast");
            st = OmniNewStep(steps, seq, "自主蜂群协同：安全/感知/检索/分析/矛盾/推演/验证并行接力", "推演", "swarm", "omni.internal.swarm_run", a3, "compute", 0, id2);
            OmniCopy(id3, sizeof(id3), XuJStr(st, "id"));
        }
        OmniCopy(lastStepId, 24, id3);
        OmniCopy(lastProducerId, 24, id3);
        OmniCopy(lastKind, 24, "swarm");
        return;
    }

    /* ---- 健康度 ---- */
    if (isHealth) {
        cJSON* a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "case_id", cid);
        st = OmniNewStep(steps, seq, "案件健康度体检（10 维可解释评分 + 缺口清单）", "分析", "health", "case.health.compute", a, "compute", 0, lastStepId);
        _snprintf(lastStepId, 24, "%s", XuJStr(st, "id"));
        snprintf(lastProducerId, 24, "%s", XuJStr(st, "id"));
        OmniCopy(lastKind, 24, "health");
        return;
    }

    /* ---- 跨案串并 ---- */
    if (isLink) {
        cJSON* a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "case_id", cid);
        cJSON_AddStringToObject(a, "trigger", "omni");
        st = OmniNewStep(steps, seq, "跨案件串并扫描（人员/电话/证件/账户/车牌/地点/哈希/手法）", "分析", "linker", "case.link.scan", a, "compute", 0, lastStepId);
        _snprintf(lastStepId, 24, "%s", XuJStr(st, "id")); OmniCopy(lastKind, 24, "link");
        return;
    }

    /* ---- 假设沙盘 ---- */
    if (isSandbox) {
        cJSON* a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "case_id", cid);
        cJSON_AddStringToObject(a, "name", clauseT);
        cJSON_AddStringToObject(a, "hypothesis", clauseT);
        if (OmniContains(clauseT, "内部") || OmniContains(clauseT, "内应")) cJSON_AddBoolToObject(a, "insider", 1);
        if (OmniContains(clauseT, "多人") || OmniContains(clauseT, "团伙")) cJSON_AddNumberToObject(a, "accomplices", 2);
        cJSON_AddBoolToObject(a, "save", 1);
        st = OmniNewStep(steps, seq, "智能假设推演/时空沙盘（支持/反对/未知证据 + 一致性）", "推演", "sandbox", "case.sandbox.evaluate", a, "compute", 0, lastStepId);
        _snprintf(lastStepId, 24, "%s", XuJStr(st, "id")); OmniCopy(lastKind, 24, "sandbox");
        {
            cJSON* ei = cJSON_GetObjectItemCaseSensitive(ent, "targets");
            if (ei && cJSON_IsArray(ei)) cJSON_AddItemToArray(ei, cJSON_CreateString("沙盘推演"));
        }
        return;
    }

    /* ---- 自主大脑 ---- */
    if (isBrain) {
        const char* act = "case.brain.status";
        const char* ttl = "自主大脑状态";
        cJSON* a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "case_id", cid);
        if (OmniContains(clauseT, "计划")) { act = "case.brain.plan"; ttl = "读取自主侦查计划"; }
        else if (OmniContains(clauseT, "简报")) { act = "case.brain.brief"; ttl = "读取自主大脑最新简报"; }
        else if (OmniContains(clauseT, "回滚")) { act = "case.brain.actions"; ttl = "查看可回滚的自主动作"; }
        else if (OmniContains(clauseT, "运行") || OmniContains(clauseT, "执行") || OmniContains(clauseT, "循环") || OmniContains(clauseT, "tick")) {
            act = "case.brain.tick"; ttl = "运行一轮自主侦查循环（评估→计划→安全动作→简报）";
            cJSON_AddStringToObject(a, "trigger", "omni");
            cJSON_AddBoolToObject(a, "force", 1);
        }
        st = OmniNewStep(steps, seq, ttl, "推演", "brain", act, a, !strcmp(act, "case.brain.tick") ? "compute" : "read", 0, lastStepId);
        _snprintf(lastStepId, 24, "%s", XuJStr(st, "id")); OmniCopy(lastKind, 24, "brain");
        return;
    }

    /* ---- 照片查找/重建/打开结果 ---- */
    if (isFindPhoto || isPhoto) {
        if (isFindPhoto) {
            cJSON* a = cJSON_CreateObject();
            cJSON_AddStringToObject(a, "op", "find_file");
            cJSON_AddStringToObject(a, "kind", "file");
            if (OmniContains(clauseT, "文件")) {
                const char* fp = strstr(clauseT, "文件");
                char kw[200] = "";
                if (fp) {
                    fp += 6;
                    while (*fp == ' ' || *fp == ':') fp++;
                    if (!strncmp(fp, "：", 3)) fp += 3;
                    while (*fp == ' ' || *fp == ':') fp++;
                    OmniClip(kw, sizeof(kw), fp, 160);
                    OmniTrim(kw);
                }
                cJSON_AddStringToObject(a, "keywords", kw[0] ? kw : "jpg,jpeg,png");
            } else cJSON_AddStringToObject(a, "keywords", "jpg,jpeg,png");
            cJSON_AddStringToObject(a, "roots", "desktop");
            cJSON_AddBoolToObject(a, "open", 0);
            cJSON_AddNumberToObject(a, "depth", 4);
            st = OmniNewStep(steps, seq, "宿主感知：查找电脑桌面最新照片（只读）", "感知", "host", "host.act", a, "read", 0, lastStepId);
            _snprintf(lastStepId, 24, "%s", XuJStr(st, "id")); OmniCopy(lastKind, 24, "hostfile");
            if (!isPhoto) return;
        }
        if (isPhoto || (isFindPhoto && OmniContains(clauseT, "重建"))) {
            char startId[24], waitId[24];
            cJSON* a = cJSON_CreateObject();
            cJSON_AddStringToObject(a, "case_id", cid);
            if (lastStepId[0]) cJSON_AddStringToObject(a, "source_step", lastStepId);
            cJSON_AddStringToObject(a, "quality", "fast");
            st = OmniNewStep(steps, seq, "发起端侧照片三维重建（写操作，需确认；自动创建独立实景世界）", "执行", "photo3d", "omni.internal.photo3d_start", a, "write", 1, lastStepId);
            OmniCopy(startId, sizeof(startId), XuJStr(st, "id"));
            {
                cJSON* a2 = cJSON_CreateObject();
                char ref[64];
                _snprintf(ref, sizeof(ref), "$%s.job_id", startId); ref[sizeof(ref) - 1] = 0;
                cJSON_AddStringToObject(a2, "job_id", ref);
                cJSON_AddNumberToObject(a2, "timeout_ms", 90000);
                st = OmniNewStep(steps, seq, "等待照片重建完成并校验结果（轮询 job_status）", "验证", "photo3d", "omni.internal.photo3d_wait", a2, "read", 0, startId);
                OmniCopy(waitId, sizeof(waitId), XuJStr(st, "id"));
            }
            OmniCopy(lastStepId, 24, waitId);
            OmniCopy(lastPhotoWaitId, 24, waitId);
            OmniCopy(lastKind, 24, "photo3d");
            if (OmniContains(clauseT, "打开")) {
                cJSON* a3 = cJSON_CreateObject();
                cJSON_AddStringToObject(a3, "page", "world");
                cJSON_AddStringToObject(a3, "case_id", cid);
                cJSON_AddStringToObject(a3, "world_from_step", waitId);
                st = OmniNewStep(steps, seq, "打开照片重建结果（实景世界）", "执行", "omni", "omni.internal.open_result", a3, "read", 0, waitId);
                OmniCopy(lastStepId, 24, XuJStr(st, "id"));
            }
        }
        return;
    }
    if (isOpenResult) {
        cJSON* a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "page", "world");
        cJSON_AddStringToObject(a, "case_id", cid);
        if (lastPhotoWaitId[0]) cJSON_AddStringToObject(a, "world_from_step", lastPhotoWaitId);
        st = OmniNewStep(steps, seq, "打开结果（实景世界）", "执行", "omni", "omni.internal.open_result", a, "read", 0, lastStepId);
        OmniCopy(lastStepId, 24, XuJStr(st, "id"));
        return;
    }

    /* ---- 监控 ---- */
    if (isSurveil) {
        cJSON* a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "case_id", cid);
        cJSON_AddStringToObject(a, "focus", clauseT);
        st = OmniNewStep(steps, seq, "获取最近上传监控并分析/比对案件（无视频则如实说明）", "感知", "surveil", "omni.internal.surveil_recent", a, "compute", 0, lastStepId);
        _snprintf(lastStepId, 24, "%s", XuJStr(st, "id")); OmniCopy(lastKind, 24, "surveil");
        return;
    }

    /* ---- 矛盾比对 ---- */
    if (isContradiction) {
        cJSON* a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "case_id", cid);
        st = OmniNewStep(steps, seq, "比对讯问/口供/文书/时间线/记忆矛盾（本地规则，带引用）", "分析", "contradiction", "omni.internal.contradiction", a, "read", 0, lastStepId);
        snprintf(lastStepId, 24, "%s", XuJStr(st, "id"));
        snprintf(lastProducerId, 24, "%s", XuJStr(st, "id"));
        OmniCopy(lastKind, 24, "contradiction");
        return;
    }

    /* ---- 记忆检索 ---- */
    if (isMemory) {
        static const char* rm[] = { "帮我", "请", "搜索", "检索", "查一下", "找一下", "看看", "回忆", "记忆", "里", "关于", "的", "内容", "资料", NULL };
        char* q = OmniCleanQuery(clauseT, rm, (int)(sizeof(rm) / sizeof(rm[0]) - 1));
        cJSON* a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "case_id", cid);
        cJSON_AddStringToObject(a, "q", q && q[0] ? q : clauseT);
        cJSON_AddNumberToObject(a, "limit", 6);
        st = OmniNewStep(steps, seq, "长期记忆检索（BM25/语义/图谱，带 [mem:条目ID] 引用）", "检索", "memory", "memory.search", a, "read", 0, lastStepId);
        _snprintf(lastStepId, 24, "%s", XuJStr(st, "id")); OmniCopy(lastKind, 24, "memory");
        if (q) free(q);
        return;
    }

    /* ---- 宿主操控 ---- */
    if (isHostCtl) {
        cJSON* a = cJSON_CreateObject();
        if (OmniContains(clauseT, "剪贴板")) {
            cJSON_AddStringToObject(a, "op", "clipboard_get");
            st = OmniNewStep(steps, seq, "宿主感知：读取剪贴板（脱敏）", "感知", "host", "host.act", a, "read", 0, lastStepId);
        } else if (OmniContains(clauseT, "音量")) {
            cJSON_AddStringToObject(a, "op", "volume_get");
            st = OmniNewStep(steps, seq, "宿主感知：读取系统音量", "感知", "host", "host.act", a, "read", 0, lastStepId);
        } else if (OmniContains(clauseT, "截图") || OmniContains(clauseT, "截屏")) {
            cJSON_AddStringToObject(a, "op", "screenshot");
            st = OmniNewStep(steps, seq, "宿主操控：截取屏幕（只读感知）", "感知", "host", "host.act", a, "write", 0, lastStepId);
        } else if (OmniContains(clauseT, "执行命令") || OmniContains(clauseT, "运行命令") || (OmniContains(clauseT, "命令") && OmniContains(clauseT, "执行"))) {
            const char* cmd = clauseT;
            const char* colon = strstr(clauseT, "：");
            if (!colon) colon = strchr(clauseT, ':');
            if (colon) cmd = colon + (colon[0] == ':' ? 1 : 3);
            cJSON_AddStringToObject(a, "op", "shell");
            cJSON_AddStringToObject(a, "cmd", cmd);
            st = OmniNewStep(steps, seq, "宿主操控：执行系统命令（危险操作，需确认）", "执行", "host", "host.act", a, "danger", 1, lastStepId);
        } else if (OmniContains(clauseT, "关闭")) {
            cJSON_AddStringToObject(a, "op", "window_close");
            cJSON_AddStringToObject(a, "title", clauseT);
            st = OmniNewStep(steps, seq, "宿主操控：关闭窗口（写操作，需确认）", "执行", "host", "host.act", a, "danger", 1, lastStepId);
        } else if (OmniContains(clauseT, "打开") && OmniContains(clauseT, "网址")) {
            const char* colon = strstr(clauseT, "：");
            if (!colon) colon = strchr(clauseT, ':');
            cJSON_AddStringToObject(a, "op", "open_url");
            cJSON_AddStringToObject(a, "url", colon ? colon + 1 : clauseT);
            st = OmniNewStep(steps, seq, "宿主操控：打开网页（写操作，需确认）", "执行", "host", "host.act", a, "write", 1, lastStepId);
        } else {
            cJSON* what = cJSON_CreateArray();
            cJSON_AddItemToArray(what, cJSON_CreateString("system"));
            cJSON_AddItemToArray(what, cJSON_CreateString("windows"));
            if (OmniContains(clauseT, "屏幕")) cJSON_AddItemToArray(what, cJSON_CreateString("screen"));
            cJSON_AddItemToObject(a, "what", what);
            cJSON_AddBoolToObject(a, "force", 1);
            st = OmniNewStep(steps, seq, "宿主感知：系统/窗口/屏幕快照（只读）", "感知", "host", "host.sense", a, "read", 0, lastStepId);
        }
        _snprintf(lastStepId, 24, "%s", XuJStr(st, "id")); OmniCopy(lastKind, 24, "host");
        return;
    }

    /* ---- 问答/全案问答 ---- */
    if (isHelp) {
        cJSON* a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "case_id", cid);
        cJSON_AddStringToObject(a, "question", "你能做什么");
        cJSON_AddStringToObject(a, "mode", "local");
        st = OmniNewStep(steps, seq, "全案问答（本地规则汇总）", "检索", "case", "omni.internal.ask", a, "read", 0, lastStepId);
        _snprintf(lastStepId, 24, "%s", XuJStr(st, "id"));
        return;
    }
    if (isAsk || !isSwarm) {
        cJSON* a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "case_id", cid);
        cJSON_AddStringToObject(a, "question", clauseT);
        cJSON_AddStringToObject(a, "mode", mode && !strcmp(mode, "local") ? "local" : "auto");
        st = OmniNewStep(steps, seq, "一问全知：综合案件/证据/记忆/蜂群/监控回答（带来源与置信度）", "检索", "case", "omni.internal.ask", a, "read", 0, lastStepId);
        _snprintf(lastStepId, 24, "%s", XuJStr(st, "id")); OmniCopy(lastKind, 24, "ask");
        return;
    }
    (void)prevId;
}

static char* OmniRunResponsePrint(OmniRunCtx* c) {
    cJSON* out;
    if (!c) return XuFail("运行上下文为空");
    out = c->result ? cJSON_Duplicate(c->result, 1) : cJSON_CreateObject();
    if (!out) out = cJSON_CreateObject();
    if (c->plan) cJSON_AddItemToObject(out, "plan", cJSON_Duplicate(c->plan, 1));
    if (c->steps) cJSON_AddItemToObject(out, "steps", cJSON_Duplicate(c->steps, 1));
    if (c->confidence) cJSON_AddItemToObject(out, "confidence", cJSON_Duplicate(c->confidence, 1));
    if (c->citations) cJSON_AddItemToObject(out, "citations", cJSON_Duplicate(c->citations, 1));
    if (c->refs) cJSON_AddItemToObject(out, "refs", cJSON_Duplicate(c->refs, 1));
    if (c->undo) cJSON_AddItemToObject(out, "undo", cJSON_Duplicate(c->undo, 1));
    OmniJsonSetStr(out, "run_id", c->id);
    OmniJsonSetStr(out, "session_id", c->session_id);
    OmniJsonSetStr(out, "case_id", c->case_id);
    OmniJsonSetStr(out, "case_title", c->case_title);
    OmniJsonSetStr(out, "intent", c->intent);
    OmniJsonSetStr(out, "status", XuJStr(c->meta, "status"));
    OmniJsonSetStr(out, "reply", c->reply);
    OmniJsonSetStr(out, "risk", XuJStr(c->plan, "risk"));
    OmniJsonSetBool(out, "ok", !strcmp(XuJStr(c->meta, "status"), "done") || !strcmp(XuJStr(c->meta, "status"), "awaiting_confirm"));
    OmniJsonSetBool(out, "requires_confirm", cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(out, "steps")) > 0 && XuJInt(c->plan, "requires_confirm", 0) ? 1 : 0);
    return XuPrint(out);
}

static void OmniSaveIntentRow(const char* kind, const char* actor, const char* session_id, const char* source,
                              const char* text, const char* case_id, const char* intent, double conf,
                              const char* risk, cJSON* plan, cJSON* entities, const char* status, const char* run_id,
                              const char* reply) {
    char id[80], at[32], *pjs = NULL, *ejs = NULL;
    NewId("oint", id, sizeof(id));
    NowStr(at, sizeof(at));
    pjs = plan ? cJSON_PrintUnformatted(plan) : _strdup("{}");
    ejs = entities ? cJSON_PrintUnformatted(entities) : _strdup("{}");
    DbRun("INSERT INTO omni_intents(id,at,actor,session_id,source,text,case_id,intent,confidence,risk,plan_json,entities_json,status,run_id,reply) "
          "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
          (const char*[]){ id, at, actor ? actor : "", session_id ? session_id : "", source ? source : "text",
                           text ? text : "", case_id ? case_id : "", intent ? intent : "", "0", risk ? risk : "read",
                           pjs ? pjs : "{}", ejs ? ejs : "{}", status ? status : "", run_id ? run_id : "", reply ? reply : "" }, 15);
    if (pjs) free(pjs);
    if (ejs) free(ejs);
    (void)conf; (void)kind;
}

static int OmniTextIsCmd(const char* t, const char* const* cmds, int n) {
    int i;
    if (!t) return 0;
    for (i = 0; i < n; i++) {
        if (!strcmp(t, cmds[i])) return 1;
    }
    return 0;
}

static char* OmniConfirmLoaded(OmniRunCtx* c) {
    char* out;
    OmniDbg("confirm start run=%s status=%s steps=%d", c ? c->id : "", c ? XuJStr(c->meta,"status") : "", c ? cJSON_GetArraySize(c->steps) : 0);
    if (strcmp(XuJStr(c->meta, "status"), "awaiting_confirm") && strcmp(XuJStr(c->meta, "status"), "planned")) {
        if (!strcmp(XuJStr(c->meta, "status"), "done")) {
            cJSON* r = cJSON_Duplicate(c->result, 1);
            cJSON_ReplaceItemInObjectCaseSensitive(r, "message", cJSON_CreateString("该计划已确认并执行完成。"));
            cJSON_AddItemToObject(r, "steps", cJSON_Duplicate(c->steps, 1));
            cJSON_AddItemToObject(r, "plan", cJSON_Duplicate(c->plan, 1));
            return XuPrint(r);
        }
        return XuFail("当前计划状态不可确认（如需重试请说重试，如已失败请重新生成）");
    }
    OmniJsonSetStr(c->meta, "confirmed", "1");
    Audit(c->actor, "OMNI_CONFIRM", "omni_run", c->id, c->intent);
    if (c->case_id[0]) XuCaseEvent(c->case_id, c->actor, "OMNI_CONFIRM", c->utterance[0] ? c->utterance : c->intent);
    OmniExecRun(c, 1);
    OmniDbg("confirm exec done status=%s", XuJStr(c->meta,"status"));
    out = OmniRunResponsePrint(c);
    OmniDbg("confirm resp built len=%d", out ? (int)strlen(out) : -1);
    return out;
}

static char* OmniCancelLoaded(OmniRunCtx* c) {
    int i, n = cJSON_GetArraySize(c->steps);
    for (i = 0; i < n; i++) {
        cJSON* st = cJSON_GetArrayItem(c->steps, i);
        const char* s = XuJStr(st, "status");
        if (!strcmp(s, "awaiting_confirm") || !strcmp(s, "pending") || !strcmp(s, "running")) {
            cJSON_ReplaceItemInObjectCaseSensitive(st, "status", cJSON_CreateString("cancelled"));
        }
    }
    OmniJsonSetStr(c->meta, "status", "cancelled");
    cJSON_ReplaceItemInObjectCaseSensitive(c->result, "status", cJSON_CreateString("cancelled"));
    cJSON_ReplaceItemInObjectCaseSensitive(c->result, "ok", cJSON_CreateBool(0));
    OmniCopy(c->reply, sizeof(c->reply), "计划已取消，未执行的写操作不会生效。");
    cJSON_ReplaceItemInObjectCaseSensitive(c->result, "reply", cJSON_CreateString(c->reply));
    cJSON_ReplaceItemInObjectCaseSensitive(c->result, "message", cJSON_CreateString(c->reply));
    OmniRunPersist(c, "cancelled", 0, 0);
    Audit(c->actor, "OMNI_CANCEL", "omni_run", c->id, c->intent);
    if (c->case_id[0]) XuCaseEvent(c->case_id, c->actor, "OMNI_CANCEL", c->utterance);
    return OmniRunResponsePrint(c);
}

static char* OmniRetryLoaded(OmniRunCtx* c) {
    int i, n = cJSON_GetArraySize(c->steps);
    for (i = 0; i < n; i++) {
        cJSON* st = cJSON_GetArrayItem(c->steps, i);
        const char* s = XuJStr(st, "status");
        if (!strcmp(s, "failed") || !strcmp(s, "unsupported") || !strcmp(s, "skipped") || !strcmp(s, "awaiting_confirm")) {
            if (!strcmp(s, "awaiting_confirm")) continue;
            cJSON_ReplaceItemInObjectCaseSensitive(st, "status", cJSON_CreateString("pending"));
            cJSON_ReplaceItemInObjectCaseSensitive(st, "error", cJSON_CreateString(""));
        }
    }
    OmniJsonSetStr(c->meta, "status", "planned");
    c->error[0] = 0;
    Audit(c->actor, "OMNI_RETRY", "omni_run", c->id, c->intent);
    if (c->case_id[0]) XuCaseEvent(c->case_id, c->actor, "OMNI_RETRY", c->utterance);
    {
        int wasConfirmed = XuJStr(c->meta, "confirmed")[0] && !strcmp(XuJStr(c->meta, "confirmed"), "1");
        if (!wasConfirmed) {
            int hasAwaiting = 0;
            for (i = 0; i < n; i++) if (!strcmp(XuJStr(cJSON_GetArrayItem(c->steps, i), "status"), "awaiting_confirm")) hasAwaiting = 1;
            if (hasAwaiting) {
                OmniExecRun(c, 0);
                return OmniRunResponsePrint(c);
            }
        }
        OmniExecRun(c, wasConfirmed ? 1 : 0);
    }
    return OmniRunResponsePrint(c);
}

static int OmniShouldDeferCore(const char* t) {
    static const char* core[] = { "新建案件", "登记证据", "登记人员", "登记财物", "登记期限", "起草", "流转", "知识图谱", "受立案", "完成待办", "打开案件", "切换到", "删除", "作废", "移送", "驳回", "确认签章", NULL };
    static const char* omniMark[] = { "简报", "我该做什么", "蜂群", "分析", "监控", "重建", "照片", "健康度", "串并", "推演", "假设", "记忆", "检索", "待办", "导出", "报告", "急停", "暂停", "恢复", "设置", "策略", "问答", "总结", "查看", "有没有", "有哪些", "矛盾", "冲突", "对比", "比对", "沙盘", "大脑", "宿主", "桌面", "电脑", "打开结果", "打开世界", NULL };
    int i;
    if (!t || !t[0]) return 0;
    for (i = 0; omniMark[i]; i++) if (OmniContains(t, omniMark[i])) return 0;
    for (i = 0; core[i]; i++) if (OmniContains(t, core[i])) return 1;
    return 0;
}

static char* OmniTurnHandle(cJSON* args, const char* user) {
    const char* text0 = XuJStr(args, "text");
    if (!text0[0]) text0 = XuJStr(args, "transcript");
    if (!text0[0]) return XuFail("缺少指令文本");
    if (OmniShouldDeferCore(text0) && !XuJInt(args, "no_defer", 0)) {
        cJSON* d = cJSON_CreateObject();
        cJSON_AddBoolToObject(d, "ok", 1);
        cJSON_AddBoolToObject(d, "defer", 1);
        cJSON_AddBoolToObject(d, "handled", 0);
        cJSON_AddStringToObject(d, "message", "该指令交给既有助手/命令面板处理");
        return XuPrint(d);
    }
    {
        char text[2048];
        OmniCopy(text, sizeof(text), text0);
        OmniTrim(text);
        if (!text[0]) return XuFail("指令为空");
        const char* source = XuJStr(args, "source");
        if (!source[0]) source = "text";
        const char* mode = XuJStr(args, "mode");
        const char* actor = user && user[0] ? user : (XuJStr(args, "actor")[0] ? XuJStr(args, "actor") : "admin");
        char role[16];
        const char* roleIn = XuJStr(args, "role");
        OmniRoleNorm(roleIn[0] ? roleIn : actor, role);
        char session[96] = "";
        OmniCopy(session, sizeof(session), XuJStr(args, "session_id"));
        if (!session[0]) {
            char* cur = DbScalar("SELECT COALESCE(value_json,'') FROM assist_context WHERE k='current' LIMIT 1", NULL, 0);
            if (cur && cur[0] == '{') {
                cJSON* cj = cJSON_Parse(cur);
                const char* sid = cj ? XuJStr(cj, "session_id") : "";
                if (sid && sid[0]) OmniCopy(session, sizeof(session), sid);
                if (cj) cJSON_Delete(cj);
            }
            free(cur);
        }
        if (!session[0]) OmniCopy(session, sizeof(session), "omni-default");
        char prevId[80] = "";
        if (XuJStr(args, "prev_run_id")[0]) OmniCopy(prevId, sizeof(prevId), XuJStr(args, "prev_run_id"));
        else OmniPrevRunIdFor(!strcmp(session, "omni-default") ? "" : session, actor, prevId, sizeof(prevId));
        {
            /* 纯控制命令：确认/继续/重试/取消/撤销 */
            static const char* cmdsConfirm[] = { "确认", "确认执行", "确定", "执行", "执行吧", "可以", "可以执行", "同意", "批准" };
            static const char* cmdsRetry[] = { "重试", "再试", "重试一下", "重新执行", "再来一次" };
            static const char* cmdsCancel[] = { "取消", "取消计划", "算了", "不做了" };
            static const char* cmdsUndo[] = { "撤销", "撤回", "回滚", "撤销刚才", "撤销上一次", "撤销上一个" };
            static const char* cmdsCont[] = { "继续", "接着做", "下一步" };
            int isConfirm = OmniTextIsCmd(text, cmdsConfirm, (int)(sizeof(cmdsConfirm) / sizeof(cmdsConfirm[0])));
            int isRetry = OmniTextIsCmd(text, cmdsRetry, (int)(sizeof(cmdsRetry) / sizeof(cmdsRetry[0])));
            int isCancel = OmniTextIsCmd(text, cmdsCancel, (int)(sizeof(cmdsCancel) / sizeof(cmdsCancel[0])));
            int isUndo = OmniTextIsCmd(text, cmdsUndo, (int)(sizeof(cmdsUndo) / sizeof(cmdsUndo[0])));
            int isCont = OmniTextIsCmd(text, cmdsCont, (int)(sizeof(cmdsCont) / sizeof(cmdsCont[0])));
            if (isConfirm || isRetry || isCancel || isUndo || isCont) {
                OmniRunCtx pv;
                if (!prevId[0]) return XuFail("没有可操作的上一个计划/运行");
                if (!OmniRunLoad(prevId, &pv)) return XuFail("未找到上一个计划/运行");
                {
                    char* out = NULL;
                    const char* st = XuJStr(pv.meta, "status");
                    if (isCont) {
                        if (!strcmp(st, "awaiting_confirm")) out = OmniConfirmLoaded(&pv);
                        else if (!strcmp(st, "failed")) out = OmniRetryLoaded(&pv);
                        else {
                            cJSON* r = cJSON_Duplicate(pv.result, 1);
                            cJSON_AddStringToObject(r, "message", "上一个任务已完成或无需继续；如需重试请说「重试」，如需撤销请说「撤销」。");
                            cJSON_AddItemToObject(r, "steps", cJSON_Duplicate(pv.steps, 1));
                            cJSON_AddItemToObject(r, "plan", cJSON_Duplicate(pv.plan, 1));
                            out = XuPrint(r);
                        }
                    } else if (isConfirm) out = OmniConfirmLoaded(&pv);
                    else if (isRetry) out = OmniRetryLoaded(&pv);
                    else if (isCancel) out = OmniCancelLoaded(&pv);
                    else if (isUndo) {
                        char msg[400] = "";
                        int un = 0;
                        OmniUndoApply(pv.undo, actor, &un, msg, sizeof(msg));
                        if (un == 0) {
                            /* 尝试从步骤收集 */
                            cJSON* st2;
                            cJSON* multi = cJSON_CreateArray();
                            cJSON_ArrayForEach(st2, pv.steps) {
                                cJSON* u = cJSON_GetObjectItemCaseSensitive(st2, "undo");
                                if (u && cJSON_IsObject(u) && XuJStr(u, "kind")[0]) cJSON_AddItemToArray(multi, cJSON_Duplicate(u, 1));
                            }
                            {
                                cJSON* m = cJSON_CreateObject();
                                cJSON_AddStringToObject(m, "kind", "multi");
                                cJSON_AddItemToObject(m, "items", multi);
                                OmniUndoApply(m, actor, &un, msg, sizeof(msg));
                                cJSON_Delete(m);
                            }
                        }
                        Audit(actor, "OMNI_UNDO", "omni_run", prevId, msg);
                        if (pv.case_id[0]) XuCaseEvent(pv.case_id, actor, "OMNI_UNDO", msg);
                        {
                            cJSON* r = cJSON_CreateObject();
                            cJSON_AddBoolToObject(r, "ok", un > 0 ? 1 : 0);
                            cJSON_AddBoolToObject(r, "undone", un > 0 ? 1 : 0);
                            cJSON_AddNumberToObject(r, "undone_count", un);
                            cJSON_AddStringToObject(r, "prev_run_id", prevId);
                            cJSON_AddStringToObject(r, "status", "done");
                            cJSON_AddStringToObject(r, "intent", "undo");
                            cJSON_AddStringToObject(r, "reply", msg[0] ? msg : "没有可撤销的写操作");
                            cJSON_AddStringToObject(r, "message", msg[0] ? msg : "没有可撤销的写操作");
                            cJSON_AddStringToObject(r, "run_id", prevId);
                            cJSON_AddStringToObject(r, "case_id", pv.case_id);
                            cJSON_AddItemToObject(r, "steps", cJSON_CreateArray());
                            cJSON_AddItemToObject(r, "plan", cJSON_CreateObject());
                            cJSON_AddItemToObject(r, "confidence", cJSON_CreateObject());
                            cJSON_AddItemToObject(r, "citations", cJSON_CreateArray());
                            cJSON_AddItemToObject(r, "refs", cJSON_CreateArray());
                            out = XuPrint(r);
                        }
                    }
                    OmniSaveIntentRow("route", actor, session, source, text, pv.case_id, "control", 1.0, "read", pv.plan, NULL,
                                      XuJStr(pv.meta, "status"), prevId, "");
                    OmniCtxFree(&pv);
                    return out ? out : XuFail("操作失败");
                }
            }
        }
        {
            char* cid = OmniResolveCaseInput(XuJStr(args, "case_id"), text);
            if (!cid) {
                return XuFail("未找到案件：请先创建案件，或在指令中写明案号/案件名称。");
            }
            {
                OmniRunCtx c;
                char runid[80], at[32];
                cJSON* ent;
                char lastStep[24] = "", lastProducer[24] = "", lastKind[24] = "", lastPhotoWait[24] = "";
                int seq = 0, ci, nCl;
                char clauses[12][512];
                const char* routeText = text;
                int modified = 0;
                OmniCtxInit(&c);
                NewId("orun", runid, sizeof(runid));
                NowStr(at, sizeof(at));
                OmniCopy(c.id, sizeof(c.id), runid);
                OmniCopy(c.case_id, sizeof(c.case_id), cid);
                {
                    char* ct = OmniCaseTitle(cid);
                    OmniCopy(c.case_title, sizeof(c.case_title), ct ? ct : "");
                    free(ct);
                }
                OmniCopy(c.actor, sizeof(c.actor), actor);
                OmniCopy(c.role, sizeof(c.role), role);
                OmniCopy(c.session_id, sizeof(c.session_id), session);
                OmniCopy(c.source, sizeof(c.source), source);
                OmniCopy(c.utterance, sizeof(c.utterance), text);
                OmniCopy(c.prev_run_id, sizeof(c.prev_run_id), prevId);
                cJSON_AddStringToObject(c.meta, "kind", "route");
                cJSON_AddStringToObject(c.meta, "created_at", at);
                ent = cJSON_CreateObject();
                cJSON_AddStringToObject(ent, "case_id", cid);
                cJSON_AddStringToObject(ent, "case_title", c.case_title);
                {
                    char* cno = DbScalar("SELECT COALESCE(case_no,'') FROM cases WHERE id=?", (const char*[]){ cid }, 1);
                    cJSON_AddStringToObject(ent, "case_no", cno ? cno : "");
                    free(cno);
                }
                cJSON_AddStringToObject(ent, "time_range", "latest");
                cJSON_AddNumberToObject(ent, "count", OmniParseCountInText(text, 3));
                cJSON_AddItemToObject(ent, "targets", cJSON_CreateArray());
                cJSON_AddItemToObject(ent, "references", cJSON_CreateObject());
                if (prevId[0]) cJSON_AddStringToObject(cJSON_GetObjectItemCaseSensitive(ent, "references"), "prev_run_id", prevId);

                /* 指代/修改：改成/改为/换成 */
                if ((OmniContains(text, "改成") || OmniContains(text, "改为") || OmniContains(text, "换成")) && prevId[0]) {
                    const char* p = strstr(text, "改成");
                    if (!p) p = strstr(text, "改为");
                    if (!p) p = strstr(text, "换成");
                    if (p) {
                        const char* tail = p + 6;
                        char tailBuf[400];
                        OmniCopy(tailBuf, sizeof(tailBuf), tail);
                        OmniTrim(tailBuf);
                        if (!strcmp(text, tailBuf)) tailBuf[0] = 0;
                        if (!strcmp(tail, "")) tail = "";
                        /* 若上一个计划待确认且包含 todo_batch：直接修改数量后重新提案 */
                        {
                            OmniRunCtx pv;
                            if (OmniRunLoad(prevId, &pv)) {
                                int hasPendingTodo = 0, k;
                                cJSON* st;
                                if (!strcmp(XuJStr(pv.meta, "status"), "awaiting_confirm")) {
                                    cJSON_ArrayForEach(st, pv.steps) {
                                        if (!strcmp(XuJStr(st, "action"), "omni.internal.todo_batch") && !strcmp(XuJStr(st, "status"), "awaiting_confirm")) {
                                            int cnt = OmniParseCountInText(tail, 0);
                                            if (cnt <= 0) {
                                                /* tail 可能只是“两条” */
                                                if (OmniContains(tail, "一")) cnt = 1; else if (OmniContains(tail, "两") || OmniContains(tail, "二")) cnt = 2;
                                                else if (OmniContains(tail, "三")) cnt = 3; else if (OmniContains(tail, "四")) cnt = 4;
                                                else if (OmniContains(tail, "五")) cnt = 5;
                                            }
                                            if (cnt > 0) {
                                                cJSON* ta = cJSON_GetObjectItemCaseSensitive(st, "args");
                                                if (ta) {
                                                    cJSON_ReplaceItemInObjectCaseSensitive(ta, "count", cJSON_CreateNumber(cnt));
                                                    cJSON_ReplaceItemInObjectCaseSensitive(st, "title", cJSON_CreateString("将结果中的前 N 条转成待办（已修改，需确认写入）"));
                                                    hasPendingTodo = 1;
                                                }
                                            }
                                            break;
                                        }
                                    }
                                }
                                if (hasPendingTodo) {
                                    /* 用上一个计划的步骤作为新计划（保留已完成安全步骤），仅重置待确认步骤的文本与数量 */
                                    cJSON_Delete(c.steps);
                                    c.steps = cJSON_Duplicate(pv.steps, 1);
                                    c.steps = c.steps ? c.steps : cJSON_CreateArray();
                                    if (pv.case_id[0] && strcmp(pv.case_id, c.case_id) != 0) {
                                        OmniCopy(c.case_id, sizeof(c.case_id), pv.case_id);
                                        OmniCopy(c.case_title, sizeof(c.case_title), pv.case_title);
                                        cJSON_ReplaceItemInObjectCaseSensitive(ent, "case_id", cJSON_CreateString(c.case_id));
                                        cJSON_ReplaceItemInObjectCaseSensitive(ent, "case_title", cJSON_CreateString(c.case_title));
                                    }
                                    OmniCopy(c.intent, sizeof(c.intent), "modify");
                                    modified = 1;
                                }
                                OmniCtxFree(&pv);
                            }
                        }
                        if (!modified && tailBuf[0]) routeText = tailBuf;
                        OmniCopy(c.utterance, sizeof(c.utterance), text);
                    }
                }
                if (modified) {
                    cJSON* p = cJSON_CreateObject();
                    cJSON_AddStringToObject(p, "title", "修改后的计划");
                    cJSON_AddStringToObject(p, "summary", "根据用户纠正修改待办数量后重新生成（保留已完成的安全步骤）");
                    cJSON_AddItemToObject(p, "entities", cJSON_Duplicate(ent, 1));
                    {
                        char fpIn[128];
                        Sha256Hex(text, fpIn);
                        cJSON_AddStringToObject(p, "fingerprint", fpIn);
                    }
                    OmniRiskSummary(c.steps, p);
                    cJSON_Delete(c.plan);
                    c.plan = p;
                    cJSON_AddItemToObject(c.confidence, "level", cJSON_CreateString("high"));
                    cJSON_AddNumberToObject(c.confidence, "score", 0.92);
                    cJSON_AddStringToObject(c.confidence, "reason", "确定性规则修改多轮计划参数；原已完成安全步骤保留");
                    OmniCopy(c.intent, sizeof(c.intent), "modify");
                    cJSON_AddStringToObject(c.meta, "modified", "1");
                    OmniSaveIntentRow("route", actor, session, source, text, c.case_id, c.intent, 0.92, XuJStr(c.plan, "risk"), c.plan, ent, "planned", c.id, "");
                    cJSON_Delete(ent);
                    free(cid);
                    OmniRunPersist(&c, "planned", 1, 0);
                    OmniExecRun(&c, 0);
                    {
                        char* out = OmniRunResponsePrint(&c);
                        OmniCtxFree(&c);
                        return out;
                    }
                }

                nCl = OmniSplitClauses(routeText, clauses, 12);
                if (nCl <= 0) { OmniCopy(clauses[0], 512, routeText); nCl = 1; }
                for (ci = 0; ci < nCl; ci++) {
                    OmniBuildClause(&c, clauses[ci], text, ent, mode, c.steps, &seq, lastStep, lastProducer, lastKind, lastPhotoWait);
                }
                {
                    cJSON* p = cJSON_CreateObject();
                    char* ents = cJSON_PrintUnformatted(ent);
                    cJSON_AddStringToObject(p, "title", c.case_title[0] ? "全能中枢 · 计划" : "全能中枢计划");
                    {
                        char sum[600];
                        _snprintf(sum, sizeof(sum), "共 %d 步：%s", cJSON_GetArraySize(c.steps),
                                  cJSON_GetArraySize(c.steps) > 0 ? XuJStr(cJSON_GetArrayItem(c.steps, 0), "title") : "无");
                        sum[sizeof(sum) - 1] = 0;
                        cJSON_AddStringToObject(p, "summary", sum);
                    }
                    if (ents) { cJSON_AddStringToObject(p, "entities_json", ents); free(ents); }
                    cJSON_AddItemToObject(p, "entities", cJSON_Duplicate(ent, 1));
                    cJSON_AddStringToObject(p, "fingerprint", "");
                    {
                        char fp[65];
                        Sha256Hex(text, fp);
                        cJSON_ReplaceItemInObjectCaseSensitive(p, "fingerprint", cJSON_CreateString(fp));
                    }
                    OmniRiskSummary(c.steps, p);
                    cJSON_Delete(c.plan);
                    c.plan = p;
                }
                /* 意图标签：综合首步动作判断 */
                {
                    const char* act0 = cJSON_GetArraySize(c.steps) > 0 ? XuJStr(cJSON_GetArrayItem(c.steps, 0), "action") : "";
                    if (OmniContains(act0, "what_todo")) OmniCopy(c.intent, sizeof(c.intent), "what_todo");
                    else if (OmniContains(act0, "swarm")) OmniCopy(c.intent, sizeof(c.intent), "swarm");
                    else if (OmniContains(act0, "brief")) OmniCopy(c.intent, sizeof(c.intent), "brief");
                    else if (OmniContains(act0, "todo")) OmniCopy(c.intent, sizeof(c.intent), "todo");
                    else if (OmniContains(act0, "ask")) OmniCopy(c.intent, sizeof(c.intent), "ask");
                    else if (OmniContains(act0, "contradiction")) OmniCopy(c.intent, sizeof(c.intent), "contradiction");
                    else if (OmniContains(act0, "health")) OmniCopy(c.intent, sizeof(c.intent), "health");
                    else if (OmniContains(act0, "surveil")) OmniCopy(c.intent, sizeof(c.intent), "surveil");
                    else if (OmniContains(act0, "photo3d") || OmniContains(act0, "host")) OmniCopy(c.intent, sizeof(c.intent), "host_photo3d");
                    else if (OmniContains(act0, "report")) OmniCopy(c.intent, sizeof(c.intent), "report");
                    else if (OmniContains(act0, "link")) OmniCopy(c.intent, sizeof(c.intent), "link");
                    else if (OmniContains(act0, "sandbox")) OmniCopy(c.intent, sizeof(c.intent), "sandbox");
                    else if (OmniContains(act0, "memory")) OmniCopy(c.intent, sizeof(c.intent), "memory");
                    else OmniCopy(c.intent, sizeof(c.intent), "chain");
                }
                cJSON_AddStringToObject(c.meta, "intent", c.intent);
                /* 只读账号（viewer）：任何写/危险/确认步骤直接拒绝 */
                if (OmniIsViewer(role)) {
                    cJSON* st;
                    int deny = 0;
                    cJSON_ArrayForEach(st, c.steps) {
                        if (XuJBool(st, "requires_confirm", 0) || OmniRiskRank(XuJStr(st, "risk")) >= 2 ||
                            OmniContains(XuJStr(st, "action"), "todo") || OmniContains(XuJStr(st, "action"), "photo3d") ||
                            OmniContains(XuJStr(st, "action"), "settings") || OmniContains(XuJStr(st, "action"), "pause") ||
                            OmniContains(XuJStr(st, "action"), "resume") || OmniContains(XuJStr(st, "action"), "estop") ||
                            OmniContains(XuJStr(st, "action"), "case.health.compute") || OmniContains(XuJStr(st, "action"), "case.link.scan") ||
                            OmniContains(XuJStr(st, "action"), "case.sandbox.evaluate") || OmniContains(XuJStr(st, "action"), "surveil_recent") ||
                            OmniContains(XuJStr(st, "action"), "swarm_run") || OmniContains(XuJStr(st, "action"), "case.swarm.analyze") ||
                            OmniContains(XuJStr(st, "action"), "host.act")) {
                            deny = 1;
                            break;
                        }
                    }
                    if (deny) {
                        cJSON* st;
                        OmniCopy(c.error, sizeof(c.error), "权限不足：当前只读账号（viewer）不允许执行写/危险/计算操作，已拒绝执行。");
                        cJSON_ArrayForEach(st, c.steps) cJSON_ReplaceItemInObjectCaseSensitive(st, "status", cJSON_CreateString("denied"));
                        OmniJsonSetStr(c.meta, "status", "denied");
                        OmniCompileResult(&c, "denied");
                        Audit(actor, "RBAC_DENIED", "omni_run", c.id, c.intent);
                        OmniSaveIntentRow("route", actor, session, source, text, cid, c.intent, 0.9, XuJStr(c.plan, "risk"), c.plan, ent, "denied", c.id, c.reply);
                        OmniRunPersist(&c, "denied", 1, 0);
                        cJSON_Delete(ent);
                        free(cid);
                        {
                            char* out = OmniRunResponsePrint(&c);
                            OmniCtxFree(&c);
                            return out;
                        }
                    }
                }
                /* 用户显式只读查询模式 mode=readonly? 跳过 */
                cJSON_Delete(ent);
                free(cid);
                OmniSaveIntentRow("route", actor, session, source, text, c.case_id, c.intent, 0.85, XuJStr(c.plan, "risk"), c.plan, cJSON_GetObjectItemCaseSensitive(c.plan, "entities"), "planned", c.id, "");
                cJSON_AddStringToObject(c.meta, "status", "planned");
                OmniRunPersist(&c, "planned", 1, 0);
                OmniExecRun(&c, 0);
                {
                    char* out = OmniRunResponsePrint(&c);
                    OmniCtxFree(&c);
                    return out;
                }
            }
        }
    }
}

/* ================================================================== */
/* 主动预计算 / 后台线程                                               */
/* ================================================================== */

static void OmniNowSql(int minusSeconds, char* out, int cap) {
    time_t t = time(NULL) - minusSeconds;
    struct tm tmv;
    localtime_s(&tmv, &t);
    strftime(out, (size_t)cap, "%Y-%m-%d %H:%M:%S", &tmv);
}

static cJSON* OmniProactiveTick(const char* trigger, int force) {
    cJSON* out = cJSON_CreateObject();
    cJSON* pushedItems = cJSON_CreateArray();
    cJSON* caseList = cJSON_CreateArray();
    int enabled = OmniSettingInt("enabled", 1);
    int paused = OmniIsPaused();
    int estop = OmniEstopActive();
    int autoBrief = OmniSettingInt("auto_brief", 1);
    int autoPush = OmniSettingInt("auto_push", 1);
    int autoSwarm = OmniSettingInt("auto_swarm", 0);
    int processed = 0, briefs = 0, pushed = 0, cases = 0, skipped = 0;
    int i;
    char at[32];
    if (!g_db) { cJSON_AddBoolToObject(out, "ok", 0); cJSON_AddStringToObject(out, "message", "数据库未就绪"); cJSON_Delete(pushedItems); cJSON_Delete(caseList); return out; }
    OmniEnsureTables();
    NowStr(at, sizeof(at));
    if (estop || ((paused || !enabled) && !force)) {
        cJSON_AddBoolToObject(out, "ok", 1);
        cJSON_AddBoolToObject(out, "skipped", 1);
        cJSON_AddStringToObject(out, "message", estop ? "急停生效中，跳过主动预计算" : (paused ? "已暂停，跳过主动预计算" : "自主中枢未启用，跳过"));
        cJSON_AddNumberToObject(out, "processed_events", 0);
        cJSON_AddNumberToObject(out, "pushed", 0);
        cJSON_Delete(pushedItems); cJSON_Delete(caseList);
        return out;
    }
    /* 1) 处理未处理事件（按案件聚合） */
    {
        cJSON* rows = XuQ("SELECT id,case_id,type,category,at FROM omni_events WHERE processed=0 AND case_id<>'' "
                          "AND category IN ('case','evidence','document','deadline','surveil','photo3d','world','host','memory','swarm','brain','capture','scan','meeting','health','link','sandbox','report','execution') "
                          "ORDER BY rowid ASC LIMIT 40", NULL, NULL, NULL, 0);
        cJSON* it;
        char seenCases[12][160];
        int nSeen = 0;
        cJSON_ArrayForEach(it, rows) {
            const char* cid = XuJStr(it, "case_id");
            int k, found = 0;
            DbRun("UPDATE omni_events SET processed=1, processed_at=? WHERE id=?", (const char*[]){ at, XuJStr(it, "id") }, 2);
            processed++;
            for (k = 0; k < nSeen; k++) if (!strcmp(seenCases[k], cid)) { found = 1; break; }
            if (!found && nSeen < 12 && cid[0]) {
                OmniCopy(seenCases[nSeen], sizeof(seenCases[nSeen]), cid);
                nSeen++;
            }
        }
        if (rows) cJSON_Delete(rows);
        for (i = 0; i < nSeen; i++) {
            const char* cid = seenCases[i];
            char ctitle[260] = "";
            char* ct = OmniCaseTitle(cid);
            OmniCopy(ctitle, sizeof(ctitle), ct ? ct : cid);
            free(ct);
            if (!autoBrief) { skipped++; continue; }
            cases++;
            if (autoSwarm) {
                cJSON* sw = OmniSwarmRunInternal(cid, "system", "admin", "证据/监控/文书/期限变更触发的自动专家协同预计算", "fast", "event");
                if (sw) cJSON_Delete(sw);
            }
            {
                cJSON* br = OmniBuildBrief(cid, "system", trigger && trigger[0] ? trigger : "event", NULL, 1, autoPush ? 1 : 0, NULL);
                if (br) {
                    if (XuJBool(br, "ok", 0)) {
                        briefs++;
                        if (XuJBool(br, "pushed", 0)) {
                            cJSON* pi = cJSON_CreateObject();
                            cJSON_AddStringToObject(pi, "case_id", cid);
                            cJSON_AddStringToObject(pi, "case_title", ctitle);
                            cJSON_AddStringToObject(pi, "brief_id", XuJStr(br, "brief_id"));
                            cJSON_AddStringToObject(pi, "title", XuJStr(br, "title"));
                            cJSON_AddStringToObject(pi, "hash", XuJStr(br, "hash"));
                            cJSON_AddItemToArray(pushedItems, pi);
                            pushed++;
                        }
                        /* 记录可追溯运行 */
                        {
                            char rid[80], fp[65];
                            cJSON* plan = cJSON_CreateObject();
                            cJSON* res = cJSON_CreateObject();
                            cJSON* steps = cJSON_CreateArray();
                            NewId("orun", rid, sizeof(rid));
                            Sha256Hex(XuJStr(br, "hash"), fp);
                            cJSON_AddStringToObject(plan, "title", "事件触发预计算简报");
                            cJSON_AddStringToObject(plan, "summary", "事件聚合→专家/健康度/期限→今日简报→去重推送");
                            cJSON_AddStringToObject(plan, "risk", "compute");
                            cJSON_AddStringToObject(plan, "fingerprint", fp);
                            cJSON_AddBoolToObject(res, "ok", 1);
                            cJSON_AddStringToObject(res, "brief_id", XuJStr(br, "brief_id"));
                            cJSON_AddStringToObject(res, "title", XuJStr(br, "title"));
                            cJSON_AddStringToObject(res, "reply", XuJStr(br, "reply"));
                            cJSON_AddStringToObject(res, "message", XuJStr(br, "reply"));
                            cJSON_AddBoolToObject(res, "pushed", XuJBool(br, "pushed", 0));
                            cJSON_AddItemToObject(res, "citations", cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(br, "citations"), 1));
                            {
                                cJSON* meta = cJSON_CreateObject();
                                cJSON_AddStringToObject(meta, "kind", "brief");
                                cJSON_AddStringToObject(meta, "status", "done");
                                OmniSaveRunRow(rid, "brief", cid, "system", "admin", "", "event", "自动预计算简报", "auto_brief",
                                               "done", "compute", 0, plan, steps, res, XuJStr(br, "reply"), XuJStr(br, "reply"),
                                               NULL, cJSON_GetObjectItemCaseSensitive(br, "citations"),
                                               cJSON_GetObjectItemCaseSensitive(br, "refs"), NULL, "", 0, "", meta, fp, 1);
                                cJSON_Delete(meta);
                            }
                            cJSON_Delete(plan); cJSON_Delete(res); cJSON_Delete(steps);
                        }
                    }
                    cJSON_Delete(br);
                }
            }
            {
                cJSON* ci = cJSON_CreateObject();
                cJSON_AddStringToObject(ci, "case_id", cid);
                cJSON_AddStringToObject(ci, "title", ctitle);
                cJSON_AddItemToArray(caseList, ci);
            }
        }
    }
    /* 2) 用户空闲触发（仅在没有事件时；按 idle_seconds 与 6 小时冷却） */
    if (0 /* 空闲定时自动简报已停用：没有实质变化不生成、不推送 */ && processed == 0 && autoBrief && autoPush) {
        int idle = OmniSettingInt("idle_seconds", 300);
        char since[32], idleSince[32];
        if (idle < 10) idle = 10;
        OmniNowSql(idle, since, sizeof(since));
        OmniNowSql(6 * 3600, idleSince, sizeof(idleSince));
        {
            int recent = DbInt("SELECT COUNT(*) FROM omni_intents WHERE at>=?", (const char*[]){ since }, 1);
            int recentRuns = DbInt("SELECT COUNT(*) FROM omni_runs WHERE at>=? AND source NOT IN ('event','idle','auto')", (const char*[]){ since }, 1);
            int recentIdle = DbInt("SELECT COUNT(*) FROM omni_briefs WHERE trigger_type='idle' AND at>=?", (const char*[]){ idleSince }, 1);
            if (recent == 0 && recentRuns == 0 && recentIdle == 0) {
                char* cid = OmniResolveCaseInput(NULL, NULL);
                if (cid) {
                    cJSON* br = OmniBuildBrief(cid, "system", "idle", NULL, 1, 1, NULL);
                    if (br && XuJBool(br, "ok", 0)) {
                        briefs++;
                        if (XuJBool(br, "pushed", 0)) {
                            cJSON* pi = cJSON_CreateObject();
                            cJSON_AddStringToObject(pi, "case_id", cid);
                            cJSON_AddStringToObject(pi, "brief_id", XuJStr(br, "brief_id"));
                            cJSON_AddStringToObject(pi, "title", XuJStr(br, "title"));
                            cJSON_AddStringToObject(pi, "trigger", "idle");
                            cJSON_AddItemToArray(pushedItems, pi);
                            pushed++;
                        }
                    }
                    if (br) cJSON_Delete(br);
                    free(cid);
                }
            }
        }
    }
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "trigger", trigger ? trigger : "auto");
    cJSON_AddStringToObject(out, "at", at);
    cJSON_AddNumberToObject(out, "processed_events", processed);
    cJSON_AddNumberToObject(out, "cases", cases);
    cJSON_AddNumberToObject(out, "briefs", briefs);
    cJSON_AddNumberToObject(out, "pushed", pushed);
    cJSON_AddNumberToObject(out, "skipped_cases", skipped);
    cJSON_AddItemToObject(out, "pushed_items", pushedItems);
    cJSON_AddItemToObject(out, "case_list", caseList);
    return out;
}

static DWORD WINAPI OmniBgThreadProc(LPVOID pv) {
    (void)pv;
    Sleep(7000);
    for (;;) {
        if (!OmniEstopActive() && !OmniIsPaused() && OmniSettingInt("enabled", 1) != 0) {
            cJSON* r = OmniProactiveTick("auto", 0);
            if (r) cJSON_Delete(r);
        }
        {
            int iv = OmniSettingInt("interval_sec", 15);
            if (iv < 10) iv = 10;
            if (iv > 60) iv = 60;
            Sleep((DWORD)iv * 1000);
        }
    }
    return 0;
}

void XzOmniEnsureInit(void) {
    if (!g_db) return;
    OmniEnsureTables();
    if (InterlockedCompareExchange(&g_omni_bg_started, 1, 0) == 0) {
        HANDLE h;
        InterlockedExchange(&g_omni_estop, OmniSettingInt("estop", 0) ? 1 : 0);
        InterlockedExchange(&g_omni_paused, OmniSettingInt("paused", 0) ? 1 : 0);
        h = CreateThread(NULL, 0, OmniBgThreadProc, NULL, 0, NULL);
        if (h) CloseHandle(h);
    }
}

/* ================================================================== */
/* 状态/设置/专家/列表 辅助                                            */
/* ================================================================== */

static cJSON* OmniSettingsJson(void) {
    cJSON* o = cJSON_CreateObject();
    static const char* keys[] = { "enabled", "paused", "estop", "auto_brief", "auto_push", "auto_swarm", "auto_memory",
                                  "idle_seconds", "budget_chars", "dedup_window_min", "interval_sec", "max_parallel", "auto_level", "notify", NULL };
    int i;
    cJSON_AddBoolToObject(o, "ok", 1);
    for (i = 0; keys[i]; i++) {
        char* v = OmniSettingGet(keys[i], "");
        if (!strcmp(keys[i], "auto_level")) cJSON_AddStringToObject(o, keys[i], v[0] ? v : "safe");
        else cJSON_AddNumberToObject(o, keys[i], v[0] ? atof(v) : 0);
        free(v);
    }
    {
        char* st = OmniSettingGet("strategy", "{}");
        cJSON* sj = cJSON_Parse(st);
        cJSON_AddItemToObject(o, "strategy", sj ? sj : cJSON_CreateObject());
        free(st);
    }
    cJSON_AddBoolToObject(o, "running", (!OmniIsPaused() && !OmniEstopActive()) ? 1 : 0);
    return o;
}

static cJSON* OmniStatusJson(void) {
    cJSON* o = cJSON_CreateObject();
    cJSON* sj = OmniSettingsJson();
    cJSON* ex = XuQ("SELECT key,name,role,capabilities,enabled,status,last_run_at,runs,failures,avg_ms FROM omni_experts ORDER BY CASE role WHEN 'safety' THEN 0 WHEN 'perception' THEN 1 WHEN 'retrieval' THEN 2 WHEN 'analysis' THEN 3 WHEN 'reasoning' THEN 4 WHEN 'execution' THEN 5 ELSE 6 END, key", NULL, NULL, NULL, 0);
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddStringToObject(o, "version", "1.0.0");
    cJSON_AddStringToObject(o, "platform", OMNI_PLATFORM);
    cJSON_AddBoolToObject(o, "host_c_available", OMNI_HOST_C_AVAILABLE);
    cJSON_AddBoolToObject(o, "ai_available", AiHasDeepSeek() ? 1 : 0);
    {
        char model[80] = "";
        AiModelForRole("summary", model, (int)sizeof(model));
        cJSON_AddStringToObject(o, "ai_model", model);
    }
    cJSON_AddBoolToObject(o, "paused", OmniIsPaused() ? 1 : 0);
    cJSON_AddBoolToObject(o, "estop", OmniEstopActive() ? 1 : 0);
    cJSON_AddItemToObject(o, "settings", cJSON_Duplicate(sj, 1));
    cJSON_Delete(sj);
    cJSON_AddNumberToObject(o, "events_total", DbInt("SELECT COUNT(*) FROM omni_events", NULL, 0));
    cJSON_AddNumberToObject(o, "events_unprocessed", DbInt("SELECT COUNT(*) FROM omni_events WHERE processed=0", NULL, 0));
    cJSON_AddNumberToObject(o, "runs_total", DbInt("SELECT COUNT(*) FROM omni_runs", NULL, 0));
    cJSON_AddNumberToObject(o, "intents_total", DbInt("SELECT COUNT(*) FROM omni_intents", NULL, 0));
    cJSON_AddNumberToObject(o, "briefs_total", DbInt("SELECT COUNT(*) FROM omni_briefs", NULL, 0));
    cJSON_AddNumberToObject(o, "contexts_total", DbInt("SELECT COUNT(*) FROM omni_context", NULL, 0));
    cJSON_AddNumberToObject(o, "tasks_total", DbInt("SELECT COUNT(*) FROM omni_tasks", NULL, 0));
    cJSON_AddItemToObject(o, "experts", ex ? ex : cJSON_CreateArray());
    {
        cJSON* lr = XuQ("SELECT id,at,case_id,kind,intent,status,substr(utterance,1,120) AS utterance,substr(reply,1,200) AS reply FROM omni_runs ORDER BY rowid DESC LIMIT 6", NULL, NULL, NULL, 0);
        cJSON_AddItemToObject(o, "latest_runs", lr ? lr : cJSON_CreateArray());
    }
    {
        cJSON* caps = cJSON_CreateArray();
        static const char* cs[] = { "事件总线 omni_events", "案件全景上下文 omni_context", "全能语义路由 omni.turn", "跨模块链式任务与确认/撤销/重试",
                                    "自主蜂群协同 omni.swarm.run", "今日简报/我该做什么", "一问全知 omni.ask", "照片3D+宿主感知联动",
                                    "监控/记忆/健康度/串并/沙盘/大脑/报告导出", "主动预计算与去重推送", "暂停/急停/策略配置/回滚", NULL };
        int i;
        for (i = 0; cs[i]; i++) cJSON_AddItemToArray(caps, cJSON_CreateString(cs[i]));
        cJSON_AddItemToObject(o, "capabilities", caps);
    }
    return o;
}

static void OmniCheckAdmin(cJSON* out, const char* actor, const char* role, int* ok) {
    if (!strcmp(role, "admin")) { *ok = 1; return; }
    *ok = 0;
    cJSON_AddBoolToObject(out, "ok", 0);
    cJSON_AddStringToObject(out, "code", "E_RBAC_FORBIDDEN");
    cJSON_AddStringToObject(out, "message", "权限不足：仅管理员可执行中枢策略/暂停/急停操作");
    Audit(actor, "RBAC_DENIED", "omni", role, "non-admin system control");
}

/* ================================================================== */
/* 动作分发                                                            */
/* ================================================================== */

char* XzOmniAction(const char* name, cJSON* args, const char* user) {
    const char* actor = (user && user[0]) ? user : "admin";
    cJSON* out = NULL;
    if (!name || strncmp(name, "omni.", 5) != 0) return NULL;
    if (!args) args = cJSON_CreateObject();
    if (!g_db) return XuFail("数据库未就绪");
    OmniEnsureTables();
    XzOmniEnsureInit();

    if (!strcmp(name, "omni.status") || !strcmp(name, "omni.capabilities") || !strcmp(name, "omni.help")) {
        out = OmniStatusJson();
    } else if (!strcmp(name, "omni.events.list")) {
        out = OmniEventsListJson(args);
    } else if (!strcmp(name, "omni.events.stats")) {
        out = OmniEventsStats();
    } else if (!strcmp(name, "omni.events.publish")) {
        char role[16];
        int adm = 0;
        char cid[160] = "";
        OmniRoleNorm(XuJStr(args, "role")[0] ? XuJStr(args, "role") : actor, role);
        out = cJSON_CreateObject();
        OmniCheckAdmin(out, actor, role, &adm);
        if (adm) {
            XzOmniPublish(XuJStr(args, "type")[0] ? XuJStr(args, "type") : "manual.event",
                          XuJStr(args, "category")[0] ? XuJStr(args, "category") : "manual",
                          XuJStr(args, "case_id"), actor, "manual", XuJStr(args, "ref_id"),
                          cJSON_GetObjectItemCaseSensitive(args, "payload"));
            OmniJsonSetBool(out, "ok", 1);
            OmniJsonSetStr(out, "message", "事件已发布到统一事件总线");
        }
        (void)cid;
    } else if (!strcmp(name, "omni.context.get") || !strcmp(name, "omni.context")) {
        int budget = XuJInt(args, "budget", OmniSettingInt("budget_chars", 4000));
        char* cid = OmniResolveCaseInput(XuJStr(args, "case_id"), XuJStr(args, "query")[0] ? XuJStr(args, "query") : NULL);
        out = OmniBuildContext(cid ? cid : XuJStr(args, "case_id"), XuJStr(args, "query"),
                               budget, XuJStr(args, "session_id"), XuJStr(args, "page"), XuJStr(args, "goal"), 1);
        free(cid);
    } else if (!strcmp(name, "omni.turn") || !strcmp(name, "omni.intent") || !strcmp(name, "omni.route")) {
        char* js = OmniTurnHandle(args, actor);
        return js ? js : XuFail("中枢处理失败");
    } else if (!strcmp(name, "omni.voice.turn")) {
        char transcript[1200] = "";
        char* base = NULL;
        int ttsOn = XuJInt(args, "tts", 0) != 0;
        if (XuJStr(args, "text")[0]) {
            OmniCopy(transcript, sizeof(transcript), XuJStr(args, "text"));
        } else if (XuJStr(args, "audio")[0]) {
            char err[300] = "";
            if (!AiAsr(XuJStr(args, "audio"), transcript, (int)sizeof(transcript), err, (int)sizeof(err)) || !transcript[0]) {
                out = cJSON_CreateObject();
                cJSON_AddBoolToObject(out, "ok", 0);
                cJSON_AddStringToObject(out, "code", "ASR_FAILED");
                cJSON_AddStringToObject(out, "message", err[0] ? err : "语音识别失败，请重试或改用文字");
                return XuPrint(out);
            }
        } else {
            return XuFail("缺少语音音频或文本");
        }
        {
            cJSON* ta = cJSON_Duplicate(args, 1);
            cJSON_AddStringToObject(ta, "text", transcript);
            cJSON_AddStringToObject(ta, "source", "voice");
            base = OmniTurnHandle(ta, actor);
            cJSON_Delete(ta);
        }
        out = base ? cJSON_Parse(base) : NULL;
        if (base) free(base);
        if (!out) return XuFail("语音指令执行失败");
        cJSON_AddStringToObject(out, "transcript", transcript);
        cJSON_AddStringToObject(out, "source", "voice");
        cJSON_AddBoolToObject(out, "asr", XuJStr(args, "audio")[0] ? 1 : 0);
        if (ttsOn) {
            char reply[1200], err[300] = "";
            char* audio = (char*)malloc(2 * 1024 * 1024);
            OmniClip(reply, sizeof(reply), XuJStr(out, "reply"), 220);
            if (audio && AiTts(reply, audio, 2 * 1024 * 1024, err, (int)sizeof(err))) {
                cJSON_AddStringToObject(out, "audio", audio);
                cJSON_AddStringToObject(out, "format", "mp3");
                cJSON_AddBoolToObject(out, "tts", 1);
            } else {
                cJSON_AddBoolToObject(out, "tts", 0);
                cJSON_AddStringToObject(out, "tts_error", err);
            }
            if (audio) free(audio);
        } else cJSON_AddBoolToObject(out, "tts", 0);
    } else if (!strcmp(name, "omni.plan.get") || !strcmp(name, "omni.run.get") || !strcmp(name, "omni.get")) {
        const char* rid = XuJStr(args, "run_id");
        if (!rid[0]) rid = XuJStr(args, "id");
        if (!rid[0]) rid = XuJStr(args, "plan_id");
        {
            OmniRunCtx c;
            if (!rid[0] || !OmniRunLoad(rid, &c)) {
                return XuFail("运行/计划不存在");
            }
            {
                char* js = OmniRunResponsePrint(&c);
                OmniCtxFree(&c);
                return js;
            }
        }
    } else if (!strcmp(name, "omni.runs") || !strcmp(name, "omni.history")) {
        int limit = XuJInt(args, "limit", 20);
        cJSON* arr;
        out = cJSON_CreateObject();
        if (limit < 1) limit = 1; if (limit > 200) limit = 200;
        {
            char sql[600];
            _snprintf(sql, sizeof(sql), "SELECT id,at,case_id,kind,source,intent,status,risk,utterance,substr(reply,1,300) AS reply,"
                      "elapsed_ms,requires_confirm,prev_run_id FROM omni_runs WHERE (?='' OR case_id=?) ORDER BY rowid DESC LIMIT %d", limit);
            sql[sizeof(sql) - 1] = 0;
            arr = XuQ(sql, XuJStr(args, "case_id"), XuJStr(args, "case_id"), NULL, 0);
        }
        cJSON_AddBoolToObject(out, "ok", 1);
        cJSON_AddItemToObject(out, "runs", arr ? arr : cJSON_CreateArray());
    } else if (!strcmp(name, "omni.confirm") || !strcmp(name, "omni.plan.confirm")) {
        const char* rid = XuJStr(args, "run_id");
        OmniRunCtx c;
        if (!rid[0]) rid = XuJStr(args, "id");
        if (!rid[0]) rid = XuJStr(args, "plan_id");
        if (!rid[0] || !OmniRunLoad(rid, &c)) return XuFail("计划/运行不存在");
        {
            char* js = OmniConfirmLoaded(&c);
            OmniCtxFree(&c);
            return js ? js : XuFail("确认失败");
        }
    } else if (!strcmp(name, "omni.cancel") || !strcmp(name, "omni.plan.cancel")) {
        const char* rid = XuJStr(args, "run_id");
        if (!rid[0]) rid = XuJStr(args, "id");
        if (!rid[0]) rid = XuJStr(args, "plan_id");
        {
            OmniRunCtx c;
            if (!rid[0] || !OmniRunLoad(rid, &c)) return XuFail("计划/运行不存在");
            {
                char* js = OmniCancelLoaded(&c);
                OmniCtxFree(&c);
                return js ? js : XuFail("取消失败");
            }
        }
    } else if (!strcmp(name, "omni.retry") || !strcmp(name, "omni.plan.retry")) {
        const char* rid = XuJStr(args, "run_id");
        if (!rid[0]) rid = XuJStr(args, "id");
        if (!rid[0]) rid = XuJStr(args, "plan_id");
        {
            OmniRunCtx c;
            char prev[80] = "";
            if (!rid || !rid[0]) {
                OmniPrevRunIdFor(XuJStr(args, "session_id"), actor, prev, sizeof(prev));
                rid = prev;
            }
            if (!rid || !rid[0] || !OmniRunLoad(rid, &c)) return XuFail("运行不存在");
            {
                char* js = OmniRetryLoaded(&c);
                OmniCtxFree(&c);
                return js ? js : XuFail("重试失败");
            }
        }
    } else if (!strcmp(name, "omni.plan.update")) {
        const char* rid = XuJStr(args, "run_id");
        if (!rid[0]) rid = XuJStr(args, "id");
        if (!rid[0]) rid = XuJStr(args, "plan_id");
        {
            OmniRunCtx c;
            if (!rid[0] || !OmniRunLoad(rid, &c)) return XuFail("计划不存在");
            {
                cJSON* edits = cJSON_GetObjectItemCaseSensitive(args, "steps");
                cJSON* it;
                int changed = 0;
                if (edits && cJSON_IsArray(edits)) {
                    cJSON_ArrayForEach(it, edits) {
                        const char* sid = XuJStr(it, "id");
                        cJSON* st = OmniStepsFind(c.steps, sid);
                        if (!st) continue;
                        {
                            const char* status = XuJStr(st, "status");
                            if (strcmp(status, "pending") && strcmp(status, "awaiting_confirm")) continue;
                        }
                        if (XuJStr(it, "title")[0]) cJSON_ReplaceItemInObjectCaseSensitive(st, "title", cJSON_CreateString(XuJStr(it, "title")));
                        {
                            cJSON* na = cJSON_GetObjectItemCaseSensitive(it, "args");
                            if (na && cJSON_IsObject(na)) cJSON_ReplaceItemInObjectCaseSensitive(st, "args", cJSON_Duplicate(na, 1));
                        }
                        changed++;
                    }
                } else {
                    const char* sid = XuJStr(args, "step_id");
                    cJSON* st = OmniStepsFind(c.steps, sid);
                    if (st && (XuJStr(args, "title")[0] || (cJSON_GetObjectItemCaseSensitive(args, "args") && cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(args, "args"))))) {
                        if (XuJStr(args, "title")[0]) cJSON_ReplaceItemInObjectCaseSensitive(st, "title", cJSON_CreateString(XuJStr(args, "title")));
                        if (cJSON_GetObjectItemCaseSensitive(args, "args")) cJSON_ReplaceItemInObjectCaseSensitive(st, "args", cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(args, "args"), 1));
                        changed++;
                    }
                }
                if (!changed) { OmniCtxFree(&c); return XuFail("没有可编辑的待确认步骤"); }
                OmniRiskSummary(c.steps, c.plan);
                cJSON_AddStringToObject(c.meta, "edited", "1");
                OmniRunPersist(&c, XuJStr(c.meta, "status")[0] ? XuJStr(c.meta, "status") : "awaiting_confirm", 0, 0);
                Audit(actor, "OMNI_PLAN_UPDATE", "omni_run", c.id, "编辑待确认计划");
                {
                    char* js = OmniRunResponsePrint(&c);
                    OmniCtxFree(&c);
                    return js;
                }
            }
        }
    } else if (!strcmp(name, "omni.undo")) {
        const char* rid = XuJStr(args, "run_id");
        if (!rid[0]) rid = XuJStr(args, "id");
        if (!rid[0]) rid = XuJStr(args, "prev_run_id");
        {
            char prev[80] = "";
            if (!rid || !rid[0]) {
                OmniPrevRunIdFor(XuJStr(args, "session_id"), actor, prev, sizeof(prev));
                rid = prev;
            }
            out = OmniUndoRunById(rid && rid[0] ? rid : NULL, NULL);
        }
    } else if (!strcmp(name, "omni.ask") || !strcmp(name, "omni.answer")) {
        const char* q = XuJStr(args, "question");
        if (!q[0]) q = XuJStr(args, "text");
        if (!q[0]) q = XuJStr(args, "q");
        {
            cJSON* ans = OmniAnswer(XuJStr(args, "case_id"), q, actor, XuJStr(args, "mode"));
            char rid[80], fp[65];
            cJSON* plan = cJSON_CreateObject();
            cJSON* steps = cJSON_CreateArray();
            cJSON* conf = cJSON_GetObjectItemCaseSensitive(ans, "confidence");
            cJSON* meta = cJSON_CreateObject();
            NewId("orun", rid, sizeof(rid));
            Sha256Hex(q ? q : "", fp);
            cJSON_AddStringToObject(plan, "title", "一问全知");
            cJSON_AddStringToObject(plan, "summary", "综合案件/证据/记忆/蜂群/监控真实数据回答");
            cJSON_AddStringToObject(plan, "risk", "read");
            cJSON_AddStringToObject(plan, "fingerprint", fp);
            cJSON_AddStringToObject(meta, "kind", "ask");
            cJSON_AddStringToObject(meta, "status", "done");
            OmniSaveRunRow(rid, "ask", XuJStr(ans, "case_id"), actor, "admin", XuJStr(args, "session_id"), "text", q, "ask",
                           XuJBool(ans, "ok", 0) ? "done" : "failed", "read", 0, plan, steps, ans,
                           XuJStr(ans, "answer"), XuJStr(ans, "reply"), conf, cJSON_GetObjectItemCaseSensitive(ans, "citations"),
                           cJSON_GetObjectItemCaseSensitive(ans, "refs"), NULL, XuJStr(ans, "message"), 0, "", meta, fp, 1);
            cJSON_AddStringToObject(ans, "run_id", rid);
            cJSON_AddItemToObject(ans, "plan", cJSON_Duplicate(plan, 1));
            cJSON_AddItemToObject(ans, "steps", cJSON_CreateArray());
            Audit(actor, "OMNI_ASK", "case", XuJStr(ans, "case_id"), XuJStr(ans, "question"));
            if (XuJBool(ans, "ok", 0) && XuJStr(ans, "case_id")[0])
                XuCaseEvent(XuJStr(ans, "case_id"), actor, "OMNI_ASK", XuJStr(ans, "question"));
            OmniSaveIntentRow("ask", actor, XuJStr(args, "session_id"), "text", q, XuJStr(ans, "case_id"), "ask", 0.8, "read", plan, NULL,
                              XuJBool(ans, "ok", 0) ? "done" : "failed", rid, XuJStr(ans, "reply"));
            cJSON_Delete(plan); cJSON_Delete(steps); cJSON_Delete(meta);
            return XuPrint(ans);
        }
    } else if (!strcmp(name, "omni.brief.today") || !strcmp(name, "omni.brief.generate") || !strcmp(name, "omni.brief")) {
        int push = XuJInt(args, "push", 0);
        char* cid = OmniResolveCaseInput(XuJStr(args, "case_id"), XuJStr(args, "query")[0] ? XuJStr(args, "query") : NULL);
        cJSON* br = OmniBuildBrief(cid ? cid : XuJStr(args, "case_id"), actor, XuJStr(args, "trigger")[0] ? XuJStr(args, "trigger") : "manual",
                                   XuJStr(args, "query"), 1, push, NULL);
        if (br && XuJBool(br, "ok", 0)) {
            char rid[80], fp[65];
            cJSON* plan = cJSON_CreateObject();
            cJSON* steps = cJSON_CreateArray();
            cJSON* meta = cJSON_CreateObject();
            NewId("orun", rid, sizeof(rid));
            OmniCopy(fp, sizeof(fp), XuJStr(br, "hash"));
            cJSON_AddStringToObject(plan, "title", "今日案件简报");
            cJSON_AddStringToObject(plan, "summary", "案件全景上下文聚合 → 缺口/期限/动态/建议 → 引用");
            cJSON_AddStringToObject(plan, "risk", "compute");
            cJSON_AddStringToObject(plan, "fingerprint", fp);
            cJSON_AddStringToObject(meta, "kind", "brief");
            cJSON_AddStringToObject(meta, "status", "done");
            OmniSaveRunRow(rid, "brief", XuJStr(br, "case_id"), actor, "admin", XuJStr(args, "session_id"), "text",
                           "今日案件简报", "brief", "done", "compute", 0, plan, steps, br, XuJStr(br, "reply"),
                           XuJStr(br, "reply"), NULL, cJSON_GetObjectItemCaseSensitive(br, "citations"),
                           cJSON_GetObjectItemCaseSensitive(br, "refs"), NULL, "", 0, "", meta, fp, 1);
            cJSON_AddStringToObject(br, "run_id", rid);
            cJSON_AddItemToObject(br, "plan", cJSON_Duplicate(plan, 1));
            cJSON_AddItemToObject(br, "steps", cJSON_CreateArray());
            Audit(actor, "OMNI_BRIEF", "case", XuJStr(br, "case_id"), XuJStr(br, "title"));
            if (XuJStr(br, "case_id")[0]) XuCaseEvent(XuJStr(br, "case_id"), actor, "OMNI_BRIEF", XuJStr(br, "title"));
            cJSON_Delete(plan); cJSON_Delete(steps); cJSON_Delete(meta);
        }
        free(cid);
        if (!br) return XuFail("简报生成失败");
        return XuPrint(br);
    } else if (!strcmp(name, "omni.briefs")) {
        int limit = XuJInt(args, "limit", 20);
        if (limit < 1) limit = 1; if (limit > 100) limit = 100;
        out = cJSON_CreateObject();
        cJSON_AddBoolToObject(out, "ok", 1);
        {
            char sql[600];
            _snprintf(sql, sizeof(sql), "SELECT id,at,case_id,title,pushed,run_id,trigger_type,chars FROM omni_briefs WHERE (?='' OR case_id=?) ORDER BY rowid DESC LIMIT %d", limit);
            sql[sizeof(sql) - 1] = 0;
            cJSON_AddItemToObject(out, "briefs", XuQ(sql, XuJStr(args, "case_id"), XuJStr(args, "case_id"), NULL, 0));
        }
    } else if (!strcmp(name, "omni.swarm.run") || !strcmp(name, "omni.swarm.analyze") || !strcmp(name, "omni.swarm")) {
        char* cid = OmniResolveCaseInput(XuJStr(args, "case_id"), XuJStr(args, "goal")[0] ? XuJStr(args, "goal") : XuJStr(args, "text"));
        char role[16];
        OmniRoleNorm(XuJStr(args, "role")[0] ? XuJStr(args, "role") : actor, role);
        if (!cid) return XuFail("未找到案件");
        if (OmniIsViewer(role)) { free(cid); return XuFail("权限不足：只读账号（viewer）不允许调度专家研判"); }
        {
            out = OmniSwarmRunInternal(cid, actor, role, XuJStr(args, "goal")[0] ? XuJStr(args, "goal") : XuJStr(args, "text"),
                                       XuJStr(args, "mode"), "manual");
            cJSON_AddStringToObject(out, "session_id", XuJStr(args, "session_id"));
            free(cid);
        }
    } else if (!strcmp(name, "omni.swarm.get") || !strcmp(name, "omni.swarm.status")) {
        const char* rid = XuJStr(args, "run_id");
        if (!rid[0]) rid = XuJStr(args, "id");
        {
            cJSON* row = rid[0] ? XuQ1("SELECT * FROM omni_runs WHERE id=? AND kind='swarm'", rid, NULL, NULL) : NULL;
            if (!row) return XuFail("蜂群协同运行不存在");
            out = cJSON_CreateObject();
            cJSON_AddBoolToObject(out, "ok", 1);
            cJSON_AddStringToObject(out, "run_id", XuJStr(row, "id"));
            cJSON_AddStringToObject(out, "status", XuJStr(row, "status"));
            {
                cJSON* rj = cJSON_Parse(XuJStr(row, "result_json"));
                if (rj && cJSON_IsObject(rj)) {
                    cJSON_AddItemToObject(out, "result", cJSON_Duplicate(rj, 1));
                    cJSON_AddStringToObject(out, "summary", XuJStr(rj, "summary"));
                    cJSON_AddStringToObject(out, "headline", XuJStr(rj, "headline"));
                    cJSON_AddItemToObject(out, "findings", cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(rj, "findings"), 1));
                    cJSON_AddItemToObject(out, "experts", cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(rj, "experts"), 1));
                    cJSON_AddItemToObject(out, "citations", cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(rj, "citations"), 1));
                    cJSON_AddItemToObject(out, "refs", cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(rj, "refs"), 1));
                    cJSON_AddItemToObject(out, "confidence", cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(rj, "confidence"), 1));
                    cJSON_Delete(rj);
                }
            }
            cJSON_AddItemToObject(out, "tasks", XuQ("SELECT id,seq,role,expert,title,status,elapsed_ms,result_text FROM omni_tasks WHERE run_id=? ORDER BY seq", rid, NULL, NULL, 0));
            cJSON_Delete(row);
        }
    } else if (!strcmp(name, "omni.experts")) {
        out = cJSON_CreateObject();
        cJSON_AddBoolToObject(out, "ok", 1);
        cJSON_AddItemToObject(out, "experts", XuQ("SELECT key,name,role,capabilities,enabled,status,last_run_at,runs,failures,avg_ms FROM omni_experts ORDER BY key", NULL, NULL, NULL, 0));
    } else if (!strcmp(name, "omni.settings") || !strcmp(name, "omni.settings.get")) {
        out = OmniSettingsJson();
    } else if (!strcmp(name, "omni.settings.save")) {
        char role[16];
        int adm = 0;
        OmniRunCtx c;
        OmniRoleNorm(XuJStr(args, "role")[0] ? XuJStr(args, "role") : actor, role);
        out = cJSON_CreateObject();
        OmniCheckAdmin(out, actor, role, &adm);
        if (adm) {
            memset(&c, 0, sizeof(c));
            OmniCopy(c.actor, sizeof(c.actor), actor);
            OmniCopy(c.role, sizeof(c.role), role);
            {
                cJSON* und = cJSON_CreateObject();
                cJSON* r = OmniSettingsSaveInternal(args, &c, und);
                if (r) {
                    cJSON_AddStringToObject(out, "settings_message", XuJStr(r, "message"));
                    OmniJsonSetBool(out, "ok", XuJBool(r, "ok", 0));
                    cJSON_AddNumberToObject(out, "changed", XuJInt(r, "changed", 0));
                    cJSON_AddItemToObject(out, "undo", cJSON_Duplicate(und, 1));
                    cJSON_Delete(r);
                }
                cJSON_Delete(und);
            }
            {
                cJSON* sj = OmniSettingsJson();
                cJSON* it;
                for (it = sj ? sj->child : NULL; it; it = it->next) {
                    if (it->string && it->next) {
                        char key[64];
                        OmniCopy(key, sizeof(key), it->string);
                        if (!strcmp(key, "ok") || !strcmp(key, "strategy") || !strcmp(key, "running")) continue;
                        OmniJsonSetVal(out, key, cJSON_Duplicate(it, 1));
                    }
                }
                if (sj) cJSON_Delete(sj);
            }
        }
    } else if (!strcmp(name, "omni.pause") || !strcmp(name, "omni.resume") || !strcmp(name, "omni.estop") || !strcmp(name, "omni.estop.clear")) {
        char role[16];
        int adm = 0;
        OmniRunCtx c;
        OmniRoleNorm(XuJStr(args, "role")[0] ? XuJStr(args, "role") : actor, role);
        out = cJSON_CreateObject();
        OmniCheckAdmin(out, actor, role, &adm);
        if (adm) {
            memset(&c, 0, sizeof(c));
            OmniCopy(c.actor, sizeof(c.actor), actor);
            OmniCopy(c.case_id, sizeof(c.case_id), XuJStr(args, "case_id"));
            if (!strcmp(name, "omni.pause")) { cJSON_Delete(out); out = OmniPauseResumeInternal(1, &c); }
            else if (!strcmp(name, "omni.resume")) { cJSON_Delete(out); out = OmniPauseResumeInternal(0, &c); }
            else if (!strcmp(name, "omni.estop")) { cJSON_Delete(out); out = OmniEstopInternal(&c); }
            else {
                OmniSettingSet("estop", "0");
                OmniSettingSet("paused", "0");
                InterlockedExchange(&g_omni_estop, 0);
                InterlockedExchange(&g_omni_paused, 0);
                Audit(actor, "OMNI_ESTOP_CLEAR", "omni", "", "解除急停");
                cJSON_AddBoolToObject(out, "ok", 1);
                cJSON_AddStringToObject(out, "message", "已解除急停并恢复运行");
                cJSON_AddStringToObject(out, "reply", "已解除急停并恢复运行");
            }
        }
    } else if (!strcmp(name, "omni.proactive.tick") || !strcmp(name, "omni.proactive.run") || !strcmp(name, "omni.tick")) {
        out = OmniProactiveTick(XuJStr(args, "trigger")[0] ? XuJStr(args, "trigger") : "manual", XuJBool(args, "force", 1));
    } else if (!strcmp(name, "omni.pushes.list") || !strcmp(name, "omni.inbox")) {
        int limit = XuJInt(args, "limit", 20);
        if (limit < 1) limit = 1; if (limit > 100) limit = 100;
        out = cJSON_CreateObject();
        cJSON_AddBoolToObject(out, "ok", 1);
        {
            char sql[500];
            _snprintf(sql, sizeof(sql), "SELECT seq,id,ts,trigger,title,message,kind,priority,confidence,action,reason,hash,status,ack_at "
                      "FROM proactive_inbox WHERE kind LIKE 'omni%%' OR trigger='omni_proactive' ORDER BY seq DESC LIMIT %d", limit);
            sql[sizeof(sql) - 1] = 0;
            cJSON_AddItemToObject(out, "pushes", XuQ(sql, NULL, NULL, NULL, 0));
        }
    } else if (!strcmp(name, "omni.context.save")) {
        char* cid = OmniResolveCaseInput(XuJStr(args, "case_id"), NULL);
        out = OmniBuildContext(cid ? cid : XuJStr(args, "case_id"), XuJStr(args, "query"), XuJInt(args, "budget", 4000), NULL, XuJStr(args, "page"), XuJStr(args, "goal"), 1);
        free(cid);
    } else {
        return NULL; /* 交给后续分发（不会命中） */
    }
    if (!out) return XuFail("中枢操作失败");
    return XuPrint(out);
}







