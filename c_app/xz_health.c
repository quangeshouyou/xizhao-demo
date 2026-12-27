/* xz_health.c - 犀照「案件健康度体检」模块（桌面/鸿蒙双端同源）
 *
 * 目标：把案件侦办质量量化为 10 个可解释维度（真实公式 + 真实明细 + 证据引用），
 * 生成风险雷达数据与可落地整改建议（可一键转待办、忽略/恢复、导出 Markdown 报告）。
 *
 * 维度（权重合计 100）：
 *   evidence(15) custody(12) timeline(10) deadline(14) documents(12)
 *   scene(10) persons(8) property(7) contradiction(6) todo(6)
 *
 * 表：health_snapshots（每次体检快照）/ health_issues（按 case_id+code 去重的问题清单，
 *     支持 open / converted / ignored / resolved 状态流转，转为待办后记录 todo_id）。
 * 所有输出均来自本机 SQLite 真实业务表，AI 非必需；无数据时给出中性分并说明原因。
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

/* ================= 基础工具 ================= */

static double HClamp(double v) { return v < 0 ? 0 : (v > 100 ? 100 : v); }

static int HTableCount(const char* table, const char* case_id) {
    char sql[256];
    int n = 0;
    if (!table || !case_id) return 0;
    DbLock();
    if (XuHasTableLocked(table)) {
        sqlite3_stmt* st = NULL;
        _snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM %s WHERE case_id=?", table);
        sql[sizeof(sql) - 1] = 0;
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, case_id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) n = (int)S.column_int(st, 0);
            S.finalize(st);
        }
    }
    DbUnlock();
    return n;
}

static int HTableCountSql(const char* sql, const char* case_id) {
    int n = 0;
    if (!sql || !case_id) return 0;
    DbLock();
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, case_id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) n = (int)S.column_int(st, 0);
            S.finalize(st);
        }
    }
    DbUnlock();
    return n;
}

static int HTableHas(const char* table) {
    int ok;
    DbLock();
    ok = XuHasTableLocked(table);
    DbUnlock();
    return ok;
}

static void HAddIssue(cJSON* issues, const char* code, const char* dim, const char* sev,
                      const char* title, const char* detail, const char* suggestion,
                      const char* ref1, const char* ref2, const char* ref3) {
    cJSON* o = cJSON_CreateObject();
    cJSON* refs = cJSON_CreateArray();
    if (!o) return;
    if (ref1 && ref1[0]) cJSON_AddItemToArray(refs, cJSON_CreateString(ref1));
    if (ref2 && ref2[0]) cJSON_AddItemToArray(refs, cJSON_CreateString(ref2));
    if (ref3 && ref3[0]) cJSON_AddItemToArray(refs, cJSON_CreateString(ref3));
    cJSON_AddStringToObject(o, "code", code);
    cJSON_AddStringToObject(o, "dimension", dim);
    cJSON_AddStringToObject(o, "severity", sev);
    cJSON_AddStringToObject(o, "title", title);
    cJSON_AddStringToObject(o, "detail", detail ? detail : "");
    cJSON_AddStringToObject(o, "suggestion", suggestion ? suggestion : "");
    cJSON_AddItemToObject(o, "refs", refs);
    cJSON_AddItemToArray(issues, o);
}

static cJSON* HMakeDim(const char* key, const char* name, double weight, double score,
                       const char* detail, cJSON* metrics) {
    cJSON* d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "key", key);
    cJSON_AddStringToObject(d, "name", name);
    cJSON_AddNumberToObject(d, "weight", weight);
    cJSON_AddNumberToObject(d, "score", floor(score * 10.0 + 0.5) / 10.0);
    cJSON_AddStringToObject(d, "detail", detail ? detail : "");
    cJSON_AddStringToObject(d, "status", score >= 85 ? "good" : (score >= 70 ? "warn" : "risk"));
    if (metrics) cJSON_AddItemToObject(d, "metrics", metrics);
    return d;
}

static int HDeadlineCount(const char* sql, const char* case_id) {
    return HTableCountSql(sql, case_id);
}

static void HEnsureTables(void) {
    if (!g_db) return;
    DbRun("CREATE TABLE IF NOT EXISTS health_snapshots("
          "id TEXT PRIMARY KEY, case_id TEXT, score REAL DEFAULT 0, grade TEXT DEFAULT '', "
          "dims_json TEXT DEFAULT '[]', issues_json TEXT DEFAULT '[]', metrics_json TEXT DEFAULT '{}', "
          "fp TEXT DEFAULT '', created_by TEXT DEFAULT '', created_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_health_snap_case ON health_snapshots(case_id, created_at)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS health_issues("
          "id TEXT PRIMARY KEY, case_id TEXT NOT NULL, code TEXT NOT NULL, dimension TEXT DEFAULT '', "
          "severity TEXT DEFAULT 'medium', title TEXT DEFAULT '', detail TEXT DEFAULT '', suggestion TEXT DEFAULT '', "
          "refs_json TEXT DEFAULT '[]', status TEXT DEFAULT 'open', todo_id TEXT DEFAULT '', note TEXT DEFAULT '', "
          "first_seen_at TEXT DEFAULT '', last_seen_at TEXT DEFAULT '', resolved_at TEXT DEFAULT '', updated_at TEXT DEFAULT '', "
          "UNIQUE(case_id, code))", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_health_issue_case ON health_issues(case_id, status)", NULL, 0);
}

void XzHealthEnsureTables(void) { HEnsureTables(); }

/* ================= 体检计算核心 ================= */

char* XzHealthComputeJson(const char* case_in, const char* actor, int persist) {
    char* cid = NULL;
    cJSON* caseRow = NULL;
    cJSON* dims = NULL;
    cJSON* issues = NULL;
    cJSON* evRows = NULL;
    cJSON* custRows = NULL;
    cJSON* docRows = NULL;
    cJSON* dlRows = NULL;
    cJSON* perRows = NULL;
    cJSON* propRows = NULL;
    char at[32];
    char snapshotId[64] = "";
    double total = 0;
    const char* grade = "D";
    const char* gradeLabel = "风险高";
    char ctitle[256] = "", cno[64] = "";
    int snapSaved = 0; /* 持久化时快照是否真正写入成功 */

    if (!g_db) return XuFail("数据库未就绪");
    cid = XuResolveCaseId(case_in);
    if (!cid) return XuFail("案件不存在");
    HEnsureTables();
    NowStr(at, sizeof(at));
    caseRow = XuQ1("SELECT COALESCE(title,'') title,COALESCE(case_no,'') case_no,COALESCE(status,'') status,"
                   "COALESCE(summary,'') summary,COALESCE(type,'') type,COALESCE(occurred_at,'') occurred_at FROM cases WHERE id=?", cid, NULL, NULL);
    if (!caseRow) { free(cid); return XuFail("案件不存在"); }
    XuClipUtf8(ctitle, sizeof(ctitle), XuJStr(caseRow, "title"), 240);
    XuCopy(cno, sizeof(cno), XuJStr(caseRow, "case_no"));

    dims = cJSON_CreateArray();
    issues = cJSON_CreateArray();

    /* 载入业务数据（均带案件条件） */
    evRows = XuQ("SELECT id,COALESCE(code,'') code,COALESCE(type,'') type,COALESCE(status,'') status,"
                 "COALESCE(hash,'') hash,COALESCE(description,'') description,COALESCE(source,'') source "
                 "FROM evidence WHERE case_id=? ORDER BY rowid", cid, NULL, NULL, 0);
    custRows = XuQ("SELECT c.evidence_id evidence_id,COUNT(*) c,"
                   "SUM(CASE WHEN COALESCE(c.hash,'')<>'' THEN 1 ELSE 0 END) h,"
                   "SUM(CASE WHEN COALESCE(c.prev_hash,'')<>'' THEN 1 ELSE 0 END) p "
                   "FROM evidence_custody c JOIN evidence e ON e.id=c.evidence_id WHERE e.case_id=? GROUP BY c.evidence_id", cid, NULL, NULL, 0);
    docRows = XuQ("SELECT id,COALESCE(type,'') type,COALESCE(title,'') title,COALESCE(status,'') status,"
                  "LENGTH(COALESCE(content,'')) clen FROM documents WHERE case_id=? ORDER BY rowid", cid, NULL, NULL, 0);
    dlRows = XuQ("SELECT id,COALESCE(node_type,'') node_type,COALESCE(due_at,'') due_at,COALESCE(status,'') status "
                 "FROM deadlines WHERE case_id=? ORDER BY due_at", cid, NULL, NULL, 0);
    perRows = XuQ("SELECT p.id id,COALESCE(p.name,'') name,COALESCE(p.id_no,'') id_no,COALESCE(p.tags,'') tags,"
                  "COALESCE(cp.role,'') role FROM case_persons cp JOIN persons p ON p.id=cp.person_id WHERE cp.case_id=?", cid, NULL, NULL, 0);
    propRows = XuQ("SELECT id,COALESCE(code,'') code,COALESCE(name,'') name,COALESCE(status,'') status,COALESCE(value,'') value "
                   "FROM properties WHERE case_id=? ORDER BY rowid", cid, NULL, NULL, 0);

    /* ---------- 1. 证据完备度 ---------- */
    {
        int total_ev = cJSON_GetArraySize(evRows), sealed = 0, hashed = 0, i;
        const char* types[16]; int ntypes = 0, j;
        int hasExam = 0;
        double score; char det[300]; cJSON* m = cJSON_CreateObject();
        cJSON* it;
        cJSON_ArrayForEach(it, evRows) {
            const char* stt = XuJStr(it, "status");
            const char* h = XuJStr(it, "hash");
            const char* tp = XuJStr(it, "type");
            if (!XuStrcmpI(stt, "SEALED") || !XuStrcmpI(stt, "TESTED") || !XuStrcmpI(stt, "SUBMITTED") ||
                !XuStrcmpI(stt, "TRANSFERRED") || !XuStrcmpI(stt, "ARCHIVED")) sealed++;
            if (h[0]) hashed++;
            if (tp[0]) {
                int found = 0;
                for (j = 0; j < ntypes; j++) if (!strcmp(types[j], tp)) { found = 1; break; }
                if (!found && ntypes < 16) types[ntypes++] = tp;
                if (strstr(tp, "鉴定") || strstr(tp, "检验") || strstr(tp, "勘验") || strstr(tp, "检查") || strstr(tp, "足迹") || strstr(tp, "指纹") || strstr(tp, "DNA") || strstr(tp, "生物")) hasExam = 1;
            }
        }
        if (total_ev == 0) {
            score = 0;
            _snprintf(det, sizeof(det), "证据数=0，无法形成证据基础（评分=0）");
            HAddIssue(issues, "EV_NONE", "evidence", "critical", "案件尚无任何证据登记",
                      "证据表 evidence 中该案件记录数为 0，案件缺乏事实支撑。",
                      "立即将现场物证/书证/电子数据/监控/证人证言等登记入卷并生成哈希。", cid, NULL, NULL);
        } else {
            double rTotal = total_ev >= 4 ? 1.0 : total_ev / 4.0;
            double rType = ntypes >= 3 ? 1.0 : ntypes / 3.0;
            double rHash = (double)hashed / total_ev;
            double rSeal = (double)sealed / total_ev;
            score = 20 + 20 * rTotal + 20 * rType + 20 * rHash + 20 * rSeal;
            _snprintf(det, sizeof(det), "20 + 数量%.0f + 类型多样性%.0f + 哈希率%.0f + 封存/送检率%.0f = %.1f",
                      20 * rTotal, 20 * rType, 20 * rHash, 20 * rSeal, score);
            if (hashed < total_ev)
                HAddIssue(issues, "EV_HASH_MISSING", "evidence", "high", "部分证据缺少哈希值",
                          "有证据未生成哈希，无法校验完整性。", "为缺少哈希的证据补算 SHA-256 并重新封存。", cid, NULL, NULL);
            if (sealed == 0)
                HAddIssue(issues, "EV_NOT_SEALED", "evidence", "high", "证据均未封存/送检",
                          "全部证据仍处于发现/提取阶段，未形成可移送证据链。", "按流程完成提取、封存与送检鉴定。", cid, NULL, NULL);
            if (ntypes < 2)
                HAddIssue(issues, "EV_TYPE_SINGLE", "evidence", "medium", "证据类型单一",
                          "当前仅有一类证据，证明力存在单点风险。", "围绕时间、地点、人物、手段补充多类型证据相互印证。", cid, NULL, NULL);
            if (!hasExam)
                HAddIssue(issues, "EXAM_MISSING", "evidence", "medium", "缺少鉴定/勘验类证据",
                          "未发现鉴定、检验或勘验检查类证据。", "对关键物证（指纹/足迹/生物检材/电子数据）委托鉴定或补充勘验笔录。", cid, NULL, NULL);
        }
        cJSON_AddNumberToObject(m, "total", total_ev);
        cJSON_AddNumberToObject(m, "sealed", sealed);
        cJSON_AddNumberToObject(m, "hashed", hashed);
        cJSON_AddNumberToObject(m, "types", ntypes);
        cJSON_AddBoolToObject(m, "has_exam", hasExam);
        cJSON_AddItemToArray(dims, HMakeDim("evidence", "证据完备度", 15, score, det, m));
    }

    /* ---------- 2. 保管链完整率 ---------- */
    {
        int total_ev = cJSON_GetArraySize(evRows), withCust = 0, chainOk = 0, i;
        double score; char det[300]; cJSON* m = cJSON_CreateObject();
        for (i = 0; i < total_ev; i++) {
            cJSON* ev = cJSON_GetArrayItem(evRows, i);
            const char* eid = XuJStr(ev, "id");
            cJSON* cr;
            cJSON_ArrayForEach(cr, custRows) {
                if (!strcmp(XuJStr(cr, "evidence_id"), eid)) {
                    int c = atoi(XuJStr(cr, "c"));
                    int h = atoi(XuJStr(cr, "h"));
                    withCust++;
                    if (c > 0 && h == c) chainOk++;
                    break;
                }
            }
        }
        if (total_ev == 0) {
            score = 50;
            _snprintf(det, sizeof(det), "无证据，保管链按中性 50 计");
        } else {
            double rCov = (double)withCust / total_ev;
            double rChain = (double)chainOk / total_ev;
            score = 60 * rCov + 40 * rChain;
            _snprintf(det, sizeof(det), "60×有保管记录占比%.0f%% + 40×哈希链完整占比%.0f%% = %.1f",
                      rCov * 100, rChain * 100, score);
            if (withCust < total_ev)
                HAddIssue(issues, "CUSTODY_MISSING", "custody", "high", "存在证据无保管链记录",
                          "部分证据未在 evidence_custody 中登记流转记录。", "为每件证据补录发现、提取、封存、移交等保管链条目。", cid, NULL, NULL);
            else if (chainOk < total_ev)
                HAddIssue(issues, "CUSTODY_CHAIN_BROKEN", "custody", "medium", "保管链哈希不连续",
                          "部分证据的保管记录缺少 prev_hash/hash，链条不可验证。", "调用保管链校验并修复缺失哈希。", cid, NULL, NULL);
        }
        cJSON_AddNumberToObject(m, "evidence_total", total_ev);
        cJSON_AddNumberToObject(m, "with_custody", withCust);
        cJSON_AddNumberToObject(m, "chain_ok", chainOk);
        cJSON_AddItemToArray(dims, HMakeDim("custody", "保管链完整率", 12, score, det, m));
    }

    /* ---------- 3. 时间线连续性 / 鉴定 ---------- */
    {
        int evc = HTableCount("case_events", cid);
        int annN = HTableCount("scene_annotations", cid);
        int survEv = HTableCount("surveil_events", cid);
        int distinctKinds = 0;
        double score; char det[300]; cJSON* m = cJSON_CreateObject();
        cJSON* kinds = NULL;
        int hasExam = 0;
        {
            cJSON* e4 = cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(dims, 0), "metrics");
            hasExam = e4 ? XuJBool(e4, "has_exam", 0) : 0;
        }
        kinds = XuQ("SELECT COUNT(DISTINCT COALESCE(kind,'')) c FROM case_events WHERE case_id=?", cid, NULL, NULL, 0);
        if (kinds && cJSON_GetArraySize(kinds) > 0) distinctKinds = atoi(XuJStr(cJSON_GetArrayItem(kinds, 0), "c"));
        if (kinds) cJSON_Delete(kinds);
        if (evc == 0 && annN == 0 && survEv == 0) {
            score = 0;
            _snprintf(det, sizeof(det), "时间线事件=0，现场标注=0，监控事件=0（评分=0）");
            HAddIssue(issues, "TIMELINE_EMPTY", "timeline", "high", "案件时间线为空",
                      "未发现 case_events / 现场标注 / 监控事件等时间线索。", "梳理发案、发现、报警、勘查等关键节点并补录时间线。", cid, NULL, NULL);
        } else {
            double sEv = (evc >= 8 ? 1.0 : evc / 8.0) * 56.0;
            double sKind = (distinctKinds >= 4 ? 1.0 : distinctKinds / 4.0) * 24.0;
            double sAux = ((annN > 0 ? 1.0 : 0.0) + (survEv > 0 ? 1.0 : 0.0)) / 2.0 * 10.0;
            double sExam = hasExam ? 10.0 : 0.0;
            score = sEv + sKind + sAux + sExam;
            _snprintf(det, sizeof(det), "事件数得分%.0f/56 + 节点类型%.0f/24 + 标注/监控%.0f/10 + 鉴定%.0f/10 = %.1f",
                      sEv, sKind, sAux, sExam, score);
            if (evc < 3)
                HAddIssue(issues, "TIMELINE_SPARSE", "timeline", "medium", "时间线节点偏少",
                          "事件记录较少，难以构建完整时空链条。", "补充案发前后关键时间点，并与监控/标注时间对齐。", cid, NULL, NULL);
            if (survEv == 0 && HTableCount("surveil_analyses", cid) == 0)
                HAddIssue(issues, "TIMELINE_NO_SURVEIL", "timeline", "low", "尚未接入监控事件时间线",
                          "未发现监控结构化事件。", "导入案发时段监控视频并执行智能分析，提取事件时间点。", cid, NULL, NULL);
        }
        cJSON_AddNumberToObject(m, "events", evc);
        cJSON_AddNumberToObject(m, "kinds", distinctKinds);
        cJSON_AddNumberToObject(m, "annotations", annN);
        cJSON_AddNumberToObject(m, "surveil_events", survEv);
        cJSON_AddItemToArray(dims, HMakeDim("timeline", "时间线连续性", 10, score, det, m));
    }

    /* ---------- 4. 程序期限 ---------- */
    {
        int total_dl = cJSON_GetArraySize(dlRows);
        int overdue, soon, done = 0, pending = 0, i;
        double score; char det[300]; cJSON* m = cJSON_CreateObject();
        overdue = HDeadlineCount("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND COALESCE(status,'') NOT IN ('DONE','CANCELLED','COMPLETED','CLOSED') AND COALESCE(due_at,'')<>'' AND due_at < datetime('now','localtime')", cid);
        soon = HDeadlineCount("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND COALESCE(status,'') NOT IN ('DONE','CANCELLED','COMPLETED','CLOSED') AND COALESCE(due_at,'')<>'' AND due_at >= datetime('now','localtime') AND due_at <= datetime('now','localtime','+7 days')", cid);
        for (i = 0; i < total_dl; i++) {
            const char* stt = XuJStr(cJSON_GetArrayItem(dlRows, i), "status");
            if (!XuStrcmpI(stt, "DONE") || !XuStrcmpI(stt, "COMPLETED") || !XuStrcmpI(stt, "CLOSED")) done++;
            else if (!XuStrcmpI(stt, "CANCELLED")) pending++;
        }
        if (total_dl == 0) {
            score = 45;
            _snprintf(det, sizeof(det), "未登记任何法定期限节点（中性偏风险 45）");
            HAddIssue(issues, "DL_NONE", "deadline", "medium", "未登记法定期限节点",
                      "案件没有任何期限/到期日登记，存在超期风险。", "根据强制措施与办案节点登记法定期限并设置提醒。", cid, NULL, NULL);
        } else {
            score = 100.0 - overdue * 40.0 - soon * 12.0 - (pending > soon ? (pending - soon) * 4.0 : 0);
            if (score < 0) score = 0;
            _snprintf(det, sizeof(det), "100 - 超期%d×40 - 7日内到期%d×12 - 其他未结%d×4 = %.1f", overdue, soon, pending > soon ? pending - soon : 0, score);
            if (overdue > 0) {
                char dt[256], sug[256];
                _snprintf(dt, sizeof(dt), "存在 %d 项已超期且未处置的法定期限（共 %d 项）。", overdue, total_dl);
                _snprintf(sug, sizeof(sug), "立即核对超期节点，依法办理延期/变更或说明理由并留存审批记录。");
                HAddIssue(issues, "DL_OVERDUE", "deadline", "critical", "存在超期法定期限", dt, sug, cid, NULL, NULL);
            }
            if (soon > 0) {
                char dt[256];
                _snprintf(dt, sizeof(dt), "有 %d 项期限将在 7 日内到期。", soon);
                HAddIssue(issues, "DL_DUE_SOON", "deadline", "high", "法定期限临近", dt, "提前准备延期/移送/告知等文书材料，避免逾期。", cid, NULL, NULL);
            }
        }
        cJSON_AddNumberToObject(m, "total", total_dl);
        cJSON_AddNumberToObject(m, "overdue", overdue);
        cJSON_AddNumberToObject(m, "due_soon", soon);
        cJSON_AddNumberToObject(m, "done", done);
        cJSON_AddNumberToObject(m, "pending", pending);
        cJSON_AddItemToArray(dims, HMakeDim("deadline", "程序期限", 14, score, det, m));
    }

    /* ---------- 5. 文书齐备度 ---------- */
    {
        int nDocs = cJSON_GetArraySize(docRows), draft = 0, sealed = 0, i;
        int totalAct = HDeadlineCount("SELECT COUNT(*) FROM measures WHERE case_id=? AND COALESCE(status,'')='ACTIVE'", cid);
        int hasDet = HDeadlineCount("SELECT COUNT(*) FROM measures WHERE case_id=? AND (COALESCE(type,'') LIKE '%拘留%')", cid);
        int hasSum = HDeadlineCount("SELECT COUNT(*) FROM measures WHERE case_id=? AND (COALESCE(type,'') LIKE '%传唤%' OR COALESCE(type,'') LIKE '%拘传%')", cid);
        int need = 3 + (cJSON_GetArraySize(perRows) > 0 ? 1 : 0) + (hasDet > 0 ? 1 : 0) + (hasSum > 0 ? 1 : 0);
        int have = 0;
        char missing[200] = "";
        const char* reqKeys[6] = { "受案", "立案", "起诉意见书", "讯问", "拘留", "传唤" };
        const char* reqNames[6] = { "受案登记表", "立案决定书", "起诉意见书", "讯问/询问笔录", "拘留证", "传唤证" };
        int reqCount = 3 + (cJSON_GetArraySize(perRows) > 0 ? 1 : 0) + (hasDet > 0 ? 1 : 0) + (hasSum > 0 ? 1 : 0);
        double score; char det[400]; cJSON* m = cJSON_CreateObject();
        for (i = 0; i < reqCount; i++) {
            int found = 0, j;
            for (j = 0; j < nDocs; j++) {
                cJSON* dr = cJSON_GetArrayItem(docRows, j);
                if (strstr(XuJStr(dr, "type"), reqKeys[i]) || strstr(XuJStr(dr, "title"), reqKeys[i])) { found = 1; break; }
            }
            if (found) have++;
            else {
                if (strlen(missing) + strlen(reqNames[i]) + 4 < sizeof(missing)) {
                    if (missing[0]) strncat(missing, "、", sizeof(missing) - strlen(missing) - 1);
                    strncat(missing, reqNames[i], sizeof(missing) - strlen(missing) - 1);
                }
            }
        }
        for (i = 0; i < nDocs; i++) {
            const char* stt = XuJStr(cJSON_GetArrayItem(docRows, i), "status");
            if (!XuStrcmpI(stt, "DRAFT")) draft++;
            if (!XuStrcmpI(stt, "SEALED") || !XuStrcmpI(stt, "SERVED") || !XuStrcmpI(stt, "ARCHIVED") || !XuStrcmpI(stt, "APPROVED")) sealed++;
        }
        if (nDocs == 0) {
            score = 0;
            _snprintf(det, sizeof(det), "文书数=0，缺少全部核心文书（评分=0）");
            HAddIssue(issues, "DOC_NONE", "documents", "critical", "案件尚无任何文书",
                      "未发现受案/立案/笔录等文书草稿或正式文书。", "先起草受案登记表与立案决定书，再随侦查进度补齐笔录和强制措施文书。", cid, NULL, NULL);
        } else if (reqCount > 0) {
            double rHave = (double)have / reqCount;
            double rSeal = (double)sealed / nDocs;
            score = 85 * rHave + 15 * rSeal;
            _snprintf(det, sizeof(det), "85×核心文书齐备率%d/%d + 15×已签章/批准占比%d/%d = %.1f", have, reqCount, sealed, nDocs, score);
            if (have < reqCount)
                HAddIssue(issues, "DOC_MISSING_CORE", "documents", have < 2 ? "critical" : "high", "核心文书不齐备",
                          missing, "使用文书起草功能补齐缺失文书，并核对内容后提交审核签章。", cid, NULL, NULL);
            if (nDocs > 0 && draft * 2 > nDocs)
                HAddIssue(issues, "DOC_DRAFT_ONLY", "documents", "medium", "草稿文书占比偏高",
                          "超过一半文书仍为草稿状态，尚未审批签章。", "核对草稿内容后按流程流转审批、签章。", cid, NULL, NULL);
        } else {
            score = 50; _snprintf(det, sizeof(det), "无法确定必需要素，按中性 50 计");
        }
        (void)totalAct;
        (void)need;
        cJSON_AddNumberToObject(m, "total", nDocs);
        cJSON_AddNumberToObject(m, "draft", draft);
        cJSON_AddNumberToObject(m, "sealed", sealed);
        cJSON_AddNumberToObject(m, "required", reqCount);
        cJSON_AddNumberToObject(m, "have", have);
        cJSON_AddItemToArray(dims, HMakeDim("documents", "文书齐备度", 12, score, det, m));
    }

    /* ---------- 6. 现场重建/监控覆盖 ---------- */
    {
        int annN = HTableCount("scene_annotations", cid);
        int modelN = HTableCount("scene_models", cid);
        int survN = HTableCount("surveil_analyses", cid);
        int worldN = HTableCount("scene_worlds", cid);
        int p3d = HTableCount("photo3d_jobs", cid);
        double sAnn = (annN >= 5 ? 1.0 : annN / 5.0) * 40.0;
        double sMod = (modelN > 0 ? 1.0 : 0.0) * 20.0;
        double sSurv = (survN > 0 ? 1.0 : 0.0) * 25.0;
        double s3d = ((worldN > 0 || p3d > 0) ? 1.0 : 0.0) * 15.0;
        double score = sAnn + sMod + sSurv + s3d;
        char det[320]; cJSON* m = cJSON_CreateObject();
        _snprintf(det, sizeof(det), "标注%.0f/40(共%d) + 现场模型%.0f/20 + 监控分析%.0f/25 + 3D/实景%.0f/15 = %.1f",
                  sAnn, annN, sMod, sSurv, s3d, score);
        if (annN == 0 && modelN == 0 && survN == 0 && worldN == 0 && p3d == 0) {
            HAddIssue(issues, "SCENE_NONE", "scene", "high", "尚未开展现场数字化与监控分析",
                      "没有现场标注、三维模型、监控分析或实景世界记录。", "开展现场勘查标注/照片3D重建，并导入监控视频执行智能分析。", cid, NULL, NULL);
        } else {
            if (annN == 0) HAddIssue(issues, "SCENE_NO_ANNOTATION", "scene", "medium", "现场缺少空间标注", "未发现 scene_annotations 记录。", "在三维现场中标注物证/痕迹/出入口位置，形成空间证据链。", cid, NULL, NULL);
            if (survN == 0) HAddIssue(issues, "SCENE_NO_SURVEIL", "scene", "medium", "尚未分析监控视频", "未发现 surveil_analyses 记录。", "导入案发地及周边监控并执行智能分析。", cid, NULL, NULL);
        }
        cJSON_AddNumberToObject(m, "annotations", annN);
        cJSON_AddNumberToObject(m, "scene_models", modelN);
        cJSON_AddNumberToObject(m, "surveil_analyses", survN);
        cJSON_AddNumberToObject(m, "worlds", worldN);
        cJSON_AddNumberToObject(m, "photo3d_jobs", p3d);
        cJSON_AddItemToArray(dims, HMakeDim("scene", "现场与监控覆盖", 10, score, det, m));
    }

    /* ---------- 7. 人员关联 ---------- */
    {
        int nPer = cJSON_GetArraySize(perRows), withId = 0, withRole = 0, i;
        double score; char det[300]; cJSON* m = cJSON_CreateObject();
        for (i = 0; i < nPer; i++) {
            cJSON* pr = cJSON_GetArrayItem(perRows, i);
            if (XuJStr(pr, "id_no")[0]) withId++;
            if (XuJStr(pr, "role")[0]) withRole++;
        }
        if (nPer == 0) {
            score = 0;
            _snprintf(det, sizeof(det), "关联人员=0（评分=0）");
            HAddIssue(issues, "PERSON_NONE", "persons", "high", "尚未关联任何涉案人员",
                      "case_persons 中该案件无人员记录。", "梳理嫌疑人、被害人、证人并登记人员后关联到本案角色。", cid, NULL, NULL);
        } else {
            double rN = nPer >= 3 ? 1.0 : nPer / 3.0;
            double rId = (double)withId / nPer;
            double rRole = (double)withRole / nPer;
            score = 45 * rN + 35 * rId + 20 * rRole;
            _snprintf(det, sizeof(det), "45×人员数量%.0f%% + 35×证件号完整%.0f%% + 20×角色明确%.0f%% = %.1f",
                      nPer >= 3 ? 100 : nPer * 100.0 / 3, rId * 100, rRole * 100, score);
            if (withId < nPer)
                HAddIssue(issues, "PERSON_NODETAIL", "persons", "medium", "部分人员信息不完整",
                          "有涉案人员缺少证件号等关键识别信息。", "补充人员证件号、联系方式与体貌特征，便于串并比对。", cid, NULL, NULL);
        }
        cJSON_AddNumberToObject(m, "total", nPer);
        cJSON_AddNumberToObject(m, "with_id", withId);
        cJSON_AddNumberToObject(m, "with_role", withRole);
        cJSON_AddItemToArray(dims, HMakeDim("persons", "人员关联", 8, score, det, m));
    }

    /* ---------- 8. 财物账实一致 ---------- */
    {
        int nProp = cJSON_GetArraySize(propRows), settled = 0, withVal = 0, i;
        double score; char det[300]; cJSON* m = cJSON_CreateObject();
        for (i = 0; i < nProp; i++) {
            cJSON* pr = cJSON_GetArrayItem(propRows, i);
            const char* stt = XuJStr(pr, "status");
            if (!XuStrcmpI(stt, "IN_CUSTODY") || !XuStrcmpI(stt, "APPRAISED") || !XuStrcmpI(stt, "RETURNED") ||
                !XuStrcmpI(stt, "TRANSFERRED") || !XuStrcmpI(stt, "DISPOSED")) settled++;
            if (XuJStr(pr, "value")[0] && strcmp(XuJStr(pr, "value"), "0") != 0) withVal++;
        }
        if (nProp == 0) {
            score = 60;
            _snprintf(det, sizeof(det), "无涉案财物登记（中性偏风险 60）");
            HAddIssue(issues, "PROP_NONE", "property", "low", "未登记涉案财物",
                      "properties 表无本案记录；若确有涉案财物需及时登记。", "如案件涉及赃款赃物，请登记名称、数量、估价与保管状态；如无涉案财物可忽略。", cid, NULL, NULL);
        } else {
            double rSet = (double)settled / nProp;
            double rVal = (double)withVal / nProp;
            score = 55 * rSet + 25 * rVal + 20;
            _snprintf(det, sizeof(det), "20 + 55×已保管/估价/处置占比%.0f%% + 25×有估值占比%.0f%% = %.1f",
                      rSet * 100, rVal * 100, score);
            if (settled < nProp)
                HAddIssue(issues, "PROP_UNSETTLED", "property", "medium", "部分涉案财物状态未闭环",
                          "有涉案财物仍处于扣押/未估价等中间状态，账实尚未闭环。", "及时清点入保管库、委托估价，并记录返还/移送/处置结果。", cid, NULL, NULL);
        }
        cJSON_AddNumberToObject(m, "total", nProp);
        cJSON_AddNumberToObject(m, "settled", settled);
        cJSON_AddNumberToObject(m, "with_value", withVal);
        cJSON_AddItemToArray(dims, HMakeDim("property", "财物账实一致", 7, score, det, m));
    }

    /* ---------- 9. 矛盾与反证 ---------- */
    {
        int openConf = 0, swarmContr = 0, swarmGap = 0;
        double score; char det[300]; cJSON* m = cJSON_CreateObject();
        if (HTableHas("memory_conflicts")) {
            openConf = HTableCountSql("SELECT COUNT(*) FROM memory_conflicts WHERE case_id=? AND COALESCE(status,'open')='open'", cid);
        }
        if (HTableHas("swarm_findings")) {
            swarmContr = HTableCountSql("SELECT COUNT(*) FROM swarm_findings WHERE case_id=? AND COALESCE(status,'')='active' AND COALESCE(category,'') IN ('contradiction','conflict')", cid);
            swarmGap = HTableCountSql("SELECT COUNT(*) FROM swarm_findings WHERE case_id=? AND COALESCE(status,'')='active' AND COALESCE(category,'')='gap'", cid);
        }
        score = HClamp(100.0 - openConf * 18.0 - swarmContr * 10.0 - swarmGap * 4.0);
        _snprintf(det, sizeof(det), "100 - 未解决矛盾%d×18 - 蜂群矛盾发现%d×10 - 蜂群缺口%d×4 = %.1f", openConf, swarmContr, swarmGap, score);
        if (openConf > 0) {
            char dt[256];
            _snprintf(dt, sizeof(dt), "memory_conflicts 中有 %d 条未解决事实矛盾。", openConf);
            HAddIssue(issues, "CONFLICT_OPEN", "contradiction", "high", "存在未解决的事实矛盾", dt, "逐条核对矛盾双方的原始材料，确认采信结论并记录处理意见。", cid, NULL, NULL);
        }
        if (swarmContr > 0)
            HAddIssue(issues, "SWARM_CONTRADICTION", "contradiction", "medium", "蜂群研判存在未处置矛盾", "蜂群研判发现矛盾点尚未采纳/驳回。", "在蜂群研判面板复核相关发现并给出采纳/驳回反馈。", cid, NULL, NULL);
        if (swarmGap > 0)
            HAddIssue(issues, "SWARM_GAP", "contradiction", "medium", "蜂群研判提示证据/时间线缺口", "蜂群研判存在未闭环的缺口发现。", "逐项核查缺口并转为待办补查。", cid, NULL, NULL);
        cJSON_AddNumberToObject(m, "open_conflicts", openConf);
        cJSON_AddNumberToObject(m, "swarm_contradictions", swarmContr);
        cJSON_AddNumberToObject(m, "swarm_gaps", swarmGap);
        cJSON_AddItemToArray(dims, HMakeDim("contradiction", "矛盾控制", 6, score, det, m));
    }

    /* ---------- 10. 待办闭环 ---------- */
    {
        cJSON* todos = NULL;
        int n = 0, done = 0, doing = 0, pending = 0, blocked = 0, i;
        double score; char det[300]; cJSON* m = cJSON_CreateObject();
        if (HTableHas("agent_todos")) todos = XuQ("SELECT COALESCE(status,'') status FROM agent_todos WHERE case_id=?", cid, NULL, NULL, 0);
        if (todos) {
            n = cJSON_GetArraySize(todos);
            for (i = 0; i < n; i++) {
                const char* stt = XuJStr(cJSON_GetArrayItem(todos, i), "status");
                if (!XuStrcmpI(stt, "done") || !XuStrcmpI(stt, "completed")) done++;
                else if (!XuStrcmpI(stt, "doing")) doing++;
                else if (!XuStrcmpI(stt, "blocked")) blocked++;
                else pending++;
            }
            cJSON_Delete(todos);
        }
        if (n == 0) {
            score = 60;
            _snprintf(det, sizeof(det), "暂无待办任务（中性偏风险 60）");
        } else {
            score = HClamp(70.0 * ((double)done / n) + 20.0 * ((double)(done + doing) / n) + 10.0 - blocked * 5.0);
            if (score > 100) score = 100;
            _snprintf(det, sizeof(det), "70×完成率%d/%d + 20×已启动占比%d/%d + 10 - 阻塞%d×5 = %.1f",
                      done, n, done + doing, n, blocked, score);
            if (pending + blocked > 0 && done == 0)
                HAddIssue(issues, "TODO_NOT_STARTED", "todo", "low", "待办任务尚未开始闭环",
                          "案件已有待办但全部未完成。", "从优先度最高的缺口任务开始推进，完成后及时更新状态。", cid, NULL, NULL);
        }
        cJSON_AddNumberToObject(m, "total", n);
        cJSON_AddNumberToObject(m, "done", done);
        cJSON_AddNumberToObject(m, "doing", doing);
        cJSON_AddNumberToObject(m, "pending", pending);
        cJSON_AddNumberToObject(m, "blocked", blocked);
        cJSON_AddItemToArray(dims, HMakeDim("todo", "待办闭环", 6, score, det, m));
    }

    /* ---------- 总分 / 等级 ---------- */
    {
        int i, n = cJSON_GetArraySize(dims);
        double sum = 0, wsum = 0;
        for (i = 0; i < n; i++) {
            cJSON* d = cJSON_GetArrayItem(dims, i);
            double sc = XuJNum(d, "score", 0), w = XuJNum(d, "weight", 0);
            sum += sc * w; wsum += w;
        }
        total = wsum > 0 ? sum / wsum : 0;
        total = floor(total * 10.0 + 0.5) / 10.0;
        if (total >= 85) { grade = "A"; gradeLabel = "优"; }
        else if (total >= 70) { grade = "B"; gradeLabel = "良"; }
        else if (total >= 55) { grade = "C"; gradeLabel = "待改进"; }
        else { grade = "D"; gradeLabel = "风险高"; }
    }

    /* ---------- 持久化（快照 + 问题清单状态同步） ---------- */
    if (persist) {
        cJSON* mergedIssues = cJSON_CreateArray();
        cJSON* it;
        char fpSeed[512], fp[65];
        NewId("hlt", snapshotId, sizeof(snapshotId));
        /* 先同步问题清单，再把带 id/status 的问题写回响应 */
        {
            char allCodes[4096] = "";
            cJSON_ArrayForEach(it, issues) {
                const char* code = XuJStr(it, "code");
                char seed[300], hid[48], hh[65], ipId[128] = "";
                char firstSeen[40] = "";
                char* existing = NULL;
                char refsJson[512];
                char* rj;
                if (!code[0]) continue;
                _snprintf(seed, sizeof(seed), "%s|%s", cid, code);
                Sha256Hex(seed, hh);
                _snprintf(hid, sizeof(hid), "hi_%.16s", hh);
                if (strlen(allCodes) + strlen(code) + 4 < sizeof(allCodes)) {
                    if (allCodes[0]) strncat(allCodes, "\x1f", sizeof(allCodes) - strlen(allCodes) - 1);
                    strncat(allCodes, code, sizeof(allCodes) - strlen(allCodes) - 1);
                }
                {
                    char qsql[160];
                    _snprintf(qsql, sizeof(qsql), "SELECT id,status,todo_id,note,first_seen_at FROM health_issues WHERE case_id=? AND code=?");
                    existing = DbScalar2(qsql, cid, code);
                }
                rj = cJSON_PrintUnformatted(cJSON_GetObjectItemCaseSensitive(it, "refs"));
                XuCopy(refsJson, sizeof(refsJson), rj ? rj : "[]");
                if (rj) free(rj);
                if (existing && existing[0]) {
                    free(existing);
                    /* 保留用户的 converted/ignored 状态与 todo_id/note/first_seen_at */
                    {
                        const char* ps[10];
                        ps[0] = XuJStr(it, "dimension"); ps[1] = XuJStr(it, "severity"); ps[2] = XuJStr(it, "title");
                        ps[3] = XuJStr(it, "detail"); ps[4] = XuJStr(it, "suggestion"); ps[5] = refsJson;
                        ps[6] = at; ps[7] = at; ps[8] = cid; ps[9] = code;
                        DbRun("UPDATE health_issues SET dimension=?,severity=?,title=?,detail=?,suggestion=?,refs_json=?,"
                              "last_seen_at=?,updated_at=?,"
                              "status=CASE WHEN status IN ('converted','ignored') THEN status ELSE 'open' END,"
                              "resolved_at=CASE WHEN status IN ('converted','ignored') THEN resolved_at ELSE '' END "
                              "WHERE case_id=? AND code=?", ps, 10);
                    }
                    ipId[0] = 0;
                } else {
                    free(existing);
                    {
                        const char* ps[12];
                        ps[0] = hid; ps[1] = cid; ps[2] = code; ps[3] = XuJStr(it, "dimension"); ps[4] = XuJStr(it, "severity");
                        ps[5] = XuJStr(it, "title"); ps[6] = XuJStr(it, "detail"); ps[7] = XuJStr(it, "suggestion"); ps[8] = refsJson;
                        ps[9] = at; ps[10] = at; ps[11] = at;
                        DbRun("INSERT OR IGNORE INTO health_issues(id,case_id,code,dimension,severity,title,detail,suggestion,refs_json,status,todo_id,note,first_seen_at,last_seen_at,resolved_at,updated_at) "
                              "VALUES(?,?,?,?,?,?,?,?,?,'open','','',?,?, '',?)", ps, 12);
                    }
                }
                /* 读取最终状态与 id 写回 JSON */
                {
                    cJSON* row = XuQ1("SELECT id,COALESCE(status,'open') status,COALESCE(todo_id,'') todo_id,COALESCE(note,'') note,COALESCE(first_seen_at,'') first_seen_at,COALESCE(last_seen_at,'') last_seen_at FROM health_issues WHERE case_id=? AND code=?", cid, code, NULL);
                    if (row) {
                        cJSON_AddStringToObject(it, "id", XuJStr(row, "id"));
                        cJSON_AddStringToObject(it, "status", XuJStr(row, "status"));
                        cJSON_AddStringToObject(it, "todo_id", XuJStr(row, "todo_id"));
                        cJSON_AddStringToObject(it, "note", XuJStr(row, "note"));
                        cJSON_AddStringToObject(it, "first_seen_at", XuJStr(row, "first_seen_at"));
                        cJSON_AddStringToObject(it, "last_seen_at", XuJStr(row, "last_seen_at"));
                        cJSON_Delete(row);
                    }
                }
                cJSON_AddItemToArray(mergedIssues, cJSON_Duplicate(it, 1));
            }
            /* 不再出现且仍 open 的问题标记 resolved */
            {
                cJSON* olds = XuQ("SELECT id,code FROM health_issues WHERE case_id=? AND status='open'", cid, NULL, NULL, 0);
                cJSON* orow;
                cJSON_ArrayForEach(orow, olds) {
                    const char* code = XuJStr(orow, "code");
                    int still = 0;
                    char pat[128];
                    _snprintf(pat, sizeof(pat), "\x1f%s\x1f", code);
                    if (strstr(allCodes, code)) {
                        /* 精确判断：在 allCodes 中按 0x1f 分隔包含 */
                        char* p = allCodes;
                        while (p && *p) {
                            char* q2 = strchr(p, '\x1f');
                            size_t len = q2 ? (size_t)(q2 - p) : strlen(p);
                            if (len == strlen(code) && !strncmp(p, code, len)) { still = 1; break; }
                            if (!q2) break;
                            p = q2 + 1;
                        }
                    }
                    (void)pat;
                    if (!still) {
                        const char* ps[3] = { at, at, XuJStr(orow, "id") };
                        DbRun("UPDATE health_issues SET status='resolved',resolved_at=?,updated_at=? WHERE id=?", ps, 3);
                    }
                }
                if (olds) cJSON_Delete(olds);
            }
        }
        /* 快照写库 */
        {
            char* dj = cJSON_PrintUnformatted(dims);
            char* ij = cJSON_PrintUnformatted(mergedIssues);
            char* mj = cJSON_PrintUnformatted(caseRow);
            char fseed[1024];
            _snprintf(fseed, sizeof(fseed), "%s|%.1f|%s|%s", cid, total, dj ? dj : "", ij ? ij : "");
            Sha256Hex(fseed, fp);
            {
                const char* ps[10];
                ps[0] = snapshotId; ps[1] = cid;
                {
                    char nb[24]; _snprintf(nb, sizeof(nb), "%.1f", total); ps[2] = nb;
                    ps[3] = grade; ps[4] = dj ? dj : "[]"; ps[5] = ij ? ij : "[]"; ps[6] = mj ? mj : "{}";
                    ps[7] = fp; ps[8] = (actor && actor[0]) ? actor : "admin"; ps[9] = at;
                    snapSaved = DbRun("INSERT INTO health_snapshots(id,case_id,score,grade,dims_json,issues_json,metrics_json,fp,created_by,created_at) VALUES(?,?,?,?,?,?,?,?,?,?)", ps, 10) ? 1 : 0;
                }
            }
            if (dj) free(dj);
            if (ij) free(ij);
            if (mj) free(mj);
        }
        cJSON_Delete(issues);
        issues = mergedIssues;
    } else {
        /* 非持久化：为每个问题补充确定性 id 与 open 状态 */
        cJSON* it;
        cJSON_ArrayForEach(it, issues) {
            char seed[300], hh[65];
            _snprintf(seed, sizeof(seed), "%s|%s", cid, XuJStr(it, "code"));
            Sha256Hex(seed, hh);
            {
                char hid[48];
                _snprintf(hid, sizeof(hid), "hi_%.16s", hh);
                cJSON_AddStringToObject(it, "id", hid);
            }
            cJSON_AddStringToObject(it, "status", "open");
            cJSON_AddStringToObject(it, "todo_id", "");
        }
    }

    /* ---------- 组装响应 ---------- */
    {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "case_id", cid);
        cJSON_AddStringToObject(o, "case_title", ctitle);
        cJSON_AddStringToObject(o, "case_no", cno);
        if (persist) cJSON_AddStringToObject(o, "snapshot_id", snapshotId);
        cJSON_AddNumberToObject(o, "score", total);
        cJSON_AddStringToObject(o, "grade", grade);
        cJSON_AddStringToObject(o, "grade_label", gradeLabel);
        cJSON_AddItemToObject(o, "dims", dims);
        cJSON_AddItemToObject(o, "issues", issues);
        cJSON_AddStringToObject(o, "formula", "总分 = Σ(维度得分 × 权重) / Σ权重；各维度公式与真实统计见 detail/metrics");
        cJSON_AddStringToObject(o, "generated_at", at);
        cJSON_AddBoolToObject(o, "saved", persist ? (snapSaved ? 1 : 0) : 0);
        cJSON_Delete(caseRow);
        /* 释放业务查询结果，避免每次体检泄漏 6 份行数据 */
        if (evRows) cJSON_Delete(evRows);
        if (custRows) cJSON_Delete(custRows);
        if (docRows) cJSON_Delete(docRows);
        if (dlRows) cJSON_Delete(dlRows);
        if (perRows) cJSON_Delete(perRows);
        if (propRows) cJSON_Delete(propRows);
        free(cid);
        return XuPrint(o);
    }
}

/* ================= 动作实现 ================= */

static cJSON* HLoadIssues(const char* cid, const char* status) {
    cJSON* arr = cJSON_CreateArray();
    cJSON* rows;
    if (status && status[0]) rows = XuQ("SELECT * FROM health_issues WHERE case_id=? AND status=? ORDER BY CASE severity WHEN 'critical' THEN 0 WHEN 'high' THEN 1 WHEN 'medium' THEN 2 ELSE 3 END, code", cid, status, NULL, 200);
    else rows = XuQ("SELECT * FROM health_issues WHERE case_id=? ORDER BY CASE status WHEN 'open' THEN 0 WHEN 'converted' THEN 1 WHEN 'ignored' THEN 2 ELSE 3 END, CASE severity WHEN 'critical' THEN 0 WHEN 'high' THEN 1 WHEN 'medium' THEN 2 ELSE 3 END, code", cid, NULL, NULL, 300);
    {
        cJSON* r;
        cJSON_ArrayForEach(r, rows) {
            cJSON* o = cJSON_CreateObject();
            const char* rj = XuJStr(r, "refs_json");
            cJSON* refs = (rj && rj[0]) ? cJSON_Parse(rj) : NULL;
            cJSON_AddStringToObject(o, "id", XuJStr(r, "id"));
            cJSON_AddStringToObject(o, "case_id", XuJStr(r, "case_id"));
            cJSON_AddStringToObject(o, "code", XuJStr(r, "code"));
            cJSON_AddStringToObject(o, "dimension", XuJStr(r, "dimension"));
            cJSON_AddStringToObject(o, "severity", XuJStr(r, "severity"));
            cJSON_AddStringToObject(o, "title", XuJStr(r, "title"));
            cJSON_AddStringToObject(o, "detail", XuJStr(r, "detail"));
            cJSON_AddStringToObject(o, "suggestion", XuJStr(r, "suggestion"));
            if (!refs || !cJSON_IsArray(refs)) { if (refs) cJSON_Delete(refs); refs = cJSON_CreateArray(); }
            cJSON_AddItemToObject(o, "refs", refs);
            cJSON_AddStringToObject(o, "status", XuJStr(r, "status"));
            cJSON_AddStringToObject(o, "todo_id", XuJStr(r, "todo_id"));
            cJSON_AddStringToObject(o, "note", XuJStr(r, "note"));
            cJSON_AddStringToObject(o, "first_seen_at", XuJStr(r, "first_seen_at"));
            cJSON_AddStringToObject(o, "last_seen_at", XuJStr(r, "last_seen_at"));
            cJSON_AddItemToArray(arr, o);
        }
    }
    cJSON_Delete(rows);
    return arr;
}

static char* HExportReport(cJSON* args, const char* user) {
    const char* cin = XuJStr(args, "case_id");
    char* cid;
    char* comp;
    cJSON* compJ = NULL;
    char fn[128], stamp[32], at[32];
    char absPath[512] = "", relPath[256] = "", fileHash[65] = "";
    XuBuf b;
    time_t tt; struct tm tmv;
    if (!cin[0]) return XuFail("缺少 case_id");
    cid = XuResolveCaseId(cin);
    if (!cid) return XuFail("案件不存在");
    comp = XzHealthComputeJson(cid, user, 1);
    compJ = comp ? cJSON_Parse(comp) : NULL;
    if (!compJ || !XuJBool(compJ, "ok", 0)) { free(cid); free(comp); if (compJ) cJSON_Delete(compJ); return XuFail("体检计算失败"); }
    NowStr(at, sizeof(at));
    tt = time(NULL); localtime_s(&tmv, &tt);
    strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &tmv);
    _snprintf(fn, sizeof(fn), "health_%s.md", stamp);
    fn[sizeof(fn) - 1] = 0;
    XuBufInit(&b);
    XuBufAddF(&b, "# 案件健康度体检报告\n\n- 案件：%s（%s）\n- 案件ID：%s\n- 生成时间：%s\n- 体检得分：%.1f / 100（%s · %s）\n\n",
              XuJStr(compJ, "case_title"), XuJStr(compJ, "case_no"), cid, at,
              XuJNum(compJ, "score", 0), XuJStr(compJ, "grade"), XuJStr(compJ, "grade_label"));
    XuBufAdd(&b, "## 一、维度得分与计算依据\n\n| 维度 | 权重 | 得分 | 状态 | 计算依据 |\n|---|---|---|---|---|\n");
    {
        cJSON* dims = cJSON_GetObjectItemCaseSensitive(compJ, "dims");
        cJSON* d;
        cJSON_ArrayForEach(d, dims) {
            const char* stt = XuJStr(d, "status");
            XuBufAddF(&b, "| %s | %.0f | %.1f | %s | %s |\n", XuJStr(d, "name"), XuJNum(d, "weight", 0),
                      XuJNum(d, "score", 0), !strcmp(stt, "good") ? "良好" : (!strcmp(stt, "warn") ? "关注" : "风险"),
                      XuJStr(d, "detail"));
        }
    }
    XuBufAdd(&b, "\n## 二、问题清单与整改建议\n\n");
    {
        cJSON* issues = cJSON_GetObjectItemCaseSensitive(compJ, "issues");
        cJSON* it;
        int n = 0;
        if (issues && cJSON_IsArray(issues) && cJSON_GetArraySize(issues) > 0) {
            cJSON_ArrayForEach(it, issues) {
                n++;
                XuBufAddF(&b, "### %d. [%s] %s（%s）\n\n- 问题：%s\n- 建议：%s\n- 引用：", n, XuJStr(it, "severity"), XuJStr(it, "title"), XuJStr(it, "code"), XuJStr(it, "detail"), XuJStr(it, "suggestion"));
                {
                    cJSON* refs = cJSON_GetObjectItemCaseSensitive(it, "refs");
                    cJSON* rf; int first = 1;
                    cJSON_ArrayForEach(rf, refs) {
                        if (cJSON_IsString(rf)) { XuBufAddF(&b, "%s%s", first ? "" : ", ", rf->valuestring); first = 0; }
                    }
                }
                XuBufAdd(&b, "\n\n");
            }
        } else {
            XuBufAdd(&b, "暂无未解决问题。\n\n");
        }
    }
    XuBufAdd(&b, "## 三、说明\n\n本报告由犀照案件健康度引擎依据本机 SQLite 真实业务数据自动计算，公式与统计口径见各维度计算依据，结果供侦查管理参考。\n");
    Sha256Hex(b.p ? b.p : "", fileHash);
    if (!XuWriteExport("health", fn, b.p ? b.p : "", absPath, sizeof(absPath), relPath, sizeof(relPath))) {
        XuBufFree(&b);
        cJSON_Delete(compJ);
        free(comp);
        free(cid);
        return XuFail("报告文件写入失败（无法写入导出目录）");
    }
    Audit((user && user[0]) ? user : "admin", "HEALTH_EXPORT", "case", cid, fn);
    {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "format", "md");
        cJSON_AddStringToObject(o, "filename", fn);
        cJSON_AddStringToObject(o, "path", relPath);
        cJSON_AddStringToObject(o, "abs_path", absPath);
        cJSON_AddStringToObject(o, "sha256", fileHash);
        cJSON_AddStringToObject(o, "content", b.p ? b.p : "");
        cJSON_AddStringToObject(o, "case_id", cid);
        XuBufFree(&b);
        cJSON_Delete(compJ);
        free(comp);
        free(cid);
        return XuPrint(o);
    }
}

char* XzHealthAction(const char* name, cJSON* args, const char* user) {
    const char* u = (user && user[0]) ? user : "admin";
    if (!name || strncmp(name, "case.health.", 12) != 0) return NULL;
    if (!args) args = NULL;
    if (!g_db) return XuFail("数据库未就绪");
    HEnsureTables();

    if (!strcmp(name, "case.health.compute") || !strcmp(name, "case.health.report") || !strcmp(name, "case.health.check")) {
        const char* cin = XuJStr(args, "case_id");
        char* cid;
        char* r;
        if (!cin[0]) cin = XuJStr(args, "id");
        if (!cin[0]) return XuFail("缺少 case_id");
        cid = XuResolveCaseId(cin);
        if (!cid) return XuFail("案件不存在");
        r = XzHealthComputeJson(cid, u, 1);
        Audit(u, "HEALTH_COMPUTED", "case", cid, "健康度体检");
        free(cid);
        return r;
    }
    if (!strcmp(name, "case.health.get") || !strcmp(name, "case.health.latest")) {
        const char* cin = XuJStr(args, "case_id");
        const char* sid = XuJStr(args, "snapshot_id");
        char* cid;
        cJSON* row;
        if (!cin[0] && sid[0]) {
            char* c2 = DbScalar2("SELECT COALESCE(case_id,'') FROM health_snapshots WHERE id=?", sid, NULL);
            if (!c2 || !c2[0]) { free(c2); return XuFail("快照不存在"); }
            cid = c2;
        } else {
            if (!cin[0]) cin = XuJStr(args, "id");
            if (!cin[0]) return XuFail("缺少 case_id");
            cid = XuResolveCaseId(cin);
        }
        if (!cid || !cid[0]) { free(cid); return XuFail("案件不存在"); }
        if (sid[0]) row = XuQ1("SELECT * FROM health_snapshots WHERE id=? AND case_id=?", sid, cid, NULL);
        else row = XuQ1("SELECT * FROM health_snapshots WHERE case_id=? ORDER BY created_at DESC, rowid DESC LIMIT 1", cid, NULL, NULL);
        if (!row) {
            char* r = XzHealthComputeJson(cid, u, 1);
            Audit(u, "HEALTH_COMPUTED", "case", cid, "首次体检");
            free(cid);
            return r;
        }
        {
            cJSON* o = cJSON_CreateObject();
            cJSON* dims = cJSON_Parse(XuJStr(row, "dims_json"));
            cJSON* savedIss = cJSON_Parse(XuJStr(row, "issues_json"));
            cJSON* issues = HLoadIssues(cid, XuJStr(args, "issue_status"));
            cJSON* cur;
            /* 用当前问题状态补全/覆盖快照内的问题 */
            cJSON_AddBoolToObject(o, "ok", 1);
            cJSON_AddStringToObject(o, "case_id", cid);
            cJSON_AddStringToObject(o, "snapshot_id", XuJStr(row, "id"));
            cJSON_AddNumberToObject(o, "score", XuJNum(row, "score", 0));
            cJSON_AddStringToObject(o, "grade", XuJStr(row, "grade"));
            {
                const char* g = XuJStr(row, "grade");
                cJSON_AddStringToObject(o, "grade_label", !strcmp(g, "A") ? "优" : (!strcmp(g, "B") ? "良" : (!strcmp(g, "C") ? "待改进" : "风险高")));
            }
            cJSON_AddItemToObject(o, "dims", (dims && cJSON_IsArray(dims)) ? dims : cJSON_CreateArray());
            if (dims && !cJSON_IsArray(dims)) { cJSON_Delete(dims); dims = NULL; }
            cJSON_AddItemToObject(o, "issues", issues);
            cJSON_AddStringToObject(o, "created_at", XuJStr(row, "created_at"));
            cJSON_AddStringToObject(o, "formula", "总分 = Σ(维度得分 × 权重) / Σ权重；各维度公式与真实统计见 detail/metrics");
            cJSON_AddBoolToObject(o, "saved", 1);
            cJSON_AddBoolToObject(o, "from_snapshot", 1);
            (void)cur;
            if (savedIss) cJSON_Delete(savedIss);
            cJSON_Delete(row);
            free(cid);
            return XuPrint(o);
        }
    }
    if (!strcmp(name, "case.health.history")) {
        const char* cin = XuJStr(args, "case_id");
        int limit = XuJInt(args, "limit", 20);
        char* cid;
        cJSON* rows;
        cJSON* out;
        if (!cin[0]) return XuFail("缺少 case_id");
        cid = XuResolveCaseId(cin);
        if (!cid) return XuFail("案件不存在");
        if (limit < 1) limit = 1;
        if (limit > 100) limit = 100;
        {
            char sql[320];
            _snprintf(sql, sizeof(sql), "SELECT id,score,grade,created_by,created_at FROM health_snapshots WHERE case_id=? ORDER BY created_at DESC, rowid DESC LIMIT %d", limit);
            rows = XuQ(sql, cid, NULL, NULL, 0);
        }
        out = cJSON_CreateObject();
        cJSON_AddBoolToObject(out, "ok", 1);
        cJSON_AddStringToObject(out, "case_id", cid);
        cJSON_AddItemToObject(out, "history", rows);
        free(cid);
        return XuPrint(out);
    }
    if (!strcmp(name, "case.health.issues")) {
        const char* cin = XuJStr(args, "case_id");
        char* cid;
        cJSON* o;
        if (!cin[0]) return XuFail("缺少 case_id");
        cid = XuResolveCaseId(cin);
        if (!cid) return XuFail("案件不存在");
        o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "case_id", cid);
        cJSON_AddItemToObject(o, "issues", HLoadIssues(cid, XuJStr(args, "status")));
        free(cid);
        return XuPrint(o);
    }
    if (!strcmp(name, "case.health.todo")) {
        const char* iid = XuJStr(args, "issue_id");
        const char* cin = XuJStr(args, "case_id");
        int makeAll = XuJBool(args, "all", 0);
        char* cid = NULL;
        cJSON* rows = NULL;
        cJSON* done = cJSON_CreateArray();
        int created = 0;
        if (iid[0]) {
            cJSON* one = XuQ1("SELECT * FROM health_issues WHERE id=?", iid, NULL, NULL);
            if (!one) { cJSON_Delete(done); return XuFail("问题不存在"); }
            cid = _strdup(XuJStr(one, "case_id"));
            if (!cid) { cJSON_Delete(one); cJSON_Delete(done); return XuFail("内存不足"); }
            rows = cJSON_CreateArray();
            cJSON_AddItemToArray(rows, one);
        } else {
            if (!cin[0]) return XuFail("缺少 issue_id 或 case_id");
            cid = XuResolveCaseId(cin);
            if (!cid) return XuFail("案件不存在");
            if (makeAll || !iid[0]) {
                rows = XuQ("SELECT * FROM health_issues WHERE case_id=? AND status IN ('open','converted') ORDER BY CASE severity WHEN 'critical' THEN 0 WHEN 'high' THEN 1 WHEN 'medium' THEN 2 ELSE 3 END, code", cid, NULL, NULL, 0);
            }
        }
        if (rows) {
            cJSON* it;
            int guard = 0;
            cJSON_ArrayForEach(it, rows) {
                const char* hid = XuJStr(it, "id");
                char todoId[64], at[32], title[320], meta[400];
                if (guard++ >= 30) break;
                if (!strcmp(XuJStr(it, "status"), "converted") && XuJStr(it, "todo_id")[0]) {
                    cJSON* o2 = cJSON_CreateObject();
                    cJSON_AddStringToObject(o2, "issue_id", hid);
                    cJSON_AddStringToObject(o2, "todo_id", XuJStr(it, "todo_id"));
                    cJSON_AddBoolToObject(o2, "existed", 1);
                    cJSON_AddItemToArray(done, o2);
                    continue;
                }
                NowStr(at, sizeof(at));
                NewId("todo", todoId, sizeof(todoId));
                _snprintf(title, sizeof(title), "【整改】%s：%s", XuJStr(it, "title"), XuJStr(it, "suggestion"));
                title[sizeof(title) - 1] = 0;
                XuClipUtf8(title, sizeof(title), title, 290);
                _snprintf(meta, sizeof(meta), "{\"source\":\"health\",\"issue_id\":\"%s\",\"code\":\"%s\",\"reversible\":1}", hid, XuJStr(it, "code"));
                meta[sizeof(meta) - 1] = 0;
                {
                    const char* prio = !strcmp(XuJStr(it, "severity"), "critical") ? "1" : "2";
                    const char* ps[10];
                    ps[0] = todoId; ps[1] = cid; ps[2] = "health"; ps[3] = title; ps[4] = "pending";
                    ps[5] = prio; ps[6] = at; ps[7] = at; ps[8] = meta; ps[9] = NULL;
                    if (DbRun("INSERT INTO agent_todos(id,case_id,run_id,agent,title,status,priority,created_at,updated_at,meta_json) VALUES(?,?,'',?,?,?,?,?,?,?)", ps, 9)) {
                        DbRun("UPDATE health_issues SET status='converted',todo_id=?,updated_at=? WHERE id=?", (const char*[]){ todoId, at, hid }, 3);
                        created++;
                        {
                            cJSON* o2 = cJSON_CreateObject();
                            cJSON_AddStringToObject(o2, "issue_id", hid);
                            cJSON_AddStringToObject(o2, "todo_id", todoId);
                            cJSON_AddStringToObject(o2, "title", title);
                            cJSON_AddItemToArray(done, o2);
                        }
                        Audit(u, "HEALTH_TODO_CREATED", "case", cid, hid);
                    }
                }
            }
            cJSON_Delete(rows);
        }
        {
            cJSON* out = cJSON_CreateObject();
            cJSON_AddBoolToObject(out, "ok", 1);
            cJSON_AddStringToObject(out, "case_id", cid ? cid : "");
            cJSON_AddNumberToObject(out, "created", created);
            cJSON_AddItemToObject(out, "items", done);
            free(cid);
            return XuPrint(out);
        }
    }
    if (!strcmp(name, "case.health.ignore") || !strcmp(name, "case.health.reopen")) {
        const char* iid = XuJStr(args, "issue_id");
        char at[32];
        cJSON* row;
        const char* stt;
        if (!iid[0]) return XuFail("缺少 issue_id");
        row = XuQ1("SELECT id,case_id FROM health_issues WHERE id=?", iid, NULL, NULL);
        if (!row) return XuFail("问题不存在");
        NowStr(at, sizeof(at));
        stt = !strcmp(name, "case.health.ignore") ? "ignored" : "open";
        if (!DbRun("UPDATE health_issues SET status=?,note=?,resolved_at=?,updated_at=? WHERE id=?",
                   (const char*[]){ stt, XuJStr(args, "note"), !strcmp(stt, "open") ? "" : at, at, iid }, 5)) {
            cJSON_Delete(row);
            return XuFail("更新问题状态失败");
        }
        Audit(u, !strcmp(name, "case.health.ignore") ? "HEALTH_ISSUE_IGNORED" : "HEALTH_ISSUE_REOPENED", "health_issue", iid, XuJStr(row, "case_id"));
        {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddBoolToObject(o, "ok", 1);
            cJSON_AddStringToObject(o, "issue_id", iid);
            cJSON_AddStringToObject(o, "status", stt);
            cJSON_AddStringToObject(o, "case_id", XuJStr(row, "case_id"));
            cJSON_Delete(row);
            return XuPrint(o);
        }
    }
    if (!strcmp(name, "case.health.export")) return HExportReport(args, u);
    if (!strcmp(name, "case.health.delete")) {
        const char* sid = XuJStr(args, "snapshot_id");
        if (!sid[0]) sid = XuJStr(args, "id");
        if (!sid[0]) return XuFail("缺少 snapshot_id");
        {
            char* cid = DbScalar2("SELECT COALESCE(case_id,'') FROM health_snapshots WHERE id=?", sid, NULL);
            int ch = 0;
            if (!cid || !cid[0]) { free(cid); return XuFail("快照不存在"); }
            if (!DbRunEx("DELETE FROM health_snapshots WHERE id=?", (const char*[]){ sid }, 1, &ch) || ch <= 0) {
                free(cid); return XuFail("删除失败");
            }
            Audit(u, "HEALTH_SNAPSHOT_DELETED", "case", cid, sid);
            {
                cJSON* o = cJSON_CreateObject();
                cJSON_AddBoolToObject(o, "ok", 1);
                cJSON_AddStringToObject(o, "snapshot_id", sid);
                free(cid);
                return XuPrint(o);
            }
        }
    }
    return NULL;
}
