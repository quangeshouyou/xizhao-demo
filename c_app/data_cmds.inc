/* 业务数据层：真实 SQLite 列表 / 详情 / 动作（由 main.c 包含） */
#include "path_guard.h"
#include "compliance.h"
#include "case_review.h"
#include "ocr_review.h"
#include "eval.h"
#include "trace_export.h"
#include "forensics.h"
#include "cite_verify.h"
#include "hypothesis.h"
#include "scans.h"
#include "intent.h"
#include "presence.h"
#include "capture_platform.h"
#include "system_api.h"
#include "harness.h"
#include "care_mem.h"
#include "care_guard.h"
#include "care_reflect.h"
#include "wenjian_activity.h"
static char* DCaseReviewInput(const char* cid);
static char* DTraceInput(const char* cid);
/* 创新功能扩展动作（卷宗→3D自动还原 / 空间证据链 / AI补正闭环），由各自 .c 实现，未命中返回 NULL */
char* XzReenactAction(const char* name, cJSON* args, const char* user);
char* XzAnchorAction(const char* name, cJSON* args, const char* user);
char* XzCorrectAction(const char* name, cJSON* args, const char* user);
char* XzWorldAction(const char* name, cJSON* args, const char* user);
char* XzDeicticAction(const char* name, cJSON* args, const char* user);
/* 照片真实三维重建（本地位姿 + 多视照片烘焙 / 局域网协同；由 xz_photo3d.c 实现，双端同源） */
char* XzPhoto3DAction(const char* name, cJSON* args, const char* user);
/* 长期记忆 + 全类型案件知识库（xz_memory.c，双端同源） */
char* XzMemoryAction(const char* name, cJSON* args, const char* user);
void XzMemoryOnAction(const char* action_name, cJSON* args);
int XzMemoryToolExec(const char* name, const char* args_json, char* out, int cap);
/* 智能体执行流：上下文记忆 + 多步计划 + 确认/撤销 + 主动建议 + 语音指令（xz_agentflow.c） */
char* XzAgentflowAction(const char* name, cJSON* args, const char* user);
/* 监控视频智能关联案件分析（元信息/抽帧/视觉AI/事件聚合/案件关联；由 xz_surveil.c 实现，双端同源） */
char* XzSurveilAction(const char* name, cJSON* args, const char* user);
/* 蜂群智能主动全路径案件分析推演（8 专家并行 + 协调器汇聚 + 主动触发；由 xz_swarm.c 实现，双端同源） */
#include "xz_swarm.h"
/* 自主侦查大脑 / 案件健康度 / 跨案串并 / 假设沙盘（新增独立模块，双端同源） */
#include "xz_health.h"
#include "xz_linker.h"
#include "xz_sandbox.h"
#include "xz_brain.h"
/* 宿主电脑感知与操控（xz_host.c；契约见 research_lab/host_contract.md） */
#include "xz_host.h"
#include "xz_omni.h"
/* 供创新模块复用的案件上下文组装（返回 malloc JSON，调用方 free） */
char* XzInnovReviewInput(const char* cid);
char* XzInnovNarrativeInput(const char* cid);
#include "kg.h"
#include "device_ops.h"
#include "xz_equip.h"
#include "xz_portrait.h"
#include "proactive_brain.h"

static void DAddCol(cJSON* cols, const char* k, const char* t) {
    cJSON* c = cJSON_CreateObject();
    cJSON_AddStringToObject(c, "k", k);
    cJSON_AddStringToObject(c, "t", t);
    cJSON_AddItemToArray(cols, c);
}
static void DAddRow(cJSON* rows, sqlite3_stmt* st, const char* const* keys, int n) {
    cJSON* o = cJSON_CreateObject();
    for (int i = 0; i < n; i++) {
        const unsigned char* v = S.column_text(st, i);
        cJSON_AddStringToObject(o, keys[i], v ? (const char*)v : "");
    }
    cJSON_AddItemToArray(rows, o);
}
static const char* DGS(cJSON* o, const char* k) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(o, k);
    return (v && cJSON_IsString(v) && v->valuestring) ? v->valuestring : "";
}
static cJSON* DActionItem(const char* k, const char* label, const char* id, const char* to) {
    cJSON* a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "k", k);
    cJSON_AddStringToObject(a, "label", label);
    cJSON* args = cJSON_CreateObject();
    if (id) cJSON_AddStringToObject(args, "id", id);
    if (to) cJSON_AddStringToObject(args, "to", to);
    cJSON_AddItemToObject(a, "args", args);
    return a;
}
static cJSON* DRespOk(const char* msg) {
    cJSON* r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", 1);
    cJSON_AddStringToObject(r, "message", msg ? msg : "");
    cJSON_AddBoolToObject(r, "refresh", 1);
    return r;
}
static cJSON* DRespFail(const char* msg) {
    cJSON* r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", 0);
    cJSON_AddStringToObject(r, "message", msg ? msg : "操作失败");
    return r;
}

/* ---------- 数据目录路径白名单 ---------- */
static int DHasDotDot(const char* p) { return p && strstr(p, "..") != NULL; }
static int DIsAbsPath(const char* p) {
    if (!p || !p[0]) return 0;
    if (p[0] == '\\' || p[0] == '/') return 1;
    if (((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) && p[1] == ':') return 1;
    return 0;
}
static int DFixFullW(const wchar_t* in, wchar_t* out, int cap) {
    DWORD n = GetFullPathNameW(in, (DWORD)cap, out, NULL);
    return n > 0 && n < (DWORD)cap;
}
static void DStripSlashW(wchar_t* s) {
    size_t n = s ? wcslen(s) : 0;
    while (n > 0 && (s[n - 1] == L'\\' || s[n - 1] == L'/')) s[--n] = 0;
}
static int DWithinW(const wchar_t* base, const wchar_t* full) {
    wchar_t bf[MAX_PATH * 2];
    if (!base || !full || !DFixFullW(base, bf, MAX_PATH * 2)) return 0;
    DStripSlashW(bf);
    size_t bl = wcslen(bf);
    if (bl == 0) return 0;
    if (_wcsnicmp(full, bf, bl) != 0) return 0;
    if (!(full[bl] == L'\\' || full[bl] == L'/' || full[bl] == 0)) return 0;
    /* 重解析点（符号链接/junction）防护：逐级检查并验证真实路径仍在 base 内 */
    if (!PgSafeWithinW(base, full, 0, NULL, 0)) return 0;
    return 1;
}
static void DSanitizePartW(const wchar_t* in, wchar_t* out, int cap) {
    int j = 0;
    if (cap <= 0) return;
    for (int i = 0; in && in[i] && j < cap - 2; i++) {
        wchar_t c = in[i];
        if (c < 32 || c == L'<' || c == L'>' || c == L':' || c == L'"' ||
            c == L'/' || c == L'\\' || c == L'|' || c == L'?' || c == L'*') c = L'_';
        out[j++] = c;
    }
    while (j > 0 && (out[j - 1] == L' ' || out[j - 1] == L'.')) j--;
    if (j == 0) { out[0] = L'_'; j = 1; }
    out[j] = 0;
}
/* 相对路径安全拼接到 baseW 下：拒绝绝对路径和 ..，逐段安全化 */
static int DJoinRelW(const wchar_t* baseW, const char* relU8, wchar_t* out, int cap) {
    if (!relU8 || !relU8[0] || DHasDotDot(relU8) || DIsAbsPath(relU8)) return 0;
    wchar_t relW[2048];
    if (MultiByteToWideChar(CP_UTF8, 0, relU8, -1, relW, 2048) <= 0) return 0;
    wchar_t joined[2400];
    _snwprintf(joined, 2400, L"%s", baseW);
    joined[2399] = 0;
    wchar_t* save = NULL;
    wchar_t* tok = wcstok(relW, L"\\/", &save);
    while (tok) {
        if (tok[0] && wcscmp(tok, L".") != 0) {
            if (!wcscmp(tok, L"..")) return 0;
            wchar_t safe[260];
            DSanitizePartW(tok, safe, 260);
            if (wcslen(joined) + 1 + wcslen(safe) + 1 >= 2400) return 0;
            wcscat(joined, L"\\");
            wcscat(joined, safe);
        }
        tok = wcstok(NULL, L"\\/", &save);
    }
    return DFixFullW(joined, out, cap) && DWithinW(baseW, out);
}
/* 绝对路径必须位于允许的根目录之一 */
static int DAbsWithinW(const char* absU8, const wchar_t* const* roots, int nroots, wchar_t* out, int cap) {
    if (!absU8 || !absU8[0] || DHasDotDot(absU8) || !DIsAbsPath(absU8)) return 0;
    wchar_t raw[2048];
    if (MultiByteToWideChar(CP_UTF8, 0, absU8, -1, raw, 2048) <= 0) return 0;
    if (!DFixFullW(raw, out, cap)) return 0;
    for (int i = 0; i < nroots; i++) {
        if (roots[i] && roots[i][0] && DWithinW(roots[i], out)) return 1;
    }
    return 0;
}
static void DExportsDirW(wchar_t* out, int cap) {
    _snwprintf(out, (size_t)cap, L"%s\\exports", g_dataDir);
    out[cap - 1] = 0;
    CreateDirectoryW(out, NULL);
}
static void DDataDirW(wchar_t* out, int cap) {
    _snwprintf(out, (size_t)cap, L"%s", g_dataDir);
    out[cap - 1] = 0;
}
static void DExeDirW(wchar_t* out, int cap) {
    wchar_t exe[MAX_PATH] = {0};
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    wchar_t* s = wcsrchr(exe, L'\\');
    if (s) *s = 0;
    _snwprintf(out, (size_t)cap, L"%s", exe);
    out[cap - 1] = 0;
}

/* 案件时间线：按案件分别成哈希链，记录真实业务动作 */
static void DCaseEvent(const char* case_id, const char* kind, const char* detail) {
    if (!case_id || !case_id[0]) return;
    char at[32]; NowStr(at, sizeof(at));
    const char* ps0[1] = { case_id };
    char* prev = DbScalar("SELECT hash FROM case_events WHERE case_id=? ORDER BY seq DESC LIMIT 1", ps0, 1);
    if (!prev || !prev[0]) { free(prev); prev = _strdup("GENESIS"); }
    char canon[2048], h[65];
    _snprintf(canon, sizeof(canon), "%s|%s|%s|%s|%s", prev, case_id, kind ? kind : "", detail ? detail : "", at);
    Sha256Hex(canon, h);
    const char* ps[7] = { case_id, g_user ? g_user : "admin", kind ? kind : "", detail ? detail : "", at, prev, h };
    DbRun("INSERT INTO case_events(case_id,actor,kind,detail,at,prev_hash,hash) VALUES(?,?,?,?,?,?,?)", ps, 7);
    free(prev);
}

/* 证据保管链：同一条证据的每次流转按哈希链接续 */
static void DCustodyAdd(const char* evid, const char* action, const char* from, const char* to) {
    if (!evid || !evid[0]) return;
    char at[32]; NowStr(at, sizeof(at));
    const char* ps0[1] = { evid };
    char* prev = DbScalar("SELECT hash FROM evidence_custody WHERE evidence_id=? ORDER BY rowid DESC LIMIT 1", ps0, 1);
    if (!prev || !prev[0]) { free(prev); prev = _strdup("GENESIS"); }
    char canon[512], h[65];
    _snprintf(canon, sizeof(canon), "%s|%s|%s|%s|%s|%s", prev, evid, action ? action : "", from ? from : "", to ? to : "", at);
    Sha256Hex(canon, h);
    char id[64]; NewId("cust", id, sizeof(id));
    const char* ps[8] = { id, evid, action ? action : "", from ? from : "", to ? to : "", at, prev, h };
    DbRun("INSERT INTO evidence_custody(id,evidence_id,action,from_party,to_party,at,prev_hash,hash) VALUES(?,?,?,?,?,?,?,?)", ps, 8);
    free(prev);
}
static int DCustodyVerify(const char* evid, char* out, int cap) {
    sqlite3_stmt* st = NULL;
    DbLock();
    if (S.prepare_v2(g_db, "SELECT action,COALESCE(from_party,''),COALESCE(to_party,''),COALESCE(at,''),COALESCE(hash,'') FROM evidence_custody WHERE evidence_id=? ORDER BY rowid", -1, &st, NULL) != SQLITE_OK) {
        DbUnlock();
        _snprintf(out, cap, "保管链读取失败"); return 0;
    }
    S.bind_text(st, 1, evid ? evid : "", -1, SQLITE_TRANSIENT);
    char prev[65] = "GENESIS"; int n = 0, bad = 0;
    while (S.step(st) == SQLITE_ROW) {
        const char* act = (const char*)S.column_text(st, 0);
        const char* from = (const char*)S.column_text(st, 1);
        const char* to = (const char*)S.column_text(st, 2);
        const char* at = (const char*)S.column_text(st, 3);
        const char* h = (const char*)S.column_text(st, 4);
        char canon[512], calc[65];
        _snprintf(canon, sizeof(canon), "%s|%s|%s|%s|%s|%s", prev, evid ? evid : "", act ? act : "", from ? from : "", to ? to : "", at ? at : "");
        Sha256Hex(canon, calc);
        n++;
        if (!h || _stricmp(h, calc) != 0) { bad = n; break; }
        _snprintf(prev, sizeof(prev), "%s", h);
    }
    S.finalize(st);
    DbUnlock();
    if (bad) { _snprintf(out, cap, "保管链断裂于第 %d 条流转，证据完整性存在风险", bad); return 0; }
    if (n == 0) { _snprintf(out, cap, "尚无保管链记录"); return 0; }
    _snprintf(out, cap, "保管链完整（%d 条流转，哈希逐条校验通过）", n);
    return 1;
}
static void DDocEvent(const char* doc_id, const char* case_id, const char* from, const char* to, const char* detail) {
    char at[32]; NowStr(at, sizeof(at));
    char canon[1024], h[65];
    _snprintf(canon, sizeof(canon), "%s|%s|%s|%s|%s", doc_id ? doc_id : "", from ? from : "", to ? to : "", detail ? detail : "", at);
    Sha256Hex(canon, h);
    char id[64]; NewId("docv", id, sizeof(id));
    const char* ps[9] = { id, doc_id ? doc_id : "", case_id ? case_id : "", g_user ? g_user : "admin", from ? from : "", to ? to : "", detail ? detail : "", at, h };
    DbRun("INSERT INTO document_events(id,document_id,case_id,actor,from_status,to_status,detail,at,hash) VALUES(?,?,?,?,?,?,?,?,?)", ps, 9);
}
static void DDeadlineEvent(const char* dl_id, const char* action, const char* detail) {
    if (!dl_id || !dl_id[0]) return;
    char at[32]; NowStr(at, sizeof(at));
    char id[64]; NewId("dlv", id, sizeof(id));
    const char* ps[6] = { id, dl_id, g_user ? g_user : "admin", action ? action : "", detail ? detail : "", at };
    DbRun("INSERT INTO deadline_events(id,deadline_id,actor,action,detail,at) VALUES(?,?,?,?,?,?)", ps, 6);
}

static char* XzDataListLocked(const char* module) {
    cJSON* root = cJSON_CreateObject();
    cJSON* cols = cJSON_CreateArray();
    cJSON* rows = cJSON_CreateArray();
    const char* m = module ? module : "";
    int count = 0;

    if (!strcmp(m, "cases")) {
        cJSON_AddStringToObject(root, "title", "案件");
        DAddCol(cols, "case_no", "案号"); DAddCol(cols, "title", "标题"); DAddCol(cols, "type", "类型");
        DAddCol(cols, "status", "状态"); DAddCol(cols, "severity", "等级"); DAddCol(cols, "owner", "承办");
        DAddCol(cols, "created_at", "创建时间");
        sqlite3_stmt* st = NULL;
        S.prepare_v2(g_db, "SELECT id,case_no,COALESCE(title,''),COALESCE(type,''),COALESCE(status,''),COALESCE(severity,''),COALESCE(owner,''),COALESCE(created_at,'') FROM cases ORDER BY created_at DESC LIMIT 300", -1, &st, NULL);
        const char* keys[] = { "id","case_no","title","type","status","severity","owner","created_at" };
        while (st && S.step(st) == SQLITE_ROW) { DAddRow(rows, st, keys, 8); count++; }
        S.finalize(st);
    } else if (!strcmp(m, "persons")) {
        cJSON_AddStringToObject(root, "title", "人员");
        DAddCol(cols, "name", "姓名"); DAddCol(cols, "gender", "性别"); DAddCol(cols, "id_no", "证件号");
        DAddCol(cols, "tags", "标签"); DAddCol(cols, "created_at", "登记时间");
        sqlite3_stmt* st = NULL;
        S.prepare_v2(g_db, "SELECT id,name,COALESCE(gender,''),CASE WHEN id_no IS NULL OR id_no='' THEN '' ELSE '已加密' END,COALESCE(tags,''),COALESCE(created_at,'') FROM persons ORDER BY created_at DESC LIMIT 300", -1, &st, NULL);
        const char* keys[] = { "id","name","gender","id_no","tags","created_at" };
        while (st && S.step(st) == SQLITE_ROW) { DAddRow(rows, st, keys, 6); count++; }
        S.finalize(st);
    } else if (!strcmp(m, "evidence")) {
        cJSON_AddStringToObject(root, "title", "证据");
        DAddCol(cols, "code", "编号"); DAddCol(cols, "case_no", "案件"); DAddCol(cols, "type", "类型");
        DAddCol(cols, "status", "状态"); DAddCol(cols, "hash", "哈希"); DAddCol(cols, "collected_at", "提取时间");
        sqlite3_stmt* st = NULL;
        S.prepare_v2(g_db, "SELECT e.id,COALESCE(e.code,''),COALESCE(c.case_no,''),COALESCE(e.type,''),COALESCE(e.status,''),COALESCE(substr(e.hash,1,16),''),COALESCE(e.collected_at,'') FROM evidence e LEFT JOIN cases c ON c.id=e.case_id ORDER BY e.collected_at DESC LIMIT 300", -1, &st, NULL);
        const char* keys[] = { "id","code","case_no","type","status","hash","collected_at" };
        while (st && S.step(st) == SQLITE_ROW) { DAddRow(rows, st, keys, 7); count++; }
        S.finalize(st);
    } else if (!strcmp(m, "documents")) {
        cJSON_AddStringToObject(root, "title", "文书");
        DAddCol(cols, "title", "标题"); DAddCol(cols, "type", "类型"); DAddCol(cols, "status", "状态");
        DAddCol(cols, "version", "版本"); DAddCol(cols, "case_no", "案件"); DAddCol(cols, "created_at", "创建时间");
        sqlite3_stmt* st = NULL;
        S.prepare_v2(g_db, "SELECT d.id,COALESCE(d.title,''),COALESCE(d.type,''),COALESCE(d.status,''),COALESCE(CAST(d.version AS TEXT),'1'),COALESCE(c.case_no,''),COALESCE(d.created_at,'') FROM documents d LEFT JOIN cases c ON c.id=d.case_id ORDER BY d.created_at DESC LIMIT 300", -1, &st, NULL);
        const char* keys[] = { "id","title","type","status","version","case_no","created_at" };
        while (st && S.step(st) == SQLITE_ROW) { DAddRow(rows, st, keys, 7); count++; }
        S.finalize(st);
    } else if (!strcmp(m, "deadlines")) {
        cJSON_AddStringToObject(root, "title", "期限");
        DAddCol(cols, "node_type", "节点"); DAddCol(cols, "case_no", "案件"); DAddCol(cols, "due_at", "到期");
        DAddCol(cols, "status", "状态"); DAddCol(cols, "level", "预警"); DAddCol(cols, "legal_basis", "法条");
        sqlite3_stmt* st = NULL;
        S.prepare_v2(g_db,
            "SELECT dl.id,COALESCE(dl.node_type,''),COALESCE(c.case_no,''),COALESCE(dl.due_at,''),COALESCE(dl.status,''),"
            "CASE WHEN dl.status='DONE' THEN '已完成' "
            "WHEN dl.due_at < datetime('now','localtime') THEN '已超期' "
            "WHEN dl.due_at < datetime('now','localtime','+4 hours') THEN 'T-4h' "
            "WHEN dl.due_at < datetime('now','localtime','+12 hours') THEN 'T-12h' "
            "WHEN dl.due_at < datetime('now','localtime','+24 hours') THEN 'T-24h' "
            "WHEN dl.due_at < datetime('now','localtime','+72 hours') THEN 'T-72h' ELSE '正常' END,"
            "COALESCE(dl.legal_basis,'') FROM deadlines dl LEFT JOIN cases c ON c.id=dl.case_id ORDER BY dl.due_at ASC LIMIT 300",
            -1, &st, NULL);
        const char* keys[] = { "id","node_type","case_no","due_at","status","level","legal_basis" };
        while (st && S.step(st) == SQLITE_ROW) { DAddRow(rows, st, keys, 7); count++; }
        S.finalize(st);
    } else if (!strcmp(m, "properties")) {
        cJSON_AddStringToObject(root, "title", "涉案财物");
        DAddCol(cols, "code", "编号"); DAddCol(cols, "name", "名称"); DAddCol(cols, "category", "类别");
        DAddCol(cols, "status", "状态"); DAddCol(cols, "value", "价值"); DAddCol(cols, "case_no", "案件");
        sqlite3_stmt* st = NULL;
        S.prepare_v2(g_db, "SELECT p.id,COALESCE(p.code,''),COALESCE(p.name,''),COALESCE(p.category,''),COALESCE(p.status,''),COALESCE(CAST(p.value AS TEXT),''),COALESCE(c.case_no,'') FROM properties p LEFT JOIN cases c ON c.id=p.case_id ORDER BY p.created_at DESC LIMIT 300", -1, &st, NULL);
        const char* keys[] = { "id","code","name","category","status","value","case_no" };
        while (st && S.step(st) == SQLITE_ROW) { DAddRow(rows, st, keys, 7); count++; }
        S.finalize(st);
    } else if (!strcmp(m, "meetings")) {
        cJSON_AddStringToObject(root, "title", "会议 / 审讯");
        DAddCol(cols, "title", "标题"); DAddCol(cols, "kind", "类型"); DAddCol(cols, "status", "状态"); DAddCol(cols, "created_at", "创建时间");
        sqlite3_stmt* st = NULL;
        S.prepare_v2(g_db, "SELECT id,COALESCE(title,''),COALESCE(kind,''),COALESCE(status,''),COALESCE(created_at,'') FROM meetings ORDER BY created_at DESC LIMIT 300", -1, &st, NULL);
        const char* keys[] = { "id","title","kind","status","created_at" };
        while (st && S.step(st) == SQLITE_ROW) { DAddRow(rows, st, keys, 5); count++; }
        S.finalize(st);
    } else if (!strcmp(m, "agents")) {
        cJSON_AddStringToObject(root, "title", "Agent 编排");
        DAddCol(cols, "name", "名称"); DAddCol(cols, "code", "编码"); DAddCol(cols, "role", "职责");
        sqlite3_stmt* st = NULL;
        S.prepare_v2(g_db, "SELECT code,COALESCE(name,''),code,COALESCE(role,'') FROM agents ORDER BY code", -1, &st, NULL);
        const char* keys[] = { "id","name","code","role" };
        while (st && S.step(st) == SQLITE_ROW) { DAddRow(rows, st, keys, 4); count++; }
        S.finalize(st);
    } else if (!strcmp(m, "audit")) {
        cJSON_AddStringToObject(root, "title", "审计日志");
        DAddCol(cols, "seq", "#"); DAddCol(cols, "at", "时间"); DAddCol(cols, "actor", "操作人");
        DAddCol(cols, "action", "动作"); DAddCol(cols, "resource", "对象"); DAddCol(cols, "hash", "哈希");
        sqlite3_stmt* st = NULL;
        S.prepare_v2(g_db, "SELECT CAST(seq AS TEXT),CAST(seq AS TEXT),COALESCE(at,''),COALESCE(actor,''),COALESCE(action,''),COALESCE(resource,''),COALESCE(substr(hash,1,16),'') FROM audit_events ORDER BY seq DESC LIMIT 300", -1, &st, NULL);
        const char* keys[] = { "id","seq","at","actor","action","resource","hash" };
        while (st && S.step(st) == SQLITE_ROW) { DAddRow(rows, st, keys, 7); count++; }
        S.finalize(st);
    } else {
        cJSON_Delete(cols); cJSON_Delete(rows); cJSON_Delete(root);
        return _strdup("{\"title\":\"未知模块\",\"columns\":[],\"rows\":[],\"count\":0}");
    }

    cJSON_AddItemToObject(root, "columns", cols);
    cJSON_AddItemToObject(root, "rows", rows);
    {
        /* 全量条数：列表仅加载最近 300 条，界面据此提示“已加载/总数”，避免把 300 当成全部 */
        int totalCount = count;
        if (!strcmp(m, "cases")) totalCount = DbInt("SELECT COUNT(*) FROM cases", NULL, 0);
        else if (!strcmp(m, "persons")) totalCount = DbInt("SELECT COUNT(*) FROM persons", NULL, 0);
        else if (!strcmp(m, "evidence")) totalCount = DbInt("SELECT COUNT(*) FROM evidence", NULL, 0);
        else if (!strcmp(m, "documents")) totalCount = DbInt("SELECT COUNT(*) FROM documents", NULL, 0);
        else if (!strcmp(m, "deadlines")) totalCount = DbInt("SELECT COUNT(*) FROM deadlines", NULL, 0);
        else if (!strcmp(m, "properties")) totalCount = DbInt("SELECT COUNT(*) FROM properties", NULL, 0);
        else if (!strcmp(m, "meetings")) totalCount = DbInt("SELECT COUNT(*) FROM meetings", NULL, 0);
        else if (!strcmp(m, "agents")) totalCount = DbInt("SELECT COUNT(*) FROM agents", NULL, 0);
        else if (!strcmp(m, "audit")) totalCount = DbInt("SELECT COUNT(*) FROM audit_events", NULL, 0);
        cJSON_AddNumberToObject(root, "total", totalCount);
    }
    cJSON_AddNumberToObject(root, "count", count);
    char* s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return s;
}

char* XzDataList(const char* module) {
    DbLock();
    char* r = XzDataListLocked(module);
    DbUnlock();
    return r;
}

static void DAddField(cJSON* arr, const char* label, const char* value) {
    cJSON* f = cJSON_CreateArray();
    cJSON_AddItemToArray(f, cJSON_CreateString(label ? label : ""));
    cJSON_AddItemToArray(f, cJSON_CreateString(value ? value : ""));
    cJSON_AddItemToArray(arr, f);
}

static char* XzDataDetailLocked(const char* module, const char* id) {
    cJSON* root = cJSON_CreateObject();
    cJSON* fields = cJSON_CreateArray();
    cJSON* actions = cJSON_CreateArray();
    const char* m = module ? module : "";
    const char* theId = id ? id : "";
    char title[256] = "";

    if (!strcmp(m, "cases")) {
        sqlite3_stmt* st = NULL;
        S.prepare_v2(g_db, "SELECT case_no,title,type,status,severity,owner,summary,created_at FROM cases WHERE id=?", -1, &st, NULL);
        S.bind_text(st, 1, theId, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            _snprintf(title, sizeof(title), "%s", S.column_text(st, 1) ? (const char*)S.column_text(st, 1) : "");
            DAddField(fields, "案号", (const char*)S.column_text(st, 0));
            DAddField(fields, "标题", (const char*)S.column_text(st, 1));
            DAddField(fields, "类型", (const char*)S.column_text(st, 2));
            const char* status = (const char*)S.column_text(st, 3);
            DAddField(fields, "状态", status);
            DAddField(fields, "等级", (const char*)S.column_text(st, 4));
            DAddField(fields, "承办人", (const char*)S.column_text(st, 5));
            DAddField(fields, "摘要", (const char*)S.column_text(st, 6));
            DAddField(fields, "创建时间", (const char*)S.column_text(st, 7));
            char cnt[128];
            int ev = DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=?", (const char*[]){theId}, 1);
            int dc = DbInt("SELECT COUNT(*) FROM documents WHERE case_id=?", (const char*[]){theId}, 1);
            int dl = DbInt("SELECT COUNT(*) FROM deadlines WHERE case_id=?", (const char*[]){theId}, 1);
            _snprintf(cnt, sizeof(cnt), "证据 %d · 文书 %d · 期限 %d", ev, dc, dl);
            DAddField(fields, "关联", cnt);
            char tl[3000] = "";
            sqlite3_stmt* te = NULL;
            S.prepare_v2(g_db, "SELECT at,kind,COALESCE(detail,'') FROM (SELECT seq,at,kind,detail FROM case_events WHERE case_id=? ORDER BY seq DESC LIMIT 20) ORDER BY seq ASC", -1, &te, NULL);
            S.bind_text(te, 1, theId, -1, SQLITE_TRANSIENT);
            while (te && S.step(te) == SQLITE_ROW) {
                char line[260];
                _snprintf(line, sizeof(line), "%s  %s%s%s\n", S.column_text(te,0) ? (const char*)S.column_text(te,0) : "",
                    S.column_text(te,1) ? (const char*)S.column_text(te,1) : "",
                    S.column_text(te,2) && ((const char*)S.column_text(te,2))[0] ? " · " : "",
                    S.column_text(te,2) ? (const char*)S.column_text(te,2) : "");
                if (strlen(tl) + strlen(line) < sizeof(tl) - 1) strcat(tl, line);
            }
            S.finalize(te);
            DAddField(fields, "时间线", tl[0] ? tl : "暂无业务动作记录");
            cJSON_AddItemToArray(actions, DActionItem("case.dossier", "生成组卷材料", theId, NULL));
            if (!strcmp(status, "ACCEPTED")) { cJSON_AddItemToArray(actions, DActionItem("case.transition", "立案", theId, "FILED")); cJSON_AddItemToArray(actions, DActionItem("case.transition", "不予立案", theId, "NOT_FILED")); }
            else if (!strcmp(status, "FILED")) cJSON_AddItemToArray(actions, DActionItem("case.transition", "进入侦查", theId, "INVESTIGATING"));
            else if (!strcmp(status, "INVESTIGATING")) { cJSON_AddItemToArray(actions, DActionItem("case.transition", "移送审查起诉", theId, "TRANSFERRED")); cJSON_AddItemToArray(actions, DActionItem("case.transition", "结案", theId, "CLOSED")); }
            else if (!strcmp(status, "TRANSFERRED")) { cJSON_AddItemToArray(actions, DActionItem("case.transition", "退回补充侦查", theId, "SUPPLEMENT")); cJSON_AddItemToArray(actions, DActionItem("case.transition", "结案", theId, "CLOSED")); }
            else if (!strcmp(status, "SUPPLEMENT")) cJSON_AddItemToArray(actions, DActionItem("case.transition", "继续侦查", theId, "INVESTIGATING"));
            else if (!strcmp(status, "CLOSED")) cJSON_AddItemToArray(actions, DActionItem("case.transition", "归档", theId, "ARCHIVED"));
        }
        S.finalize(st);
    } else if (!strcmp(m, "persons")) {
        sqlite3_stmt* st = NULL;
        S.prepare_v2(g_db, "SELECT name,gender,id_no,tags,created_at FROM persons WHERE id=?", -1, &st, NULL);
        S.bind_text(st, 1, theId, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            _snprintf(title, sizeof(title), "%s", S.column_text(st, 0) ? (const char*)S.column_text(st, 0) : "");
            DAddField(fields, "姓名", (const char*)S.column_text(st, 0));
            DAddField(fields, "性别", (const char*)S.column_text(st, 1));
            const char* enc = (const char*)S.column_text(st, 2);
            char idbuf[256] = "";
            if (enc && enc[0]) { char* dec = UnprotectHex(enc); if (dec) { _snprintf(idbuf, sizeof(idbuf), "%s", dec[0] ? dec : "已加密"); free(dec); } else _snprintf(idbuf, sizeof(idbuf), "已加密"); }
            DAddField(fields, "证件号", idbuf);
            DAddField(fields, "标签", (const char*)S.column_text(st, 3));
            DAddField(fields, "登记时间", (const char*)S.column_text(st, 4));
            sqlite3_stmt* st2 = NULL;
            S.prepare_v2(g_db, "SELECT c.case_no,cp.role FROM case_persons cp LEFT JOIN cases c ON c.id=cp.case_id WHERE cp.person_id=?", -1, &st2, NULL);
            S.bind_text(st2, 1, theId, -1, SQLITE_TRANSIENT);
            char links[1024] = "";
            while (st2 && S.step(st2) == SQLITE_ROW) {
                const char* no = (const char*)S.column_text(st2, 0);
                const char* role = (const char*)S.column_text(st2, 1);
                if (strlen(links) < sizeof(links) - 80) { strncat(links, no ? no : "", 60); strncat(links, "(", 2); strncat(links, role ? role : "", 60); strncat(links, ") ", 3); }
            }
            S.finalize(st2);
            DAddField(fields, "关联案件", links);
        }
        S.finalize(st);
    } else if (!strcmp(m, "evidence")) {
        sqlite3_stmt* st = NULL;
        S.prepare_v2(g_db, "SELECT code,type,status,source,hash,description,collected_at FROM evidence WHERE id=?", -1, &st, NULL);
        S.bind_text(st, 1, theId, -1, SQLITE_TRANSIENT);
        char status[32] = "";
        if (S.step(st) == SQLITE_ROW) {
            _snprintf(title, sizeof(title), "%s", S.column_text(st, 0) ? (const char*)S.column_text(st, 0) : "");
            DAddField(fields, "编号", (const char*)S.column_text(st, 0));
            DAddField(fields, "类型", (const char*)S.column_text(st, 1));
            _snprintf(status, sizeof(status), "%s", S.column_text(st, 2) ? (const char*)S.column_text(st, 2) : "");
            DAddField(fields, "状态", status);
            DAddField(fields, "来源", (const char*)S.column_text(st, 3));
            DAddField(fields, "哈希", (const char*)S.column_text(st, 4));
            DAddField(fields, "描述", (const char*)S.column_text(st, 5));
            DAddField(fields, "提取时间", (const char*)S.column_text(st, 6));
            char chain[2400] = "";
            sqlite3_stmt* ct = NULL;
            S.prepare_v2(g_db, "SELECT action,COALESCE(from_party,''),COALESCE(to_party,''),COALESCE(at,'') FROM evidence_custody WHERE evidence_id=? ORDER BY rowid", -1, &ct, NULL);
            S.bind_text(ct, 1, theId, -1, SQLITE_TRANSIENT);
            while (ct && S.step(ct) == SQLITE_ROW) {
                char line[240];
                _snprintf(line, sizeof(line), "%s  %s  %s→%s\n", S.column_text(ct,3), S.column_text(ct,0), S.column_text(ct,1), S.column_text(ct,2));
                if (strlen(chain) + strlen(line) < sizeof(chain) - 1) strcat(chain, line);
            }
            S.finalize(ct);
            char cv[256] = ""; DCustodyVerify(theId, cv, sizeof(cv));
            DAddField(fields, "保管链", chain[0] ? chain : "暂无流转记录");
            DAddField(fields, "链校验", cv);
            cJSON_AddItemToArray(actions, DActionItem("evidence.verifyCustody", "校验保管链", theId, NULL));
            static const char* evNext[][2] = { {"DISCOVERED","EXTRACTED"},{"EXTRACTED","SEALED"},{"SEALED","SUBMITTED"},{"SUBMITTED","TESTED"},{"TESTED","NOTIFIED"},{"NOTIFIED","TRANSFERRED"},{"TRANSFERRED","ARCHIVED"} };
            static const char* evLabel[][2] = { {"DISCOVERED","标记提取"},{"EXTRACTED","封存"},{"SEALED","送检"},{"SUBMITTED","鉴定完成"},{"TESTED","告知"},{"NOTIFIED","移送"},{"TRANSFERRED","归档"} };
            for (int i = 0; i < 7; i++) if (!strcmp(status, evNext[i][0])) cJSON_AddItemToArray(actions, DActionItem("evidence.transition", evLabel[i][1], theId, evNext[i][1]));
            if (strcmp(status, "DISCOVERED") == 0 || strcmp(status, "EXTRACTED") == 0) cJSON_AddItemToArray(actions, DActionItem("evidence.transition", "驳回", theId, "REJECTED"));
        }
        S.finalize(st);
    } else if (!strcmp(m, "documents")) {
        sqlite3_stmt* st = NULL;
        S.prepare_v2(g_db, "SELECT title,type,status,version,content,seal_hash,created_at FROM documents WHERE id=?", -1, &st, NULL);
        S.bind_text(st, 1, theId, -1, SQLITE_TRANSIENT);
        char status[32] = "";
        if (S.step(st) == SQLITE_ROW) {
            _snprintf(title, sizeof(title), "%s", S.column_text(st, 0) ? (const char*)S.column_text(st, 0) : "");
            DAddField(fields, "标题", (const char*)S.column_text(st, 0));
            DAddField(fields, "类型", (const char*)S.column_text(st, 1));
            _snprintf(status, sizeof(status), "%s", S.column_text(st, 2) ? (const char*)S.column_text(st, 2) : "");
            DAddField(fields, "状态", status);
            DAddField(fields, "版本", (const char*)S.column_text(st, 3));
            DAddField(fields, "签章哈希", (const char*)S.column_text(st, 5));
            DAddField(fields, "创建时间", (const char*)S.column_text(st, 6));
            DAddField(fields, "内容预览", (const char*)S.column_text(st, 4));
            char hist[2200] = "";
            sqlite3_stmt* dh = NULL;
            S.prepare_v2(g_db, "SELECT at,COALESCE(actor,''),COALESCE(from_status,''),COALESCE(to_status,''),COALESCE(detail,'') FROM document_events WHERE document_id=? ORDER BY at ASC", -1, &dh, NULL);
            S.bind_text(dh, 1, theId, -1, SQLITE_TRANSIENT);
            while (dh && S.step(dh) == SQLITE_ROW) {
                char line[260];
                _snprintf(line, sizeof(line), "%s  %s  %s→%s  %s\n", S.column_text(dh,0), S.column_text(dh,1), S.column_text(dh,2), S.column_text(dh,3), S.column_text(dh,4));
                if (strlen(hist) + strlen(line) < sizeof(hist) - 1) strcat(hist, line);
            }
            S.finalize(dh);
            DAddField(fields, "流转记录", hist[0] ? hist : "暂无审批留痕");
            if (!strcmp(status, "DRAFT")) cJSON_AddItemToArray(actions, DActionItem("document.transition", "提交审核", theId, "REVIEW"));
            else if (!strcmp(status, "REVIEW")) { cJSON_AddItemToArray(actions, DActionItem("document.transition", "批准", theId, "APPROVED")); cJSON_AddItemToArray(actions, DActionItem("document.transition", "退回", theId, "RETURNED")); }
            else if (!strcmp(status, "RETURNED")) cJSON_AddItemToArray(actions, DActionItem("document.transition", "重新编辑", theId, "DRAFT"));
            else if (!strcmp(status, "APPROVED")) cJSON_AddItemToArray(actions, DActionItem("document.transition", "电子签章", theId, "SEALED"));
            else if (!strcmp(status, "SEALED")) cJSON_AddItemToArray(actions, DActionItem("document.transition", "登记送达", theId, "SERVED"));
            else if (!strcmp(status, "SERVED")) cJSON_AddItemToArray(actions, DActionItem("document.transition", "归档", theId, "ARCHIVED"));
            if (!strcmp(status, "DRAFT")) cJSON_AddItemToArray(actions, DActionItem("document.transition", "作废", theId, "CANCELLED"));
        }
        S.finalize(st);
    } else if (!strcmp(m, "deadlines")) {
        sqlite3_stmt* st = NULL;
        S.prepare_v2(g_db, "SELECT node_type,due_at,status,legal_basis,case_id FROM deadlines WHERE id=?", -1, &st, NULL);
        S.bind_text(st, 1, theId, -1, SQLITE_TRANSIENT);
        char status[32] = "";
        if (S.step(st) == SQLITE_ROW) {
            _snprintf(title, sizeof(title), "%s", S.column_text(st, 0) ? (const char*)S.column_text(st, 0) : "");
            DAddField(fields, "节点", (const char*)S.column_text(st, 0));
            DAddField(fields, "到期", (const char*)S.column_text(st, 1));
            _snprintf(status, sizeof(status), "%s", S.column_text(st, 2) ? (const char*)S.column_text(st, 2) : "");
            DAddField(fields, "状态", status);
            DAddField(fields, "法条依据", (const char*)S.column_text(st, 3));
            char* lv = DbScalar("SELECT CASE WHEN status='DONE' THEN '已完成' WHEN due_at < datetime('now','localtime') THEN '已超期' "
                "WHEN due_at < datetime('now','localtime','+4 hours') THEN 'T-4h' WHEN due_at < datetime('now','localtime','+12 hours') THEN 'T-12h' "
                "WHEN due_at < datetime('now','localtime','+24 hours') THEN 'T-24h' WHEN due_at < datetime('now','localtime','+72 hours') THEN 'T-72h' ELSE '正常' END "
                "FROM deadlines WHERE id=?", (const char*[]){theId}, 1);
            DAddField(fields, "预警级别", lv ? lv : "");
            free(lv);
            if (strcmp(status, "DONE") != 0) {
                cJSON_AddItemToArray(actions, DActionItem("deadline.done", "标记完成", theId, NULL));
                cJSON_AddItemToArray(actions, DActionItem("deadline.extend", "延期", theId, NULL));
            }
        }
        S.finalize(st);
    } else if (!strcmp(m, "properties")) {
        sqlite3_stmt* st = NULL;
        S.prepare_v2(g_db, "SELECT code,name,category,status,value,created_at FROM properties WHERE id=?", -1, &st, NULL);
        S.bind_text(st, 1, theId, -1, SQLITE_TRANSIENT);
        char status[32] = "";
        if (S.step(st) == SQLITE_ROW) {
            _snprintf(title, sizeof(title), "%s", S.column_text(st, 1) ? (const char*)S.column_text(st, 1) : "");
            DAddField(fields, "编号", (const char*)S.column_text(st, 0));
            DAddField(fields, "名称", (const char*)S.column_text(st, 1));
            DAddField(fields, "类别", (const char*)S.column_text(st, 2));
            _snprintf(status, sizeof(status), "%s", S.column_text(st, 3) ? (const char*)S.column_text(st, 3) : "");
            DAddField(fields, "状态", status);
            DAddField(fields, "价值", (const char*)S.column_text(st, 4));
            DAddField(fields, "登记时间", (const char*)S.column_text(st, 5));
            static const char* pNext[][2] = { {"SEIZED","IN_CUSTODY"},{"IN_CUSTODY","APPRAISED"},{"APPRAISED","RETURNED"},{"APPRAISED","TRANSFERRED"},{"APPRAISED","DISPOSED"},{"IN_CUSTODY","RETURNED"} };
            static const char* pLabel[][2] = { {"SEIZED","入库保管"},{"IN_CUSTODY","完成估价"},{"APPRAISED","返还"},{"APPRAISED","移送"},{"APPRAISED","处置"},{"IN_CUSTODY","返还"} };
            for (int i = 0; i < 6; i++) if (!strcmp(status, pNext[i][0])) cJSON_AddItemToArray(actions, DActionItem("property.transition", pLabel[i][1], theId, pNext[i][1]));
        }
        S.finalize(st);
    } else if (!strcmp(m, "meetings")) {
        sqlite3_stmt* st = NULL;
        S.prepare_v2(g_db, "SELECT title,kind,status,created_at FROM meetings WHERE id=?", -1, &st, NULL);
        S.bind_text(st, 1, theId, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            _snprintf(title, sizeof(title), "%s", S.column_text(st, 0) ? (const char*)S.column_text(st, 0) : "");
            DAddField(fields, "标题", (const char*)S.column_text(st, 0));
            DAddField(fields, "类型", (const char*)S.column_text(st, 1));
            DAddField(fields, "状态", (const char*)S.column_text(st, 2));
            DAddField(fields, "创建时间", (const char*)S.column_text(st, 3));
            int u = DbInt("SELECT COUNT(*) FROM utterances WHERE meeting_id=?", (const char*[]){theId}, 1);
            char buf[64]; _snprintf(buf, sizeof(buf), "%d 条", u); DAddField(fields, "转写条数", buf);
            char excerpt[3600] = ""; sqlite3_stmt* us = NULL;
            S.prepare_v2(g_db, "SELECT speaker,text FROM utterances WHERE meeting_id=? ORDER BY ms ASC, rowid ASC LIMIT 60", -1, &us, NULL);
            S.bind_text(us, 1, theId, -1, SQLITE_TRANSIENT);
            while (us && S.step(us) == SQLITE_ROW) {
                char line[300];
                _snprintf(line, sizeof(line), "发言人%d：%s\n", S.column_int(us,0), S.column_text(us,1) ? (const char*)S.column_text(us,1) : "");
                if (strlen(excerpt) + strlen(line) < sizeof(excerpt) - 1) strcat(excerpt, line);
            }
            S.finalize(us);
            DAddField(fields, "转写摘录", excerpt[0] ? excerpt : "（暂无，可上传音视频自动转写）");
            DAddField(fields, "操作", "可添加转写并生成纪要");
            cJSON_AddItemToArray(actions, DActionItem("meeting.minutes", "生成纪要", theId, NULL));
            cJSON_AddItemToArray(actions, DActionItem("meeting.addUtterance", "添加转写", theId, NULL));
            cJSON_AddItemToArray(actions, DActionItem("interrogation.analyze", "智能审讯分析", theId, NULL));
            cJSON_AddItemToArray(actions, DActionItem("interrogation.qc", "实时质控告警", theId, NULL));
            cJSON_AddItemToArray(actions, DActionItem("interrogation.qc.run", "重跑质控规则", theId, NULL));
        }
        S.finalize(st);
    } else if (!strcmp(m, "agents")) {
        sqlite3_stmt* st = NULL;
        S.prepare_v2(g_db, "SELECT name,role FROM agents WHERE code=?", -1, &st, NULL);
        S.bind_text(st, 1, theId, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            _snprintf(title, sizeof(title), "%s", S.column_text(st, 0) ? (const char*)S.column_text(st, 0) : "");
            DAddField(fields, "名称", (const char*)S.column_text(st, 0));
            DAddField(fields, "职责", (const char*)S.column_text(st, 1));
            cJSON_AddItemToArray(actions, DActionItem("agent.run", "立即运行", theId, NULL));
        }
        S.finalize(st);
    } else if (!strcmp(m, "audit")) {
        sqlite3_stmt* st = NULL;
        S.prepare_v2(g_db, "SELECT at,actor,action,resource,resource_id,prev_hash,hash,detail FROM audit_events WHERE seq=?", -1, &st, NULL);
        S.bind_text(st, 1, theId, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            _snprintf(title, sizeof(title), "审计事件 #%s", theId);
            DAddField(fields, "时间", (const char*)S.column_text(st, 0));
            DAddField(fields, "操作人", (const char*)S.column_text(st, 1));
            DAddField(fields, "动作", (const char*)S.column_text(st, 2));
            DAddField(fields, "对象", (const char*)S.column_text(st, 3));
            DAddField(fields, "对象ID", (const char*)S.column_text(st, 4));
            DAddField(fields, "前哈希", (const char*)S.column_text(st, 5));
            DAddField(fields, "本哈希", (const char*)S.column_text(st, 6));
            DAddField(fields, "详情", (const char*)S.column_text(st, 7));
        }
        S.finalize(st);
    }

    cJSON_AddStringToObject(root, "title", title[0] ? title : "详情");
    cJSON_AddItemToObject(root, "fields", fields);
    cJSON_AddItemToObject(root, "actions", actions);
    char* s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return s;
}

char* XzDataDetail(const char* module, const char* id) {
    DbLock();
    char* r = XzDataDetailLocked(module, id);
    DbUnlock();
    return r;
}

static int DCaseAllowed(const char* from, const char* to) {
    static const char* map[][2] = { {"ACCEPTED","FILED"},{"ACCEPTED","NOT_FILED"},{"FILED","INVESTIGATING"},
        {"INVESTIGATING","TRANSFERRED"},{"INVESTIGATING","CLOSED"},{"TRANSFERRED","SUPPLEMENT"},
        {"SUPPLEMENT","INVESTIGATING"},{"TRANSFERRED","CLOSED"},{"CLOSED","ARCHIVED"} };
    for (int i = 0; i < 9; i++) if (!strcmp(from, map[i][0]) && !strcmp(to, map[i][1])) return 1;
    return 0;
}
static int DEvidenceAllowed(const char* from, const char* to) {
    static const char* map[][2] = { {"DISCOVERED","EXTRACTED"},{"EXTRACTED","SEALED"},{"SEALED","SUBMITTED"},
        {"SUBMITTED","TESTED"},{"TESTED","NOTIFIED"},{"NOTIFIED","TRANSFERRED"},{"TRANSFERRED","ARCHIVED"},
        {"DISCOVERED","REJECTED"},{"EXTRACTED","REJECTED"} };
    for (int i = 0; i < 9; i++) if (!strcmp(from, map[i][0]) && !strcmp(to, map[i][1])) return 1;
    return 0;
}
static int DDocAllowed(const char* from, const char* to) {
    static const char* map[][2] = { {"DRAFT","REVIEW"},{"REVIEW","APPROVED"},{"REVIEW","RETURNED"},
        {"RETURNED","DRAFT"},{"APPROVED","SEALED"},{"SEALED","SERVED"},{"SERVED","ARCHIVED"},{"DRAFT","CANCELLED"} };
    for (int i = 0; i < 8; i++) if (!strcmp(from, map[i][0]) && !strcmp(to, map[i][1])) return 1;
    return 0;
}
static int DPropAllowed(const char* from, const char* to) {
    static const char* map[][2] = { {"SEIZED","IN_CUSTODY"},{"IN_CUSTODY","APPRAISED"},{"APPRAISED","RETURNED"},
        {"APPRAISED","TRANSFERRED"},{"APPRAISED","DISPOSED"},{"IN_CUSTODY","RETURNED"} };
    for (int i = 0; i < 6; i++) if (!strcmp(from, map[i][0]) && !strcmp(to, map[i][1])) return 1;
    return 0;
}

static const char* DColTxt(sqlite3_stmt* st, int i) {
    const unsigned char* t = S.column_text(st, i);
    return t ? (const char*)t : "";
}

/* 原地按 UTF-8 字符边界截断（不会切坏多字节汉字） */
static void DClipUtf8InPlace(char* s, int maxBytes) {
    int n;
    if (!s || maxBytes <= 0) return;
    n = (int)strlen(s);
    if (n <= maxBytes) return;
    n = maxBytes;
    while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
    s[n] = 0;
}

/* 画像 features 摘要文本（供 AI 阅读的 human-readable 文本，不包含 png_b64） */
static void DPortraitFeatBrief(cJSON* f, char* out, int cap) {
    int len = 0, cnt = 0;
    cJSON* it;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!f || !cJSON_IsObject(f)) return;
    cJSON_ArrayForEach(it, f) {
        const char* k = it->string ? it->string : "";
        char vb[160];
        if (!k[0] || !strcmp(k, "png_b64")) continue;
        vb[0] = 0;
        if (cJSON_IsString(it) && it->valuestring) {
            _snprintf(vb, sizeof(vb), "%s", it->valuestring);
            vb[sizeof(vb) - 1] = 0;
            DClipUtf8InPlace(vb, 120);
        } else if (cJSON_IsNumber(it)) {
            _snprintf(vb, sizeof(vb), "%.4g", it->valuedouble);
        } else if (cJSON_IsBool(it)) {
            _snprintf(vb, sizeof(vb), "%s", cJSON_IsTrue(it) ? "true" : "false");
        } else if (cJSON_IsArray(it)) {
            _snprintf(vb, sizeof(vb), "[%d项]", cJSON_GetArraySize(it));
        } else if (cJSON_IsObject(it)) {
            _snprintf(vb, sizeof(vb), "{%d项}", cJSON_GetArraySize(it));
        }
        if (!vb[0]) continue;
        {
            char kv[320];
            _snprintf(kv, sizeof(kv), "%s%s=%s", cnt ? "；" : "", k, vb);
            kv[sizeof(kv) - 1] = 0;
            if (len + (int)strlen(kv) + 1 >= cap) break;
            memcpy(out + len, kv, strlen(kv) + 1);
            len += (int)strlen(kv);
            cnt++;
            if (cnt >= 12) break;
        }
    }
    DClipUtf8InPlace(out, cap - 1);
}

/* 读取本案模拟画像成果摘要（portrait_sketches），返回 cJSON 数组（调用方 cJSON_Delete）。
 * features 解析为 JSON 对象放回对象；不读取 png_b64。human-readable 摘要写入 textOut。
 * 调用方必须已持有 DbLock（表不存在时 prepare 失败，返回空数组，不报错）。 */
static cJSON* DPortraitsJsonLocked(const char* cid, char* textOut, int textCap) {
    cJSON* arr = cJSON_CreateArray();
    int tlen = 0;
    if (textOut && textCap > 0) textOut[0] = 0;
    if (!arr) return NULL;
    if (!g_db || !cid || !cid[0]) return arr;
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT COALESCE(id,''),COALESCE(target_type,''),COALESCE(name,''),COALESCE(features,''),"
                "COALESCE(note,''),COALESCE(source,''),COALESCE(updated_at,'') FROM portrait_sketches "
                "WHERE case_id=? ORDER BY CASE COALESCE(target_type,'') WHEN 'scene' THEN 0 WHEN 'suspect' THEN 1 "
                "WHEN 'vehicle' THEN 2 WHEN 'evidence' THEN 3 WHEN 'object' THEN 4 ELSE 5 END, "
                "COALESCE(updated_at,'') DESC, rowid DESC LIMIT 12", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                const char* id = DColTxt(st, 0);
                const char* tt = DColTxt(st, 1);
                const char* nm = DColTxt(st, 2);
                const char* feats = DColTxt(st, 3);
                const char* note = DColTxt(st, 4);
                const char* src = DColTxt(st, 5);
                const char* upd = DColTxt(st, 6);
                cJSON* fj = NULL;
                if (!o) continue;
                if (feats && feats[0]) fj = cJSON_Parse(feats);
                if (fj && !cJSON_IsObject(fj) && !cJSON_IsArray(fj)) { cJSON_Delete(fj); fj = NULL; }
                cJSON_AddStringToObject(o, "id", id);
                cJSON_AddStringToObject(o, "target_type", tt);
                cJSON_AddStringToObject(o, "name", nm);
                if (fj) {
                    cJSON_AddItemToObject(o, "features", fj);
                } else {
                    cJSON_AddItemToObject(o, "features", cJSON_CreateObject());
                    if (feats && feats[0]) {
                        char raw[520];
                        _snprintf(raw, sizeof(raw), "%s", feats);
                        raw[sizeof(raw) - 1] = 0;
                        DClipUtf8InPlace(raw, 480);
                        cJSON_AddStringToObject(o, "features_raw", raw);
                    }
                }
                cJSON_AddStringToObject(o, "note", note ? note : "");
                cJSON_AddStringToObject(o, "source", src ? src : "");
                cJSON_AddStringToObject(o, "updated_at", upd ? upd : "");
                cJSON_AddItemToArray(arr, o);
                if (textOut && textCap > 0 && tlen < textCap - 1) {
                    char brief[420] = "", line[900];
                    char ttLabel[32];
                    cJSON* fo = cJSON_GetObjectItemCaseSensitive(o, "features");
                    DPortraitFeatBrief(fo, brief, (int)sizeof(brief));
                    if (!strcmp(tt, "suspect")) _snprintf(ttLabel, sizeof(ttLabel), "%s", "嫌疑人画像");
                    else if (!strcmp(tt, "vehicle")) _snprintf(ttLabel, sizeof(ttLabel), "%s", "车辆画像");
                    else if (!strcmp(tt, "scene")) _snprintf(ttLabel, sizeof(ttLabel), "%s", "现场还原图");
                    else _snprintf(ttLabel, sizeof(ttLabel), "%s", "物证画像");
                    ttLabel[sizeof(ttLabel) - 1] = 0;
                    if (!tlen) {
                        _snprintf(textOut, (size_t)textCap, "%s", "模拟画像成果：\n");
                        tlen = (int)strlen(textOut);
                    }
                    _snprintf(line, sizeof(line), "- [%s] %s（id=%s）特征：%s%s%s\n",
                              ttLabel, nm && nm[0] ? nm : "未命名", id ? id : "",
                              brief[0] ? brief : "（无结构化特征）",
                              note && note[0] ? "；备注：" : "", note && note[0] ? note : "");
                    line[sizeof(line) - 1] = 0;
                    if (tlen + (int)strlen(line) >= textCap) {
                        /* 超出缓冲时按 UTF-8 边界截断后停止追加 */
                        int room = textCap - 1 - tlen;
                        if (room > 0) {
                            memcpy(textOut + tlen, line, (size_t)room);
                            textOut[textCap - 1] = 0;
                            DClipUtf8InPlace(textOut, textCap - 1);
                        }
                        tlen = (int)strlen(textOut);
                    } else {
                        memcpy(textOut + tlen, line, strlen(line) + 1);
                        tlen += (int)strlen(line);
                    }
                }
            }
            S.finalize(st);
        }
    }
    return arr;
}

/* 组装 cite_verify 索引 JSON（案件证据/文书/转写/标注） */
static char* DCiteIndexJson(const char* cid) {
    cJSON* root = cJSON_CreateObject();
    if (!root) return NULL;
    cJSON_AddStringToObject(root, "case_id", cid ? cid : "");
    cJSON* ev = cJSON_CreateArray();
    cJSON* docs = cJSON_CreateArray();
    cJSON* utts = cJSON_CreateArray();
    cJSON* anns = cJSON_CreateArray();
    cJSON_AddItemToObject(root, "evidence", ev);
    cJSON_AddItemToObject(root, "documents", docs);
    cJSON_AddItemToObject(root, "utterances", utts);
    cJSON_AddItemToObject(root, "annotations", anns);
    DbLock();
    if (g_db && cid && cid[0]) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(code,''),COALESCE(description,'') "
                               "FROM evidence WHERE case_id=? LIMIT 1000", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* e = cJSON_CreateObject();
                if (!e) continue;
                cJSON_AddStringToObject(e, "id", DColTxt(st, 0));
                cJSON_AddStringToObject(e, "code", DColTxt(st, 1));
                cJSON_AddStringToObject(e, "description", DColTxt(st, 2));
                cJSON_AddItemToArray(ev, e);
            }
            S.finalize(st);
        }
        st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(title,'') FROM documents WHERE case_id=? LIMIT 500",
                         -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* d = cJSON_CreateObject();
                if (!d) continue;
                cJSON_AddStringToObject(d, "id", DColTxt(st, 0));
                cJSON_AddStringToObject(d, "title", DColTxt(st, 1));
                cJSON_AddItemToArray(docs, d);
            }
            S.finalize(st);
        }
        st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(u.id,''),COALESCE(u.text,'') FROM utterances u "
                               "JOIN meetings m ON m.id=u.meeting_id WHERE m.case_id=? LIMIT 2000",
                         -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* u = cJSON_CreateObject();
                if (!u) continue;
                cJSON_AddStringToObject(u, "id", DColTxt(st, 0));
                cJSON_AddStringToObject(u, "text", DColTxt(st, 1));
                cJSON_AddItemToArray(utts, u);
            }
            S.finalize(st);
        }
        st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(label,''),COALESCE(evidence_id,'') "
                               "FROM scene_annotations WHERE case_id=? LIMIT 1000", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* a = cJSON_CreateObject();
                if (!a) continue;
                cJSON_AddStringToObject(a, "id", DColTxt(st, 0));
                cJSON_AddStringToObject(a, "label", DColTxt(st, 1));
                cJSON_AddStringToObject(a, "evidence_id", DColTxt(st, 2));
                cJSON_AddItemToArray(anns, a);
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    char* out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

/* 组装 hypothesis 输入 JSON（案件/证据/文书/转写/事件/时间线事实） */
static char* DHypothesisInputJson(const char* cid, cJSON* hypotheses) {
    cJSON* root = cJSON_CreateObject();
    if (!root) return NULL;
    cJSON_AddStringToObject(root, "case_id", cid ? cid : "");
    cJSON* cobj = cJSON_CreateObject();
    cJSON* ev = cJSON_CreateArray();
    cJSON* docs = cJSON_CreateArray();
    cJSON* utts = cJSON_CreateArray();
    cJSON* events = cJSON_CreateArray();
    cJSON* facts = cJSON_CreateArray();
    cJSON* portraits = NULL;
    char ptText[4096] = "";
    DbLock();
    if (g_db && cid && cid[0]) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(title,''),COALESCE(summary,''),COALESCE(occurred_at,'') "
                               "FROM cases WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                cJSON_AddStringToObject(cobj, "title", DColTxt(st, 0));
                cJSON_AddStringToObject(cobj, "summary", DColTxt(st, 1));
                cJSON_AddStringToObject(cobj, "occurred_at", DColTxt(st, 2));
            }
            S.finalize(st);
        }
        st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(code,''),COALESCE(type,''),COALESCE(status,''),"
                               "COALESCE(description,''),COALESCE(collected_at,'') FROM evidence "
                               "WHERE case_id=? LIMIT 500", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                if (!o) continue;
                cJSON_AddStringToObject(o, "id", DColTxt(st, 0));
                cJSON_AddStringToObject(o, "code", DColTxt(st, 1));
                cJSON_AddStringToObject(o, "type", DColTxt(st, 2));
                cJSON_AddStringToObject(o, "status", DColTxt(st, 3));
                cJSON_AddStringToObject(o, "description", DColTxt(st, 4));
                cJSON_AddStringToObject(o, "collected_at", DColTxt(st, 5));
                cJSON_AddItemToArray(ev, o);
            }
            S.finalize(st);
        }
        st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(type,''),COALESCE(title,''),COALESCE(status,''),"
                               "COALESCE(substr(content,1,4000),'') FROM documents WHERE case_id=? LIMIT 300",
                         -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                if (!o) continue;
                cJSON_AddStringToObject(o, "id", DColTxt(st, 0));
                cJSON_AddStringToObject(o, "type", DColTxt(st, 1));
                cJSON_AddStringToObject(o, "title", DColTxt(st, 2));
                cJSON_AddStringToObject(o, "status", DColTxt(st, 3));
                cJSON_AddStringToObject(o, "content", DColTxt(st, 4));
                cJSON_AddItemToArray(docs, o);
            }
            S.finalize(st);
        }
        st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(u.id,''),COALESCE(u.text,''),u.speaker FROM utterances u "
                               "JOIN meetings m ON m.id=u.meeting_id WHERE m.case_id=? LIMIT 2000",
                         -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                if (!o) continue;
                char spk[32];
                _snprintf(spk, sizeof(spk), "%d", S.column_int(st, 2));
                spk[sizeof(spk) - 1] = 0;
                cJSON_AddStringToObject(o, "id", DColTxt(st, 0));
                cJSON_AddStringToObject(o, "text", DColTxt(st, 1));
                cJSON_AddStringToObject(o, "speaker", spk);
                cJSON_AddItemToArray(utts, o);
            }
            S.finalize(st);
        }
        st = NULL;
        if (S.prepare_v2(g_db, "SELECT seq,COALESCE(kind,''),COALESCE(detail,''),COALESCE(at,'') "
                               "FROM case_events WHERE case_id=? ORDER BY seq LIMIT 500", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                if (!o) continue;
                cJSON_AddNumberToObject(o, "seq", (double)S.column_int(st, 0));
                cJSON_AddStringToObject(o, "kind", DColTxt(st, 1));
                cJSON_AddStringToObject(o, "detail", DColTxt(st, 2));
                cJSON_AddStringToObject(o, "at", DColTxt(st, 3));
                cJSON_AddItemToArray(events, o);
            }
            S.finalize(st);
        }
        KgEnsureTables();
        st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(subject,''),COALESCE(predicate,''),"
                               "COALESCE(object,''),COALESCE(confidence,0) FROM kg_facts WHERE case_id=? LIMIT 500",
                         -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                if (!o) continue;
                cJSON_AddStringToObject(o, "id", DColTxt(st, 0));
                cJSON_AddStringToObject(o, "subject", DColTxt(st, 1));
                cJSON_AddStringToObject(o, "predicate", DColTxt(st, 2));
                cJSON_AddStringToObject(o, "object", DColTxt(st, 3));
                cJSON_AddNumberToObject(o, "confidence", atof(DColTxt(st, 4)));
                cJSON_AddItemToArray(facts, o);
            }
            S.finalize(st);
        }
        /* 模拟画像成果（portrait_sketches）：features 解析为 JSON，不含 png_b64 */
        portraits = DPortraitsJsonLocked(cid, ptText, (int)sizeof(ptText));
    }
    DbUnlock();
    cJSON_AddItemToObject(root, "case", cobj);
    cJSON_AddItemToObject(root, "evidence", ev);
    cJSON_AddItemToObject(root, "documents", docs);
    cJSON_AddItemToObject(root, "utterances", utts);
    cJSON_AddItemToObject(root, "events", events);
    cJSON_AddItemToObject(root, "timeline_facts", facts);
    cJSON_AddItemToObject(root, "portraits", portraits ? portraits : cJSON_CreateArray());
    cJSON_AddStringToObject(root, "portraits_text", ptText);
    if (hypotheses && cJSON_IsArray(hypotheses))
        cJSON_AddItemToObject(root, "hypotheses", cJSON_Duplicate(hypotheses, 1));
    char* out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

/* ---- 通用记录读取/更新/删除辅助（语义工具的全量 CRUD 落点） ---- */
static char* XzDcOkMsg(const char* msg) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return _strdup("{\"ok\":true}");
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddStringToObject(o, "message", msg ? msg : "");
    char* s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s;
}
static char* XzDcGetById(const char* table, const char* fields, const char* id) {
    if (!id || !id[0]) return cJSON_PrintUnformatted(DRespFail("缺少 id"));
    char sql[768];
    _snprintf(sql, sizeof(sql), "SELECT %s FROM %s WHERE id=? LIMIT 1", fields, table);
    sql[sizeof(sql) - 1] = 0;
    sqlite3_stmt* st = NULL;
    cJSON* o = NULL;
    DbLock();
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            o = cJSON_CreateObject();
            if (o) {
                cJSON_AddBoolToObject(o, "ok", 1);
                int n = S.column_count(st), i;
                for (i = 0; i < n; i++) {
                    const char* cn = S.column_name(st, i);
                    const unsigned char* tv = S.column_text(st, i);
                    cJSON_AddStringToObject(o, cn ? cn : "col", tv ? (const char*)tv : "");
                }
            }
        }
    }
    S.finalize(st);
    DbUnlock();
    if (!o) return cJSON_PrintUnformatted(DRespFail("记录不存在"));
    {
        char* js = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
        return js;
    }
}
/* 记录归属案件查询：用于修改/删除时补写案件时间线（无归属返回 NULL） */
static char* XzDcCaseIdOf(const char* table, const char* id) {
    if (!table || !id || !id[0]) return NULL;
    if (!strcmp(table, "cases")) return _strdup(id);
    char sql[160];
    if (!strcmp(table, "evidence")) _snprintf(sql, sizeof(sql), "SELECT case_id FROM evidence WHERE id=?");
    else if (!strcmp(table, "documents")) _snprintf(sql, sizeof(sql), "SELECT case_id FROM documents WHERE id=?");
    else if (!strcmp(table, "deadlines")) _snprintf(sql, sizeof(sql), "SELECT case_id FROM deadlines WHERE id=?");
    else if (!strcmp(table, "properties")) _snprintf(sql, sizeof(sql), "SELECT case_id FROM properties WHERE id=?");
    else if (!strcmp(table, "meetings")) _snprintf(sql, sizeof(sql), "SELECT case_id FROM meetings WHERE id=?");
    else return NULL;
    sql[sizeof(sql) - 1] = 0;
    return DbScalar(sql, (const char*[]){id}, 1);
}
/* 表名转审计动作前缀：CASES -> CASE，其余 EVIDENCE/PERSONS/DOCUMENTS/PROPERTIES/MEETINGS/DEADLINES -> 原大写 */
static void XzDcAuditAction(const char* table, const char* suffix, char* out, int cap) {
    char up[40]; int n = 0;
    if (table) for (int i = 0; table[i] && n < 32; i++) up[n++] = (char)toupper((unsigned char)table[i]);
    up[n] = 0;
    int len = (int)strlen(up);
    if (!strcmp(up, "PROPERTIES")) strcpy(up, "PROPERTY");
    else if (len > 1 && up[len - 1] == 'S') { up[len - 1] = 0; } /* cases -> CASE；其余复数表去 s 保持统一单数资源名 */
    _snprintf(out, cap, "%s_%s", up, suffix);
}
static char* XzDcUpdateGeneric(const char* table, const char* id, cJSON* args, const char* const* cols, int ncols) {
    char colsSql[512] = "";
    char colList[256] = "";
    /* 字符串字段直接引用 args 内的字符串（args 在 DbRun 返回前保持有效），避免 512 字节截断；
     * 数值/布尔使用本地小缓冲。 */
    const char* vals[16];
    char numBuf[16][48];
    int n = 0, i;
    if (!id || !id[0]) return cJSON_PrintUnformatted(DRespFail("缺少 id"));
    for (i = 0; i < ncols && n < 16; i++) {
        cJSON* v = cJSON_GetObjectItemCaseSensitive(args, cols[i]);
        if (!v) continue;
        if (cJSON_IsString(v)) vals[n] = v->valuestring ? v->valuestring : "";
        else if (cJSON_IsNumber(v)) { _snprintf(numBuf[n], sizeof(numBuf[n]), "%g", v->valuedouble); numBuf[n][sizeof(numBuf[n]) - 1] = 0; vals[n] = numBuf[n]; }
        else if (cJSON_IsBool(v)) { _snprintf(numBuf[n], sizeof(numBuf[n]), "%d", cJSON_IsTrue(v) ? 1 : 0); numBuf[n][sizeof(numBuf[n]) - 1] = 0; vals[n] = numBuf[n]; }
        else continue;
        /* 仅记录真正发生变化的字段，避免“全字段已修改”的失实留痕与无效写库 */
        {
            char oldSql[240];
            _snprintf(oldSql, sizeof(oldSql), "SELECT COALESCE(CAST(%s AS TEXT),'') FROM %s WHERE id=?", cols[i], table);
            oldSql[sizeof(oldSql) - 1] = 0;
            char* oldv = DbScalar(oldSql, (const char*[]){id}, 1);
            int same = (oldv && strcmp(oldv, vals[n]) == 0);
            free(oldv);
            if (same) continue;
        }
        if (n) strncat(colsSql, ",", sizeof(colsSql) - strlen(colsSql) - 1);
        strncat(colsSql, cols[i], sizeof(colsSql) - strlen(colsSql) - 1);
        strncat(colsSql, "=?", sizeof(colsSql) - strlen(colsSql) - 1);
        if (colList[0]) strncat(colList, ",", sizeof(colList) - strlen(colList) - 1);
        strncat(colList, cols[i], sizeof(colList) - strlen(colList) - 1);
        n++;
    }
    if (!n) return cJSON_PrintUnformatted(DRespOk("未检测到修改"));
    {
        char chk[256];
        const char* idp[1] = { id };
        _snprintf(chk, sizeof(chk), "SELECT COUNT(*) FROM %s WHERE id=?", table);
        if (DbInt(chk, idp, 1) <= 0) return cJSON_PrintUnformatted(DRespFail("记录不存在"));
    }
    {
        char sql[1024];
        const char* ps[17];
        _snprintf(sql, sizeof(sql), "UPDATE %s SET %s WHERE id=?", table, colsSql);
        sql[sizeof(sql) - 1] = 0;
        for (i = 0; i < n; i++) ps[i] = vals[i];
        ps[n] = id;
        if (!DbRun(sql, ps, n + 1)) return cJSON_PrintUnformatted(DRespFail("更新失败"));
    }
    /* 可追溯：每次修改写审计链 + 关联案件时间线（只记录字段名，不记录敏感值） */
    {
        char act[64], detail[300];
        XzDcAuditAction(table, "UPDATED", act, sizeof(act));
        _snprintf(detail, sizeof(detail), "修改字段：%s", colList);
        detail[sizeof(detail) - 1] = 0;
        Audit(g_user ? g_user : "admin", act, table, id, detail);
        char* cid = XzDcCaseIdOf(table, id);
        if (cid && cid[0]) DCaseEvent(cid, "记录修改", detail);
        free(cid);
    }
    return XzDcOkMsg("已更新并写入审计链");
}
static char* XzDcDeleteGeneric(const char* table, const char* id) {
    const char* idp[1];
    char* cid = NULL;
    if (!id || !id[0]) return cJSON_PrintUnformatted(DRespFail("缺少 id"));
    idp[0] = id;
    {
        char chk[256];
        _snprintf(chk, sizeof(chk), "SELECT COUNT(*) FROM %s WHERE id=?", table);
        if (DbInt(chk, idp, 1) <= 0) return cJSON_PrintUnformatted(DRespFail("记录不存在"));
    }
    cid = XzDcCaseIdOf(table, id);
    {
        char sql[256];
        _snprintf(sql, sizeof(sql), "DELETE FROM %s WHERE id=?", table);
        if (!DbRun(sql, idp, 1)) { free(cid); return cJSON_PrintUnformatted(DRespFail("删除失败")); }
    }
    {
        char act[64];
        XzDcAuditAction(table, "DELETED", act, sizeof(act));
        Audit(g_user ? g_user : "admin", act, table, id, "删除记录");
        if (cid && cid[0]) DCaseEvent(cid, "记录删除", table);
    }
    free(cid);
    return XzDcOkMsg("已删除");
}

/* 文书正文历史版本落库（修改/回退前快照旧内容，可按版本追溯与恢复） */
static int XzDcDocArchive(const char* docId, int version, const char* content) {
    char id[64], at[32], ver[24], h[65];
    if (!docId || !docId[0]) return 0;
    DbRun("CREATE TABLE IF NOT EXISTS document_versions(id TEXT PRIMARY KEY, document_id TEXT, version INTEGER, content TEXT, actor TEXT, at TEXT, hash TEXT)", NULL, 0);
    NewId("docver", id, sizeof(id));
    NowStr(at, sizeof(at));
    _snprintf(ver, sizeof(ver), "%d", version);
    Sha256Hex(content ? content : "", h);
    const char* ps[7] = { id, docId, ver, content ? content : "", g_user ? g_user : "admin", at, h };
    return DbRun("INSERT INTO document_versions(id,document_id,version,content,actor,at,hash) VALUES(?,?,?,?,?,?,?)", ps, 7);
}

#include "xz_module_actions.inc"

char* XzDataAction(const char* name, cJSON* args) {
    const char* user = g_user ? g_user : "admin";
    if (!name) return cJSON_PrintUnformatted(DRespFail("未知动作"));
    if (!args) args = cJSON_CreateObject();
    /* 信号定位（星闪/蓝牙/Wi-Fi）模块动作：sigloc.<action> -> XzSigLocAction */
    if (!strncmp(name, "sigloc.", 7)) {
        extern char* XzSigLocAction(const char* action, const char* req_json, char* err, int err_cap);
        char xsl_err[512] = {0};
        char* xsl_req = cJSON_PrintUnformatted(args);
        char* xsl_out = XzSigLocAction(name + 7, xsl_req ? xsl_req : "{}", xsl_err, (int)sizeof(xsl_err));
        if (xsl_req) free(xsl_req);
        if (!xsl_out) {
            char xsl_m[640];
            _snprintf(xsl_m, sizeof(xsl_m), "信号定位失败：%s", xsl_err[0] ? xsl_err : "模块未返回结果");
            return cJSON_PrintUnformatted(DRespFail(xsl_m));
        }
        return xsl_out;
    }
    /* 证言核验（证言×现场3D）：testimony.verify / testimony.scene */
    if (!strcmp(name, "testimony.verify") || !strcmp(name, "testimony.scene")) {
        extern char* XzTestimonyVerify(const char* req_json, char* err, int err_cap);
        extern char* XzTestimonyVerifyScene(const char* req_json, char* err, int err_cap);
        char xtv_err[512] = {0};
        char* xtv_req = cJSON_PrintUnformatted(args);
        char* xtv_out = (strcmp(name, "testimony.verify") == 0)
            ? XzTestimonyVerify(xtv_req ? xtv_req : "{}", xtv_err, (int)sizeof(xtv_err))
            : XzTestimonyVerifyScene(xtv_req ? xtv_req : "{}", xtv_err, (int)sizeof(xtv_err));
        if (xtv_req) free(xtv_req);
        if (!xtv_out) {
            char xtv_m[640];
            _snprintf(xtv_m, sizeof(xtv_m), "证言核验失败：%s", xtv_err[0] ? xtv_err : "模块未返回结果");
            return cJSON_PrintUnformatted(DRespFail(xtv_m));
        }
        return xtv_out;
    }
    /* 全量语义模块动作：直接调用各模块导出的真实计算函数（见 xz_module_actions.inc） */
    {
        int xm_i;
        for (xm_i = 0; xm_i < XZ_MODULE_ACTION_COUNT; xm_i++) {
            if (strcmp(name, g_xz_module_actions[xm_i].id) != 0) continue;
            {
                char xm_err[512] = {0};
                char* xm_req = cJSON_PrintUnformatted(args);
                char* xm_out = g_xz_module_actions[xm_i].fn(xm_req ? xm_req : "{}", xm_err, (int)sizeof(xm_err));
                cJSON* xm_wrap = cJSON_CreateObject();
                if (xm_req) free(xm_req);
                if (!xm_out) {
                    char xm_m[700];
                    _snprintf(xm_m, sizeof(xm_m), "%s失败：%s", g_xz_module_actions[xm_i].label, xm_err[0] ? xm_err : "模块未返回结果");
                    if (xm_wrap) { cJSON_AddBoolToObject(xm_wrap, "ok", 0); cJSON_AddStringToObject(xm_wrap, "message", xm_m); }
                    xm_out = xm_wrap ? cJSON_PrintUnformatted(xm_wrap) : _strdup("{\"ok\":false}");
                    if (xm_wrap) cJSON_Delete(xm_wrap);
                    return xm_out;
                }
                {
                    cJSON* xm_dj = cJSON_Parse(xm_out);
                    int xm_ok = 1;
                    const char* xm_msg = g_xz_module_actions[xm_i].label;
                    if (xm_dj && cJSON_IsObject(xm_dj)) {
                        cJSON* xo = cJSON_GetObjectItemCaseSensitive(xm_dj, "ok");
                        if (xo && ((cJSON_IsBool(xo) && !cJSON_IsTrue(xo)) || (cJSON_IsNumber(xo) && xo->valuedouble == 0))) xm_ok = 0;
                        {
                            cJSON* xmj = cJSON_GetObjectItemCaseSensitive(xm_dj, "message");
                            if (xmj && cJSON_IsString(xmj) && xmj->valuestring && xmj->valuestring[0]) xm_msg = xmj->valuestring;
                        }
                    }
                    if (xm_wrap) {
                        cJSON_AddBoolToObject(xm_wrap, "ok", xm_ok);
                        cJSON_AddStringToObject(xm_wrap, "message", xm_msg);
                        cJSON_AddStringToObject(xm_wrap, "module", g_xz_module_actions[xm_i].id);
                        if (xm_dj) cJSON_AddItemToObject(xm_wrap, "data", xm_dj);
                        else cJSON_AddStringToObject(xm_wrap, "data", xm_out);
                    }
                    free(xm_out);
                    {
                        char* xm_rj = xm_wrap ? cJSON_PrintUnformatted(xm_wrap) : NULL;
                        if (xm_wrap) cJSON_Delete(xm_wrap);
                        return xm_rj ? xm_rj : _strdup("{\"ok\":true}");
                    }
                }
            }
        }
    }
    /* 蜂群模块惰性初始化（幂等建表 + 启动主动巡检线程），不影响其他动作 */
    XzSwarmEnsureInit();
    /* 自主侦查大脑：事件钩子标记案件脏位 + 惰性启动后台自主循环 */
    XzBrainOnAction(name, args);
    XzBrainEnsureInit();
    /* 全能自主中枢：统一事件总线事件聚合 + 惰性建表/启动主动预计算线程 */
    XzOmniEnsureInit();
    XzOmniOnAction(name, args, user);

    /* 系统设置读写：AI 模型/密钥/语音/视觉/同步等设置项的语义修改入口 */
    if (!strcmp(name, "app.settings")) {
        char* sj = AiSettingsJson();
        return sj ? sj : cJSON_PrintUnformatted(DRespFail("读取设置失败"));
    }
    if (!strcmp(name, "app.setting") || !strcmp(name, "settings.set")) {
        const char* k = DGS(args, "key");
        const char* v = DGS(args, "value");
        if (!k || !k[0]) return cJSON_PrintUnformatted(DRespFail("缺少 key"));
        cJSON* so = cJSON_CreateObject();
        if (!so) return cJSON_PrintUnformatted(DRespFail("内存不足"));
        if (AiSetSetting(k, v ? v : "")) {
            Audit(user, "SETTINGS_UPDATED", "setting", k, "设置项已更新");
            cJSON_AddBoolToObject(so, "ok", 1);
            cJSON_AddStringToObject(so, "message", "设置已更新");
        } else {
            cJSON_AddBoolToObject(so, "ok", 0);
            cJSON_AddStringToObject(so, "message", "设置更新失败");
        }
        char* srj = cJSON_PrintUnformatted(so);
        cJSON_Delete(so);
        return srj;
    }
    if (!strcmp(name, "audit.query")) {
        /* 审计日志服务端检索（按动作/操作人/全文关键词，跨全量日志，不受列表加载上限影响） */
        const char* fa = DGS(args, "action");
        const char* fu = DGS(args, "actor");
        const char* fq = DGS(args, "q");
        int limit = 300, offset = 0;
        cJSON* lj = cJSON_GetObjectItemCaseSensitive(args, "limit");
        cJSON* oj = cJSON_GetObjectItemCaseSensitive(args, "offset");
        if (lj && cJSON_IsNumber(lj)) limit = lj->valueint;
        if (oj && cJSON_IsNumber(oj)) offset = oj->valueint;
        if (limit < 1) limit = 1;
        if (limit > 1000) limit = 1000;
        if (offset < 0) offset = 0;
        char pa[160], pu[160], pq[256];
        _snprintf(pa, sizeof(pa), "%%%s%%", fa);
        _snprintf(pu, sizeof(pu), "%%%s%%", fu);
        _snprintf(pq, sizeof(pq), "%%%s%%", fq);
        pa[sizeof(pa) - 1] = 0; pu[sizeof(pu) - 1] = 0; pq[sizeof(pq) - 1] = 0;
        const char* ps6[6] = { fa, pa, fu, pu, fq, pq };
        const char* where =
            " WHERE (?='' OR COALESCE(action,'') LIKE ?)"
            " AND (?='' OR COALESCE(actor,'') LIKE ?)"
            " AND (?='' OR (COALESCE(action,'')||' '||COALESCE(resource,'')||' '||COALESCE(resource_id,'')||' '||COALESCE(detail,'')) LIKE ?)";
        int totalAll = 0, matched = 0, got = 0;
        cJSON* root = cJSON_CreateObject();
        cJSON* cols = cJSON_CreateArray();
        cJSON* rows = cJSON_CreateArray();
        DAddCol(cols, "seq", "#"); DAddCol(cols, "at", "时间"); DAddCol(cols, "actor", "操作人");
        DAddCol(cols, "action", "动作"); DAddCol(cols, "resource", "对象"); DAddCol(cols, "hash", "哈希");
        DbLock();
        totalAll = DbInt("SELECT COUNT(*) FROM audit_events", NULL, 0);
        {
            char csql[1024];
            _snprintf(csql, sizeof(csql), "SELECT COUNT(*) FROM audit_events%s", where);
            csql[sizeof(csql) - 1] = 0;
            matched = DbInt(csql, ps6, 6);
        }
        {
            char sql[1400];
            _snprintf(sql, sizeof(sql),
                "SELECT CAST(seq AS TEXT),CAST(seq AS TEXT),COALESCE(at,''),COALESCE(actor,''),COALESCE(action,''),COALESCE(resource,''),COALESCE(substr(hash,1,16),'') "
                "FROM audit_events%s ORDER BY seq DESC LIMIT %d OFFSET %d", where, limit, offset);
            sql[sizeof(sql) - 1] = 0;
            sqlite3_stmt* st = NULL;
            if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
                for (int bi = 0; bi < 6; bi++) S.bind_text(st, bi + 1, ps6[bi] ? ps6[bi] : "", -1, SQLITE_TRANSIENT);
                const char* keys[] = { "id","seq","at","actor","action","resource","hash" };
                while (st && S.step(st) == SQLITE_ROW) { DAddRow(rows, st, keys, 7); got++; }
            }
            S.finalize(st);
        }
        DbUnlock();
        cJSON_AddStringToObject(root, "title", "审计日志查询");
        cJSON_AddItemToObject(root, "columns", cols);
        cJSON_AddItemToObject(root, "rows", rows);
        cJSON_AddNumberToObject(root, "count", got);
        cJSON_AddNumberToObject(root, "matched", matched);
        cJSON_AddNumberToObject(root, "total", totalAll);
        cJSON_AddNumberToObject(root, "limit", limit);
        cJSON_AddNumberToObject(root, "offset", offset);
        { char* js = cJSON_PrintUnformatted(root); cJSON_Delete(root); return js; }
    }
    /* ---- 语义工具全量记录级读写：案件/证据/人员/财物/文书/会议/期限 ---- */
    if (!strcmp(name, "case.list") || !strcmp(name, "cases.list"))
        return XzDataList("cases");
    if (!strcmp(name, "case.get"))
        return XzDcGetById("cases", "id,case_no,type,title,status,severity,owner,summary,occurred_at,created_at", DGS(args, "id"));
    if (!strcmp(name, "case.update")) {
        static const char* const cols[] = { "title","status","summary","severity","owner","occurred_at","case_no","type" };
        return XzDcUpdateGeneric("cases", DGS(args, "id"), args, cols, 8);
    }
    if (!strcmp(name, "evidence.get"))
        return XzDcGetById("evidence", "id,case_id,code,type,status,source,hash,description,collected_at", DGS(args, "id"));
    if (!strcmp(name, "evidence.update")) {
        static const char* const cols[] = { "case_id","code","type","status","source","description" };
        return XzDcUpdateGeneric("evidence", DGS(args, "id"), args, cols, 6);
    }
    if (!strcmp(name, "evidence.delete")) return XzDcDeleteGeneric("evidence", DGS(args, "id"));
    if (!strcmp(name, "person.get"))
        return XzDcGetById("persons", "id,name,gender,id_no,tags,created_at", DGS(args, "id"));
    if (!strcmp(name, "person.update")) {
        /* 证件号保持加密存储：仅当提供非空 id_no 时重新加密写入；留空表示保持不变 */
        const char* pid = DGS(args, "id");
        const char* idno = DGS(args, "id_no");
        cJSON* cp = cJSON_CreateObject();
        if (!cp) return cJSON_PrintUnformatted(DRespFail("内存不足"));
        static const char* const cols[] = { "name","gender","tags" };
        int any = 0;
        for (int ci = 0; ci < 3; ci++) {
            cJSON* v = cJSON_GetObjectItemCaseSensitive(args, cols[ci]);
            if (v && (cJSON_IsString(v) || cJSON_IsNumber(v) || cJSON_IsBool(v))) {
                cJSON_AddItemToObject(cp, cols[ci], cJSON_Duplicate(v, 1));
                any = 1;
            }
        }
        if (idno && idno[0]) {
            char* e = ProtectHex(idno);
            if (!e) { cJSON_Delete(cp); return cJSON_PrintUnformatted(DRespFail("证件号加密失败，未更新")); }
            cJSON_AddStringToObject(cp, "id_no", e);
            free(e);
            any = 1;
        }
        if (!any) { cJSON_Delete(cp); return cJSON_PrintUnformatted(DRespFail("没有可更新的字段")); }
        static const char* const allcols[] = { "name","gender","id_no","tags" };
        char* r = XzDcUpdateGeneric("persons", pid, cp, allcols, 4);
        cJSON_Delete(cp);
        return r;
    }
    if (!strcmp(name, "person.delete")) {
        const char* pid = DGS(args, "id");
        char* pr = XzDcDeleteGeneric("persons", pid);
        if (pid && pid[0]) {
            const char* lp[1] = { pid };
            DbRun("DELETE FROM case_persons WHERE person_id=?", lp, 1);
        }
        return pr;
    }
    if (!strcmp(name, "property.get"))
        return XzDcGetById("properties", "id,case_id,code,name,category,status,value,created_at", DGS(args, "id"));
    if (!strcmp(name, "property.update")) {
        static const char* const cols[] = { "case_id","code","name","category","status","value" };
        return XzDcUpdateGeneric("properties", DGS(args, "id"), args, cols, 6);
    }
    if (!strcmp(name, "property.delete")) return XzDcDeleteGeneric("properties", DGS(args, "id"));
    if (!strcmp(name, "document.get"))
        return XzDcGetById("documents", "id,case_id,type,title,status,version,created_at,content", DGS(args, "id"));
    if (!strcmp(name, "document.versions")) {
        const char* did = DGS(args, "id");
        if (!did[0]) return cJSON_PrintUnformatted(DRespFail("缺少 id"));
        cJSON* rt = cJSON_CreateObject();
        cJSON* arr = cJSON_CreateArray();
        DbRun("CREATE TABLE IF NOT EXISTS document_versions(id TEXT PRIMARY KEY, document_id TEXT, version INTEGER, content TEXT, actor TEXT, at TEXT, hash TEXT)", NULL, 0);
        sqlite3_stmt* vst = NULL;
        DbLock();
        if (S.prepare_v2(g_db, "SELECT id,COALESCE(version,0),COALESCE(actor,''),COALESCE(at,''),COALESCE(hash,''),LENGTH(COALESCE(content,'')) FROM document_versions WHERE document_id=? ORDER BY version DESC, at DESC LIMIT 50", -1, &vst, NULL) == SQLITE_OK) {
            S.bind_text(vst, 1, did, -1, SQLITE_TRANSIENT);
            while (vst && S.step(vst) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                if (!o) continue;
                cJSON_AddStringToObject(o, "id", DColTxt(vst, 0));
                cJSON_AddNumberToObject(o, "version", (double)S.column_int(vst, 1));
                cJSON_AddStringToObject(o, "actor", DColTxt(vst, 2));
                cJSON_AddStringToObject(o, "at", DColTxt(vst, 3));
                cJSON_AddStringToObject(o, "hash", DColTxt(vst, 4));
                cJSON_AddNumberToObject(o, "length", (double)S.column_int64(vst, 5));
                cJSON_AddItemToArray(arr, o);
            }
        }
        S.finalize(vst);
        DbUnlock();
        cJSON_AddBoolToObject(rt, "ok", 1);
        cJSON_AddItemToObject(rt, "versions", arr);
        { char* js = cJSON_PrintUnformatted(rt); cJSON_Delete(rt); return js; }
    }
    if (!strcmp(name, "document.revert")) {
        const char* did = DGS(args, "id");
        const char* vid = DGS(args, "version_id");
        if (!did[0] || !vid[0]) return cJSON_PrintUnformatted(DRespFail("缺少文书 id 或版本 id"));
        char* status = DbScalar("SELECT status FROM documents WHERE id=?", (const char*[]){did}, 1);
        if (!status) return cJSON_PrintUnformatted(DRespFail("文书不存在"));
        if (strcmp(status, "DRAFT") && strcmp(status, "RETURNED")) {
            char m[180]; _snprintf(m, sizeof(m), "当前状态（%s）不可回退版本；仅草稿/已退回文书可修改或回退", status);
            free(status); return cJSON_PrintUnformatted(DRespFail(m));
        }
        char* curContent = DbScalar("SELECT COALESCE(content,'') FROM documents WHERE id=?", (const char*[]){did}, 1);
        int curVer = DbInt("SELECT COALESCE(version,1) FROM documents WHERE id=?", (const char*[]){did}, 1);
        char* caseId = DbScalar("SELECT COALESCE(case_id,'') FROM documents WHERE id=?", (const char*[]){did}, 1);
        char* oldContent = DbScalar("SELECT content FROM document_versions WHERE id=? AND document_id=?", (const char*[]){vid, did}, 2);
        int oldVer = DbInt("SELECT COALESCE(version,0) FROM document_versions WHERE id=? AND document_id=?", (const char*[]){vid, did}, 2);
        if (!oldContent) {
            free(status); free(curContent); free(caseId);
            return cJSON_PrintUnformatted(DRespFail("目标版本不存在"));
        }
        if (!XzDcDocArchive(did, curVer, curContent ? curContent : "")) {
            free(status); free(curContent); free(caseId); free(oldContent);
            return cJSON_PrintUnformatted(DRespFail("历史版本归档失败，未回退"));
        }
        int newVer = curVer + 1;
        char verBuf[24]; _snprintf(verBuf, sizeof(verBuf), "%d", newVer);
        int chg = 0;
        if (!DbRunEx("UPDATE documents SET content=?, version=?, seal_hash=NULL WHERE id=?", (const char*[]){oldContent, verBuf, did}, 3, &chg) || chg == 0) {
            free(status); free(curContent); free(caseId); free(oldContent);
            return cJSON_PrintUnformatted(DRespFail("版本回退更新失败"));
        }
        {
            char det[160];
            _snprintf(det, sizeof(det), "恢复至历史版本 v%d（生成新版本 v%d）", oldVer, newVer);
            DDocEvent(did, caseId ? caseId : "", status, status, det);
            DCaseEvent(caseId ? caseId : "", "文书回退", det);
            Audit(user, "DOCUMENT_REVERTED", "document", did, det);
        }
        {
            char m[200]; _snprintf(m, sizeof(m), "已恢复为 v%d 内容，当前版本 v%d", oldVer, newVer);
            free(status); free(curContent); free(caseId); free(oldContent);
            return cJSON_PrintUnformatted(DRespOk(m));
        }
    }
    if (!strcmp(name, "document.update")) {
        /* 文书修改：正文修改自动归档旧版本并递增版本号；已批准/签章文书禁止直接改正文 */
        const char* did = DGS(args, "id");
        if (!did[0]) return cJSON_PrintUnformatted(DRespFail("缺少 id"));
        char* status = DbScalar("SELECT status FROM documents WHERE id=?", (const char*[]){did}, 1);
        if (!status) return cJSON_PrintUnformatted(DRespFail("文书不存在"));
        int curVer = DbInt("SELECT COALESCE(version,1) FROM documents WHERE id=?", (const char*[]){did}, 1);
        char* oldContent = DbScalar("SELECT COALESCE(content,'') FROM documents WHERE id=?", (const char*[]){did}, 1);
        char* caseId = DbScalar("SELECT COALESCE(case_id,'') FROM documents WHERE id=?", (const char*[]){did}, 1);
        cJSON* cj = cJSON_GetObjectItemCaseSensitive(args, "content");
        int hasContent = (cj && cJSON_IsString(cj));
        int contentChanged = 0;
        const char* newContent = hasContent ? (cj->valuestring ? cj->valuestring : "") : "";
        if (hasContent) {
            if (!newContent[0]) { free(status); free(oldContent); free(caseId); return cJSON_PrintUnformatted(DRespFail("文书正文不能为空")); }
            if (strcmp(status, "DRAFT") && strcmp(status, "RETURNED")) {
                char m[180]; _snprintf(m, sizeof(m), "当前状态（%s）不可修改正文；已批准/签章文书请先退回或作废", status);
                free(status); free(oldContent); free(caseId);
                return cJSON_PrintUnformatted(DRespFail(m));
            }
            contentChanged = strcmp(oldContent ? oldContent : "", newContent) != 0;
        }
        char setSql[768] = "";
        char valBuf[16][2048];
        const char* ps[18];
        int pn = 0;
        const char* fieldsLogged[8];
        int fl = 0;
        #define DC_ADDF(col, val) do { \
            const char* xz_v_ = (val); \
            if (pn) strncat(setSql, ",", sizeof(setSql) - strlen(setSql) - 1); \
            strncat(setSql, col, sizeof(setSql) - strlen(setSql) - 1); \
            strncat(setSql, "=?", sizeof(setSql) - strlen(setSql) - 1); \
            if (xz_v_ && strlen(xz_v_) >= sizeof(valBuf[pn])) { ps[pn] = xz_v_; } \
            else { \
                _snprintf(valBuf[pn], sizeof(valBuf[pn]), "%s", xz_v_ ? xz_v_ : ""); \
                valBuf[pn][sizeof(valBuf[pn]) - 1] = 0; \
                ps[pn] = valBuf[pn]; \
            } \
            if (fl < 8) fieldsLogged[fl++] = col; \
            pn++; \
        } while (0)
        const char* title = DGS(args, "title");
        if (cJSON_GetObjectItemCaseSensitive(args, "title")) {
            if (!title[0]) { free(status); free(oldContent); free(caseId); return cJSON_PrintUnformatted(DRespFail("文书标题不能为空")); }
            DC_ADDF("title", title);
        }
        const char* dtype = DGS(args, "type");
        if (cJSON_GetObjectItemCaseSensitive(args, "type") && dtype[0]) DC_ADDF("type", dtype);
        const char* cidIn = DGS(args, "case_id");
        if (cJSON_GetObjectItemCaseSensitive(args, "case_id") && cidIn[0]) DC_ADDF("case_id", cidIn);
        if (hasContent && contentChanged) {
            XzDcDocArchive(did, curVer, oldContent ? oldContent : "");
            DC_ADDF("content", newContent);
            char vbuf[24]; _snprintf(vbuf, sizeof(vbuf), "%d", curVer + 1);
            DC_ADDF("version", vbuf);
            DC_ADDF("seal_hash", "");
        }
        #undef DC_ADDF
        if (pn == 0) {
            free(status); free(oldContent); free(caseId);
            return cJSON_PrintUnformatted(DRespOk("未检测到修改"));
        }
        {
            char sql[1024];
            _snprintf(sql, sizeof(sql), "UPDATE documents SET %s WHERE id=?", setSql);
            sql[sizeof(sql) - 1] = 0;
            ps[pn] = did;
            int chg = 0;
            if (!DbRunEx(sql, ps, pn + 1, &chg) || chg == 0) {
                free(status); free(oldContent); free(caseId);
                return cJSON_PrintUnformatted(DRespFail("文书更新失败"));
            }
        }
        {
            char det[256]; det[0] = 0;
            for (int fi = 0; fi < fl; fi++) {
                if (fi) strncat(det, ",", sizeof(det) - strlen(det) - 1);
                strncat(det, fieldsLogged[fi], sizeof(det) - strlen(det) - 1);
            }
            if (contentChanged) {
                char extra[96];
                _snprintf(extra, sizeof(extra), "；正文修订至 v%d", curVer + 1);
                strncat(det, extra, sizeof(det) - strlen(det) - 1);
                DDocEvent(did, caseId ? caseId : "", status, status, det);
                DCaseEvent(caseId ? caseId : "", "文书修订", det);
            }
            Audit(user, "DOCUMENT_UPDATED", "document", did, det);
        }
        {
            char m[200];
            if (contentChanged) _snprintf(m, sizeof(m), "文书已保存（版本 v%d）", curVer + 1);
            else _snprintf(m, sizeof(m), "文书信息已保存");
            free(status); free(oldContent); free(caseId);
            return cJSON_PrintUnformatted(DRespOk(m));
        }
    }
    if (!strcmp(name, "document.delete")) return XzDcDeleteGeneric("documents", DGS(args, "id"));
    if (!strcmp(name, "meeting.get"))
        return XzDcGetById("meetings", "id,title,kind,case_id,status,created_at,officer_speakers", DGS(args, "id"));
    if (!strcmp(name, "meeting.update")) {
        static const char* const cols[] = { "title","kind","case_id","status" };
        return XzDcUpdateGeneric("meetings", DGS(args, "id"), args, cols, 4);
    }
    if (!strcmp(name, "meeting.delete")) {
        const char* mid = DGS(args, "id");
        char* mr = XzDcDeleteGeneric("meetings", mid);
        if (mid && mid[0]) {
            const char* lp[1] = { mid };
            DbRun("DELETE FROM utterances WHERE meeting_id=?", lp, 1);
            DbRun("DELETE FROM minutes WHERE meeting_id=?", lp, 1);
        }
        return mr;
    }
    if (!strcmp(name, "deadline.get"))
        return XzDcGetById("deadlines", "id,case_id,measure_id,node_type,due_at,status,legal_basis", DGS(args, "id"));
    if (!strcmp(name, "deadline.update")) {
        static const char* const cols[] = { "due_at","status","node_type","legal_basis","case_id" };
        return XzDcUpdateGeneric("deadlines", DGS(args, "id"), args, cols, 5);
    }
    if (!strcmp(name, "deadline.delete")) return XzDcDeleteGeneric("deadlines", DGS(args, "id"));
    if (!strcmp(name, "utterance.delete")) return XzDcDeleteGeneric("utterances", DGS(args, "id"));
    if (!strcmp(name, "deadline.list")) {
        const char* cid = DGS(args, "case_id");
        const char* stt = DGS(args, "status");
        cJSON* rt = cJSON_CreateObject();
        cJSON* arr = cJSON_CreateArray();
        sqlite3_stmt* st = NULL;
        DbLock();
        if (S.prepare_v2(g_db, "SELECT id,case_id,COALESCE(node_type,''),COALESCE(due_at,''),COALESCE(status,''),COALESCE(legal_basis,'') "
            "FROM deadlines WHERE (?='' OR case_id=?) AND (?='' OR status=?) ORDER BY due_at LIMIT 100", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, cid, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 3, stt, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 4, stt, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                if (!o) continue;
                cJSON_AddStringToObject(o, "id", DColTxt(st, 0));
                cJSON_AddStringToObject(o, "case_id", DColTxt(st, 1));
                cJSON_AddStringToObject(o, "node_type", DColTxt(st, 2));
                cJSON_AddStringToObject(o, "due_at", DColTxt(st, 3));
                cJSON_AddStringToObject(o, "status", DColTxt(st, 4));
                cJSON_AddStringToObject(o, "legal_basis", DColTxt(st, 5));
                cJSON_AddItemToArray(arr, o);
            }
        }
        S.finalize(st);
        DbUnlock();
        cJSON_AddBoolToObject(rt, "ok", 1);
        cJSON_AddItemToObject(rt, "deadlines", arr);
        { char* js = cJSON_PrintUnformatted(rt); cJSON_Delete(rt); return js; }
    }
    if (!strcmp(name, "utterance.list")) {
        const char* mid = DGS(args, "meeting_id");
        cJSON* rt = cJSON_CreateObject();
        cJSON* arr = cJSON_CreateArray();
        sqlite3_stmt* st = NULL;
        DbLock();
        if (S.prepare_v2(g_db, "SELECT id,COALESCE(speaker,0),COALESCE(text,''),COALESCE(ms,0) FROM utterances "
            "WHERE (?='' OR meeting_id=?) ORDER BY rowid LIMIT 500", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, mid, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, mid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                if (!o) continue;
                cJSON_AddStringToObject(o, "id", DColTxt(st, 0));
                cJSON_AddNumberToObject(o, "speaker", (double)S.column_int(st, 1));
                cJSON_AddStringToObject(o, "text", DColTxt(st, 2));
                cJSON_AddNumberToObject(o, "ms", (double)S.column_int64(st, 3));
                cJSON_AddItemToArray(arr, o);
            }
        }
        S.finalize(st);
        DbUnlock();
        cJSON_AddBoolToObject(rt, "ok", 1);
        cJSON_AddItemToObject(rt, "utterances", arr);
        { char* js = cJSON_PrintUnformatted(rt); cJSON_Delete(rt); return js; }
    }
    if (!strcmp(name, "minutes.get")) {
        const char* mid = DGS(args, "meeting_id");
        cJSON* rt = cJSON_CreateObject();
        sqlite3_stmt* st = NULL;
        int found = 0;
        DbLock();
        if (S.prepare_v2(g_db, "SELECT COALESCE(overview,''),COALESCE(topics,''),COALESCE(decisions,''),COALESCE(actions,''),COALESCE(created_at,'') "
            "FROM minutes WHERE meeting_id=? ORDER BY created_at DESC, rowid DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, mid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                found = 1;
                cJSON_AddBoolToObject(rt, "ok", 1);
                cJSON_AddStringToObject(rt, "overview", DColTxt(st, 0));
                cJSON_AddStringToObject(rt, "topics", DColTxt(st, 1));
                cJSON_AddStringToObject(rt, "decisions", DColTxt(st, 2));
                cJSON_AddStringToObject(rt, "actions", DColTxt(st, 3));
                cJSON_AddStringToObject(rt, "created_at", DColTxt(st, 4));
            }
        }
        S.finalize(st);
        DbUnlock();
        if (!found) { cJSON_Delete(rt); return cJSON_PrintUnformatted(DRespFail("该会议暂无纪要")); }
        { char* js = cJSON_PrintUnformatted(rt); cJSON_Delete(rt); return js; }
    }
    if (!strcmp(name, "minutes.save")) {
        /* 纪要人工编辑保存：按会议幂等更新纪要并留痕（会议纪要可修改、可追溯） */
        const char* mid = DGS(args, "meeting_id");
        if (!mid[0]) mid = DGS(args, "id");
        if (!mid[0]) return cJSON_PrintUnformatted(DRespFail("缺少 meeting_id"));
        char* mtitle = DbScalar("SELECT COALESCE(title,'') FROM meetings WHERE id=?", (const char*[]){mid}, 1);
        if (!mtitle) return cJSON_PrintUnformatted(DRespFail("会议不存在"));
        free(mtitle);
        const char* ov = DGS(args, "overview");
        const char* tp = DGS(args, "topics");
        const char* dc = DGS(args, "decisions");
        const char* ac = DGS(args, "actions");
        if (!ov[0] && !tp[0] && !dc[0] && !ac[0])
            return cJSON_PrintUnformatted(DRespFail("纪要不为空，至少填写概要或要点"));
        char id[300], at[32];
        _snprintf(id, sizeof(id), "min_%s", mid);
        id[sizeof(id) - 1] = 0;
        NowStr(at, sizeof(at));
        const char* ps[7] = { id, mid, ov, tp, dc, ac, at };
        if (!DbRun("INSERT INTO minutes(id,meeting_id,overview,topics,decisions,actions,created_at) VALUES(?,?,?,?,?,?,?) "
                   "ON CONFLICT(id) DO UPDATE SET overview=excluded.overview,topics=excluded.topics,"
                   "decisions=excluded.decisions,actions=excluded.actions,created_at=excluded.created_at", ps, 7))
            return cJSON_PrintUnformatted(DRespFail("纪要保存失败"));
        char* caseId = DbScalar("SELECT COALESCE(case_id,'') FROM meetings WHERE id=?", (const char*[]){mid}, 1);
        if (caseId && caseId[0]) DCaseEvent(caseId, "纪要修订", "人工编辑保存纪要");
        free(caseId);
        Audit(user, "MINUTES_SAVED", "meeting", mid, "人工编辑保存纪要");
        {
            cJSON* out = cJSON_CreateObject();
            cJSON_AddBoolToObject(out, "ok", 1);
            cJSON_AddStringToObject(out, "message", "纪要已保存");
            cJSON_AddStringToObject(out, "id", id);
            char* js = cJSON_PrintUnformatted(out);
            cJSON_Delete(out);
            return js ? js : cJSON_PrintUnformatted(DRespFail("序列化失败"));
        }
    }
    /* 警用装备智能中枢（全类别装备/语义调度/蜂群任务/健康巡检）：equip.* 动作 */
    if (!strncmp(name, "equip.", 6)) {
        char* eqa = cJSON_PrintUnformatted(args ? args : cJSON_CreateObject());
        char* eqr = XzEquipAction(name + 6, eqa ? eqa : "{}", NULL, 0);
        if (eqa) free(eqa);
        return eqr ? eqr : cJSON_PrintUnformatted(DRespFail("装备操作失败"));
    }
    /* 模拟画像室（嫌疑人/物证/车辆/现场瞬间还原；AI 精修/写实/还原图）：portrait.* 动作 */
    if (!strncmp(name, "portrait.", 9)) {
        char* pa = cJSON_PrintUnformatted(args ? args : cJSON_CreateObject());
        char perr[320] = "";
        char* pr = XzPortraitAction(name + 9, pa ? pa : "{}", perr, (int)sizeof(perr));
        if (pa) free(pa);
        return pr ? pr : cJSON_PrintUnformatted(DRespFail(perr[0] ? perr : "画像操作失败"));
    }
    /* 警用无人机 / 机器狗：设备注册、遥测、指令队列（HTTP /device/* 与前端 action 共用） */
    if (!strncmp(name, "device.", 7)) {
        char* aj = args ? cJSON_PrintUnformatted(args) : NULL;
        char* dj = DeviceOpsHandle(name + 7, aj ? aj : "{}");
        if (aj) free(aj);
        return dj ? dj : cJSON_PrintUnformatted(DRespFail("设备操作失败"));
    }
    /* 智能主动研判：桌面在场上报 / 消息收件箱（proactive_brain） */
    if (!strcmp(name, "proactive.report")) {
        char* j = ProactiveStoreReportJson(args);
        return j ? j : cJSON_PrintUnformatted(DRespFail("在场上报失败"));
    }
    if (!strcmp(name, "proactive.poll")) {
        long long since = 0;
        cJSON* sv = cJSON_GetObjectItemCaseSensitive(args, "since");
        if (sv && cJSON_IsNumber(sv)) since = (long long)sv->valuedouble;
        else if (sv && cJSON_IsString(sv) && sv->valuestring) since = atoll(sv->valuestring);
        char* j = ProactiveInboxPollJson(since);
        return j ? j : cJSON_PrintUnformatted(DRespFail("读取主动消息失败"));
    }
    if (!strcmp(name, "proactive.ack")) {
        char* j = ProactiveInboxAckJson(args);
        return j ? j : cJSON_PrintUnformatted(DRespFail("确认失败"));
    }
    /* 语义意图解析（与 8766 /intent/resolve、/capabilities 共用同一实现，走登录态） */
    if (!strcmp(name, "intent.capabilities")) {
        char* js = IntentCapabilitiesJson();
        return js ? js : cJSON_PrintUnformatted(DRespFail("能力目录生成失败"));
    }
    if (!strcmp(name, "intent.resolve")) {
        const char* text = DGS(args, "text");
        if (!text[0]) return cJSON_PrintUnformatted(DRespFail("缺少 text"));
        cJSON* req = cJSON_CreateObject();
        if (!req) return cJSON_PrintUnformatted(DRespFail("内存不足"));
        cJSON_AddStringToObject(req, "text", text);
        const char* src = DGS(args, "source");
        cJSON_AddStringToObject(req, "source", src[0] ? src : "text");
        const char* sid = DGS(args, "session_id");
        if (sid[0]) cJSON_AddStringToObject(req, "session_id", sid);
        cJSON* ctx = cJSON_GetObjectItemCaseSensitive(args, "context");
        if (ctx && cJSON_IsObject(ctx))
            cJSON_AddItemToObject(req, "context", cJSON_Duplicate(ctx, 1));
        cJSON* cp = cJSON_GetObjectItemCaseSensitive(args, "current_permissions");
        if (cp && cJSON_IsObject(cp))
            cJSON_AddItemToObject(req, "current_permissions", cJSON_Duplicate(cp, 1));
        {
            char rlkey[96];
            _snprintf(rlkey, sizeof(rlkey), "ui:%s", user && user[0] ? user : "admin");
            rlkey[sizeof(rlkey) - 1] = 0;
            int status = 200;
            char* js = IntentResolveJson(req, user, rlkey, &status);
            cJSON_Delete(req);
            return js ? js : cJSON_PrintUnformatted(DRespFail("意图解析失败"));
        }
    }

    if (!strcmp(name, "login.status")) {
        const char* acc = DGS(args, "account");
        if (!acc[0]) acc = g_user ? g_user : "";
        cJSON* r = cJSON_CreateObject();
        cJSON_AddBoolToObject(r, "ok", 1);
        cJSON_AddStringToObject(r, "account", acc);
        cJSON_AddBoolToObject(r, "must_change_pwd", UserMustChangePwd(acc) ? 1 : 0);
        char* s = cJSON_PrintUnformatted(r);
        cJSON_Delete(r);
        return s ? s : cJSON_PrintUnformatted(DRespFail("序列化失败"));
    }
    if (!strcmp(name, "account.changePwd")) {
        const char* oldp = DGS(args, "old_password");
        if (!oldp[0]) oldp = DGS(args, "old");
        const char* newp = DGS(args, "new_password");
        if (!newp[0]) newp = DGS(args, "new");
        const char* acc = DGS(args, "account");
        if (!acc[0]) acc = g_user ? g_user : "";
        if (!newp[0] || strlen(newp) < 10) return cJSON_PrintUnformatted(DRespFail("新密码至少 10 位"));
        if (!ChangePassword(acc, oldp, newp)) return cJSON_PrintUnformatted(DRespFail("原密码不正确或改密失败"));
        Audit(acc, "PASSWORD_CHANGED", "user", acc, "");
        return cJSON_PrintUnformatted(DRespOk("密码已修改"));
    }

    if (!strcmp(name, "case.create")) {
        const char* title = DGS(args, "title");
        if (!title[0]) return cJSON_PrintUnformatted(DRespFail("请填写案件标题"));
        char msg[1024] = "";
        if (!CreateCaseCore(title, DGS(args, "type"), msg, sizeof(msg)))
            return cJSON_PrintUnformatted(DRespFail(msg[0] ? msg : "案件创建失败"));
        Audit(user, "CASE_CREATED", "case", "", title);
        return cJSON_PrintUnformatted(DRespOk(msg));
    }
    if (!strcmp(name, "case.transition")) {
        const char* id = DGS(args, "id");
        const char* to = DGS(args, "to");
        char* status = DbScalar("SELECT status FROM cases WHERE id=?", (const char*[]){id}, 1);
        if (!status) return cJSON_PrintUnformatted(DRespFail("案件不存在"));
        if (!DCaseAllowed(status, to)) { char m[128]; _snprintf(m, sizeof(m), "不允许从 %s 迁移到 %s", status, to); free(status); return cJSON_PrintUnformatted(DRespFail(m)); }
        if (!strcmp(to, "TRANSFERRED")) {
            int sealed = DbInt("SELECT COUNT(*) FROM documents WHERE case_id=? AND status IN ('SEALED','SERVED','ARCHIVED')", (const char*[]){id}, 1);
            if (sealed == 0) { free(status); return cJSON_PrintUnformatted(DRespFail("移送前必须至少有一份已签章文书")); }
            int od = DbInt("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE' AND due_at < datetime('now','localtime')", (const char*[]){id}, 1);
            if (od > 0) { char m[160]; _snprintf(m, sizeof(m), "存在 %d 项超期期限，禁止移送；请先处置或依法延期", od); free(status); return cJSON_PrintUnformatted(DRespFail(m)); }
        }
        int ch_case = 0;
        if (!DbRunEx("UPDATE cases SET status=? WHERE id=?", (const char*[]){to, id}, 2, &ch_case)) {
            free(status);
            return cJSON_PrintUnformatted(DRespFail("案件状态更新失败"));
        }
        if (ch_case == 0) {
            free(status);
            return cJSON_PrintUnformatted(DRespFail("案件不存在或状态未变化"));
        }
        DCaseEvent(id, "状态变更", to);
        Audit(user, "CASE_STATUS", "case", id, to);
        char m[128]; _snprintf(m, sizeof(m), "案件状态已更新为 %s", to);
        free(status);
        return cJSON_PrintUnformatted(DRespOk(m));
    }
    if (!strcmp(name, "person.create")) {
        const char* nm = DGS(args, "name");
        if (!nm[0]) return cJSON_PrintUnformatted(DRespFail("请填写姓名"));
        char id[64], at[32]; NewId("person", id, sizeof(id)); NowStr(at, sizeof(at));
        char enced[512] = "";
        const char* idno = DGS(args, "id_no");
        if (idno[0]) { char* e = ProtectHex(idno); if (e) { _snprintf(enced, sizeof(enced), "%s", e); free(e); } else return cJSON_PrintUnformatted(DRespFail("证件号加密失败，人员未登记")); }
        const char* ps[6] = { id, nm, DGS(args, "gender"), enced, DGS(args, "tags"), at };
        if (!DbRun("INSERT INTO persons(id,name,gender,id_no,tags,created_at) VALUES(?,?,?,?,?,?)", ps, 6)) return cJSON_PrintUnformatted(DRespFail("人员登记失败"));
        Audit(user, "PERSON_CREATED", "person", id, nm);
        return cJSON_PrintUnformatted(DRespOk("人员已登记"));
    }
    if (!strcmp(name, "person.link")) {
        const char* pid = DGS(args, "person_id");
        const char* cid = DGS(args, "case_id");
        const char* role = DGS(args, "role");
        if (!pid[0] || !cid[0]) return cJSON_PrintUnformatted(DRespFail("请选择人员与案件"));
        char id[64]; NewId("cp", id, sizeof(id));
        const char* ps[4] = { id, cid, pid, role };
        if (!DbRun("INSERT INTO case_persons(id,case_id,person_id,role) VALUES(?,?,?,?)", ps, 4))
            return cJSON_PrintUnformatted(DRespFail("人员关联失败"));
        Audit(user, "PERSON_LINKED", "case", cid, pid);
        return cJSON_PrintUnformatted(DRespOk("已关联人员到案件"));
    }
    if (!strcmp(name, "evidence.create")) {
        const char* cid = DGS(args, "case_id");
        const char* code = DGS(args, "code");
        if (!cid[0] || !code[0]) return cJSON_PrintUnformatted(DRespFail("请选择案件并填写证据编号"));
        char id[64], at[32]; NewId("ev", id, sizeof(id)); NowStr(at, sizeof(at));
        char hash[65] = "";
        const char* userHash = DGS(args, "hash");
        if (userHash[0]) _snprintf(hash, sizeof(hash), "%s", userHash);
        else { char canon[1024]; _snprintf(canon, sizeof(canon), "%s|%s|%s|%s", code, DGS(args, "description"), DGS(args, "type"), at); Sha256Hex(canon, hash); }
        const char* ps[9] = { id, cid, code, DGS(args, "type"), "DISCOVERED", DGS(args, "source"), hash, DGS(args, "description"), at };
        if (!DbRun("INSERT INTO evidence(id,case_id,code,type,status,source,hash,description,collected_at) VALUES(?,?,?,?,?,?,?,?,?)", ps, 9))
            return cJSON_PrintUnformatted(DRespFail("证据登记失败"));
        DCustodyAdd(id, "DISCOVERED", "", user);
        DCaseEvent(cid, "证据登记", code);
        Audit(user, "EVIDENCE_CREATED", "evidence", id, code);
        return cJSON_PrintUnformatted(DRespOk("证据已登记并生成哈希"));
    }
    if (!strcmp(name, "evidence.transition")) {
        const char* id = DGS(args, "id");
        const char* to = DGS(args, "to");
        char* status = DbScalar("SELECT status FROM evidence WHERE id=?", (const char*[]){id}, 1);
        char* hash = DbScalar("SELECT hash FROM evidence WHERE id=?", (const char*[]){id}, 1);
        if (!status) return cJSON_PrintUnformatted(DRespFail("证据不存在"));
        if (!DEvidenceAllowed(status, to)) { char m[128]; _snprintf(m, sizeof(m), "不允许从 %s 迁移到 %s", status, to); free(status); free(hash); return cJSON_PrintUnformatted(DRespFail(m)); }
        if (!strcmp(to, "SEALED") && (!hash || !hash[0])) { free(status); free(hash); return cJSON_PrintUnformatted(DRespFail("封存前必须有哈希")); }
        int ch_ev = 0;
        if (!DbRunEx("UPDATE evidence SET status=? WHERE id=?", (const char*[]){to, id}, 2, &ch_ev) || ch_ev == 0) {
            free(status); free(hash);
            return cJSON_PrintUnformatted(DRespFail("证据状态更新失败"));
        }
        DCustodyAdd(id, to, user, user);
        char* caseId = DbScalar("SELECT case_id FROM evidence WHERE id=?", (const char*[]){id}, 1);
        DCaseEvent(caseId, "证据流转", to);
        free(caseId);
        Audit(user, "EVIDENCE_STATUS", "evidence", id, to);
        free(status); free(hash);
        return cJSON_PrintUnformatted(DRespOk("证据状态已更新"));
    }
    if (!strcmp(name, "evidence.verifyCustody")) {
        const char* id = DGS(args, "id");
        char out[256] = "";
        int ok = DCustodyVerify(id, out, sizeof(out));
        Audit(user, "CUSTODY_VERIFIED", "evidence", id, out);
        return cJSON_PrintUnformatted(ok ? DRespOk(out) : DRespFail(out));
    }
    if (!strcmp(name, "evidence.detail")) {
        const char* id = DGS(args, "id");
        if (!id[0]) id = DGS(args, "evidence_id");
        if (!id[0]) return cJSON_PrintUnformatted(DRespFail("缺少 id"));
        cJSON* resp = NULL;
        sqlite3_stmt* st = NULL;
        DbLock();
        if (S.prepare_v2(g_db,
            "SELECT id,COALESCE(case_id,''),COALESCE(kind,''),COALESCE(label,''),COALESCE(model_path,''),"
            "COALESCE(thumb_path,''),COALESCE(note,''),COALESCE(metadata,''),COALESCE(created_at,'') "
            "FROM evidence_items WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                resp = cJSON_CreateObject();
                if (resp) {
                    cJSON_AddBoolToObject(resp, "ok", 1);
                    cJSON_AddStringToObject(resp, "id", (const char*)S.column_text(st, 0));
                    cJSON_AddStringToObject(resp, "case_id", (const char*)S.column_text(st, 1));
                    cJSON_AddStringToObject(resp, "kind", (const char*)S.column_text(st, 2));
                    cJSON_AddStringToObject(resp, "label", (const char*)S.column_text(st, 3));
                    cJSON_AddStringToObject(resp, "model_path", (const char*)S.column_text(st, 4));
                    cJSON_AddStringToObject(resp, "thumb_path", (const char*)S.column_text(st, 5));
                    cJSON_AddStringToObject(resp, "note", (const char*)S.column_text(st, 6));
                    cJSON_AddStringToObject(resp, "metadata", (const char*)S.column_text(st, 7));
                    cJSON_AddStringToObject(resp, "created_at", (const char*)S.column_text(st, 8));
                }
            }
            S.finalize(st);
        }
        DbUnlock();
        if (!resp) return cJSON_PrintUnformatted(DRespFail("证物条目不存在"));
        {
            char* outJson = cJSON_PrintUnformatted(resp);
            cJSON_Delete(resp);
            return outJson ? outJson : cJSON_PrintUnformatted(DRespFail("序列化失败"));
        }
    }
    if (!strcmp(name, "deadline.done")) {
        const char* id = DGS(args, "id");
        char* cur = DbScalar("SELECT status FROM deadlines WHERE id=?", (const char*[]){id}, 1);
        if (!cur) return cJSON_PrintUnformatted(DRespFail("期限不存在"));
        if (!strcmp(cur, "DONE")) { free(cur); return cJSON_PrintUnformatted(DRespFail("期限已完成，无需重复标记")); }
        free(cur);
        int ch_dl = 0;
        if (!DbRunEx("UPDATE deadlines SET status='DONE' WHERE id=?", (const char*[]){id}, 1, &ch_dl) || ch_dl == 0)
            return cJSON_PrintUnformatted(DRespFail("期限状态更新失败"));
        DDeadlineEvent(id, "DONE", "标记完成");
        char* cid = DbScalar("SELECT case_id FROM deadlines WHERE id=?", (const char*[]){id}, 1);
        DCaseEvent(cid, "期限完成", id);
        free(cid);
        Audit(user, "DEADLINE_DONE", "deadline", id, "");
        return cJSON_PrintUnformatted(DRespOk("期限已标记完成"));
    }
    if (!strcmp(name, "deadline.extend")) {
        const char* id = DGS(args, "id");
        int days = 0;
        cJSON* dj = cJSON_GetObjectItemCaseSensitive(args, "days");
        if (dj && cJSON_IsNumber(dj)) days = dj->valueint;
        const char* until = DGS(args, "until");
        const char* reason = DGS(args, "reason");
        char* status = DbScalar("SELECT status FROM deadlines WHERE id=?", (const char*[]){id}, 1);
        char* oldDue;
        char* mid;
        char* mtype;
        char* startAt;
        char* due = NULL;
        int addDays = 0;
        int curDays = 0;
        char lmsg[300] = "";
        if (!status) return cJSON_PrintUnformatted(DRespFail("期限不存在"));
        if (!strcmp(status, "DONE")) { free(status); return cJSON_PrintUnformatted(DRespFail("已完成的期限不能延期")); }
        oldDue = DbScalar("SELECT COALESCE(due_at,'') FROM deadlines WHERE id=?", (const char*[]){id}, 1);
        mid = DbScalar("SELECT COALESCE(measure_id,'') FROM deadlines WHERE id=?", (const char*[]){id}, 1);
        mtype = (mid && mid[0]) ? DbScalar("SELECT type FROM measures WHERE id=?", (const char*[]){mid}, 1) : NULL;
        startAt = (mtype && mtype[0]) ? DbScalar("SELECT COALESCE(start_at,'') FROM measures WHERE id=?", (const char*[]){mid}, 1) : NULL;
        if (startAt && startAt[0])
            curDays = DbInt("SELECT CAST(julianday('now','localtime')-julianday(?) AS INTEGER)", (const char*[]){startAt}, 1);
        if (curDays < 0) curDays = 0;

        if (until[0]) {
            due = DbScalar("SELECT datetime(?)", (const char*[]){until}, 1);
            if (!due || !due[0]) {
                free(status); free(oldDue); free(mid); free(mtype); free(startAt); free(due);
                return cJSON_PrintUnformatted(DRespFail("新到期时间格式无效"));
            }
            if (oldDue && oldDue[0]) {
                char* diff = DbScalar("SELECT CAST(CEIL(julianday(?) - julianday(?)) AS INTEGER)", (const char*[]){due, oldDue}, 2);
                addDays = diff ? atoi(diff) : 0;
                free(diff);
                if (addDays <= 0) {
                    free(status); free(oldDue); free(mid); free(mtype); free(startAt); free(due);
                    return cJSON_PrintUnformatted(DRespFail("新到期时间必须晚于当前到期时间"));
                }
            } else {
                addDays = days > 0 ? days : 1;
            }
        } else if (days > 0) {
            char mod[32];
            _snprintf(mod, sizeof(mod), "%+d days", days);
            due = DbScalar("SELECT datetime(due_at, ?) FROM deadlines WHERE id=?", (const char*[]){mod, id}, 2);
            addDays = days;
        } else {
            free(status); free(oldDue); free(mid); free(mtype); free(startAt); free(due);
            return cJSON_PrintUnformatted(DRespFail("请提供正数延期天数或新到期时间"));
        }
        if (!due || !due[0]) {
            free(status); free(oldDue); free(mid); free(mtype); free(startAt); free(due);
            return cJSON_PrintUnformatted(DRespFail("请提供延期天数或新到期时间"));
        }
        if (mtype && mtype[0]) {
            if (!LegalCanExtend(mtype, curDays, addDays, lmsg, sizeof(lmsg))) {
                free(status); free(oldDue); free(mid); free(mtype); free(startAt); free(due);
                return cJSON_PrintUnformatted(DRespFail(lmsg[0] ? lmsg : "超过法定延期上限"));
            }
        }
        int ch_dle = 0;
        if (!DbRunEx("UPDATE deadlines SET due_at=?, status='PENDING' WHERE id=?", (const char*[]){due, id}, 2, &ch_dle) || ch_dle == 0) {
            free(status); free(oldDue); free(mid); free(mtype); free(startAt); free(due);
            return cJSON_PrintUnformatted(DRespFail("期限延期更新失败"));
        }
        {
            char detail[700];
            _snprintf(detail, sizeof(detail), "延期至 %s；理由：%s", due, reason[0] ? reason : "（未填写）");
            detail[sizeof(detail) - 1] = 0;
            DDeadlineEvent(id, "EXTENDED", detail);
            {
                char* cid = DbScalar("SELECT case_id FROM deadlines WHERE id=?", (const char*[]){id}, 1);
                DCaseEvent(cid, "期限延期", detail);
                free(cid);
            }
            Audit(user, "DEADLINE_EXTENDED", "deadline", id, detail);
            {
                char m[700];
                _snprintf(m, sizeof(m), "期限已延期至 %s，理由：%s%s%s", due, reason[0] ? reason : "（未填写）",
                          lmsg[0] ? "；提示：" : "", lmsg[0] ? lmsg : "");
                m[sizeof(m) - 1] = 0;
                free(status); free(oldDue); free(mid); free(mtype); free(startAt); free(due);
                return cJSON_PrintUnformatted(DRespOk(m));
            }
        }
    }
    if (!strcmp(name, "legal.importHolidays")) {
        const char* pathIn = DGS(args, "path");
        if (!pathIn[0]) return cJSON_PrintUnformatted(DRespFail("请提供节假日文件路径"));
        wchar_t dataW[MAX_PATH], resolvedW[MAX_PATH * 2];
        DDataDirW(dataW, MAX_PATH);
        int p_ok = 0;
        if (DIsAbsPath(pathIn)) {
            const wchar_t* roots[1] = { dataW };
            p_ok = DAbsWithinW(pathIn, roots, 1, resolvedW, MAX_PATH * 2);
        } else {
            p_ok = DJoinRelW(dataW, pathIn, resolvedW, MAX_PATH * 2);
        }
        if (!p_ok) return cJSON_PrintUnformatted(DRespFail("路径必须位于 data 目录内（不得包含 .. 或越界）"));
        char* resolvedU8 = W2U8_Alloc(resolvedW);
        char err[512] = "";
        int ok = LegalHolidayImport(resolvedU8 ? resolvedU8 : "", err, sizeof(err));
        Audit(user, "HOLIDAY_IMPORT", "legal", resolvedU8 ? resolvedU8 : "", ok ? "OK" : err);
        free(resolvedU8);
        return cJSON_PrintUnformatted(ok ? DRespOk("节假日/调休表已导入") : DRespFail(err[0] ? err : "导入失败"));
    }
    if (!strcmp(name, "measure.create")) {
        const char* cid = DGS(args, "case_id");
        const char* type = DGS(args, "type");
        const char* start = DGS(args, "start_at");
        if (!cid[0] || !type[0]) return cJSON_PrintUnformatted(DRespFail("请选择案件与措施类型"));
        char id[64]; NewId("measure", id, sizeof(id));
        char dueBuf[64] = "", basisBuf[300] = "";
        if (!LegalMeasureDeadline(type, start[0] ? start : NULL, dueBuf, sizeof(dueBuf), basisBuf, sizeof(basisBuf))) {
            char em[360];
            _snprintf(em, sizeof(em), "法定期限计算失败：%s", basisBuf[0] ? basisBuf : "不支持的措施类型或起始时间无效");
            em[sizeof(em) - 1] = 0;
            return cJSON_PrintUnformatted(DRespFail(em));
        }
        /* 事务期间必须持有全局 DB 锁（SQLite 单连接共享），否则其他线程会插入同一事务 */
        DbLock();
        if (S.exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
            DbUnlock();
            return cJSON_PrintUnformatted(DRespFail("数据库忙，请稍后重试"));
        }
        {
            const char* ps[7] = { id, cid, DGS(args, "person_id"), type, "ACTIVE", start, basisBuf };
            int ok1 = DbRun("INSERT INTO measures(id,case_id,person_id,type,status,start_at,legal_basis) VALUES(?,?,?,?,?,?,?)", ps, 7);
            char did[64]; NewId("dl", did, sizeof(did));
            char node[128]; _snprintf(node, sizeof(node), "%s期限届满", type);
            const char* dps[7] = { did, cid, id, node, dueBuf, "PENDING", basisBuf };
            int ok2 = ok1 ? DbRun("INSERT INTO deadlines(id,case_id,measure_id,node_type,due_at,status,legal_basis) VALUES(?,?,?,?,?,?,?)", dps, 7) : 0;
            if (!ok1 || !ok2) {
                S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
                DbUnlock();
                return cJSON_PrintUnformatted(DRespFail("强制措施登记失败"));
            }
            if (S.exec(g_db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
                S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
                DbUnlock();
                return cJSON_PrintUnformatted(DRespFail("强制措施登记提交失败"));
            }
            DbUnlock();
            DDeadlineEvent(did, "CREATED", basisBuf);
        }
        DCaseEvent(cid, "强制措施", type);
        Audit(user, "MEASURE_CREATED", "measure", id, type);
        {
            char m[512]; _snprintf(m, sizeof(m), "措施已登记，到期时间 %s（%s）", dueBuf, basisBuf);
            return cJSON_PrintUnformatted(DRespOk(m));
        }
    }
    if (!strcmp(name, "property.create")) {
        const char* cid = DGS(args, "case_id");
        const char* code = DGS(args, "code");
        if (!cid[0] || !code[0]) return cJSON_PrintUnformatted(DRespFail("请选择案件并填写财物编号"));
        char id[64], at[32]; NewId("prop", id, sizeof(id)); NowStr(at, sizeof(at));
        const char* ps[8] = { id, cid, code, DGS(args, "name"), DGS(args, "category"), "SEIZED", DGS(args, "value"), at };
        if (!DbRun("INSERT INTO properties(id,case_id,code,name,category,status,value,created_at) VALUES(?,?,?,?,?,?,?,?)", ps, 8))
            return cJSON_PrintUnformatted(DRespFail("财物登记失败"));
        DCaseEvent(cid, "财物登记", code);
        Audit(user, "PROPERTY_CREATED", "property", id, code);
        return cJSON_PrintUnformatted(DRespOk("财物已登记"));
    }
    if (!strcmp(name, "property.transition")) {
        const char* id = DGS(args, "id");
        const char* to = DGS(args, "to");
        char* status = DbScalar("SELECT status FROM properties WHERE id=?", (const char*[]){id}, 1);
        if (!status) return cJSON_PrintUnformatted(DRespFail("财物不存在"));
        if (!DPropAllowed(status, to)) { char m[128]; _snprintf(m, sizeof(m), "不允许从 %s 迁移到 %s", status, to); free(status); return cJSON_PrintUnformatted(DRespFail(m)); }
        int ch_pr = 0;
        if (!DbRunEx("UPDATE properties SET status=? WHERE id=?", (const char*[]){to, id}, 2, &ch_pr) || ch_pr == 0) {
            free(status);
            return cJSON_PrintUnformatted(DRespFail("财物状态更新失败"));
        }
        char* cid = DbScalar("SELECT case_id FROM properties WHERE id=?", (const char*[]){id}, 1);
        DCaseEvent(cid, "财物流转", to);
        free(cid);
        Audit(user, "PROPERTY_STATUS", "property", id, to);
        free(status);
        return cJSON_PrintUnformatted(DRespOk("财物状态已更新"));
    }
    if (!strcmp(name, "document.draft")) {
        const char* cid = DGS(args, "case_id");
        const char* type = DGS(args, "type");
        if (!cid[0] || !type[0]) return cJSON_PrintUnformatted(DRespFail("请选择案件与文书类型"));
        char* caseNo = DbScalar("SELECT case_no FROM cases WHERE id=?", (const char*[]){cid}, 1);
        char* caseTitle = DbScalar("SELECT title FROM cases WHERE id=?", (const char*[]){cid}, 1);
        char* owner = DbScalar("SELECT COALESCE(owner,'') FROM cases WHERE id=?", (const char*[]){cid}, 1);
        char* summary = DbScalar("SELECT COALESCE(summary,'') FROM cases WHERE id=?", (const char*[]){cid}, 1);
        const char* no = caseNo ? caseNo : "";
        const char* ttl0 = caseTitle ? caseTitle : "";
        const char* ow = owner ? owner : "";
        const char* sm = (summary && summary[0]) ? summary : "（待补充案件事实）";
        char content[4096];
        if (strstr(type, "受案")) {
            _snprintf(content, sizeof(content),
                "受案登记表\n\n案号：%s\n案件：%s\n承办人：%s\n\n一、报案情况\n报案人：\n联系方式：\n报案时间：\n报案方式：\n\n二、案件概要\n%s\n\n三、受案意见\n经审查，该案属于本单位管辖，建议依法受理并开展初查。\n\n法律依据：《公安机关办理刑事案件程序规定》第一百七十五条。\n\n（依据案件主数据自动生成，请人工核对后签章。）",
                no, ttl0, ow, sm);
        } else if (strstr(type, "不予立案")) {
            _snprintf(content, sizeof(content),
                "不予立案通知书\n\n案号：%s\n案件：%s\n承办人：%s\n\n经审查，认为现有材料不足以证明有犯罪事实，或者依法不需要追究刑事责任，根据《中华人民共和国刑事诉讼法》第一百一十二条之规定，决定不予立案。\n\n如不服本决定，可以在收到本通知书之日起七日内向本单位申请复议。\n\n（依据案件主数据自动生成，请人工核对后签章。）",
                no, ttl0, ow);
        } else if (strstr(type, "立案")) {
            _snprintf(content, sizeof(content),
                "立案决定书\n\n案号：%s\n案件：%s\n承办人：%s\n\n根据《中华人民共和国刑事诉讼法》第一百一十二条之规定，经审查，认为有犯罪事实需要追究刑事责任，决定对%s案立案侦查。\n\n案件概要：%s\n\n（依据案件主数据自动生成，请人工核对后签章。）",
                no, ttl0, ow, ttl0, sm);
        } else if (strstr(type, "传唤") || strstr(type, "拘传")) {
            _snprintf(content, sizeof(content),
                "%s证\n\n案号：%s\n案件：%s\n承办人：%s\n\n被传唤人：\n身份证号：\n住址：\n传唤时间：\n传唤地点：\n\n根据《中华人民共和国刑事诉讼法》第一百一十九条之规定，现传唤你于上述时间到指定地点接受讯问。无正当理由拒不接受传唤或者逃避传唤的，可以依法拘传。\n\n（依据案件主数据自动生成，请人工核对后签章。）",
                type, no, ttl0, ow);
        } else if (strstr(type, "拘留")) {
            _snprintf(content, sizeof(content),
                "拘留证\n\n案号：%s\n案件：%s\n承办人：%s\n\n被拘留人：\n身份证号：\n住址：\n涉嫌罪名：\n\n根据《中华人民共和国刑事诉讼法》第八十二条之规定，决定对犯罪嫌疑人执行拘留，送看守所羁押。\n\n执行时间：\n执行地点：\n\n（依据案件主数据自动生成，请人工核对后签章。）",
                no, ttl0, ow);
        } else if (strstr(type, "询问") || strstr(type, "讯问")) {
            _snprintf(content, sizeof(content),
                "%s笔录\n\n案号：%s\n案件：%s\n承办人：%s\n\n时间：\n地点：\n被%s人：\n性别：\n年龄：\n身份证号：\n住址：\n\n问：\n答：\n\n（以上笔录已向被%s人宣读/交其核对，记录属实。）\n\n被%s人签名：            办案人签名：\n\n（依据案件主数据自动生成，请在询问/讯问过程中实时补录。）",
                type, no, ttl0, ow, type, type, type);
        } else if (strstr(type, "起诉意见书")) {
            _snprintf(content, sizeof(content),
                "起诉意见书\n\n案号：%s\n案件：%s\n承办人：%s\n\n犯罪嫌疑人：\n性别：\n年龄：\n身份证号：\n住址：\n\n一、案件来源及侦查经过\n%s\n\n二、犯罪事实\n（依据证据材料归纳，不得编造。）\n\n三、证据情况\n（列明证据名称、来源及证明事项。）\n\n四、法律依据及处理意见\n依据《中华人民共和国刑事诉讼法》第一百六十二条之规定，建议将该案移送人民检察院审查起诉。\n\n（依据案件主数据自动生成，请人工核对后签章。）",
                no, ttl0, ow, sm);
        } else {
            _snprintf(content, sizeof(content),
                "%s\n\n案号：%s\n案件：%s\n承办人：%s\n\n一、基本情况\n%s\n\n二、事实与依据\n（请人工补充。）\n\n三、处理意见\n（请人工补充。）\n\n（依据案件主数据自动生成，请人工核对后签章。）",
                type, no, ttl0, ow, sm);
        }
        char id[64], at[32]; NewId("doc", id, sizeof(id)); NowStr(at, sizeof(at));
        char ttl[256]; _snprintf(ttl, sizeof(ttl), "%s · %s", type, no);
        const char* ps[7] = { id, cid, type, ttl, "DRAFT", content, at };
        if (!DbRun("INSERT INTO documents(id,case_id,type,title,status,content,version,created_at) VALUES(?,?,?,?,?,?,1,?)", ps, 7)) {
            free(caseNo); free(caseTitle); free(owner); free(summary);
            return cJSON_PrintUnformatted(DRespFail("文书起草写入失败"));
        }
        DDocEvent(id, cid, "", "DRAFT", "起草");
        DCaseEvent(cid, "文书起草", type);
        Audit(user, "DOCUMENT_DRAFTED", "document", id, type);
        free(caseNo); free(caseTitle); free(owner); free(summary);
        return cJSON_PrintUnformatted(DRespOk("文书已起草，状态为草稿"));
    }
    if (!strcmp(name, "document.transition")) {
        const char* id = DGS(args, "id");
        const char* to = DGS(args, "to");
        char* status = DbScalar("SELECT status FROM documents WHERE id=?", (const char*[]){id}, 1);
        if (!status) return cJSON_PrintUnformatted(DRespFail("文书不存在"));
        if (!DDocAllowed(status, to)) { char m[128]; _snprintf(m, sizeof(m), "不允许从 %s 迁移到 %s", status, to); free(status); return cJSON_PrintUnformatted(DRespFail(m)); }
        char* caseId = DbScalar("SELECT case_id FROM documents WHERE id=?", (const char*[]){id}, 1);
        if (!strcmp(to, "SEALED")) {
            int od = DbInt("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE' AND due_at < datetime('now','localtime')", (const char*[]){caseId}, 1);
            if (od > 0) {
                char m[160]; _snprintf(m, sizeof(m), "存在 %d 项超期期限，禁止签章；请先处置或依法延期", od);
                free(caseId); free(status);
                return cJSON_PrintUnformatted(DRespFail(m));
            }
            char* content = DbScalar("SELECT content FROM documents WHERE id=?", (const char*[]){id}, 1);
            char h[65]; Sha256Hex(content ? content : "", h); free(content);
            int ch_doc = 0;
            if (!DbRunEx("UPDATE documents SET status=?, seal_hash=? WHERE id=?", (const char*[]){to, h, id}, 3, &ch_doc) || ch_doc == 0) {
                free(caseId); free(status);
                return cJSON_PrintUnformatted(DRespFail("文书签章更新失败"));
            }
            DDocEvent(id, caseId, status, to, "电子签章完成");
            DCaseEvent(caseId, "文书签章", id);
        } else {
            int ch_doc2 = 0;
            if (!DbRunEx("UPDATE documents SET status=? WHERE id=?", (const char*[]){to, id}, 2, &ch_doc2) || ch_doc2 == 0) {
                free(caseId); free(status);
                return cJSON_PrintUnformatted(DRespFail("文书状态更新失败"));
            }
            DDocEvent(id, caseId, status, to, "");
            if (!strcmp(to, "SERVED")) DCaseEvent(caseId, "文书送达", id);
            else if (!strcmp(to, "APPROVED")) DCaseEvent(caseId, "文书批准", id);
        }
        Audit(user, "DOCUMENT_STATUS", "document", id, to);
        free(caseId);
        free(status);
        return cJSON_PrintUnformatted(DRespOk("文书状态已更新"));
    }
    if (!strcmp(name, "meeting.create")) {
        const char* t = DGS(args, "title");
        if (!t[0]) return cJSON_PrintUnformatted(DRespFail("请填写会议/审讯标题"));
        char id[64], at[32]; NewId("meet", id, sizeof(id)); NowStr(at, sizeof(at));
        const char* ps[6] = { id, t, DGS(args, "kind"), DGS(args, "case_id"), "ACTIVE", at };
        if (!DbRun("INSERT INTO meetings(id,title,kind,case_id,status,created_at) VALUES(?,?,?,?,?,?)", ps, 6))
            return cJSON_PrintUnformatted(DRespFail("会议创建失败"));
        DCaseEvent(DGS(args, "case_id"), "会议/审讯", t);
        Audit(user, "MEETING_CREATED", "meeting", id, t);
        return cJSON_PrintUnformatted(DRespOk("已创建"));
    }
    if (!strcmp(name, "meeting.addUtterance")) {
        const char* mid = DGS(args, "id");
        const char* text = DGS(args, "text");
        if (!mid[0] || !text[0]) return cJSON_PrintUnformatted(DRespFail("缺少转写内容"));
        char id[64]; NewId("utt", id, sizeof(id));
        char spk[8]; _snprintf(spk, sizeof(spk), "%d", (int)(cJSON_GetObjectItemCaseSensitive(args, "speaker") ? cJSON_GetObjectItemCaseSensitive(args, "speaker")->valueint : 0));
        /* 未显式提供 ms 时自动补递增时间戳（现有最大 ms + 1000） */
        int msV = 0;
        {
            cJSON* mj = cJSON_GetObjectItemCaseSensitive(args, "ms");
            if (mj && cJSON_IsNumber(mj)) msV = (int)mj->valuedouble;
            else msV = DbInt("SELECT COALESCE(MAX(ms),0)+1000 FROM utterances WHERE meeting_id=?", (const char*[]){mid}, 1);
        }
        {
            char mss[32];
            _snprintf(mss, sizeof(mss), "%d", msV);
            const char* ps[5] = { id, mid, spk, text, mss };
            if (!DbRun("INSERT INTO utterances(id,meeting_id,speaker,text,ms) VALUES(?,?,?,?,?)", ps, 5))
                return cJSON_PrintUnformatted(DRespFail("转写写入失败"));
        }
        Audit(user, "UTTERANCE_ADDED", "meeting", mid, "");
        return cJSON_PrintUnformatted(DRespOk("转写已添加"));
    }
    if (!strcmp(name, "meeting.minutes")) {
        const char* mid = DGS(args, "id");
        int n = DbInt("SELECT COUNT(*) FROM utterances WHERE meeting_id=?", (const char*[]){mid}, 1);
        char overview[2048], topics[2048] = "", decisions[2048] = "", acts[2048] = "";
        _snprintf(overview, sizeof(overview), "本次会议共 %d 条转写，已生成纪要草稿。关键决定与待办需人工确认。", n);
        int ai_generated = 0;
        char ai_msg[256] = "";
        char* transcript = (char*)malloc(24000);
        if (transcript) {
            transcript[0] = 0;
            sqlite3_stmt* us = NULL;
            DbLock();
            S.prepare_v2(g_db, "SELECT speaker,text FROM utterances WHERE meeting_id=? ORDER BY ms ASC, rowid ASC LIMIT 300", -1, &us, NULL);
            S.bind_text(us, 1, mid, -1, SQLITE_TRANSIENT);
            while (us && S.step(us) == SQLITE_ROW) {
                char line[400];
                _snprintf(line, sizeof(line), "发言人%d：%s\n", S.column_int(us,0), S.column_text(us,1) ? (const char*)S.column_text(us,1) : "");
                if (strlen(transcript) + strlen(line) < 23000) strcat(transcript, line);
            }
            S.finalize(us);
            DbUnlock();
            if (AiHasDeepSeek() && transcript[0]) {
                char resp[8192] = "", err[256] = "";
                const char* sys = "你是警务会议纪要助手。根据转写文本输出严格 JSON，字段为 overview、topics、decisions、actions；客观简洁，不得编造。";
                if (AiChatSimple(sys, transcript, resp, sizeof(resp), err, sizeof(err))) {
                    ai_generated = 1;
                    cJSON* j = cJSON_Parse(resp);
                    if (j) {
                        cJSON* o = cJSON_GetObjectItem(j, "overview");
                        if (o && cJSON_IsString(o)) _snprintf(overview, sizeof(overview), "%s", o->valuestring);
                        cJSON* t = cJSON_GetObjectItem(j, "topics");
                        cJSON* d = cJSON_GetObjectItem(j, "decisions");
                        cJSON* a2 = cJSON_GetObjectItem(j, "actions");
                        if (t) { char* tj = cJSON_PrintUnformatted(t); if (tj) { _snprintf(topics, sizeof(topics), "%s", tj); free(tj); } }
                        if (d) { char* dj = cJSON_PrintUnformatted(d); if (dj) { _snprintf(decisions, sizeof(decisions), "%s", dj); free(dj); } }
                        if (a2) { char* aj = cJSON_PrintUnformatted(a2); if (aj) { _snprintf(acts, sizeof(acts), "%s", aj); free(aj); } }
                        cJSON_Delete(j);
                    } else {
                        _snprintf(overview, sizeof(overview), "%s", resp);
                    }
                } else {
                    _snprintf(ai_msg, sizeof(ai_msg), "%s", err[0] ? err : "AI 调用失败");
                }
            } else if (!AiHasDeepSeek()) {
                _snprintf(ai_msg, sizeof(ai_msg), "%s", "未配置 AI");
            } else {
                _snprintf(ai_msg, sizeof(ai_msg), "%s", "无转写内容");
            }
            free(transcript);
        }
        char id[300], at[32];
        _snprintf(id, sizeof(id), "min_%s", mid);
        id[sizeof(id) - 1] = 0;
        NowStr(at, sizeof(at));
        const char* ps[7] = { id, mid, overview, topics, decisions, acts, at };
        if (!DbRun("INSERT INTO minutes(id,meeting_id,overview,topics,decisions,actions,created_at) VALUES(?,?,?,?,?,?,?) "
                   "ON CONFLICT(id) DO UPDATE SET overview=excluded.overview,topics=excluded.topics,"
                   "decisions=excluded.decisions,actions=excluded.actions,created_at=excluded.created_at", ps, 7))
            return cJSON_PrintUnformatted(DRespFail("纪要写入失败"));
        char* mcid = DbScalar("SELECT case_id FROM meetings WHERE id=?", (const char*[]){mid}, 1);
        DCaseEvent(mcid, ai_generated ? "纪要生成" : "纪要草稿", ai_generated ? "" : "AI 不可用，仅生成草稿结构");
        free(mcid);
        if (ai_generated) Audit(user, "MINUTES_GENERATED", "meeting", mid, "");
        else Audit(user, "MINUTES_DRAFT", "meeting", mid, ai_msg[0] ? ai_msg : "AI 不可用");
        cJSON* out = cJSON_CreateObject();
        cJSON_AddBoolToObject(out, "ok", 1);
        cJSON_AddBoolToObject(out, "refresh", 1);
        cJSON_AddBoolToObject(out, "ai_generated", ai_generated ? 1 : 0);
        cJSON_AddBoolToObject(out, "draft", ai_generated ? 0 : 1);
        cJSON_AddStringToObject(out, "message", ai_generated ? overview : "AI 不可用，仅生成草稿结构");
        cJSON_AddStringToObject(out, "id", id);
        cJSON_AddStringToObject(out, "overview", overview);
        cJSON_AddStringToObject(out, "topics", topics);
        cJSON_AddStringToObject(out, "decisions", decisions);
        cJSON_AddStringToObject(out, "actions", acts);
        char* res = cJSON_PrintUnformatted(out);
        cJSON_Delete(out);
        return res ? res : cJSON_PrintUnformatted(DRespFail("序列化失败"));
    }
    if (!strcmp(name, "case.dossier")) {
        const char* cid = DGS(args, "id");
        char* caseNo = DbScalar("SELECT case_no FROM cases WHERE id=?", (const char*[]){cid}, 1);
        if (!caseNo) return cJSON_PrintUnformatted(DRespFail("案件不存在"));
        char* caseTitle = DbScalar("SELECT title FROM cases WHERE id=?", (const char*[]){cid}, 1);
        char* caseStatus = DbScalar("SELECT status FROM cases WHERE id=?", (const char*[]){cid}, 1);
        int ev = DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=?", (const char*[]){cid}, 1);
        int evSealed = DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=? AND status IN ('SEALED','SUBMITTED','TESTED','NOTIFIED','TRANSFERRED','ARCHIVED')", (const char*[]){cid}, 1);
        int evGap = DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=? AND (hash IS NULL OR hash='')", (const char*[]){cid}, 1);
        int docs = DbInt("SELECT COUNT(*) FROM documents WHERE case_id=?", (const char*[]){cid}, 1);
        int docsSealed = DbInt("SELECT COUNT(*) FROM documents WHERE case_id=? AND status IN ('SEALED','SERVED','ARCHIVED')", (const char*[]){cid}, 1);
        int persons = DbInt("SELECT COUNT(*) FROM case_persons WHERE case_id=?", (const char*[]){cid}, 1);
        int measures = DbInt("SELECT COUNT(*) FROM measures WHERE case_id=?", (const char*[]){cid}, 1);
        int openDl = DbInt("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE'", (const char*[]){cid}, 1);
        char missing[1200] = "";
        if (docsSealed == 0) strncat(missing, "诉讼卷：缺少已签章文书（如起诉意见书）；\n", sizeof(missing) - strlen(missing) - 1);
        if (ev == 0) strncat(missing, "证据卷：尚无证据材料；\n", sizeof(missing) - strlen(missing) - 1);
        else if (evSealed == 0) strncat(missing, "证据卷：尚无已封存证据；\n", sizeof(missing) - strlen(missing) - 1);
        if (evGap > 0) { char t[128]; _snprintf(t, sizeof(t), "证据卷：%d 项证据缺少哈希；\n", evGap); strncat(missing, t, sizeof(missing) - strlen(missing) - 1); }
        if (persons == 0) strncat(missing, "工作卷：尚未关联涉案人员；\n", sizeof(missing) - strlen(missing) - 1);
        if (measures == 0) strncat(missing, "工作卷：尚未登记强制措施；\n", sizeof(missing) - strlen(missing) - 1);
        if (openDl > 0) { char t[128]; _snprintf(t, sizeof(t), "工作卷：%d 项期限尚未完成；\n", openDl); strncat(missing, t, sizeof(missing) - strlen(missing) - 1); }
        char content[8192];
        _snprintf(content, sizeof(content),
            "组卷材料（诉讼卷 / 证据卷 / 工作卷）\n\n案号：%s\n案件：%s\n案件状态：%s\n\n"
            "一、诉讼卷（正卷）\n文书 %d 份，其中已签章/送达/归档 %d 份。\n\n"
            "二、证据卷\n证据 %d 项，其中已封存及以后状态 %d 项，缺少哈希 %d 项。\n\n"
            "三、工作卷（副卷）\n涉案人员 %d 名，强制措施 %d 项，未结期限 %d 项。\n\n"
            "四、缺件核验\n%s\n"
            "说明：本材料由案件主数据自动汇总，卷内页码、目录及装订需人工完成；签章、移送须由承办人确认。",
            caseNo, caseTitle ? caseTitle : "", caseStatus ? caseStatus : "",
            docs, docsSealed, ev, evSealed, evGap, persons, measures, openDl,
            missing[0] ? missing : "未发现缺件。\n");
        char did[64], at[32]; NewId("doc", did, sizeof(did)); NowStr(at, sizeof(at));
        char ttl[256]; _snprintf(ttl, sizeof(ttl), "组卷材料 · %s", caseNo);
        const char* ps[7] = { did, cid, "组卷材料", ttl, "DRAFT", content, at };
        if (!DbRun("INSERT INTO documents(id,case_id,type,title,status,content,version,created_at) VALUES(?,?,?,?,?,?,1,?)", ps, 7)) {
            free(caseNo); free(caseTitle); free(caseStatus);
            return cJSON_PrintUnformatted(DRespFail("组卷材料写入失败"));
        }
        DDocEvent(did, cid, "", "DRAFT", "组卷材料生成");
        DCaseEvent(cid, "组卷", missing[0] ? "存在缺件" : "材料齐备");
        Audit(user, "DOSSIER_GENERATED", "case", cid, missing[0] ? missing : "材料齐备");
        char msg[1800];
        _snprintf(msg, sizeof(msg), "已生成组卷材料草稿（待人工核对签章）。\n诉讼卷文书 %d 份 / 已签章 %d 份；证据卷 %d 项 / 已封存 %d 项；工作卷人员 %d 名、措施 %d 项、未结期限 %d 项。\n%s",
            docs, docsSealed, ev, evSealed, persons, measures, openDl,
            missing[0] ? missing : "缺件核验：未发现缺件。");
        free(caseNo); free(caseTitle); free(caseStatus);
        return cJSON_PrintUnformatted(DRespOk(msg));
    }
    if (!strcmp(name, "vision.analyze")) {
        const char* eid = DGS(args, "evidence_id");
        const char* img = DGS(args, "image");
        const char* mime = DGS(args, "mime");
        const char* mode = DGS(args, "mode");
        if (!img[0]) return cJSON_PrintUnformatted(DRespFail("缺少图片数据"));
        char* text = (char*)malloc(65536);
        char err[512] = "";
        if (!text) return cJSON_PrintUnformatted(DRespFail("内存不足"));
        text[0] = 0;
        int ok = VisionAnalyze(img, mime[0] ? mime : "image/jpeg", mode[0] ? mode : "scene", text, 65536, err, sizeof(err));
        if (!ok) { free(text); return cJSON_PrintUnformatted(DRespFail(err[0] ? err : "视觉分析失败")); }
        if (eid[0]) {
            err[0] = 0;
            if (!VisionStoreAnalysis(eid, mode[0] ? mode : "scene", text, err, sizeof(err))) {
                free(text);
                return cJSON_PrintUnformatted(DRespFail(err[0] ? err : "视觉分析结果入库失败"));
            }
        }
        Audit(user, "VISION_ANALYZE", "evidence", eid, mode);
        cJSON* r = DRespOk(text);
        free(text);
        return cJSON_PrintUnformatted(r);
    }
    if (!strcmp(name, "vision.list")) {
        const char* eid = DGS(args, "evidence_id");
        char* js = VisionAnalysesJson(eid);
        cJSON* arr = js ? cJSON_Parse(js) : NULL;
        if (js) free(js);
        cJSON* r = cJSON_CreateObject();
        cJSON_AddBoolToObject(r, "ok", 1);
        cJSON_AddItemToObject(r, "analyses", arr ? arr : cJSON_CreateArray());
        char* s = cJSON_PrintUnformatted(r);
        cJSON_Delete(r);
        return s;
    }
    if (!strcmp(name, "face.analyze")) {
        const char* eid = DGS(args, "evidence_id");
        char* payload = cJSON_PrintUnformatted(args);
        if (!payload) return cJSON_PrintUnformatted(DRespFail("请求构造失败"));
        char* resp = (char*)malloc(65536);
        char err[512] = "";
        int ok = resp ? FaceServiceCall(payload, resp, 65536, err, sizeof(err)) : 0;
        free(payload);
        if (!ok) { free(resp); return cJSON_PrintUnformatted(DRespFail(err[0] ? err : "人脸服务调用失败")); }
        if (eid[0]) {
            err[0] = 0;
            if (!VisionStoreAnalysis(eid, "face_service", resp, err, sizeof(err))) {
                free(resp);
                return cJSON_PrintUnformatted(DRespFail(err[0] ? err : "人脸分析结果入库失败"));
            }
        }
        Audit(user, "FACE_SERVICE", "evidence", eid, "");
        cJSON* r = DRespOk(resp);
        free(resp);
        return cJSON_PrintUnformatted(r);
    }
    if (!strcmp(name, "interrogation.analyze")) {
        const char* mid = DGS(args, "id");
        if (!mid[0]) mid = DGS(args, "meeting_id");
        const char* focus = DGS(args, "focus");
        char err[512] = "";
        char* js = InterrogationAnalyze(mid, focus, err, sizeof(err));
        if (!js) return cJSON_PrintUnformatted(DRespFail(err[0] ? err : "审讯分析失败"));
        return js;
    }
    if (!strcmp(name, "interrogation.report")) {
        const char* mid = DGS(args, "id");
        if (!mid[0]) mid = DGS(args, "meeting_id");
        char* js = InterrogationReportJson(mid);
        return js ? js : cJSON_PrintUnformatted(DRespFail("暂无审讯分析报告"));
    }
    if (!strcmp(name, "interrogation.qc")) {
        const char* mid = DGS(args, "meeting_id");
        if (!mid[0]) mid = DGS(args, "id");
        const char* cid = DGS(args, "case_id");
        if (!mid[0] && !cid[0]) return cJSON_PrintUnformatted(DRespFail("缺少 meeting_id 或 case_id"));
        char* js = QcAlertsJson(mid, cid);
        if (!js) return cJSON_PrintUnformatted(DRespFail("质控告警查询失败"));
        return js;
    }
    if (!strcmp(name, "interrogation.qc.run")) {
        const char* mid = DGS(args, "meeting_id");
        if (!mid[0]) mid = DGS(args, "id");
        if (!mid[0]) return cJSON_PrintUnformatted(DRespFail("缺少 meeting_id"));
        char* js = NULL;
        int r = QcRunMeeting(mid, &js);
        if (r < 0 || !js) { if (js) free(js); return cJSON_PrintUnformatted(DRespFail("会议不存在或质控执行失败")); }
        Audit(user, "QC_RUN", "meeting", mid, "deterministic qc rerun");
        return js;
    }
    if (!strcmp(name, "recon.submit")) {
        const char* cid = DGS(args, "case_id");
        cJSON* imgs = cJSON_GetObjectItemCaseSensitive(args, "images");
        if (!cid[0] || !imgs || !cJSON_IsArray(imgs) || cJSON_GetArraySize(imgs) == 0)
            return cJSON_PrintUnformatted(DRespFail("请选择案件并提供现场图片"));
        char* ij = cJSON_PrintUnformatted(imgs);
        char err[512] = "";
        char* js = ij ? ReconSubmit(cid, ij, err, sizeof(err)) : NULL;
        if (ij) free(ij);
        return js ? js : cJSON_PrintUnformatted(DRespFail(err[0] ? err : "重建提交失败"));
    }
    if (!strcmp(name, "recon.status")) {
        const char* jid = DGS(args, "id");
        if (!jid[0]) return cJSON_PrintUnformatted(DRespFail("缺少重建任务 ID"));
        char err[512] = "";
        char* js = ReconStatus(jid, err, sizeof(err));
        return js ? js : cJSON_PrintUnformatted(DRespFail(err[0] ? err : "查询重建任务失败"));
    }
    if (!strcmp(name, "recon.list")) {
        const char* cid = DGS(args, "case_id");
        char* js = ReconList(cid);
        return js ? js : cJSON_PrintUnformatted(DRespFail("读取重建任务失败"));
    }
    if (!strcmp(name, "recon.attach")) {
        const char* jid = DGS(args, "id");
        char* cid = DbScalar("SELECT case_id FROM recon_jobs WHERE id=?", (const char*[]){jid}, 1);
        char* st = DbScalar("SELECT status FROM recon_jobs WHERE id=?", (const char*[]){jid}, 1);
        char* rj = DbScalar("SELECT COALESCE(result_json,'') FROM recon_jobs WHERE id=?", (const char*[]){jid}, 1);
        if (!cid) { free(st); free(rj); return cJSON_PrintUnformatted(DRespFail("重建任务不存在")); }
        if (!st || _stricmp(st, "succeeded") != 0) { free(cid); free(st); free(rj); return cJSON_PrintUnformatted(DRespFail("重建尚未成功，不能归档为证据")); }
        char evid[64], code[64], at[32]; NewId("ev", evid, sizeof(evid)); NowStr(at, sizeof(at));
        _snprintf(code, sizeof(code), "3DGS-%s", jid + (strlen(jid) > 12 ? strlen(jid) - 12 : 0));
        char canon[9000], hash[65];
        _snprintf(canon, sizeof(canon), "%s|%s|%s", jid, rj ? rj : "", at);
        Sha256Hex(canon, hash);
        const char* ps[9] = { evid, cid, code, "三维重建", "DISCOVERED", "3DGS服务", hash, rj ? rj : "", at };
        if (!DbRun("INSERT INTO evidence(id,case_id,code,type,status,source,hash,description,collected_at) VALUES(?,?,?,?,?,?,?,?,?)", ps, 9)) {
            free(cid); free(st); free(rj);
            return cJSON_PrintUnformatted(DRespFail("证据归档失败"));
        }
        DCustodyAdd(evid, "DISCOVERED", "3DGS服务", user);
        DCaseEvent(cid, "三维重建归档", code);
        Audit(user, "RECON_ATTACHED", "evidence", evid, jid);
        free(cid); free(st); free(rj);
        char m[256]; _snprintf(m, sizeof(m), "重建结果已归档为证据 %s", code);
        return cJSON_PrintUnformatted(DRespOk(m));
    }
    if (!strcmp(name, "agent.run")) {
        const char* codeIn = DGS(args, "id");
        if (!codeIn[0]) codeIn = DGS(args, "code");
        if (!codeIn[0]) codeIn = DGS(args, "agent");
        const char* input = DGS(args, "input");
        char* resolved = NULL;
        char* caseid = NULL;
        char taskId[64], at[32], res[4096];
        int ok;
        if (!codeIn[0]) return cJSON_PrintUnformatted(DRespFail("缺少 Agent code"));
        {
            const char* ps[2] = { codeIn, codeIn };
            char* r = DbScalar("SELECT code FROM agents WHERE code=? COLLATE NOCASE OR name=? LIMIT 1", ps, 2);
            if (r && r[0]) resolved = r; else free(r);
        }
        if (!resolved) {
            /* 兼容传中文简称（如“证据/接处警”）：agents.name 为“证据 Agent”形式 */
            char nm2[128];
            _snprintf(nm2, sizeof(nm2), "%s Agent", codeIn);
            {
                const char* ps2[2] = { nm2, nm2 };
                char* r2 = DbScalar("SELECT code FROM agents WHERE code=? COLLATE NOCASE OR name=? LIMIT 1", ps2, 2);
                if (r2 && r2[0]) resolved = r2; else free(r2);
            }
        }
        if (!resolved) return cJSON_PrintUnformatted(DRespFail("未知 Agent：请确认 agents 表中的英文 code"));
        {
            const char* cin = DGS(args, "case_id");
            if (cin[0]) {
                const char* ps[2] = { cin, cin };
                caseid = DbScalar("SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", ps, 2);
                if (!caseid || !caseid[0]) {
                    free(caseid); free(resolved);
                    return cJSON_PrintUnformatted(DRespFail("案件不存在"));
                }
            } else {
                caseid = LatestCase();
                if (!caseid) caseid = _strdup("");
            }
        }
        NewId("task", taskId, sizeof(taskId));
        NowStr(at, sizeof(at));
        {
            const char* ps[7] = { taskId, resolved, caseid, input, "QUEUED", "P1", at };
            if (!DbRun("INSERT INTO agent_tasks(id,agent_code,case_id,input,status,priority,created_at) VALUES(?,?,?,?,?,?,?)", ps, 7)) {
                free(caseid); free(resolved);
                return cJSON_PrintUnformatted(DRespFail("Agent 任务登记失败"));
            }
        }
        res[0] = 0;
        ok = RunAgent(resolved, input, caseid, taskId, res, (int)sizeof(res));
        if (!ok) {
            char em[4300];
            _snprintf(em, sizeof(em), "%s", res[0] ? res : "Agent 执行失败");
            free(caseid); free(resolved);
            return cJSON_PrintUnformatted(DRespFail(em));
        }
        {
            cJSON* r = cJSON_CreateObject();
            cJSON_AddBoolToObject(r, "ok", 1);
            cJSON_AddStringToObject(r, "message", res);
            cJSON_AddStringToObject(r, "task_id", taskId);
            cJSON_AddStringToObject(r, "agent", resolved);
            cJSON_AddStringToObject(r, "case_id", caseid);
            cJSON_AddBoolToObject(r, "refresh", 1);
            free(caseid); free(resolved);
            return cJSON_PrintUnformatted(r);
        }
    }
    if (!strcmp(name, "agent.orchestrate")) {
        char* caseid = NULL;
        char codes[24][24];
        int nc = 0;
        {
            const char* cin = DGS(args, "case_id");
            if (cin[0]) {
                const char* ps[2] = { cin, cin };
                caseid = DbScalar("SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", ps, 2);
                if (!caseid || !caseid[0]) { free(caseid); return cJSON_PrintUnformatted(DRespFail("案件不存在")); }
            } else {
                caseid = LatestCase();
                if (!caseid) caseid = _strdup("");
            }
        }
        {
            cJSON* arr = cJSON_GetObjectItemCaseSensitive(args, "agents");
            if (arr && cJSON_IsArray(arr)) {
                cJSON* it = NULL;
                cJSON_ArrayForEach(it, arr) {
                    if (cJSON_IsString(it) && it->valuestring && it->valuestring[0] && nc < 24) {
                        const char* in = it->valuestring;
                        char* resolved = NULL;
                        {
                            const char* ps[2] = { in, in };
                            char* r = DbScalar("SELECT code FROM agents WHERE code=? COLLATE NOCASE OR name=? LIMIT 1", ps, 2);
                            if (r && r[0]) resolved = r; else free(r);
                        }
                        if (!resolved) {
                            char nm2[128];
                            _snprintf(nm2, sizeof(nm2), "%s Agent", in);
                            {
                                const char* ps2[2] = { nm2, nm2 };
                                char* r2 = DbScalar("SELECT code FROM agents WHERE code=? COLLATE NOCASE OR name=? LIMIT 1", ps2, 2);
                                if (r2 && r2[0]) resolved = r2; else free(r2);
                            }
                        }
                        if (resolved) { _snprintf(codes[nc], sizeof(codes[nc]), "%s", resolved); nc++; free(resolved); }
                    }
                }
            }
        }
        if (nc == 0) {
            const char* prof = DGS(args, "profile");
            int jz = (prof && (strstr(prof, "经侦") || strstr(prof, "economic") || strstr(prof, "jingzhen"))) ? 1 : 0;
            int xz = (prof && (strstr(prof, "刑侦") || strstr(prof, "criminal") || strstr(prof, "xingzhen"))) ? 1 : 0;
            int mode = 2;
            if (jz && !xz) mode = 0; else if (xz && !jz) mode = 1;
            if (mode == 0) {
                const char* d[] = { "intake","filing","finance","evidence","document","dossier","property","supervision" };
                for (int i = 0; i < 8; i++) { _snprintf(codes[nc], sizeof(codes[nc]), "%s", d[i]); nc++; }
            } else if (mode == 1) {
                const char* d[] = { "intake","filing","intelligence","interrogation","evidence","deadline","document","dossier","supervision" };
                for (int i = 0; i < 9; i++) { _snprintf(codes[nc], sizeof(codes[nc]), "%s", d[i]); nc++; }
            } else {
                const char* d[] = { "intake","filing","intelligence","finance","interrogation","evidence","document","dossier","property","supervision" };
                for (int i = 0; i < 10; i++) { _snprintf(codes[nc], sizeof(codes[nc]), "%s", d[i]); nc++; }
            }
        }
        {
            const char* input = DGS(args, "input");
            cJSON* rarr = cJSON_CreateArray();
            char* msg = (char*)malloc(20000);
            size_t ml = 0;
            int okCount = 0;
            if (msg) msg[0] = 0;
            for (int i = 0; i < nc; i++) {
                char taskId[64], at[32], res[4096];
                int ok;
                NewId("task", taskId, sizeof(taskId));
                NowStr(at, sizeof(at));
                {
                    const char* ps[7] = { taskId, codes[i], caseid, input, "QUEUED", "P1", at };
                    DbRun("INSERT INTO agent_tasks(id,agent_code,case_id,input,status,priority,created_at) VALUES(?,?,?,?,?,?,?)", ps, 7);
                }
                res[0] = 0;
                ok = RunAgent(codes[i], input, caseid, taskId, res, (int)sizeof(res));
                {
                    const char* ups[2] = { ok ? res : (res[0] ? res : "执行失败"), taskId };
                    DbRun(ok ? "UPDATE agent_tasks SET status='SUCCEEDED', output=? WHERE id=?" : "UPDATE agent_tasks SET status='FAILED', output=? WHERE id=?", ups, 2);
                }
                if (ok) okCount++;
                if (rarr) {
                    cJSON* one = cJSON_CreateObject();
                    if (one) {
                        cJSON_AddStringToObject(one, "code", codes[i]);
                        cJSON_AddBoolToObject(one, "ok", ok);
                        cJSON_AddStringToObject(one, "output", res[0] ? res : "执行失败");
                        cJSON_AddItemToArray(rarr, one);
                    }
                }
                if (msg && ml < 16000) {
                    int w = _snprintf(msg + ml, 20000 - ml, "【%s】%s\n%s\n\n", codes[i], ok ? "完成" : "失败", res[0] ? res : "执行失败");
                    if (w > 0) ml += (size_t)w;
                }
            }
            Audit(user, "ASSISTANT_ORCHESTRATE", "agent_task", caseid, "多 Agent 编排");
            {
                cJSON* outj = cJSON_CreateObject();
                if (outj) {
                    char head[320];
                    _snprintf(head, sizeof(head), "多 Agent 编排：%d/%d 成功%s%s", okCount, nc, (caseid && caseid[0]) ? "，案件 " : "", caseid && caseid[0] ? caseid : "");
                    cJSON_AddBoolToObject(outj, "ok", nc > 0 && okCount > 0);
                    cJSON_AddStringToObject(outj, "summary", head);
                    cJSON_AddStringToObject(outj, "message", (msg && msg[0]) ? msg : head);
                    cJSON_AddStringToObject(outj, "case_id", caseid ? caseid : "");
                    if (rarr) cJSON_AddItemToObject(outj, "results", rarr);
                    free(msg); free(caseid);
                    return cJSON_PrintUnformatted(outj);
                }
            }
            if (rarr) cJSON_Delete(rarr);
            free(msg); free(caseid);
            return cJSON_PrintUnformatted(DRespFail("内存不足"));
        }
    }
    if (!strcmp(name, "agent.proposals")) {
        const char* cidIn = DGS(args, "case_id");
        const char* status = DGS(args, "status");
        return AgentProposalsJson(cidIn, status);
    }
    if (!strcmp(name, "agent.confirm")) {
        const char* pid = DGS(args, "id");
        const char* actor = DGS(args, "actor");
        int approve = 0;
        cJSON* aj = cJSON_GetObjectItemCaseSensitive(args, "approve");
        if (aj) {
            if (cJSON_IsBool(aj)) approve = cJSON_IsTrue(aj) ? 1 : 0;
            else if (cJSON_IsNumber(aj)) approve = aj->valuedouble != 0 ? 1 : 0;
            else if (cJSON_IsString(aj) && aj->valuestring &&
                     (_stricmp(aj->valuestring, "true") == 0 || !strcmp(aj->valuestring, "1") || strcmp(aj->valuestring, "批准") == 0)) approve = 1;
        }
        if (!pid[0]) return cJSON_PrintUnformatted(DRespFail("缺少提案 id"));
        return AgentProposalDecideJson(pid, approve, actor[0] ? actor : user);
    }
    if (!strcmp(name, "scene.model.update")) {
        const char* cid = DGS(args, "case_id");
        char* cex;
        if (!cid[0]) return cJSON_PrintUnformatted(DRespFail("缺少 case_id"));
        cex = DbScalar("SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", (const char*[]){cid, cid}, 2);
        if (!cex || !cex[0]) { free(cex); return cJSON_PrintUnformatted(DRespFail("案件不存在")); }
        {
            cJSON* meta = cJSON_CreateObject();
            static const char* keys[12] = { "real_length","real_width","real_height","scale_x","scale_y","scale_z","rotation_x","rotation_y","rotation_z","offset_x","offset_y","offset_z" };
            char id[64], at[32], mj[2048] = "";
            char* mjs;
            int ok;
            for (int i = 0; i < 12; i++) {
                cJSON* v = cJSON_GetObjectItemCaseSensitive(args, keys[i]);
                if (v && cJSON_IsNumber(v)) cJSON_AddNumberToObject(meta, keys[i], v->valuedouble);
            }
            cJSON_AddStringToObject(meta, "environment", DGS(args, "environment"));
            cJSON_AddStringToObject(meta, "weather", DGS(args, "weather"));
            mjs = cJSON_PrintUnformatted(meta);
            cJSON_Delete(meta);
            if (mjs) { _snprintf(mj, sizeof(mj), "%s", mjs); free(mjs); }
            NewId("ann", id, sizeof(id)); NowStr(at, sizeof(at));
            ok = DbRun("INSERT INTO scene_annotations(id,case_id,evidence_id,kind,label,x,y,z,note,created_at,media_url,media_type,thumbnail_url,observed_at,source,status,metadata) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
                       (const char*[]){ id, cex, "", "reconstruction", "现场模型参数", "0.5", "0.5", "0.5", "由 Agent 按真实测量修正", at, "", "", "", "", "agent", "confirmed", mj }, 17);
            if (!ok) { free(cex); return cJSON_PrintUnformatted(DRespFail("现场模型参数写入失败")); }
            DCaseEvent(cex, "现场参数修正", "Agent 写入真实尺寸/环境参数");
            Audit(user, "SCENE_MODEL_UPDATED", "case", cex, "agent");
            free(cex);
            return cJSON_PrintUnformatted(DRespOk("现场模型参数已更新，鸿蒙端可通过事件刷新并应用"));
        }
    }
    if (!strcmp(name, "compliance.manifest")) {
        /* 证据/文件哈希清单：files 数组或 case_id 关联的入库文件 */
        const char* paths[128];
        int n = 0;
        cJSON* fa = cJSON_GetObjectItemCaseSensitive(args, "files");
        char* tmpPaths[128] = {0};
        if (fa && cJSON_IsArray(fa)) {
            int sz = cJSON_GetArraySize(fa);
            for (int i = 0; i < sz && n < 128; i++) {
                cJSON* it = cJSON_GetArrayItem(fa, i);
                if (it && cJSON_IsString(it) && it->valuestring && it->valuestring[0]) paths[n++] = it->valuestring;
            }
        } else {
            const char* cid = DGS(args, "case_id");
            if (!cid[0]) return cJSON_PrintUnformatted(DRespFail("缺少 files 或 case_id"));
            sqlite3_stmt* st = NULL;
            DbLock();
            S.prepare_v2(g_db, "SELECT path FROM ingested_files WHERE case_id=? AND COALESCE(path,'')<>'' LIMIT 100", -1, &st, NULL);
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (st && S.step(st) == SQLITE_ROW && n < 128) {
                const char* p = (const char*)S.column_text(st, 0);
                if (p && p[0]) { tmpPaths[n] = _strdup(p); paths[n] = tmpPaths[n]; n++; }
            }
            S.finalize(st);
            DbUnlock();
        }
        if (n == 0) return cJSON_PrintUnformatted(DRespFail("没有可校验的文件"));
        char* manifest = NULL;
        int rc = HashManifestBuild(paths, n, &manifest);
        if (rc != 0 || !manifest) {
            for (int i = 0; i < n; i++) free(tmpPaths[i]);
            return cJSON_PrintUnformatted(DRespFail("生成哈希清单失败"));
        }
        /* 对清单总哈希追加本地可信时间戳 */
        char* ts = NULL;
        cJSON* mj = cJSON_Parse(manifest);
        if (mj) {
            cJSON* tv = cJSON_GetObjectItemCaseSensitive(mj, "total_sha256");
            if (tv && cJSON_IsString(tv) && tv->valuestring) TimeStampRequest(tv->valuestring, &ts);
            cJSON_Delete(mj);
        }
        for (int i = 0; i < n; i++) free(tmpPaths[i]);
        Audit(user, "COMPLIANCE_MANIFEST", "evidence", DGS(args, "case_id"), "SHA256+SM3 manifest");
        cJSON* out = cJSON_CreateObject();
        cJSON_AddBoolToObject(out, "ok", 1);
        cJSON_AddNumberToObject(out, "files", n);
        cJSON* mjson = manifest ? cJSON_Parse(manifest) : NULL;
        if (mjson) cJSON_AddItemToObject(out, "manifest", mjson);
        if (ts) { cJSON* tj = cJSON_Parse(ts); if (tj) cJSON_AddItemToObject(out, "timestamp", tj); }
        free(manifest); free(ts);
        char* res = cJSON_PrintUnformatted(out);
        cJSON_Delete(out);
        return res;
    }
    if (!strcmp(name, "compliance.verify")) {
        const char* manifest = DGS(args, "manifest");
        if (!manifest[0]) return cJSON_PrintUnformatted(DRespFail("缺少 manifest"));
        const char* paths[128];
        int n = 0;
        cJSON* fa = cJSON_GetObjectItemCaseSensitive(args, "files");
        if (fa && cJSON_IsArray(fa)) {
            int sz = cJSON_GetArraySize(fa);
            for (int i = 0; i < sz && n < 128; i++) {
                cJSON* it = cJSON_GetArrayItem(fa, i);
                if (it && cJSON_IsString(it) && it->valuestring) paths[n++] = it->valuestring;
            }
        }
        char* report = NULL;
        int rc = HashManifestVerify(manifest, n > 0 ? paths : NULL, n, &report);
        cJSON* out = cJSON_CreateObject();
        cJSON_AddBoolToObject(out, "ok", rc == HASH_MANIFEST_OK ? 1 : 0);
        cJSON_AddNumberToObject(out, "result", rc);
        cJSON* rj = report ? cJSON_Parse(report) : NULL;
        if (rj) cJSON_AddItemToObject(out, "report", rj);
        else if (report) cJSON_AddStringToObject(out, "report", report);
        free(report);
        char* res = cJSON_PrintUnformatted(out);
        cJSON_Delete(out);
        return res;
    }
    if (!strcmp(name, "compliance.pdf") || !strcmp(name, "compliance.ofd")) {
        int is_pdf = !strcmp(name, "compliance.pdf");
        const char* title = DGS(args, "title");
        const char* body = DGS(args, "text");
        if (!title[0]) title = "犀照导出文书";
        if (!body[0]) body = DGS(args, "body");
        /* 输出目录：data\exports，文件名由前端传入或自动生成 */
        wchar_t expDir[MAX_PATH];
        _snwprintf(expDir, MAX_PATH, L"%s\\exports", g_dataDir);
        CreateDirectoryW(expDir, NULL);
        if (PgPathHasReparseW(expDir)) return cJSON_PrintUnformatted(DRespFail("导出目录 data\\exports 包含重解析点，已拒绝写入"));
        char at[32]; NowStr(at, sizeof(at));
        char stamp[40]; _snprintf(stamp, sizeof(stamp), "%s", at);
        for (char* p = stamp; *p; p++) if (*p == ' ' || *p == ':') *p = '-';
        const char* outName = DGS(args, "out_path");
        char fullPathUtf8[MAX_PATH * 3];
        if (outName[0]) {
            wchar_t resolvedW[MAX_PATH * 2];
            const wchar_t* roots[1] = { expDir };
            int p_ok = DIsAbsPath(outName)
                ? DAbsWithinW(outName, roots, 1, resolvedW, MAX_PATH * 2)
                : DJoinRelW(expDir, outName, resolvedW, MAX_PATH * 2);
            if (!p_ok) return cJSON_PrintUnformatted(DRespFail("输出路径必须位于 data\\exports 内且不得包含 .."));
            char* u = W2U8_Alloc(resolvedW);
            _snprintf(fullPathUtf8, sizeof(fullPathUtf8), "%s", u ? u : "");
            free(u);
        } else {
            wchar_t fullPath[MAX_PATH];
            wchar_t wstamp[64];
            MultiByteToWideChar(CP_UTF8, 0, stamp, -1, wstamp, 64);
            _snwprintf(fullPath, MAX_PATH, L"%s\\report_%s.%s", expDir, wstamp, is_pdf ? L"pdf" : L"ofd");
            char* u = W2U8_Alloc(fullPath);
            _snprintf(fullPathUtf8, sizeof(fullPathUtf8), "%s", u ? u : "");
            free(u);
        }
        {
            wchar_t* fullW = (wchar_t*)U82W_Alloc(fullPathUtf8);
            int ok = fullW && !PgPathHasReparseW(expDir) && PgSafeWithinW(expDir, fullW, 0, NULL, 0);
            free(fullW);
            if (!ok) return cJSON_PrintUnformatted(DRespFail("输出路径必须位于 data\\exports 内且不得经过重解析点"));
        }
        char* err = NULL;
        int rc = is_pdf ? PdfAExport(fullPathUtf8, title, body, &err)
                        : OfdExport(fullPathUtf8, title, body, NULL, 0, &err);
        cJSON* out = cJSON_CreateObject();
        cJSON_AddBoolToObject(out, "ok", rc == 0 ? 1 : 0);
        if (rc == 0) {
            cJSON_AddStringToObject(out, "path", fullPathUtf8);
            cJSON_AddStringToObject(out, "message", is_pdf ? "PDF/A 已导出" : "OFD 已导出");
            Audit(user, is_pdf ? "EXPORT_PDFA" : "EXPORT_OFD", "report", fullPathUtf8, title);
        } else {
            cJSON_AddStringToObject(out, "message", err ? err : "导出失败");
        }
        if (err) free(err);
        char* res = cJSON_PrintUnformatted(out);
        cJSON_Delete(out);
        return res;
    }
    if (!strcmp(name, "compliance.bundle")) {
        const char* cid = DGS(args, "case_id");
        char safeCid[96]; int scj = 0;
        if (!cid[0]) return cJSON_PrintUnformatted(DRespFail("缺少 case_id"));
        for (int i = 0; cid[i] && scj < (int)sizeof(safeCid) - 8; i++) {
            unsigned char c = (unsigned char)cid[i];
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')
                safeCid[scj++] = (char)c;
            else
                safeCid[scj++] = '_';
        }
        if (scj == 0) { memcpy(safeCid, "case", 5); scj = 4; }
        safeCid[scj] = 0;
        char rnd[16] = {0}; RandomHex(4, rnd, sizeof(rnd));
        wchar_t expDir[MAX_PATH], srcDir[MAX_PATH], outDir[MAX_PATH];
        _snwprintf(expDir, MAX_PATH, L"%s\\exports", g_dataDir);
        expDir[MAX_PATH - 1] = 0;
        CreateDirectoryW(expDir, NULL);
        if (PgPathHasReparseW(expDir)) return cJSON_PrintUnformatted(DRespFail("导出目录 data\\exports 包含重解析点，已拒绝写入"));
        wchar_t* wcid = (wchar_t*)U82W_Alloc(safeCid);
        if (!wcid) return cJSON_PrintUnformatted(DRespFail("内存不足"));
        _snwprintf(srcDir, MAX_PATH, L"%s\\bundle_src_%ls_%hs", expDir, wcid, rnd);
        srcDir[MAX_PATH - 1] = 0;
        CreateDirectoryW(srcDir, NULL);
        _snwprintf(outDir, MAX_PATH, L"%s\\bundle_%ls", expDir, wcid);
        outDir[MAX_PATH - 1] = 0;
        free(wcid);
        {
            const char* outDirIn = DGS(args, "out_dir");
            if (outDirIn[0]) {
                wchar_t resolvedW[MAX_PATH * 2];
                const wchar_t* roots[1] = { expDir };
                int p_ok = DIsAbsPath(outDirIn)
                    ? DAbsWithinW(outDirIn, roots, 1, resolvedW, MAX_PATH * 2)
                    : DJoinRelW(expDir, outDirIn, resolvedW, MAX_PATH * 2);
                if (!p_ok) {
                    RemoveDirectoryW(srcDir);
                    return cJSON_PrintUnformatted(DRespFail("输出目录必须位于 data\\exports 内且不得包含 .."));
                }
                wcsncpy(outDir, resolvedW, MAX_PATH - 1);
                outDir[MAX_PATH - 1] = 0;
            }
        }
        /* 复制该案件的入库文件到临时源目录（保留文件名） */
        sqlite3_stmt* st = NULL;
        int prepOk = 0;
        char* copySrcs[256] = {0};
        int nCopy = 0;
        DbLock();
        if (S.prepare_v2(g_db, "SELECT COALESCE(path,''),COALESCE(title,'') FROM ingested_files WHERE case_id=?", -1, &st, NULL) == SQLITE_OK) {
            prepOk = 1;
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && nCopy < 256) {
                const char* src = (const char*)S.column_text(st, 0);
                if (src && src[0]) copySrcs[nCopy++] = _strdup(src);
            }
            S.finalize(st);
        }
        DbUnlock();
        if (prepOk) {
            int copied = 0;
            for (int ci = 0; ci < nCopy; ci++) {
                const char* src = copySrcs[ci];
                if (!src) continue;
                wchar_t* wsrc = (wchar_t*)U82W_Alloc(src);
                if (wsrc) {
                    if (GetFileAttributesW(wsrc) != INVALID_FILE_ATTRIBUTES) {
                        const wchar_t* baseName = wcsrchr(wsrc, L'\\');
                        baseName = baseName ? baseName + 1 : wsrc;
                        char nbA[32]; _snprintf(nbA, sizeof(nbA), "%04d_", copied);
                        wchar_t dst[MAX_PATH];
                        int dn = _snwprintf(dst, MAX_PATH, L"%s\\%hs%ls", srcDir, nbA, baseName);
                        if (dn > 0 && dn < MAX_PATH && CopyFileW(wsrc, dst, TRUE)) copied++;
                    }
                    free(wsrc);
                }
                free(copySrcs[ci]);
            }
            /* 打包并清理临时源目录（仅本次复制进去的文件） */
            char* srcU8 = W2U8_Alloc(srcDir);
            char* outU8 = W2U8_Alloc(outDir);
            char* manifest = NULL;
            int rc = CaseBundleGenerate(srcU8 ? srcU8 : "", outU8 ? outU8 : "", &manifest);
            {
                wchar_t pat[MAX_PATH];
                _snwprintf(pat, MAX_PATH, L"%s\\*", srcDir);
                pat[MAX_PATH - 1] = 0;
                WIN32_FIND_DATAW fd;
                HANDLE hf = FindFirstFileW(pat, &fd);
                if (hf != INVALID_HANDLE_VALUE) {
                    do {
                        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                            wchar_t fp[MAX_PATH];
                            _snwprintf(fp, MAX_PATH, L"%s\\%ls", srcDir, fd.cFileName);
                            fp[MAX_PATH - 1] = 0;
                            DeleteFileW(fp);
                        }
                    } while (FindNextFileW(hf, &fd));
                    FindClose(hf);
                }
                RemoveDirectoryW(srcDir);
            }
            Audit(user, "COMPLIANCE_BUNDLE", "case", cid, outU8 ? outU8 : "");
            cJSON* out = cJSON_CreateObject();
            cJSON_AddBoolToObject(out, "ok", rc == 0 ? 1 : 0);
            cJSON_AddNumberToObject(out, "copied", copied);
            if (outU8) cJSON_AddStringToObject(out, "out_dir", outU8);
            if (rc == 0) cJSON_AddStringToObject(out, "message", "卷宗已打包（含编号、SHA-256/SM3 清单与 cover.ofd）");
            else cJSON_AddStringToObject(out, "message", "卷宗打包失败");
            if (manifest) { cJSON* mj = cJSON_Parse(manifest); if (mj) cJSON_AddItemToObject(out, "manifest", mj); }
            free(manifest); free(srcU8); free(outU8);
            char* res = cJSON_PrintUnformatted(out);
            cJSON_Delete(out);
            return res;
        }
        RemoveDirectoryW(srcDir);
        return cJSON_PrintUnformatted(DRespFail("卷宗打包失败"));
    }
    if (!strcmp(name, "kg.graph")) {
        const char* cidIn = DGS(args, "case_id");
        char* cid;
        char* js;
        if (!cidIn[0]) return cJSON_PrintUnformatted(DRespFail("缺少 case_id"));
        cid = DbScalar("SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", (const char*[]){ cidIn, cidIn }, 2);
        if (!cid || !cid[0]) { free(cid); return cJSON_PrintUnformatted(DRespFail("案件不存在")); }
        js = KgGraphJson(cid);
        free(cid);
        return js ? js : cJSON_PrintUnformatted(DRespFail("图谱查询失败"));
    }
    if (!strcmp(name, "kg.search")) {
        const char* cidIn = DGS(args, "case_id");
        const char* q = DGS(args, "q");
        char* cid;
        char* js;
        if (!cidIn[0]) return cJSON_PrintUnformatted(DRespFail("缺少 case_id"));
        if (!q[0]) return cJSON_PrintUnformatted(DRespFail("缺少搜索关键词 q"));
        cid = DbScalar("SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", (const char*[]){ cidIn, cidIn }, 2);
        if (!cid || !cid[0]) { free(cid); return cJSON_PrintUnformatted(DRespFail("案件不存在")); }
        js = KgSearchJson(cid, q);
        free(cid);
        return js ? js : cJSON_PrintUnformatted(DRespFail("搜索失败"));
    }
    if (!strcmp(name, "kg.rebuild")) {
        const char* cidIn = DGS(args, "case_id");
        char* cid;
        char* js = NULL;
        if (!cidIn[0]) return cJSON_PrintUnformatted(DRespFail("缺少 case_id"));
        cid = DbScalar("SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", (const char*[]){ cidIn, cidIn }, 2);
        if (!cid || !cid[0]) { free(cid); return cJSON_PrintUnformatted(DRespFail("案件不存在")); }
        KgRebuildCase(cid, &js);
        free(cid);
        return js ? js : cJSON_PrintUnformatted(DRespFail("图谱重建失败"));
    }
    if (!strcmp(name, "kg.conflicts")) {
        const char* cidIn = DGS(args, "case_id");
        char* js = KgConflictsJson(cidIn);
        return js ? js : cJSON_PrintUnformatted(DRespFail("读取冲突失败"));
    }
    if (!strcmp(name, "kg.revalidate")) {
        const char* cidIn = DGS(args, "case_id");
        char* cid = NULL;
        char* js;
        if (cidIn[0]) {
            cid = DbScalar("SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", (const char*[]){ cidIn, cidIn }, 2);
            if (!cid || !cid[0]) { free(cid); return cJSON_PrintUnformatted(DRespFail("案件不存在")); }
        }
        js = KgRevalidateCase(cid ? cid : "");
        free(cid);
        return js ? js : cJSON_PrintUnformatted(DRespFail("重新校验失败"));
    }
    if (!strcmp(name, "kg.resolve")) {
        const char* id = DGS(args, "id");
        const char* choose = DGS(args, "choose");
        char* js;
        if (!id[0]) return cJSON_PrintUnformatted(DRespFail("缺少冲突 id"));
        js = KgConflictResolveJson(id, choose[0] ? choose : "old");
        return js ? js : cJSON_PrintUnformatted(DRespFail("冲突处理失败"));
    }
    if (!strcmp(name, "kg.fact")) {
        const char* cidIn = DGS(args, "case_id");
        const char* subject = DGS(args, "subject");
        const char* pred = DGS(args, "predicate");
        const char* obj = DGS(args, "object");
        const char* source = DGS(args, "source");
        double conf = 0.8;
        int ttl = 0;
        char* cid;
        char* js = NULL;
        cJSON* v;
        if (!cidIn[0] || !subject[0] || !pred[0] || !obj[0]) return cJSON_PrintUnformatted(DRespFail("缺少 case_id/subject/predicate/object"));
        v = cJSON_GetObjectItemCaseSensitive(args, "confidence");
        if (v && cJSON_IsNumber(v)) conf = v->valuedouble;
        v = cJSON_GetObjectItemCaseSensitive(args, "ttl_days");
        if (v && cJSON_IsNumber(v)) ttl = v->valueint;
        cid = DbScalar("SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", (const char*[]){ cidIn, cidIn }, 2);
        if (!cid || !cid[0]) { free(cid); return cJSON_PrintUnformatted(DRespFail("案件不存在")); }
        KgFactUpsert(cid, subject, pred, obj, conf, source[0] ? source : "action", ttl, &js);
        free(cid);
        return js ? js : cJSON_PrintUnformatted(DRespFail("事实写入失败"));
    }
    if (!strcmp(name, "kg.facts")) {
        const char* cidIn = DGS(args, "case_id");
        const char* status = DGS(args, "status");
        char* js = KgFactsJson(cidIn, status);
        return js ? js : cJSON_PrintUnformatted(DRespFail("读取事实失败"));
    }
    if (!strcmp(name, "agent.tasks")) {
        const char* cidIn = DGS(args, "case_id");
        int limit = 20;
        cJSON* lj = cJSON_GetObjectItemCaseSensitive(args, "limit");
        char* js;
        if (lj) {
            if (cJSON_IsNumber(lj)) limit = lj->valueint;
            else if (cJSON_IsString(lj) && lj->valuestring) limit = atoi(lj->valuestring);
        }
        js = AgentTasksJson(cidIn, limit);
        return js ? js : cJSON_PrintUnformatted(DRespFail("读取任务失败"));
    }
    if (!strcmp(name, "agent.suggestions")) {
        const char* cidIn = DGS(args, "case_id");
        int limit = 30;
        cJSON* lj = cJSON_GetObjectItemCaseSensitive(args, "limit");
        char* js;
        if (lj) {
            if (cJSON_IsNumber(lj)) limit = lj->valueint;
            else if (cJSON_IsString(lj) && lj->valuestring) limit = atoi(lj->valuestring);
        }
        js = AgentSuggestionsJson(cidIn, limit);
        return js ? js : cJSON_PrintUnformatted(DRespFail("读取建议失败"));
    }
    if (!strcmp(name, "agent.blackboard")) {
        const char* cidIn = DGS(args, "case_id");
        char* js;
        if (!cidIn[0]) return cJSON_PrintUnformatted(DRespFail("缺少 case_id"));
        js = AgentBlackboardJson(cidIn);
        return js ? js : cJSON_PrintUnformatted(DRespFail("读取黑板失败"));
    }
    if (!strcmp(name, "agent.runs")) {
        const char* cidIn = DGS(args, "case_id");
        int limit = 20;
        cJSON* lj = cJSON_GetObjectItemCaseSensitive(args, "limit");
        char* js;
        if (lj) {
            if (cJSON_IsNumber(lj)) limit = lj->valueint;
            else if (cJSON_IsString(lj) && lj->valuestring) limit = atoi(lj->valuestring);
        }
        js = AgentRunsJson(cidIn, limit);
        return js ? js : cJSON_PrintUnformatted(DRespFail("读取 runs 失败"));
    }
    if (!strcmp(name, "agent.run.cancel")) {
        const char* rid = DGS(args, "run_id");
        char* js;
        if (!rid[0]) rid = DGS(args, "id");
        if (!rid[0]) return cJSON_PrintUnformatted(DRespFail("缺少 run_id"));
        js = AgentRunCancelJson(rid);
        return js ? js : cJSON_PrintUnformatted(DRespFail("取消 run 失败"));
    }
    if (!strcmp(name, "agent.tick")) {
        char cid[160] = "", ctype[256] = "", keyc[256] = "";
        DbLock();
        sqlite3_stmt* tst = NULL;
        if (S.prepare_v2(g_db,
                "SELECT c.id, COALESCE(c.type,'') FROM cases c "
                "ORDER BY MAX(COALESCE((SELECT MAX(at) FROM case_events ce WHERE ce.case_id=c.id),''), "
                "COALESCE(c.created_at,'')) DESC LIMIT 1", -1, &tst, NULL) == SQLITE_OK) {
            if (S.step(tst) == SQLITE_ROW) {
                const char* v0 = (const char*)S.column_text(tst, 0);
                const char* v1 = (const char*)S.column_text(tst, 1);
                _snprintf(cid, sizeof(cid), "%s", v0 ? v0 : "");
                _snprintf(ctype, sizeof(ctype), "%s", v1 ? v1 : "");
            }
            S.finalize(tst);
        }
        if (cid[0]) {
            const char* cps[1] = { cid };
            int evseq = DbInt("SELECT COALESCE(MAX(seq),0) FROM case_events WHERE case_id=?", cps, 1);
            int evc = DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=?", cps, 1);
            int annc = DbInt("SELECT COUNT(*) FROM scene_annotations WHERE case_id=?", cps, 1);
            int ingc = DbInt("SELECT COUNT(*) FROM ingested_files WHERE case_id=?", cps, 1);
            int meetc = DbInt("SELECT COUNT(*) FROM meetings WHERE case_id=?", cps, 1);
            _snprintf(keyc, sizeof(keyc), "tick|%d|%d|%d|%d|%d", evseq, evc, annc, ingc, meetc);
            keyc[sizeof(keyc) - 1] = 0;
        }
        DbUnlock();
        if (!cid[0]) return cJSON_PrintUnformatted(DRespFail("暂无案件可编排"));
        const char* defs[18] = { "intake","filing","intelligence","portrait","scene","reconstruction",
            "video","cyber","interrogation","evidence","finance","property","deadline","document",
            "dossier","supervision","command","training" };
        int rok = 0;
        char* rj = RunOrchestrationDag(cid, defs, 18, "手动巡检 agent.tick", 120000, "tick", keyc, &rok);
        if (!rj) return cJSON_PrintUnformatted(DRespFail("编排触发失败"));
        return rj;
    }
    if (!strcmp(name, "case.review.start")) {
        const char* cid = DGS(args, "case_id");
        char* res = NULL;
        if (!cid[0]) cid = DGS(args, "id");
        if (!cid[0]) return cJSON_PrintUnformatted(DRespFail("缺少 case_id"));
        OcrReviewRun(cid, &res);
        if (!res) return cJSON_PrintUnformatted(DRespFail("卷宗解析审查失败"));
        return res;
    }
    if (!strcmp(name, "case.review.status")) {
        const char* job = DGS(args, "job_id");
        char* res;
        if (!job[0]) job = DGS(args, "id");
        if (!job[0]) return cJSON_PrintUnformatted(DRespFail("缺少 job_id"));
        res = OcrReviewStatus(job);
        return res ? res : cJSON_PrintUnformatted(DRespFail("查询任务状态失败"));
    }
    if (!strcmp(name, "case.review.result")) {
        const char* job = DGS(args, "job_id");
        char* res;
        if (!job[0]) job = DGS(args, "id");
        if (!job[0]) return cJSON_PrintUnformatted(DRespFail("缺少 job_id"));
        res = OcrReviewResult(job);
        return res ? res : cJSON_PrintUnformatted(DRespFail("读取任务结果失败"));
    }
    if (!strcmp(name, "case.review.cancel")) {
        const char* job = DGS(args, "job_id");
        char* res;
        if (!job[0]) job = DGS(args, "id");
        if (!job[0]) return cJSON_PrintUnformatted(DRespFail("缺少 job_id"));
        res = OcrReviewCancel(job);
        return res ? res : cJSON_PrintUnformatted(DRespFail("取消任务失败"));
    }
    if (!strcmp(name, "case.review")) {
        const char* cid = DGS(args, "case_id");
        if (!cid[0]) cid = DGS(args, "id");
        if (!cid[0]) return cJSON_PrintUnformatted(DRespFail("缺少 case_id"));
        char* inp = DCaseReviewInput(cid);
        if (!inp) return cJSON_PrintUnformatted(DRespFail("组装卷宗数据失败"));
        char* res = NULL; char* err = NULL;
        int rc = CaseReviewRun(inp, &res, &err);
        free(inp);
        if (rc != 0 || !res) {
            char* e = err ? err : "卷宗审查失败";
            cJSON* f = cJSON_CreateObject();
            cJSON_AddBoolToObject(f, "ok", 0);
            cJSON_AddStringToObject(f, "message", e);
            free(err);
            char* out = cJSON_PrintUnformatted(f);
            cJSON_Delete(f);
            return out;
        }
        free(err);
        Audit(user, "CASE_REVIEW", "case", cid, "六维卷宗审查");
        return res;
    }
    if (!strcmp(name, "trace.manifest") || !strcmp(name, "trace.markdown") ||
        !strcmp(name, "trace.export.pdf") || !strcmp(name, "trace.export.ofd")) {
        const char* cid = DGS(args, "case_id");
        if (!cid[0]) cid = DGS(args, "id");
        if (!cid[0]) return cJSON_PrintUnformatted(DRespFail("缺少 case_id"));
        char* inp = DTraceInput(cid);
        if (!inp) return cJSON_PrintUnformatted(DRespFail("组装推理链数据失败"));
        if (!strcmp(name, "trace.manifest")) {
            char* res = TraceBuildManifest(inp);
            free(inp);
            return res ? res : cJSON_PrintUnformatted(DRespFail("生成推理链清单失败"));
        }
        if (!strcmp(name, "trace.markdown")) {
            char* err = NULL;
            char* md = TraceBuildMarkdown(inp, NULL, &err);
            free(inp);
            cJSON* o = cJSON_CreateObject();
            cJSON_AddBoolToObject(o, "ok", md ? 1 : 0);
            if (md) cJSON_AddStringToObject(o, "markdown", md);
            else cJSON_AddStringToObject(o, "message", err ? err : "生成失败");
            free(md); if (err) free(err);
            char* out = cJSON_PrintUnformatted(o);
            cJSON_Delete(o);
            return out;
        }
        int is_pdf = !strcmp(name, "trace.export.pdf");
        wchar_t expDir[MAX_PATH], fullPath[MAX_PATH];
        _snwprintf(expDir, MAX_PATH, L"%s\\exports", g_dataDir);
        CreateDirectoryW(expDir, NULL);
        if (PgPathHasReparseW(expDir)) { free(inp); return cJSON_PrintUnformatted(DRespFail("导出目录 data\\exports 包含重解析点，已拒绝写入")); }
        char cidSafe[64]; _snprintf(cidSafe, sizeof(cidSafe), "%s", cid);
        for (char* p = cidSafe; *p; p++) if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_' || *p == '-')) *p = '_';
        char at[32]; NowStr(at, sizeof(at));
        wchar_t wcid[80]; wchar_t wat[64];
        MultiByteToWideChar(CP_UTF8, 0, cidSafe, -1, wcid, 80);
        MultiByteToWideChar(CP_UTF8, 0, at, -1, wat, 64);
        for (int i = 0; wat[i]; i++) if (wat[i] == L' ' || wat[i] == L':') wat[i] = L'-';
        _snwprintf(fullPath, MAX_PATH, L"%s\\trace_%s_%s.%s", expDir, wcid, wat, is_pdf ? L"pdf" : L"ofd");
        if (!PgSafeWithinW(expDir, fullPath, 0, NULL, 0)) { free(inp); return cJSON_PrintUnformatted(DRespFail("输出路径必须位于 data\\exports 内且不得经过重解析点")); }
        char* fullU8 = W2U8_Alloc(fullPath);
        char* err = NULL;
        int rc = is_pdf ? TraceExportPdfA(inp, fullU8 ? fullU8 : "", &err) : TraceExportOfd(inp, fullU8 ? fullU8 : "", &err);
        free(inp);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", rc == 0 ? 1 : 0);
        if (rc == 0) {
            cJSON_AddStringToObject(o, "path", fullU8 ? fullU8 : "");
            cJSON_AddStringToObject(o, "message", is_pdf ? "推理链 PDF 已导出" : "推理链 OFD 已导出");
            Audit(user, "EXPORT_TRACE", "case", cid, fullU8 ? fullU8 : "");
        } else {
            cJSON_AddStringToObject(o, "message", err ? err : "导出失败");
        }
        if (err) free(err); free(fullU8);
        char* out = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
        return out;
    }
    if (!strcmp(name, "eval.run")) {
        const char* dirIn = DGS(args, "golden_dir");
        const char* outFile = DGS(args, "out_file");
        wchar_t dataW[MAX_PATH], exeW[MAX_PATH], exeGolden[MAX_PATH * 2], expDir[MAX_PATH], resolvedW[MAX_PATH * 2];
        DDataDirW(dataW, MAX_PATH);
        DExeDirW(exeW, MAX_PATH);
        _snwprintf(exeGolden, MAX_PATH * 2, L"%s\\eval\\golden", exeW);
        exeGolden[MAX_PATH * 2 - 1] = 0;
        DExportsDirW(expDir, MAX_PATH);
        char* goldenU8 = NULL;
        char* outU8 = NULL;
        if (dirIn[0]) {
            int okp = 0;
            if (DHasDotDot(dirIn)) return cJSON_PrintUnformatted(DRespFail("golden_dir 不得包含 .."));
            if (DIsAbsPath(dirIn)) {
                const wchar_t* roots[2] = { exeGolden, dataW };
                okp = DAbsWithinW(dirIn, roots, 2, resolvedW, MAX_PATH * 2);
            } else {
                char norm[512];
                _snprintf(norm, sizeof(norm), "%s", dirIn);
                norm[sizeof(norm) - 1] = 0;
                for (char* p = norm; *p; p++) if (*p == '\\') *p = '/';
                while (strncmp(norm, "./", 2) == 0) memmove(norm, norm + 2, strlen(norm + 2) + 1);
                size_t nn = strlen(norm);
                while (nn > 0 && norm[nn - 1] == '/') norm[--nn] = 0;
                if (_stricmp(norm, "eval/golden") == 0) okp = DFixFullW(exeGolden, resolvedW, MAX_PATH * 2);
                else okp = DJoinRelW(dataW, dirIn, resolvedW, MAX_PATH * 2);
            }
            if (!okp) return cJSON_PrintUnformatted(DRespFail("golden_dir 仅允许 exe 目录 eval\\golden 或 data 目录子路径，且不得包含 .."));
            goldenU8 = W2U8_Alloc(resolvedW);
        }
        if (outFile[0]) {
            int okp = 0;
            if (DIsAbsPath(outFile)) {
                const wchar_t* roots[1] = { expDir };
                okp = DAbsWithinW(outFile, roots, 1, resolvedW, MAX_PATH * 2);
            } else {
                okp = DJoinRelW(expDir, outFile, resolvedW, MAX_PATH * 2);
            }
            if (!okp) { free(goldenU8); return cJSON_PrintUnformatted(DRespFail("out_file 必须在 data\\exports 内且不得包含 ..")); }
            outU8 = W2U8_Alloc(resolvedW);
        }
        char* rep = EvalRunSuite(goldenU8 ? goldenU8 : NULL, outU8 ? outU8 : NULL, NULL, NULL);
        free(goldenU8);
        free(outU8);
        if (!rep) return cJSON_PrintUnformatted(DRespFail("评测运行失败（未找到黄金集或内部错误）"));
        Audit(user, "EVAL_RUN", "eval", "", "golden suite");
        return rep;
    }
    if (!strcmp(name, "forensics.parse")) {
        const char* cid = DGS(args, "case_id");
        const char* evid = DGS(args, "evidence_id");
        const char* fpath = DGS(args, "path");
        const char* pid = DGS(args, "plugin_id");
        char options[8192] = "";
        cJSON* opt = cJSON_GetObjectItemCaseSensitive(args, "options");
        if (opt && cJSON_IsObject(opt)) {
            char* os = cJSON_PrintUnformatted(opt);
            if (os) { _snprintf(options, sizeof(options), "%s", os); options[sizeof(options) - 1] = 0; free(os); }
        } else if (opt && cJSON_IsString(opt) && opt->valuestring) {
            _snprintf(options, sizeof(options), "%s", opt->valuestring);
            options[sizeof(options) - 1] = 0;
        }
        char* res = NULL;
        int ok = ForensicsParse(evid, fpath, cid, pid, options[0] ? options : NULL, &res);
        if (!res) return cJSON_PrintUnformatted(DRespFail("取证解析失败"));
        Audit(user, "FORENSICS_PARSE", "forensics", "", cid);
        return res;
    }
    if (!strcmp(name, "forensics.jobs")) {
        const char* cid = DGS(args, "case_id");
        int limit = 0;
        cJSON* lj = cJSON_GetObjectItemCaseSensitive(args, "limit");
        if (lj && cJSON_IsNumber(lj)) limit = lj->valueint;
        else if (lj && cJSON_IsString(lj) && lj->valuestring) limit = atoi(lj->valuestring);
        return ForensicsJobsJson(cid, limit);
    }
    if (!strcmp(name, "forensics.job")) {
        const char* jid = DGS(args, "id");
        if (!jid[0]) jid = DGS(args, "job_id");
        if (!jid[0]) return cJSON_PrintUnformatted(DRespFail("缺少任务 id"));
        return ForensicsJobJson(jid);
    }
    if (!strcmp(name, "forensics.entities")) {
        const char* cid = DGS(args, "case_id");
        const char* ftype = DGS(args, "type");
        int limit = 0, offset = 0;
        cJSON* lj = cJSON_GetObjectItemCaseSensitive(args, "limit");
        cJSON* oj = cJSON_GetObjectItemCaseSensitive(args, "offset");
        if (lj && cJSON_IsNumber(lj)) limit = lj->valueint;
        else if (lj && cJSON_IsString(lj) && lj->valuestring) limit = atoi(lj->valuestring);
        if (oj && cJSON_IsNumber(oj)) offset = oj->valueint;
        else if (oj && cJSON_IsString(oj) && oj->valuestring) offset = atoi(oj->valuestring);
        return ForensicsEntitiesJson(cid, ftype, limit, offset);
    }
    if (!strcmp(name, "forensics.plugins")) {
        return ForensicsPluginsJson();
    }
    if (!strcmp(name, "hypothesis.analyze")) {
        const char* cidIn = DGS(args, "case_id");
        if (!cidIn[0]) cidIn = DGS(args, "id");
        if (!cidIn[0]) return cJSON_PrintUnformatted(DRespFail("缺少 case_id"));
        char* cid = DbScalar("SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", (const char*[]){ cidIn, cidIn }, 2);
        if (!cid || !cid[0]) { free(cid); return cJSON_PrintUnformatted(DRespFail("案件不存在")); }
        cJSON* hypsIn = cJSON_GetObjectItemCaseSensitive(args, "hypotheses");
        char* input = DHypothesisInputJson(cid, (hypsIn && cJSON_IsArray(hypsIn)) ? hypsIn : NULL);
        if (!input) { free(cid); return cJSON_PrintUnformatted(DRespFail("组装假设分析输入失败")); }
        char* genErr = NULL;
        char* genOut = HypothesisGenerate(input, &genErr);
        if (!genOut) {
            char m[360];
            _snprintf(m, sizeof(m), "假设生成失败：%s", genErr ? genErr : "未知错误");
            m[sizeof(m) - 1] = 0;
            free(genErr);
            free(input);
            free(cid);
            return cJSON_PrintUnformatted(DRespFail(m));
        }
        /* 将生成的竞争假设注入评估/反证输入，保证三步链一致 */
        char* evalInput = input;
        {
            cJSON* inObj = cJSON_Parse(input);
            cJSON* genObj = cJSON_Parse(genOut);
            cJSON* genHyps = genObj ? cJSON_GetObjectItemCaseSensitive(genObj, "hypotheses") : NULL;
            char* aug = NULL;
            if (inObj && genHyps && cJSON_IsArray(genHyps)) {
                cJSON_DeleteItemFromObjectCaseSensitive(inObj, "hypotheses");
                cJSON_AddItemToObject(inObj, "hypotheses", cJSON_Duplicate(genHyps, 1));
                aug = cJSON_PrintUnformatted(inObj);
            }
            if (genObj) cJSON_Delete(genObj);
            if (inObj) cJSON_Delete(inObj);
            if (aug) { free(input); evalInput = aug; }
        }
        char* evalErr = NULL;
        char* chalErr = NULL;
        char* evalOut = HypothesisEvaluate(evalInput, &evalErr);
        char* chalOut = HypothesisChallengeList(evalInput, &chalErr);
        free(evalInput);
        free(genOut);
        free(genErr);
        cJSON* out = cJSON_CreateObject();
        cJSON_AddBoolToObject(out, "ok", 1);
        cJSON_AddStringToObject(out, "case_id", cid);
        cJSON* ej = evalOut ? cJSON_Parse(evalOut) : NULL;
        if (ej) {
            cJSON* h = cJSON_GetObjectItemCaseSensitive(ej, "hypotheses");
            cJSON_AddItemToObject(out, "hypotheses", h ? cJSON_Duplicate(h, 1) : cJSON_CreateArray());
            cJSON* p = cJSON_GetObjectItemCaseSensitive(ej, "primary_hypothesis_id");
            if (p) cJSON_AddItemToObject(out, "primary_hypothesis_id", cJSON_Duplicate(p, 1));
            else cJSON_AddStringToObject(out, "primary_hypothesis_id", "");
            cJSON* rk = cJSON_GetObjectItemCaseSensitive(ej, "ranking");
            cJSON_AddItemToObject(out, "ranking", rk ? cJSON_Duplicate(rk, 1) : cJSON_CreateArray());
            cJSON* dis = cJSON_GetObjectItemCaseSensitive(ej, "disclaimers");
            cJSON_AddItemToObject(out, "disclaimers", dis ? cJSON_Duplicate(dis, 1) : cJSON_CreateArray());
            cJSON_Delete(ej);
        } else {
            cJSON_AddBoolToObject(out, "ok", 0);
            cJSON_AddStringToObject(out, "message", evalErr ? evalErr : "假设评估失败");
            cJSON_AddItemToObject(out, "hypotheses", cJSON_CreateArray());
            cJSON_AddStringToObject(out, "primary_hypothesis_id", "");
            cJSON_AddItemToObject(out, "ranking", cJSON_CreateArray());
            cJSON_AddItemToObject(out, "disclaimers", cJSON_CreateArray());
        }
        cJSON* cj = chalOut ? cJSON_Parse(chalOut) : NULL;
        if (cj) {
            cJSON* ch = cJSON_GetObjectItemCaseSensitive(cj, "hypotheses");
            cJSON_AddItemToObject(out, "challenges", ch ? cJSON_Duplicate(ch, 1) : cJSON_CreateArray());
            cJSON_Delete(cj);
        } else {
            cJSON_AddItemToObject(out, "challenges", cJSON_CreateArray());
        }
        free(evalOut);
        free(evalErr);
        free(chalOut);
        free(chalErr);
        char* res = cJSON_PrintUnformatted(out);
        cJSON_Delete(out);
        if (res) Audit(user, "HYPOTHESIS_ANALYZED", "case", cid, "hypothesis.analyze");
        free(cid);
        return res ? res : cJSON_PrintUnformatted(DRespFail("序列化失败"));
    }
    if (!strcmp(name, "cite.verify")) {
        const char* cidIn = DGS(args, "case_id");
        if (!cidIn[0]) cidIn = DGS(args, "id");
        if (!cidIn[0]) return cJSON_PrintUnformatted(DRespFail("缺少 case_id"));
        char* cid = DbScalar("SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", (const char*[]){ cidIn, cidIn }, 2);
        if (!cid || !cid[0]) { free(cid); return cJSON_PrintUnformatted(DRespFail("案件不存在")); }
        char* idx = DCiteIndexJson(cid);
        if (!idx) { free(cid); return cJSON_PrintUnformatted(DRespFail("组装引用索引失败")); }
        const char* text = DGS(args, "text");
        cJSON* claimsIn = cJSON_GetObjectItemCaseSensitive(args, "claims");
        char* result = NULL;
        int suggestions_n = 0;
        int is_claims_mode = (claimsIn && cJSON_IsArray(claimsIn)) ? 1 : 0;
        if (text[0]) {
            result = CiteSanitizeReply(idx, text, 1);
        } else if (is_claims_mode) {
            cJSON* root = cJSON_Parse(idx);
            if (root) {
                cJSON_AddItemToObject(root, "claims", cJSON_Duplicate(claimsIn, 1));
                char* fin = cJSON_PrintUnformatted(root);
                cJSON_Delete(root);
                if (fin) { result = CiteVerifyClaims(fin); free(fin); }
            }
        } else {
            cJSON* root = cJSON_Parse(idx);
            cJSON* claims = cJSON_CreateArray();
            DbLock();
            if (g_db) {
                sqlite3_stmt* st = NULL;
                if (S.prepare_v2(g_db, "SELECT s.id,COALESCE(s.type,''),COALESCE(s.content,'') FROM agent_suggestions s "
                                       "JOIN agent_tasks t ON t.id=s.task_id WHERE t.case_id=? ORDER BY s.rowid DESC LIMIT 30",
                                 -1, &st, NULL) == SQLITE_OK) {
                    S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                    while (S.step(st) == SQLITE_ROW) {
                        cJSON* co = cJSON_CreateObject();
                        if (!co) continue;
                        cJSON_AddStringToObject(co, "id", DColTxt(st, 0));
                        cJSON_AddStringToObject(co, "text", DColTxt(st, 2));
                        cJSON_AddStringToObject(co, "kind", "general");
                        cJSON_AddItemToArray(claims, co);
                        suggestions_n++;
                    }
                    S.finalize(st);
                }
            }
            DbUnlock();
            if (root) {
                cJSON_AddItemToObject(root, "claims", claims);
                char* fin = cJSON_PrintUnformatted(root);
                cJSON_Delete(root);
                if (fin) { result = CiteVerifyClaims(fin); free(fin); }
            } else {
                cJSON_Delete(claims);
            }
        }
        free(idx);
        if (!result) { free(cid); return cJSON_PrintUnformatted(DRespFail("引用校验失败")); }
        cJSON* rj = cJSON_Parse(result);
        free(result);
        if (!rj) { free(cid); return cJSON_PrintUnformatted(DRespFail("引用校验结果解析失败")); }
        cJSON_AddStringToObject(rj, "case_id", cid);
        cJSON_AddStringToObject(rj, "mode", text[0] ? "text" : (is_claims_mode ? "claims" : "suggestions"));
        if (!text[0] && !is_claims_mode) cJSON_AddNumberToObject(rj, "suggestions_checked", suggestions_n);
        Audit(user, "CITE_VERIFIED", "case", cid, text[0] ? "text" : (is_claims_mode ? "claims" : "suggestions"));
        char* out = cJSON_PrintUnformatted(rj);
        cJSON_Delete(rj);
        free(cid);
        return out ? out : cJSON_PrintUnformatted(DRespFail("序列化失败"));
    }
    /* ---- 多设备协同现场扫描（复用 scans.c 同一实现，本机动作） ---- */
    if (!strcmp(name, "scan.create")) {
        int st = 0;
        char* js = ScanCreateSessionJson(args, &st);
        if (!js) return cJSON_PrintUnformatted(DRespFail("会话创建失败"));
        return js;
    }
    if (!strcmp(name, "scan.sessions")) {
        int st = 0;
        const char* cid = DGS(args, "case_id");
        char* js = ScanSessionsListJson(cid[0] ? cid : NULL, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("会话列表查询失败"));
    }
    if (!strcmp(name, "scan.session")) {
        int st = 0;
        const char* id = DGS(args, "id");
        if (!id[0]) id = DGS(args, "session_id");
        char* js = ScanSessionStatusJson(id, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("会话查询失败"));
    }
    if (!strcmp(name, "scan.merge")) {
        int st = 0;
        char* js = ScanMergeSessionJson(args, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("融合失败"));
    }
    if (!strcmp(name, "scan.joinCode")) {
        int st = 0;
        const char* id = DGS(args, "id");
        if (!id[0]) id = DGS(args, "session_id");
        char* js = ScanJoinCodeJson(id, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("加入码查询失败"));
    }
    if (!strcmp(name, "scan.close")) {
        int st = 0;
        const char* id = DGS(args, "id");
        if (!id[0]) id = DGS(args, "session_id");
        char* js = ScanCloseSessionJson(id, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("会话关闭失败"));
    }
    /* ---- 移动现场采集入库（复用 captures.c 同一实现） ---- */
    if (!strcmp(name, "capture.save")) {
        int st = 0;
        char* js = CaptureSaveJson(args, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("采集保存失败"));
    }
    if (!strcmp(name, "capture.list")) {
        int st = 0;
        const char* cid = DGS(args, "case_id");
        if (!cid[0]) return cJSON_PrintUnformatted(DRespFail("缺少 case_id"));
        const char* kind = DGS(args, "kind");
        int limit = 50;
        {
            cJSON* li = cJSON_GetObjectItemCaseSensitive(args, "limit");
            if (li && cJSON_IsNumber(li)) limit = li->valueint;
            else {
                const char* ls = DGS(args, "limit");
                if (ls[0]) limit = atoi(ls);
            }
        }
        if (limit <= 0) limit = 50;
        if (limit > 200) limit = 200;
        char* js = CapturesListJson(cid, kind, limit, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("采集列表查询失败"));
    }
    if (!strcmp(name, "capture.image")) {
        const char* id = DGS(args, "id");
        if (!id[0]) return cJSON_PrintUnformatted(DRespFail("缺少 id"));
        char* js = CaptureImageActionJson(id);
        return js ? js : cJSON_PrintUnformatted(DRespFail("采集文件读取失败"));
    }
    if (!strcmp(name, "capture.summary")) {
        int st = 0;
        const char* cid = DGS(args, "case_id");
        if (!cid[0]) return cJSON_PrintUnformatted(DRespFail("缺少 case_id"));
        char* js = CapturesSummaryJson(cid, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("采集汇总失败"));
    }
    /* ---- 采集平台：会话 / 时间线 / 模板 / 复核 / 封签 / 卷宗与导出包 ---- */
    if (!strcmp(name, "capture.session.create")) {
        int st = 0;
        char* js = CaptureSessionCreateJson(args, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("创建采集会话失败"));
    }
    if (!strcmp(name, "capture.sessions")) {
        int st = 0;
        const char* cid = DGS(args, "case_id");
        char* js = CaptureSessionsListJson(cid, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("采集会话列表查询失败"));
    }
    if (!strcmp(name, "capture.session")) {
        int st = 0;
        const char* id = DGS(args, "id");
        if (!id[0]) id = DGS(args, "session_id");
        char* js = CaptureSessionGetJson(id, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("采集会话查询失败"));
    }
    if (!strcmp(name, "capture.session.close")) {
        int st = 0;
        const char* id = DGS(args, "id");
        if (!id[0]) id = DGS(args, "session_id");
        char* js = CaptureSessionCloseJson(id, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("采集会话关闭失败"));
    }
    if (!strcmp(name, "capture.timeline")) {
        int st = 0;
        const char* cid = DGS(args, "case_id");
        int limit = 100;
        cJSON* lj = cJSON_GetObjectItemCaseSensitive(args, "limit");
        if (lj && cJSON_IsNumber(lj)) limit = lj->valueint;
        else {
            const char* ls = DGS(args, "limit");
            if (ls[0]) limit = atoi(ls);
        }
        if (limit <= 0) limit = 100;
        if (limit > 500) limit = 500;
        char* js = CaptureTimelineJson(cid, limit, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("采集时间线查询失败"));
    }
    if (!strcmp(name, "capture.templates")) {
        int st = 0;
        const char* cid = DGS(args, "case_id");
        char* js = CaptureTemplatesJson(cid, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("检查表模板查询失败"));
    }
    if (!strcmp(name, "capture.template.save")) {
        int st = 0;
        char* js = CaptureTemplateSaveJson(args, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("检查表模板保存失败"));
    }
    if (!strcmp(name, "capture.review.list")) {
        int st = 0;
        const char* cid = DGS(args, "case_id");
        const char* status = DGS(args, "status");
        char* js = CaptureReviewListJson(cid, status, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("复核队列查询失败"));
    }
    if (!strcmp(name, "capture.review.confirm")) {
        int st = 0;
        char* js = CaptureReviewConfirmJson(args, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("复核确认失败"));
    }
    if (!strcmp(name, "capture.seal.verify")) {
        int st = 0;
        char* js = CaptureSealVerifyJson(args, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("封签核对失败"));
    }
    if (!strcmp(name, "capture.seal.checks")) {
        int st = 0;
        const char* cid = DGS(args, "case_id");
        char* js = CaptureSealChecksJson(cid, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("封签核对记录查询失败"));
    }
    if (!strcmp(name, "capture.dossier")) {
        int st = 0;
        char* js = CaptureDossierJson(args, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("照片卷宗生成失败"));
    }
    if (!strcmp(name, "capture.package.export")) {
        int st = 0;
        char* js = CapturePackageExportJson(args, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("证据链导出包生成失败"));
    }
    if (!strcmp(name, "capture.package.verify")) {
        int st = 0;
        char* js = CapturePackageVerifyJson(args, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("证据链导出包校验失败"));
    }
    /* ---- 闻简态势与主动推送（与 8766 路由共用 presence.c 实现） ---- */
    if (!strcmp(name, "presence.list")) {
        char* js = PresenceDevicesJson();
        return js ? js : cJSON_PrintUnformatted(DRespFail("读取设备态势失败"));
    }
    if (!strcmp(name, "push.list")) {
        const char* dev = DGS(args, "device_id");
        const char* cid = DGS(args, "case_id");
        const char* stt = DGS(args, "status");
        const char* knd = DGS(args, "kind");
        int limit = 100, http = 200;
        cJSON* li = cJSON_GetObjectItemCaseSensitive(args, "limit");
        if (li && cJSON_IsNumber(li)) limit = li->valueint;
        else {
            const char* ls = DGS(args, "limit");
            if (ls[0]) limit = atoi(ls);
        }
        {
            char* js = PresencePushesJson(dev, cid, stt, knd, limit, &http);
            return js ? js : cJSON_PrintUnformatted(DRespFail("读取推送列表失败"));
        }
    }
    if (!strcmp(name, "push.send")) {
        int http = 200;
        char* js = PresencePushSendJson(args, &http);
        return js ? js : cJSON_PrintUnformatted(DRespFail("发送推送失败"));
    }
    if (!strcmp(name, "push.ack")) {
        int http = 200;
        char* js = PresenceAckJson(args, 0, &http);
        return js ? js : cJSON_PrintUnformatted(DRespFail("推送确认失败"));
    }
    /* ---- 第 18-21 轮：串并案/时空/资金分析、系统能力、行动账本 ---- */
    if (!strcmp(name, "linkage.analyze")) {
        int st = 200;
        char* js = SystemLinkageAnalyzeJson(args, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("串并案分析失败"));
    }
    if (!strcmp(name, "linkage.summary")) {
        int st = 200;
        char* js = SystemLinkageSummaryJson(args, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("串并案简报生成失败"));
    }
    if (!strcmp(name, "system.info")) {
        char* js = SystemInfoJson();
        return js ? js : cJSON_PrintUnformatted(DRespFail("系统信息获取失败"));
    }
    if (!strcmp(name, "system.health")) {
        char* js = SystemHealthJson();
        return js ? js : cJSON_PrintUnformatted(DRespFail("系统健康检查失败"));
    }
    if (!strcmp(name, "system.backup")) {
        int st = 200;
        char* js = SystemBackupJson(args, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("数据库备份失败"));
    }
    if (!strcmp(name, "system.restore")) {
        int st = 200;
        char* js = SystemRestoreJson(args, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("数据库恢复失败"));
    }
    if (!strcmp(name, "system.backups")) {
        char* js = SystemBackupsJson();
        return js ? js : cJSON_PrintUnformatted(DRespFail("备份列表查询失败"));
    }
    if (!strcmp(name, "system.audit.repair")) {
        int st = 200;
        char* js = SystemAuditRepairJson(args, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("审计链修复失败"));
    }
    if (!strcmp(name, "agent.checkpoints")) {
        const char* rid = DGS(args, "run_id");
        int limit = 100;
        cJSON* li;
        if (!rid[0]) rid = DGS(args, "proposal_id");
        li = cJSON_GetObjectItemCaseSensitive(args, "limit");
        if (li && cJSON_IsNumber(li)) limit = li->valueint;
        else {
            const char* ls = DGS(args, "limit");
            if (ls[0]) limit = atoi(ls);
        }
        if (limit <= 0) limit = 100;
        {
            char* js = SystemAgentCheckpointsJson(rid, limit);
            return js ? js : cJSON_PrintUnformatted(DRespFail("检查点查询失败"));
        }
    }
    if (!strcmp(name, "agent.rollback")) {
        int st = 200;
        char* js = SystemAgentRollbackJson(args, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("回滚失败"));
    }
    /* ---- Harness 扩展：任务清单 / 用量预算 / 运行恢复 / 安全加固 ---- */
    if (!strcmp(name, "agent.todos")) {
        const char* cid = DGS(args, "case_id");
        const char* rid = DGS(args, "run_id");
        const char* ag = DGS(args, "agent");
        const char* stt = DGS(args, "status");
        int limit = 100;
        cJSON* lj = cJSON_GetObjectItemCaseSensitive(args, "limit");
        if (lj) {
            if (cJSON_IsNumber(lj)) limit = lj->valueint;
            else if (cJSON_IsString(lj) && lj->valuestring) limit = atoi(lj->valuestring);
        }
        {
            char* js = HarnessTodosJson(cid, rid, ag, stt, limit);
            return js ? js : cJSON_PrintUnformatted(DRespFail("读取任务清单失败"));
        }
    }
    if (!strcmp(name, "agent.todos.save")) {
        int st = 200;
        char* js = HarnessTodoSaveJson(args, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("保存任务失败"));
    }
    if (!strcmp(name, "agent.todos.update")) {
        int st = 200;
        char* js = HarnessTodoUpdateJson(args, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("更新任务失败"));
    }
    if (!strcmp(name, "agent.todos.delete")) {
        int st = 200;
        char* js = HarnessTodoDeleteJson(args, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("删除任务失败"));
    }
    if (!strcmp(name, "agent.usage")) {
        const char* cid = DGS(args, "case_id");
        const char* from = DGS(args, "from");
        const char* to = DGS(args, "to");
        const char* rl = DGS(args, "role");
        int limit = 100;
        cJSON* lj = cJSON_GetObjectItemCaseSensitive(args, "limit");
        if (lj) {
            if (cJSON_IsNumber(lj)) limit = lj->valueint;
            else if (cJSON_IsString(lj) && lj->valuestring) limit = atoi(lj->valuestring);
        }
        {
            char* js = HarnessUsageJson(cid, from, to, rl, limit);
            return js ? js : cJSON_PrintUnformatted(DRespFail("读取用量失败"));
        }
    }
    if (!strcmp(name, "agent.budgets")) {
        char* js = HarnessBudgetsJson();
        return js ? js : cJSON_PrintUnformatted(DRespFail("读取预算失败"));
    }
    if (!strcmp(name, "agent.budgets.save")) {
        int st = 200;
        char* js = HarnessBudgetPostJson(args, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("保存预算失败"));
    }
    if (!strcmp(name, "agent.run.resume")) {
        const char* rid = DGS(args, "run_id");
        if (!rid[0]) rid = DGS(args, "id");
        if (!rid[0]) return cJSON_PrintUnformatted(DRespFail("缺少 run_id"));
        {
            char* js = AgentRunResumeJson(rid);
            return js ? js : cJSON_PrintUnformatted(DRespFail("恢复运行失败"));
        }
    }
    /* ---- 办案能力：案件长期记忆 / Reflexion 复核 / 护栏 / 闻简时间线 ---- */
    if (!strcmp(name, "agent.memory")) {
        int st = 200;
        int limit = 50;
        cJSON* lj = cJSON_GetObjectItemCaseSensitive(args, "limit");
        if (lj) {
            if (cJSON_IsNumber(lj)) limit = lj->valueint;
            else if (cJSON_IsString(lj) && lj->valuestring) limit = atoi(lj->valuestring);
        }
        {
            char* js = CareMemListJson(DGS(args, "case_id"), DGS(args, "q"), DGS(args, "kind"), limit, &st);
            return js ? js : cJSON_PrintUnformatted(DRespFail("读取案件记忆失败"));
        }
    }
    if (!strcmp(name, "agent.memory.save") || !strcmp(name, "agent.memory.update") ||
        !strcmp(name, "agent.memory.delete")) {
        int st = 200;
        cJSON* cp = cJSON_Duplicate(args, 1);
        char* js;
        if (!cp) return cJSON_PrintUnformatted(DRespFail("内存不足"));
        cJSON_DeleteItemFromObjectCaseSensitive(cp, "action");
        cJSON_AddStringToObject(cp, "action",
                                 !strcmp(name, "agent.memory.save") ? "save" :
                                 (!strcmp(name, "agent.memory.update") ? "update" : "delete"));
        js = CareMemPostJson(cp, &st);
        cJSON_Delete(cp);
        return js ? js : cJSON_PrintUnformatted(DRespFail("保存案件记忆失败"));
    }
    if (!strcmp(name, "agent.reflect")) {
        int st = 200;
        char* js = CareReflectPostJson(args, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("深度复核失败"));
    }
    if (!strcmp(name, "agent.reflections")) {
        int st = 200;
        int limit = 50;
        cJSON* lj = cJSON_GetObjectItemCaseSensitive(args, "limit");
        if (lj) {
            if (cJSON_IsNumber(lj)) limit = lj->valueint;
            else if (cJSON_IsString(lj) && lj->valuestring) limit = atoi(lj->valuestring);
        }
        {
            char* js = CareReflectListJson(DGS(args, "case_id"), limit, &st);
            return js ? js : cJSON_PrintUnformatted(DRespFail("读取复核记录失败"));
        }
    }
    if (!strcmp(name, "agent.guard.check")) {
        int st = 200;
        char* js = CareGuardCheckJson(args, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("护栏检测失败"));
    }
    if (!strcmp(name, "agent.guard.rules")) {
        char* js = CareGuardRulesJson();
        return js ? js : cJSON_PrintUnformatted(DRespFail("读取护栏规则失败"));
    }
    if (!strcmp(name, "agent.guard.rules.save")) {
        int st = 200;
        char* js = CareGuardRulesPostJson(args, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("更新护栏规则失败"));
    }
    if (!strcmp(name, "wenjian.timeline")) {
        int st = 200;
        int limit = 100;
        cJSON* lj = cJSON_GetObjectItemCaseSensitive(args, "limit");
        if (lj) {
            if (cJSON_IsNumber(lj)) limit = lj->valueint;
            else if (cJSON_IsString(lj) && lj->valuestring) limit = atoi(lj->valuestring);
        }
        {
            char* js = WenjianTimelineJson(DGS(args, "case_id"), limit, &st);
            return js ? js : cJSON_PrintUnformatted(DRespFail("读取闻简时间线失败"));
        }
    }
    if (!strcmp(name, "system.token.rotate")) {
        char* js = HarnessRotateSyncTokenJson();
        return js ? js : cJSON_PrintUnformatted(DRespFail("令牌轮换失败"));
    }
    if (!strcmp(name, "system.hmac")) {
        int st = 200;
        char* js = HarnessHmacManageJson(args, &st);
        return js ? js : cJSON_PrintUnformatted(DRespFail("HMAC 操作失败"));
    }
    /* 创新功能扩展动作：卷宗→3D自动还原 / 空间证据链 / AI补正闭环 */
    {
        char* ir = XzReenactAction(name, args, user);
        if (ir) return ir;
        ir = XzAnchorAction(name, args, user);
        if (ir) return ir;
        ir = XzCorrectAction(name, args, user);
        if (ir) return ir;
        ir = XzWorldAction(name, args, user);
        if (ir) return ir;
        ir = XzDeicticAction(name, args, user);
        if (ir) return ir;
        ir = XzPhoto3DAction(name, args, user);
        if (ir) return ir;
        ir = XzAgentflowAction(name, args, user);
        if (ir) return ir;
        ir = XzSurveilAction(name, args, user);
        if (ir) return ir;
        ir = XzSwarmAction(name, args, user);
        if (ir) return ir;
        ir = XzMemoryAction(name, args, user);
        if (ir) return ir;
        ir = XzHealthAction(name, args, user);
        if (ir) return ir;
        ir = XzLinkAction(name, args, user);
        if (ir) return ir;
        ir = XzSandboxAction(name, args, user);
        if (ir) return ir;
        ir = XzBrainAction(name, args, user);
        if (ir) return ir;
        ir = XzOmniAction(name, args, user);
        if (ir) return ir;
        ir = XzHostActionEx(name, args, user, g_role);
        if (ir) return ir;
    }
    return cJSON_PrintUnformatted(DRespFail("未知动作"));
}

/* 从真实数据库组装推理链导出输入 JSON（案件/任务/提案/建议/时间线事件） */
static char* DTraceInput(const char* cid) {
    cJSON* root = cJSON_CreateObject();
    if (!root) return NULL;
    DbLock();
    sqlite3_stmt* st = NULL;
    cJSON* cobj = cJSON_CreateObject();
    if (S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(case_no,''),COALESCE(title,'') FROM cases WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            const char* v0 = (const char*)S.column_text(st, 0); const char* v1 = (const char*)S.column_text(st, 1); const char* v2 = (const char*)S.column_text(st, 2);
            cJSON_AddStringToObject(cobj, "id", v0 ? v0 : ""); cJSON_AddStringToObject(cobj, "case_no", v1 ? v1 : ""); cJSON_AddStringToObject(cobj, "title", v2 ? v2 : "");
        }
        S.finalize(st);
    }
    cJSON_AddItemToObject(root, "case", cobj);
    char at[32]; NowStr(at, sizeof(at));
    cJSON_AddStringToObject(root, "generated_at", at);
    cJSON* arr = cJSON_CreateArray();
    if (S.prepare_v2(g_db, "SELECT id,COALESCE(agent_code,''),COALESCE(status,''),COALESCE(substr(input,1,500),''),COALESCE(output,''),COALESCE(created_at,'') FROM agent_tasks WHERE case_id=? ORDER BY created_at", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            const char* ks[6] = { "id","agent_code","status","input_summary","output","created_at" };
            for (int i = 0; i < 6; i++) { const char* v = (const char*)S.column_text(st, i); cJSON_AddStringToObject(o, ks[i], v ? v : ""); }
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    cJSON_AddItemToObject(root, "tasks", arr);
    arr = cJSON_CreateArray();
    if (S.prepare_v2(g_db, "SELECT id,COALESCE(tool,''),COALESCE(args,'{}'),COALESCE(status,''),COALESCE(created_at,''),COALESCE(decided_at,''),COALESCE(result,'') FROM agent_proposals WHERE case_id=? ORDER BY created_at", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            const char* ks[7] = { "id","tool","args","status","created_at","decided_at","result" };
            for (int i = 0; i < 7; i++) { const char* v = (const char*)S.column_text(st, i); cJSON_AddStringToObject(o, ks[i], v ? v : ""); }
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    cJSON_AddItemToObject(root, "proposals", arr);
    arr = cJSON_CreateArray();
    if (S.prepare_v2(g_db, "SELECT s.id,COALESCE(s.task_id,''),COALESCE(s.type,''),COALESCE(s.content,''),COALESCE(s.confidence,'') FROM agent_suggestions s JOIN agent_tasks t ON t.id=s.task_id WHERE t.case_id=?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            const char* ks[5] = { "id","task_id","type","content","confidence" };
            for (int i = 0; i < 5; i++) { const char* v = (const char*)S.column_text(st, i); cJSON_AddStringToObject(o, ks[i], v ? v : ""); }
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    cJSON_AddItemToObject(root, "suggestions", arr);
    arr = cJSON_CreateArray();
    if (S.prepare_v2(g_db, "SELECT seq,COALESCE(actor,''),COALESCE(kind,''),COALESCE(detail,''),COALESCE(at,'') FROM case_events WHERE case_id=? ORDER BY seq", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddNumberToObject(o, "seq", (double)S.column_int(st, 0));
            const char* ks[4] = { "actor","kind","detail","at" };
            for (int i = 0; i < 4; i++) { const char* v = (const char*)S.column_text(st, i + 1); cJSON_AddStringToObject(o, ks[i], v ? v : ""); }
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    cJSON_AddItemToObject(root, "events", arr);
    DbUnlock();
    char* out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

/* 从真实数据库组装卷宗六维审查输入 JSON（案件/证据/保管链/文书/期限/措施/人员/会议/待办/转写） */
static char* DCaseReviewInput(const char* cid) {
    cJSON* root = cJSON_CreateObject();
    if (!root) return NULL;
    DbLock();
    sqlite3_stmt* st = NULL;
    /* case */
    cJSON* cobj = cJSON_CreateObject();
    if (S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(case_no,''),COALESCE(type,''),COALESCE(title,''),COALESCE(status,''),COALESCE(summary,''),COALESCE(occurred_at,''),COALESCE(owner,'') FROM cases WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            const char* ks[8] = { "id","case_no","type","title","status","summary","occurred_at","owner" };
            for (int i = 0; i < 8; i++) { const char* v = (const char*)S.column_text(st, i); cJSON_AddStringToObject(cobj, ks[i], v ? v : ""); }
        }
        S.finalize(st);
    }
    cJSON_AddItemToObject(root, "case", cobj);
    /* evidences + custody */
    cJSON* arr = cJSON_CreateArray();
    if (S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(code,''),COALESCE(type,''),COALESCE(status,''),COALESCE(hash,''),COALESCE(description,''),COALESCE(collected_at,'') FROM evidence WHERE case_id=?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            const char* ks[7] = { "id","code","type","status","hash","description","collected_at" };
            for (int i = 0; i < 7; i++) { const char* v = (const char*)S.column_text(st, i); cJSON_AddStringToObject(o, ks[i], v ? v : ""); }
            const char* eid = (const char*)S.column_text(st, 0);
            cJSON* cust = cJSON_CreateArray();
            sqlite3_stmt* cs = NULL;
            if (eid && eid[0] && S.prepare_v2(g_db, "SELECT COALESCE(action,''),COALESCE(at,'') FROM evidence_custody WHERE evidence_id=? ORDER BY rowid", -1, &cs, NULL) == SQLITE_OK) {
                S.bind_text(cs, 1, eid, -1, SQLITE_TRANSIENT);
                while (S.step(cs) == SQLITE_ROW) {
                    cJSON* co = cJSON_CreateObject();
                    const char* v0 = (const char*)S.column_text(cs, 0); const char* v1 = (const char*)S.column_text(cs, 1);
                    cJSON_AddStringToObject(co, "status", v0 ? v0 : "");
                    cJSON_AddStringToObject(co, "time", v1 ? v1 : "");
                    cJSON_AddItemToArray(cust, co);
                }
                S.finalize(cs);
            }
            if (cJSON_GetArraySize(cust) > 0) cJSON_AddItemToObject(o, "custody", cust); else cJSON_Delete(cust);
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    cJSON_AddItemToObject(root, "evidences", arr);
    /* documents */
    arr = cJSON_CreateArray();
    if (S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(type,''),COALESCE(title,''),COALESCE(status,''),COALESCE(content,''),COALESCE(created_at,'') FROM documents WHERE case_id=?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            const char* ks[6] = { "id","type","title","status","content","created_at" };
            for (int i = 0; i < 6; i++) { const char* v = (const char*)S.column_text(st, i); cJSON_AddStringToObject(o, ks[i], v ? v : ""); }
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    cJSON_AddItemToObject(root, "documents", arr);
    /* deadlines */
    arr = cJSON_CreateArray();
    if (S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(node_type,''),COALESCE(due_at,''),COALESCE(status,''),COALESCE(legal_basis,'') FROM deadlines WHERE case_id=?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            const char* ks[5] = { "id","node_type","due_at","status","legal_basis" };
            for (int i = 0; i < 5; i++) { const char* v = (const char*)S.column_text(st, i); cJSON_AddStringToObject(o, ks[i], v ? v : ""); }
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    cJSON_AddItemToObject(root, "deadlines", arr);
    /* measures */
    arr = cJSON_CreateArray();
    if (S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(type,''),COALESCE(status,''),COALESCE(start_at,'') FROM measures WHERE case_id=?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            const char* ks[4] = { "id","type","status","start_at" };
            for (int i = 0; i < 4; i++) { const char* v = (const char*)S.column_text(st, i); cJSON_AddStringToObject(o, ks[i], v ? v : ""); }
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    cJSON_AddItemToObject(root, "measures", arr);
    /* persons */
    arr = cJSON_CreateArray();
    if (S.prepare_v2(g_db, "SELECT COALESCE(p.id,''),COALESCE(p.name,''),COALESCE(cp.role,'') FROM case_persons cp LEFT JOIN persons p ON p.id=cp.person_id WHERE cp.case_id=?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            const char* ks[3] = { "id","name","role" };
            for (int i = 0; i < 3; i++) { const char* v = (const char*)S.column_text(st, i); cJSON_AddStringToObject(o, ks[i], v ? v : ""); }
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    cJSON_AddItemToObject(root, "persons", arr);
    /* meetings with minutes actions */
    arr = cJSON_CreateArray();
    if (S.prepare_v2(g_db, "SELECT m.id,COALESCE(m.title,''),COALESCE(mn.id,''),COALESCE(mn.overview,''),COALESCE(mn.actions,'') FROM meetings m LEFT JOIN minutes mn ON mn.meeting_id=m.id WHERE m.case_id=?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            const char* v0 = (const char*)S.column_text(st, 0); const char* v1 = (const char*)S.column_text(st, 1);
            cJSON_AddStringToObject(o, "id", v0 ? v0 : ""); cJSON_AddStringToObject(o, "meeting_id", v0 ? v0 : "");
            cJSON_AddStringToObject(o, "title", v1 ? v1 : "");
            const char* ov = (const char*)S.column_text(st, 3);
            cJSON_AddStringToObject(o, "minutes_overview", ov ? ov : "");
            const char* ac = (const char*)S.column_text(st, 4);
            cJSON* act = ac && ac[0] ? cJSON_Parse(ac) : NULL;
            if (act && !cJSON_IsArray(act)) { cJSON_Delete(act); act = NULL; }
            if (act) { cJSON_AddItemToObject(o, "actions", act); } else { cJSON_AddItemToObject(o, "actions", cJSON_CreateArray()); }
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    cJSON_AddItemToObject(root, "meetings", arr);
    /* utterances */
    arr = cJSON_CreateArray();
    if (S.prepare_v2(g_db, "SELECT COALESCE(u.meeting_id,''),COALESCE(u.text,'') FROM utterances u JOIN meetings m ON m.id=u.meeting_id WHERE m.case_id=? ORDER BY u.ms LIMIT 2000", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            const char* v0 = (const char*)S.column_text(st, 0); const char* v1 = (const char*)S.column_text(st, 1);
            cJSON_AddStringToObject(o, "meeting_id", v0 ? v0 : "");
            cJSON_AddStringToObject(o, "text", v1 ? v1 : "");
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    cJSON_AddItemToObject(root, "utterances", arr);
    /* 模拟画像成果（portrait_sketches）：features 解析为 JSON，不含 png_b64 */
    {
        char ptText[4096] = "";
        cJSON* portraits = DPortraitsJsonLocked(cid, ptText, (int)sizeof(ptText));
        cJSON_AddItemToObject(root, "portraits", portraits ? portraits : cJSON_CreateArray());
        cJSON_AddStringToObject(root, "portraits_text", ptText);
    }
    DbUnlock();
    char* out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

/* 主动巡检：发现风险并给出建议，去重后返回新提醒 */
static void AddAlert(cJSON* arr, const char* key, const char* level, const char* title, const char* text) {
    cJSON* a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "key", key);
    cJSON_AddStringToObject(a, "level", level);
    cJSON_AddStringToObject(a, "title", title);
    cJSON_AddStringToObject(a, "text", text);
    cJSON_AddItemToArray(arr, a);
}
char* XzProactive(void) {
    cJSON* root = cJSON_CreateObject();
    cJSON* alerts = cJSON_CreateArray();
    char digest[1024] = "";
    int overdue = DbInt("SELECT COUNT(*) FROM deadlines WHERE status<>'DONE' AND due_at < datetime('now','localtime')", NULL, 0);
    int h4 = DbInt("SELECT COUNT(*) FROM deadlines WHERE status<>'DONE' AND due_at >= datetime('now','localtime') AND due_at < datetime('now','localtime','+4 hours')", NULL, 0);
    int h12 = DbInt("SELECT COUNT(*) FROM deadlines WHERE status<>'DONE' AND due_at >= datetime('now','localtime','+4 hours') AND due_at < datetime('now','localtime','+12 hours')", NULL, 0);
    int h24 = DbInt("SELECT COUNT(*) FROM deadlines WHERE status<>'DONE' AND due_at >= datetime('now','localtime','+12 hours') AND due_at < datetime('now','localtime','+24 hours')", NULL, 0);
    int h72 = DbInt("SELECT COUNT(*) FROM deadlines WHERE status<>'DONE' AND due_at >= datetime('now','localtime','+24 hours') AND due_at < datetime('now','localtime','+72 hours')", NULL, 0);
    int unfiled = DbInt("SELECT COUNT(*) FROM cases WHERE status='ACCEPTED' AND created_at < datetime('now','localtime','-1 day')", NULL, 0);
    int review = DbInt("SELECT COUNT(*) FROM documents WHERE status='REVIEW'", NULL, 0);
    int evgap = DbInt("SELECT COUNT(*) FROM evidence WHERE hash IS NULL OR hash=''", NULL, 0);
    int ready = DbInt("SELECT COUNT(*) FROM cases c WHERE c.status='INVESTIGATING' AND EXISTS(SELECT 1 FROM documents d WHERE d.case_id=c.id AND d.status IN ('SEALED','SERVED','ARCHIVED')) AND NOT EXISTS(SELECT 1 FROM evidence e WHERE e.case_id=c.id AND (e.hash IS NULL OR e.hash='')) AND EXISTS(SELECT 1 FROM evidence e2 WHERE e2.case_id=c.id)", NULL, 0);
    char audit[512] = {0};
    int aok = AuditVerify(audit, sizeof(audit));

    if (overdue > 0) {
        char t[512];
        _snprintf(t, sizeof(t), "有 %d 个期限已超期。建议立即处理并生成督办单；回复「查看超期期限」可列出明细。", overdue);
        AddAlert(alerts, "overdue", "high", "期限超期预警", t);
        strncat(digest, "O", sizeof(digest) - strlen(digest) - 1);
    }
    if (h4 > 0) {
        char t[512]; _snprintf(t, sizeof(t), "有 %d 个期限将在 4 小时内到期，请立即办理。", h4);
        AddAlert(alerts, "h4", "high", "T-4h 紧急预警", t);
        strncat(digest, "4", sizeof(digest) - strlen(digest) - 1);
    }
    if (h12 > 0) {
        char t[512]; _snprintf(t, sizeof(t), "有 %d 个期限将在 12 小时内到期，请优先处理。", h12);
        AddAlert(alerts, "h12", "high", "T-12h 预警", t);
        strncat(digest, "C", sizeof(digest) - strlen(digest) - 1);
    }
    if (h24 > 0) {
        char t[512]; _snprintf(t, sizeof(t), "有 %d 个期限将在 24 小时内到期，请核对材料。", h24);
        AddAlert(alerts, "h24", "medium", "T-24h 预警", t);
        strncat(digest, "S", sizeof(digest) - strlen(digest) - 1);
    }
    if (h72 > 0) {
        char t[512]; _snprintf(t, sizeof(t), "有 %d 个期限将在 72 小时内到期，建议提前安排。", h72);
        AddAlert(alerts, "h72", "medium", "T-72h 预警", t);
        strncat(digest, "T", sizeof(digest) - strlen(digest) - 1);
    }
    if (ready > 0) {
        char t[512]; _snprintf(t, sizeof(t), "有 %d 起侦查中案件证据哈希齐全且已有签章文书，可评估是否移送审查起诉。", ready);
        AddAlert(alerts, "ready", "medium", "可移送评估", t);
        strncat(digest, "R", sizeof(digest) - strlen(digest) - 1);
    }
    if (unfiled > 0) {
        char t[512];
        _snprintf(t, sizeof(t), "有 %d 起案件受案超过 24 小时仍未立案。建议尽快履行立案审查并起草立案/不予立案决定书。", unfiled);
        AddAlert(alerts, "unfiled", "medium", "受案未立案", t);
        strncat(digest, "U", sizeof(digest) - strlen(digest) - 1);
    }
    if (review > 0) {
        char t[512];
        _snprintf(t, sizeof(t), "有 %d 份文书处于待审核状态。建议法制审核后及时签章送达。", review);
        AddAlert(alerts, "review", "medium", "文书中审", t);
        strncat(digest, "D", sizeof(digest) - strlen(digest) - 1);
    }
    if (evgap > 0) {
        char t[512];
        _snprintf(t, sizeof(t), "有 %d 项证据缺少哈希，封存与移送存在程序瑕疵。建议补齐哈希并完善保管链。", evgap);
        AddAlert(alerts, "evgap", "high", "证据完整性风险", t);
        strncat(digest, "E", sizeof(digest) - strlen(digest) - 1);
    }
    if (!aok) {
        AddAlert(alerts, "audit", "high", "审计链异常", "审计链校验失败，可能存在数据篡改风险，请立即核查。");
        strncat(digest, "A", sizeof(digest) - strlen(digest) - 1);
    }
    char num[128];
    _snprintf(num, sizeof(num), "|%d|%d|%d|%d|%d|%d|%d|%d", overdue, h4, h12, h24, h72, unfiled, review, evgap);
    strncat(digest, ready ? "R" : "", sizeof(digest) - strlen(digest) - 1);
    (void)ready;
    strncat(digest, num, sizeof(digest) - strlen(digest) - 1);

    char last[1200] = "";
    const char* ps[1] = { "patrol_digest" };
    char* v = DbScalar("SELECT v FROM app_settings WHERE k=?", ps, 1);
    if (v) { _snprintf(last, sizeof(last), "%s", v); free(v); }
    if (last[0] && !strcmp(last, digest)) {
        cJSON_Delete(alerts);
        cJSON_AddItemToObject(root, "alerts", cJSON_CreateArray());
        cJSON_AddStringToObject(root, "status", "nochange");
        char* out = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        return out;
    }
    /* 记录本次巡检结果到记忆与设置 */
    int n = cJSON_GetArraySize(alerts);
    for (int i = 0; i < n; i++) {
        cJSON* a = cJSON_GetArrayItem(alerts, i);
        cJSON* tt = cJSON_GetObjectItem(a, "title");
        cJSON* tx = cJSON_GetObjectItem(a, "text");
        if (tt && tx) {
            char line[1024];
            _snprintf(line, sizeof(line), "【主动巡检】%s：%s", tt->valuestring, tx->valuestring);
            AiChatLog("assistant", line, "patrol");
        }
    }
    const char* ps2[2] = { "patrol_digest", digest };
    DbRun("INSERT INTO app_settings(k,v) VALUES(?,?) ON CONFLICT(k) DO UPDATE SET v=excluded.v", ps2, 2);

    cJSON_AddItemToObject(root, "alerts", alerts);
    cJSON_AddNumberToObject(root, "count", n);
    char* out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

/* 供创新扩展模块复用的案件输入组装包装（返回 malloc JSON，调用方 free） */
char* XzInnovReviewInput(const char* cid) { return DCaseReviewInput(cid); }
char* XzInnovNarrativeInput(const char* cid) { return DHypothesisInputJson(cid, NULL); }
