/* xz_actionsuggest.c - 犀照「今日行动建议」（只读 DB 汇总案件全景 + 大模型排序 + 真实依据 ref）
 *
 * 建议 HTTP 接入（主线程 agent_api.c）：POST /actions/suggest -> XzActionSuggest
 * 入口：char* XzActionSuggest(const char* req_json, char* err, int err_cap);
 * 请求：{"case_id":"可选：聚焦案件（id 或案号）","limit":10}
 *
 * 流程：
 *   1) 只读扫描真实 SQLite（DbLock + S.prepare_v2；绝不写库）：
 *      - deadlines：未完成且已逾期/30 天内即将到期的期限（按逾期优先、到期时间升序）
 *      - agent_todos：未完成待办（按优先级、更新时间）
 *      - health_issues：open/converted 的巡检问题（按严重度）
 *      - inquiry_clues：近期询问线索（PRAGMA 自适应取列，表不存在安全跳过）
 *      - cases：进行中/重点案件状态（可选 case_id 聚焦偏置时该案必含并优先）
 *      每类条目生成唯一 ref_id：deadline:<id>、todo:<id>、issue:<id>、clue:<id>、case:<id>。
 *      候选总量上限（MAX_CAND=80）与字符预算（<= 10000 字符）避免 prompt 过长；
 *      绝不读取 app_settings / users / auth_sessions 等密钥/敏感配置表。
 *   2) DB 未就绪 / 空库 / 聚焦案件不存在 -> ok:false + 中文错误码，绝不伪造。
 *   3) user prompt 仅包含今日日期、聚焦案件、limit、counts 与候选数据 JSON；
 *      system prompt 给出严格 JSON 契约与反幻觉约束（refs 必须逐字来自候选）。
 *      调用 AiJsonSimpleRoleMax("chat", focus_case_id 或 "", system, user, 4096, out, 64KB, ...)。
 *   4) 失败透明：LLM_UNAVAILABLE / LLM_INVALID_JSON / LLM_ERROR，不降级规则假装成功。
 *   5) C 侧校验模型返回：剥 ```json 围栏（容错提取首尾花括号）；refs 只保留候选池中逐字
 *      存在的 ref_id（去重）；某条无可追溯 refs 则整条丢弃；category/urgency 白名单归一；
 *      按 urgency 高>中>低 + 模型 priority 升序重排并重编 priority=1..N；最多 limit 条；
 *      截断 summary/notes；固定 requires_human_review=true。
 *
 * 兼容：C99 / OHOS clang（不出现多字节字符常量；仅普通 UTF-8 字符串字面量）。 */

#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "db.h"
#include "cJSON.h"
#include "ai.h"
#include "xz_actionsuggest.h"

#define MODEL_OUT_CAP     (64 * 1024)
#define MSG_CAP           1024
#define MAX_CAND          80
#define CAND_BYTE_BUDGET  8800
#define DEFAULT_LIMIT     8
#define MAX_LIMIT         15
#define MAX_ACTIONS_PARSE 40
#define MAX_REFS_PER      4
#define MAX_NOTES         6

/* 候选条目（字段均按 UTF-8 边界截断） */
typedef struct {
    char ref_id[128];
    char category[16];  /* deadline / todo / issue / clue / case */
    char title[160];
    char detail[280];
} Cand;

/* 候选统计下标 */
enum { CT_DEADLINE = 0, CT_TODO = 1, CT_ISSUE = 2, CT_CLUE = 3, CT_CASE = 4, CT_N };

/* 解析出的行动建议（规范化前） */
typedef struct {
    char title[260];
    char reason[620];
    char category[16];
    char urgency[12];
    int urgency_rank;   /* 0 high / 1 medium / 2 low */
    int raw_prio;       /* 模型给的 priority（缺省 999） */
    int order;
    int nrefs;
    char refs[MAX_REFS_PER][128];
} Action;

/* ================= 通用工具 ================= */
static void set_err(char* err, int err_cap, const char* msg) {
    if (err && err_cap > 0) snprintf(err, (size_t)err_cap, "%s", msg ? msg : "");
}

static char* err_json(const char* code, const char* msg, char* err, int err_cap) {
    cJSON* r;
    char* out;
    set_err(err, err_cap, msg);
    r = cJSON_CreateObject();
    if (!r) return NULL;
    cJSON_AddBoolToObject(r, "ok", 0);
    cJSON_AddStringToObject(r, "tool", "action_suggest");
    cJSON_AddStringToObject(r, "code", code ? code : "LLM_ERROR");
    cJSON_AddStringToObject(r, "message", msg ? msg : "未知错误");
    out = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return out;
}

static cJSON* obj_get(cJSON* o, const char* k) {
    return (o && cJSON_IsObject(o)) ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
}

static const char* jstr(cJSON* o, const char* k) {
    cJSON* v = obj_get(o, k);
    if (v && cJSON_IsString(v) && v->valuestring) return v->valuestring;
    return "";
}

/* UTF-8 安全截断 + 控制字符清洗：最多写 max_bytes 字节（保证不切坏汉字） */
static void clip_utf8(char* dst, size_t cap, const char* src, size_t max_bytes) {
    size_t i = 0, j = 0;
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src) return;
    if (max_bytes > cap - 1) max_bytes = cap - 1;
    while (src[i] && j < max_bytes) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x20 || c == 0x7f) {
            dst[j++] = ' ';
            i++;
            continue;
        }
        if (c < 0x80) {
            dst[j++] = (char)c;
            i++;
            continue;
        }
        {
            size_t need = 0, k;
            if ((c & 0xE0) == 0xC0) need = 2;
            else if ((c & 0xF0) == 0xE0) need = 3;
            else if ((c & 0xF8) == 0xF0) need = 4;
            else { i++; continue; }
            if (j + need > max_bytes) break;
            for (k = 1; k < need; k++) {
                unsigned char cc = (unsigned char)src[i + k];
                if (cc == 0 || (cc & 0xC0) != 0x80) break;
            }
            if (k < need) { i++; continue; }
            memcpy(dst + j, src + i, need);
            j += need;
            i += need;
        }
    }
    dst[j] = '\0';
}

static const char* txt_col(sqlite3_stmt* st, int idx) {
    const unsigned char* v = S.column_text(st, idx);
    return v ? (const char*)v : "";
}

static void sappend(char* buf, size_t cap, const char* s) {
    size_t n;
    if (!buf || cap == 0 || !s || !s[0]) return;
    n = strlen(buf);
    if (n + 1 >= cap) return;
    snprintf(buf + n, cap - n, "%s", s);
}

/* 去除首尾空白，UTF-8 安全截断；返回 1 表示结果非空 */
static int trim_copy(char* dst, size_t cap, const char* src, size_t max_bytes) {
    char tmp[4096];
    char* p;
    size_t n;
    if (!dst || cap == 0) return 0;
    dst[0] = '\0';
    if (!src) return 0;
    clip_utf8(tmp, sizeof(tmp), src, max_bytes < sizeof(tmp) - 1 ? max_bytes : sizeof(tmp) - 1);
    p = tmp;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    n = strlen(p);
    while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t' || p[n - 1] == '\r' || p[n - 1] == '\n')) p[--n] = '\0';
    if (!n) return 0;
    snprintf(dst, cap, "%s", p);
    return dst[0] ? 1 : 0;
}

static void today_str(char* out, int cap) {
    time_t t = time(NULL);
    struct tm tmv;
    if (out && cap > 0) out[0] = '\0';
    if (!out || cap <= 0) return;
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    {
        struct tm* p = localtime(&t);
        if (p) tmv = *p; else { memset(&tmv, 0, sizeof(tmv)); }
    }
#endif
    strftime(out, (size_t)cap, "%Y-%m-%d", &tmv);
}

/* ================= 候选池构建（只读） ================= */
static int table_exists_locked(const char* name) {
    sqlite3_stmt* st = NULL;
    int found = 0;
    if (!g_db || !name) return 0;
    if (S.prepare_v2(g_db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) found = 1;
        S.finalize(st);
    }
    return found;
}

static int col_exists_locked(const char* table, const char* col) {
    char sql[128];
    sqlite3_stmt* st = NULL;
    int found = 0;
    if (!g_db || !table || !col) return 0;
    snprintf(sql, sizeof(sql), "PRAGMA table_info(%s)", table);
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        while (S.step(st) == SQLITE_ROW) {
            const char* nm = txt_col(st, 1);
            if (nm && strcmp(nm, col) == 0) { found = 1; break; }
        }
        S.finalize(st);
    }
    return found;
}

static const char* pick_col_locked(const char* table, const char* const* names, int cnt) {
    int i;
    for (i = 0; i < cnt; i++) {
        if (col_exists_locked(table, names[i])) return names[i];
    }
    return NULL;
}

static int count_rows_locked(const char* table) {
    char sql[128];
    sqlite3_stmt* st = NULL;
    int n = 0;
    if (!g_db || !table) return 0;
    snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM %s", table);
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        if (S.step(st) == SQLITE_ROW) n = (int)S.column_int(st, 0);
        S.finalize(st);
    }
    return n;
}

/* 添加候选：返回 1 成功 / 0 跳过（重复或非法）/ -1 达到总量预算（调用方应停止该表遍历） */
static int cand_add(Cand* cands, int* n, int* used_bytes, int max, int budget,
                    const char* ref, const char* cat, const char* title, const char* detail) {
    char t[160], d[280];
    int cost, i;
    if (!cands || !n || !used_bytes || *n >= max) return -1;
    if (!ref || !ref[0]) return 0;
    for (i = 0; i < *n; i++) {
        if (strcmp(cands[i].ref_id, ref) == 0) return 0;
    }
    clip_utf8(t, sizeof(t), title, 150);
    clip_utf8(d, sizeof(d), detail, 240);
    if (!t[0]) snprintf(t, sizeof(t), "%s", (cat && cat[0]) ? cat : "entry");
    /* 估算序列化后 JSON 字符成本（键名/标点约 60 字节 + 各字段 UTF-8 字节 + 转义余量） */
    cost = 60 + (int)strlen(ref) + (int)strlen(cat ? cat : "") + (int)strlen(t) + (int)strlen(d) + (int)strlen(d) / 4;
    if (*used_bytes + cost > budget) return -1;
    memset(&cands[*n], 0, sizeof(cands[*n]));
    snprintf(cands[*n].ref_id, sizeof(cands[*n].ref_id), "%s", ref);
    snprintf(cands[*n].category, sizeof(cands[*n].category), "%s", cat ? cat : "");
    snprintf(cands[*n].title, sizeof(cands[*n].title), "%s", t);
    snprintf(cands[*n].detail, sizeof(cands[*n].detail), "%s", d);
    (*n)++;
    *used_bytes += cost;
    return 1;
}

/* 拼“案件 <案号或标题>；”前缀 */
static void append_case_label(char* buf, size_t cap, const char* case_no, const char* case_title, const char* case_id) {
    sappend(buf, cap, "案件 ");
    if (case_no && case_no[0]) sappend(buf, cap, case_no);
    else if (case_title && case_title[0]) sappend(buf, cap, case_title);
    else sappend(buf, cap, case_id && case_id[0] ? case_id : "未知");
    if (case_no && case_no[0] && case_title && case_title[0]) {
        sappend(buf, cap, " ");
        sappend(buf, cap, case_title);
    }
    sappend(buf, cap, "；");
}

/* 构建全局候选池（只读）。返回值：
 *   >=1 候选数
 *   -1  DB 未就绪
 *   -2  数据库为空 / 无任何可汇总记录
 *   -3  聚焦案件不存在（cases 非空但未匹配 case_id/case_no）
 * 输出 out_focus 为规范化后的真实聚焦案件 id（无则 ""）；out_counts(CT_N 项) 各类候选数量。 */
static int build_candidates(const char* focus_in, Cand* cands, int max, int budget,
                            char* out_focus, int out_focus_cap, int* out_counts) {
    int n = 0, used = 0, i;
    int cnt[CT_N];
    char real_focus[128] = "";
    char sql[1024];
    sqlite3_stmt* st = NULL;
    int cases_n = 0;
    for (i = 0; i < CT_N; i++) cnt[i] = 0;
    if (out_focus && out_focus_cap > 0) out_focus[0] = '\0';
    if (!g_db) return -1;

    DbLock();

    /* 0) 是否存在 cases 表 / 是否有任何数据 */
    if (!table_exists_locked("cases")) { DbUnlock(); return -2; }
    cases_n = count_rows_locked("cases");
    if (cases_n <= 0) {
        int any = count_rows_locked("deadlines") + count_rows_locked("health_issues") +
                  count_rows_locked("agent_todos") + count_rows_locked("inquiry_clues");
        if (any <= 0) { DbUnlock(); return -2; } /* 空库：无论是否给出聚焦案件均为 DB_EMPTY */
        /* cases 为空但其他表仍有记录：不提前返回，继续按空 cases 表收集期限/待办/问题/线索；
         * 若给出聚焦案件，会在下方因无法匹配任何案件而返回 -3。 */
    }

    /* 1) 聚焦案件解析（支持 id 或案号） */
    if (focus_in && focus_in[0]) {
        if (S.prepare_v2(g_db, "SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, focus_in, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, focus_in, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                const char* id = txt_col(st, 0);
                if (id[0]) snprintf(real_focus, sizeof(real_focus), "%s", id);
            }
            S.finalize(st);
            st = NULL;
        }
        if (!real_focus[0]) { DbUnlock(); return -3; }
    }
    if (out_focus && out_focus_cap > 0) snprintf(out_focus, (size_t)out_focus_cap, "%s", real_focus);
    {
        const char* f = real_focus; /* 无聚焦时为空串，不会匹配任何 case_id */

        /* 2) cases（进行中 / 重点 / 聚焦案件） */
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(case_no,''), COALESCE(title,''), COALESCE(status,''), COALESCE(severity,''), "
            "COALESCE(summary,''), COALESCE(occurred_at,''), COALESCE(owner,'') FROM cases "
            "WHERE (UPPER(COALESCE(status,'')) IN ('ACCEPTED','ACTIVE','IN_PROGRESS','OPEN','PENDING','REVIEW','SUPERVISED','ONGOING','INVESTIGATING') "
            "OR COALESCE(status,'') IN ('进行中','重点','在办') "
            "OR UPPER(COALESCE(severity,'')) IN ('HIGH','CRITICAL','URGENT') "
            "OR COALESCE(severity,'') IN ('重点','高') "
            "OR UPPER(id)=UPPER(?) OR COALESCE(case_no,'')=?) "
            "ORDER BY CASE WHEN UPPER(id)=UPPER(?) OR COALESCE(case_no,'')=? THEN 0 ELSE 1 END, "
            "CASE UPPER(COALESCE(status,'')) WHEN 'ACCEPTED' THEN 0 WHEN 'IN_PROGRESS' THEN 1 WHEN 'ACTIVE' THEN 2 "
            "WHEN 'OPEN' THEN 3 WHEN 'PENDING' THEN 4 ELSE 5 END, "
            "CASE UPPER(COALESCE(severity,'')) WHEN 'CRITICAL' THEN 0 WHEN 'HIGH' THEN 1 ELSE 2 END, "
            "COALESCE(created_at,'') DESC, id LIMIT 8", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, f, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, f, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 3, f, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 4, f, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                const char* id = txt_col(st, 0);
                const char* case_no = txt_col(st, 1);
                const char* title = txt_col(st, 2);
                const char* status = txt_col(st, 3);
                const char* sev = txt_col(st, 4);
                const char* summary = txt_col(st, 5);
                const char* occurred = txt_col(st, 6);
                const char* owner = txt_col(st, 7);
                char ref[192], det[600], tb[200];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "case:%s", id);
                det[0] = 0;
                if (case_no[0]) { sappend(det, sizeof(det), "案号 "); sappend(det, sizeof(det), case_no); sappend(det, sizeof(det), "；"); }
                if (status[0]) { sappend(det, sizeof(det), "状态 "); sappend(det, sizeof(det), status); sappend(det, sizeof(det), "；"); }
                if (sev[0]) { sappend(det, sizeof(det), "严重程度 "); sappend(det, sizeof(det), sev); sappend(det, sizeof(det), "；"); }
                if (owner[0]) { sappend(det, sizeof(det), "主办 "); sappend(det, sizeof(det), owner); sappend(det, sizeof(det), "；"); }
                if (occurred[0]) { sappend(det, sizeof(det), "发案 "); sappend(det, sizeof(det), occurred); sappend(det, sizeof(det), "；"); }
                if (summary[0]) { sappend(det, sizeof(det), "摘要 "); sappend(det, sizeof(det), summary); }
                if (title[0]) snprintf(tb, sizeof(tb), "%s", title);
                else if (case_no[0]) snprintf(tb, sizeof(tb), "%s", case_no);
                else snprintf(tb, sizeof(tb), "%s", id);
                ar = cand_add(cands, &n, &used, max, budget, ref, "case", tb, det);
                if (ar < 0) goto done;
                if (ar == 1) cnt[CT_CASE]++;
            }
            S.finalize(st);
            st = NULL;
        }

        /* 3) deadlines（未完成且已逾期 / 30 天内即将到期） */
        if (table_exists_locked("deadlines")) {
            if (S.prepare_v2(g_db,
                "SELECT d.id, COALESCE(d.case_id,''), COALESCE(d.node_type,''), COALESCE(d.due_at,''), COALESCE(d.status,''), "
                "COALESCE(d.legal_basis,''), COALESCE(c.title,''), COALESCE(c.case_no,''), "
                "CAST(ROUND(COALESCE(julianday(d.due_at)-julianday('now','localtime'),0)) AS INTEGER), "
                "CASE WHEN d.due_at < datetime('now','localtime') THEN 1 ELSE 0 END "
                "FROM deadlines d LEFT JOIN cases c ON c.id=d.case_id "
                "WHERE COALESCE(d.status,'') NOT IN ('DONE','CANCELLED','COMPLETED','CLOSED') "
                "AND COALESCE(d.due_at,'')<>'' AND d.due_at <= datetime('now','localtime','+30 days') "
                "ORDER BY CASE WHEN d.case_id=? THEN 0 ELSE 1 END, "
                "CASE WHEN d.due_at < datetime('now','localtime') THEN 0 ELSE 1 END, d.due_at ASC, d.id LIMIT 20",
                -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, f, -1, SQLITE_TRANSIENT);
                while (S.step(st) == SQLITE_ROW) {
                    const char* id = txt_col(st, 0);
                    const char* cid = txt_col(st, 1);
                    const char* node = txt_col(st, 2);
                    const char* due = txt_col(st, 3);
                    const char* status = txt_col(st, 4);
                    const char* basis = txt_col(st, 5);
                    const char* ctitle = txt_col(st, 6);
                    const char* cno = txt_col(st, 7);
                    int days = (int)S.column_int(st, 8);
                    int overdue = (int)S.column_int(st, 9);
                    char ref[192], det[700], tb[200], nb[96];
                    int ar;
                    if (!id[0]) continue;
                    snprintf(ref, sizeof(ref), "deadline:%s", id);
                    det[0] = 0;
                    append_case_label(det, sizeof(det), cno, ctitle, cid);
                    if (due[0]) { sappend(det, sizeof(det), "到期 "); sappend(det, sizeof(det), due); sappend(det, sizeof(det), "；"); }
                    if (overdue) {
                        if (days < 0) snprintf(nb, sizeof(nb), "已逾期 %d 天；", -days);
                        else snprintf(nb, sizeof(nb), "已到/超过到期时间；");
                    } else {
                        snprintf(nb, sizeof(nb), "剩余 %d 天；", days < 0 ? 0 : days);
                    }
                    sappend(det, sizeof(det), nb);
                    if (status[0]) { sappend(det, sizeof(det), "状态 "); sappend(det, sizeof(det), status); sappend(det, sizeof(det), "；"); }
                    if (basis[0]) { sappend(det, sizeof(det), "法律依据 "); sappend(det, sizeof(det), basis); sappend(det, sizeof(det), "；"); }
                    snprintf(tb, sizeof(tb), "%s", node[0] ? node : "期限内节点");
                    ar = cand_add(cands, &n, &used, max, budget, ref, "deadline", tb, det);
                    if (ar < 0) goto done;
                    if (ar == 1) cnt[CT_DEADLINE]++;
                }
                S.finalize(st);
                st = NULL;
            }
        }

        /* 4) agent_todos（未完成待办） */
        if (table_exists_locked("agent_todos") && col_exists_locked("agent_todos", "case_id") &&
            col_exists_locked("agent_todos", "title") && col_exists_locked("agent_todos", "status")) {
            if (S.prepare_v2(g_db,
                "SELECT t.id, COALESCE(t.case_id,''), COALESCE(t.title,''), COALESCE(t.status,''), COALESCE(t.priority,0), "
                "COALESCE(t.updated_at,''), COALESCE(c.title,''), COALESCE(c.case_no,'') "
                "FROM agent_todos t LEFT JOIN cases c ON c.id=t.case_id "
                "WHERE COALESCE(t.status,'') NOT IN ('done','cancelled','canceled','completed','closed') "
                "ORDER BY CASE WHEN t.case_id=? THEN 0 ELSE 1 END, COALESCE(t.priority,9) ASC, "
                "COALESCE(t.updated_at,'') DESC, t.id LIMIT 30", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, f, -1, SQLITE_TRANSIENT);
                while (S.step(st) == SQLITE_ROW) {
                    const char* id = txt_col(st, 0);
                    const char* cid = txt_col(st, 1);
                    const char* title = txt_col(st, 2);
                    const char* status = txt_col(st, 3);
                    int prio = (int)S.column_int(st, 4);
                    const char* updated = txt_col(st, 5);
                    const char* ctitle = txt_col(st, 6);
                    const char* cno = txt_col(st, 7);
                    char ref[192], det[600], tb[240], nb[64];
                    int ar;
                    if (!id[0]) continue;
                    snprintf(ref, sizeof(ref), "todo:%s", id);
                    det[0] = 0;
                    append_case_label(det, sizeof(det), cno, ctitle, cid);
                    if (status[0]) { sappend(det, sizeof(det), "状态 "); sappend(det, sizeof(det), status); sappend(det, sizeof(det), "；"); }
                    snprintf(nb, sizeof(nb), "优先级 P%d；", prio);
                    sappend(det, sizeof(det), nb);
                    if (updated[0]) { sappend(det, sizeof(det), "更新 "); sappend(det, sizeof(det), updated); }
                    snprintf(tb, sizeof(tb), "%s", title[0] ? title : "未命名待办");
                    ar = cand_add(cands, &n, &used, max, budget, ref, "todo", tb, det);
                    if (ar < 0) goto done;
                    if (ar == 1) cnt[CT_TODO]++;
                }
                S.finalize(st);
                st = NULL;
            }
        }

        /* 5) health_issues（open / converted 巡检问题） */
        if (table_exists_locked("health_issues")) {
            if (S.prepare_v2(g_db,
                "SELECT h.id, COALESCE(h.case_id,''), COALESCE(h.severity,''), COALESCE(h.title,''), COALESCE(h.detail,''), "
                "COALESCE(h.suggestion,''), COALESCE(h.status,''), COALESCE(h.dimension,''), COALESCE(c.title,''), COALESCE(c.case_no,'') "
                "FROM health_issues h LEFT JOIN cases c ON c.id=h.case_id "
                "WHERE COALESCE(h.status,'open') IN ('open','converted') "
                "ORDER BY CASE WHEN h.case_id=? THEN 0 ELSE 1 END, "
                "CASE h.severity WHEN 'critical' THEN 0 WHEN 'high' THEN 1 WHEN 'medium' THEN 2 ELSE 3 END, "
                "COALESCE(h.last_seen_at,'') DESC, h.id LIMIT 20", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, f, -1, SQLITE_TRANSIENT);
                while (S.step(st) == SQLITE_ROW) {
                    const char* id = txt_col(st, 0);
                    const char* cid = txt_col(st, 1);
                    const char* sev = txt_col(st, 2);
                    const char* title = txt_col(st, 3);
                    const char* detail = txt_col(st, 4);
                    const char* sug = txt_col(st, 5);
                    const char* status = txt_col(st, 6);
                    const char* dim = txt_col(st, 7);
                    const char* ctitle = txt_col(st, 8);
                    const char* cno = txt_col(st, 9);
                    char ref[192], det[700], tb[200];
                    int ar;
                    if (!id[0]) continue;
                    snprintf(ref, sizeof(ref), "issue:%s", id);
                    det[0] = 0;
                    append_case_label(det, sizeof(det), cno, ctitle, cid);
                    if (sev[0]) { sappend(det, sizeof(det), "严重度 "); sappend(det, sizeof(det), sev); sappend(det, sizeof(det), "；"); }
                    if (dim[0]) { sappend(det, sizeof(det), "维度 "); sappend(det, sizeof(det), dim); sappend(det, sizeof(det), "；"); }
                    if (status[0]) { sappend(det, sizeof(det), "状态 "); sappend(det, sizeof(det), status); sappend(det, sizeof(det), "；"); }
                    if (detail[0]) { sappend(det, sizeof(det), detail); sappend(det, sizeof(det), "；"); }
                    if (sug[0]) { sappend(det, sizeof(det), "建议 "); sappend(det, sizeof(det), sug); }
                    snprintf(tb, sizeof(tb), "%s", title[0] ? title : "巡检问题");
                    ar = cand_add(cands, &n, &used, max, budget, ref, "issue", tb, det);
                    if (ar < 0) goto done;
                    if (ar == 1) cnt[CT_ISSUE]++;
                }
                S.finalize(st);
                st = NULL;
            }
        }

        /* 6) inquiry_clues（近期询问线索；列不固定：PRAGMA 自适应，表不存在安全跳过） */
        if (table_exists_locked("inquiry_clues") && col_exists_locked("inquiry_clues", "case_id")) {
            static const char* const label_names[] = { "label", "title", "name", "kind", "content", "payload" };
            static const char* const mod_names[] = { "modality", "kind", "source" };
            const char* lcol = pick_col_locked("inquiry_clues", label_names, (int)(sizeof(label_names) / sizeof(label_names[0])));
            const char* mcol = pick_col_locked("inquiry_clues", mod_names, (int)(sizeof(mod_names) / sizeof(mod_names[0])));
            const char* kcol = col_exists_locked("inquiry_clues", "kind") ? "kind" : NULL;
            const char* pcol = col_exists_locked("inquiry_clues", "payload") ? "payload" : NULL;
            const char* tcol = col_exists_locked("inquiry_clues", "ts") ? "ts" : (col_exists_locked("inquiry_clues", "created_at") ? "created_at" : NULL);
            char id_expr[96], c_expr[96], l_expr[128], m_expr[128], k_expr[128], p_expr[128], t_expr[128], cf_expr[128];
            if (col_exists_locked("inquiry_clues", "id"))
                snprintf(id_expr, sizeof(id_expr), "COALESCE(CAST(id AS TEXT),'')");
            else
                snprintf(id_expr, sizeof(id_expr), "COALESCE(CAST(rowid AS TEXT),'')");
            snprintf(c_expr, sizeof(c_expr), "COALESCE(CAST(case_id AS TEXT),'')");
            if (lcol) snprintf(l_expr, sizeof(l_expr), "COALESCE(CAST(%s AS TEXT),'')", lcol);
            else snprintf(l_expr, sizeof(l_expr), "''");
            if (mcol) snprintf(m_expr, sizeof(m_expr), "COALESCE(CAST(%s AS TEXT),'')", mcol);
            else snprintf(m_expr, sizeof(m_expr), "''");
            if (kcol) snprintf(k_expr, sizeof(k_expr), "COALESCE(CAST(%s AS TEXT),'')", kcol);
            else snprintf(k_expr, sizeof(k_expr), "''");
            if (pcol) snprintf(p_expr, sizeof(p_expr), "COALESCE(CAST(%s AS TEXT),'')", pcol);
            else snprintf(p_expr, sizeof(p_expr), "''");
            if (tcol) snprintf(t_expr, sizeof(t_expr), "COALESCE(CAST(%s AS TEXT),'')", tcol);
            else snprintf(t_expr, sizeof(t_expr), "''");
            if (col_exists_locked("inquiry_clues", "confidence"))
                snprintf(cf_expr, sizeof(cf_expr), "COALESCE(CAST(confidence AS TEXT),'')");
            else
                snprintf(cf_expr, sizeof(cf_expr), "''");
            if (!tcol) {
                snprintf(sql, sizeof(sql),
                         "SELECT %s, %s, %s, %s, %s, %s, %s, %s FROM inquiry_clues "
                         "ORDER BY CASE WHEN case_id=? THEN 0 ELSE 1 END, rowid DESC LIMIT 12",
                         id_expr, c_expr, l_expr, m_expr, k_expr, p_expr, t_expr, cf_expr);
            } else {
                snprintf(sql, sizeof(sql),
                         "SELECT %s, %s, %s, %s, %s, %s, %s, %s FROM inquiry_clues "
                         "ORDER BY CASE WHEN case_id=? THEN 0 ELSE 1 END, %s DESC, rowid DESC LIMIT 12",
                         id_expr, c_expr, l_expr, m_expr, k_expr, p_expr, t_expr, cf_expr, t_expr);
            }
            if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, f, -1, SQLITE_TRANSIENT);
                while (S.step(st) == SQLITE_ROW) {
                    const char* id = txt_col(st, 0);
                    const char* cid = txt_col(st, 1);
                    const char* label = txt_col(st, 2);
                    const char* mod = txt_col(st, 3);
                    const char* kind = txt_col(st, 4);
                    const char* payload = txt_col(st, 5);
                    const char* ts = txt_col(st, 6);
                    const char* conf = txt_col(st, 7);
                    char ref[192], det[600], tb[160];
                    int ar;
                    if (!id[0]) continue;
                    snprintf(ref, sizeof(ref), "clue:%s", id);
                    det[0] = 0;
                    sappend(det, sizeof(det), "案件 ");
                    sappend(det, sizeof(det), cid[0] ? cid : "未知");
                    sappend(det, sizeof(det), "；");
                    if (mod[0]) { sappend(det, sizeof(det), "模态 "); sappend(det, sizeof(det), mod); sappend(det, sizeof(det), "；"); }
                    if (kind[0]) { sappend(det, sizeof(det), "类型 "); sappend(det, sizeof(det), kind); sappend(det, sizeof(det), "；"); }
                    if (payload[0]) { sappend(det, sizeof(det), payload); sappend(det, sizeof(det), "；"); }
                    if (ts[0]) { sappend(det, sizeof(det), "时间 "); sappend(det, sizeof(det), ts); sappend(det, sizeof(det), "；"); }
                    if (conf[0]) { sappend(det, sizeof(det), "置信度 "); sappend(det, sizeof(det), conf); }
                    if (label[0]) snprintf(tb, sizeof(tb), "%s", label);
                    else if (kind[0]) snprintf(tb, sizeof(tb), "%s", kind);
                    else snprintf(tb, sizeof(tb), "询问线索");
                    ar = cand_add(cands, &n, &used, max, budget, ref, "clue", tb, det);
                    if (ar < 0) goto done;
                    if (ar == 1) cnt[CT_CLUE]++;
                }
                S.finalize(st);
                st = NULL;
            }
        }
    }

done:
    if (st) { S.finalize(st); st = NULL; } /* cand_add 达上限提前跳出时释放未完成的语句 */
    DbUnlock();
    if (out_counts) for (i = 0; i < CT_N; i++) out_counts[i] = cnt[i];
    return n;
}

/* ================= 提示词 ================= */
static const char* const SYS_PROMPT =
    "你是「犀照」办案工作台助理，仅提供办案辅助，所有建议必须由办案人员人工复核。\n"
    "你会收到 date（今天日期）、可选 focus_case（聚焦案件 id，可能为空）、limit（最多行动条数）、"
    "counts（各类候选数量）以及从真实数据库只读汇总的候选条目 candidates。"
    "每个候选有唯一 ref_id 与 category（deadline 期限/todo 待办/issue 巡检问题/clue 询问线索/case 案件状态）、title、detail。\n"
    "\n"
    "任务：基于给定候选条目，按紧急度与重要性排序列出“今日应优先做的行动”。\n"
    "硬性约束（必须遵守，违反即无效）：\n"
    "- 只依据 candidates 中的真实条目；refs 必须逐字复制候选中的 ref_id，严禁编造、改写或猜测任何 ref_id。\n"
    "- 不得编造期限日期、案号、待办、法条、人员或证据；detail 中没有的日期/编号不要写进理由。\n"
    "- 若 focus_case 非空，优先围绕该案给出建议，但不得忽略其他案件已逾期/高危的事项。\n"
    "- 每条 top_actions 至少包含 1 个真实 refs；无法对应候选条目的行动不要输出。\n"
    "- urgency 取 high|medium|low：已逾期期限、critical/high 级别问题、明显紧迫的线索为 high；"
    "30 天内到期期限、未完成待办等按紧迫程度为 medium；其余为 low。\n"
    "- category 仅取 deadline|todo|evidence|clue|review|other；巡检问题/证据缺口归 review 或 evidence，"
    "期限归 deadline，待办归 todo，询问线索归 clue，案件整体状态归 other。\n"
    "- top_actions 按紧急度从高到低排列，最多 limit 条；没有紧迫事项就少给或给空数组，并在 summary 或 notes 中说明。\n"
    "- title 用简体中文且不超过 24 字，reason 用简体中文且不超过 60 字并说明为何今日优先（可引用候选中的关键事实）。\n"
    "- notes 给出 0~3 条简短提醒（如需人工核实的数据缺口）；summary 用 1~2 句中文总述。\n"
    "- 不输出有罪推定、法律定性/量刑结论或情绪测谎结论；只基于库内记录提出工作建议。\n"
    "\n"
    "输出必须是且仅是一个严格 JSON 对象（不要 Markdown 代码块，不要分析/思考过程，不要英文解释，不要注释，直接以 { 开头）；"
    "必须紧凑输出（不要缩进与多余换行），确保 JSON 完整闭合；schema 如下：\n"
    "{\"summary\":\"总述\",\"top_actions\":[{\"priority\":1,\"title\":\"行动标题\",\"reason\":\"中文理由\","
    "\"category\":\"deadline|todo|evidence|clue|review|other\",\"urgency\":\"high|medium|low\",\"refs\":[\"候选ref_id\"]}],"
    "\"notes\":[\"...\"]}\n";

/* user prompt：今日日期 + 聚焦案件 + limit + 统计 + 候选 JSON */
static char* build_user_prompt(const char* today, const char* focus, int limit,
                               const int* counts, const Cand* cands, int n) {
    cJSON* u = cJSON_CreateObject();
    cJSON* arr;
    cJSON* jc;
    char* s;
    int i;
    if (!u) return NULL;
    cJSON_AddStringToObject(u, "date", today ? today : "");
    cJSON_AddStringToObject(u, "focus_case", (focus && focus[0]) ? focus : "");
    cJSON_AddNumberToObject(u, "limit", limit);
    jc = cJSON_CreateObject();
    cJSON_AddNumberToObject(jc, "deadline", counts[CT_DEADLINE]);
    cJSON_AddNumberToObject(jc, "todo", counts[CT_TODO]);
    cJSON_AddNumberToObject(jc, "issue", counts[CT_ISSUE]);
    cJSON_AddNumberToObject(jc, "clue", counts[CT_CLUE]);
    cJSON_AddNumberToObject(jc, "case", counts[CT_CASE]);
    cJSON_AddItemToObject(u, "counts", jc);
    arr = cJSON_CreateArray();
    cJSON_AddItemToObject(u, "candidates", arr);
    for (i = 0; i < n; i++) {
        cJSON* o = cJSON_CreateObject();
        if (!o) continue;
        cJSON_AddStringToObject(o, "ref_id", cands[i].ref_id);
        cJSON_AddStringToObject(o, "category", cands[i].category);
        cJSON_AddStringToObject(o, "title", cands[i].title);
        cJSON_AddStringToObject(o, "detail", cands[i].detail);
        cJSON_AddItemToArray(arr, o);
    }
    s = cJSON_PrintUnformatted(u);
    cJSON_Delete(u);
    return s;
}

/* ================= 模型输出清洗/校验 ================= */
static char* trim_ws(char* s) {
    size_t n;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) s[--n] = '\0';
    return s;
}

/* 剥离 ``` / ```json 代码块围栏与首尾空白 */
static char* strip_code_fence(char* s) {
    char* p = trim_ws(s);
    if (strncmp(p, "```", 3) == 0) {
        char* nl = strchr(p, '\n');
        if (nl) p = nl + 1;
        else p = p + 3;
        p = trim_ws(p);
        {
            size_t n = strlen(p);
            if (n >= 3 && strcmp(p + n - 3, "```") == 0) {
                p[n - 3] = '\0';
                p = trim_ws(p);
            } else {
                char* last = NULL;
                char* q = p;
                while ((q = strstr(q, "```")) != NULL) { last = q; q += 3; }
                if (last) { *last = '\0'; p = trim_ws(p); }
            }
        }
    }
    return p;
}

/* 容错解析：先直接解析，失败则提取首 { 到末 } 的子串再解析 */
static cJSON* parse_model_json(char* cleaned) {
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

/* 小写副本（仅用于白名单匹配） */
static void lower_copy(char* dst, size_t cap, const char* src) {
    size_t i = 0;
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src) return;
    while (src[i] && i + 1 < cap) {
        char c = src[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        dst[i] = c;
        i++;
    }
    dst[i] = '\0';
}

/* category 白名单归一：deadline|todo|evidence|clue|review|other */
static void norm_category(const char* in, char* out, int cap) {
    char t[48];
    lower_copy(t, sizeof(t), in);
    {
        char* p = t;
        size_t n;
        while (*p == ' ' || *p == '\t') p++;
        n = strlen(p);
        while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t')) p[--n] = '\0';
        if (!strcmp(p, "deadline") || strstr(p, "deadline") || strstr(p, "期限")) { snprintf(out, (size_t)cap, "deadline"); return; }
        if (!strcmp(p, "todo") || strstr(p, "todo") || strstr(p, "待办")) { snprintf(out, (size_t)cap, "todo"); return; }
        if (!strcmp(p, "evidence") || strstr(p, "evidence") || strstr(p, "证据")) { snprintf(out, (size_t)cap, "evidence"); return; }
        if (!strcmp(p, "clue") || strstr(p, "clue") || strstr(p, "线索")) { snprintf(out, (size_t)cap, "clue"); return; }
        if (!strcmp(p, "review") || !strcmp(p, "issue") || !strcmp(p, "issues") || strstr(p, "review") ||
            strstr(p, "issue") || strstr(p, "health") || strstr(p, "inspect") || strstr(p, "review") ||
            strstr(p, "复核") || strstr(p, "巡检")) { snprintf(out, (size_t)cap, "review"); return; }
        snprintf(out, (size_t)cap, "other");
    }
}

/* urgency 白名单归一：high|medium|low；同时返回 rank（0/1/2） */
static int norm_urgency(const char* in, char* out, int cap) {
    char t[48];
    lower_copy(t, sizeof(t), in);
    {
        char* p = t;
        size_t n;
        while (*p == ' ' || *p == '\t') p++;
        n = strlen(p);
        while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t')) p[--n] = '\0';
        if (!strcmp(p, "high") || !strcmp(p, "critical") || !strcmp(p, "urgent") || !strcmp(p, "p0") ||
            strstr(p, "high") || strstr(p, "urgent") || strstr(p, "critical") || strstr(p, "紧急") || strstr(p, "高")) {
            snprintf(out, (size_t)cap, "high");
            return 0;
        }
        if (!strcmp(p, "low") || !strcmp(p, "info") || !strcmp(p, "minor") || !strcmp(p, "p3") ||
            strstr(p, "low") || strstr(p, "低")) {
            snprintf(out, (size_t)cap, "low");
            return 2;
        }
        snprintf(out, (size_t)cap, "medium");
        return 1;
    }
}

static int priority_of(cJSON* it) {
    cJSON* v = obj_get(it, "priority");
    int p = 999;
    if (!v) return 999;
    if (cJSON_IsNumber(v)) {
        p = (int)v->valuedouble;
    } else if (cJSON_IsString(v) && v->valuestring) {
        p = atoi(v->valuestring);
        if (p <= 0) {
            char low[32];
            lower_copy(low, sizeof(low), v->valuestring);
            if (strstr(low, "high") || strstr(low, "高")) p = 1;
            else if (strstr(low, "medium") || strstr(low, "中")) p = 2;
            else if (strstr(low, "low") || strstr(low, "低")) p = 3;
            else p = 999;
        }
    }
    if (p < 1 || p > 99) p = 999;
    return p;
}

/* 校验并组装成功响应 */
static char* build_response(const char* today, const int* counts, int cand_n,
                            const Cand* cands, int limit, cJSON* model) {
    Action* acts = NULL;
    int nact = 0, dropped = 0, i, j;
    cJSON* jta;
    cJSON* out = NULL;
    cJSON* jactions = NULL;
    cJSON* jnotes = NULL;
    cJSON* jcounts = NULL;
    char* result = NULL;
    int arr_cnt;

    acts = (Action*)calloc(MAX_ACTIONS_PARSE, sizeof(Action));
    if (!acts) return NULL;

    jta = obj_get(model, "top_actions");
    arr_cnt = (jta && cJSON_IsArray(jta)) ? cJSON_GetArraySize(jta) : 0;
    for (i = 0; i < arr_cnt && nact < MAX_ACTIONS_PARSE; i++) {
        cJSON* it = cJSON_GetArrayItem(jta, i);
        Action* a;
        cJSON* jrefs;
        int rc, k, rn;
        if (!it || !cJSON_IsObject(it)) continue;
        a = &acts[nact];
        memset(a, 0, sizeof(*a));
        /* refs：只保留候选池中逐字存在的 ref_id（去重，最多 MAX_REFS_PER 个） */
        jrefs = obj_get(it, "refs");
        if (!jrefs) jrefs = obj_get(it, "ref_ids");
        if (!jrefs) jrefs = obj_get(it, "ref");
        if (cJSON_IsString(jrefs) && jrefs->valuestring) {
            /* 允许单个字符串形式的 refs */
            cJSON* tmp = jrefs;
            jrefs = NULL;
            {
                int found = -1;
                for (k = 0; k < cand_n; k++) {
                    if (strcmp(cands[k].ref_id, tmp->valuestring) == 0) { found = k; break; }
                }
                if (found >= 0 && a->nrefs < MAX_REFS_PER) {
                    snprintf(a->refs[a->nrefs], sizeof(a->refs[0]), "%s", cands[found].ref_id);
                    a->nrefs++;
                }
            }
        } else if (jrefs && cJSON_IsArray(jrefs)) {
            rn = cJSON_GetArraySize(jrefs);
            for (k = 0; k < rn && a->nrefs < MAX_REFS_PER; k++) {
                cJSON* rv = cJSON_GetArrayItem(jrefs, k);
                const char* r = NULL;
                int found = -1, dup = 0, m;
                if (cJSON_IsString(rv) && rv->valuestring) r = rv->valuestring;
                else if (cJSON_IsObject(rv)) r = jstr(rv, "ref_id");
                if (!r || !r[0]) continue;
                for (m = 0; m < cand_n; m++) {
                    if (strcmp(cands[m].ref_id, r) == 0) { found = m; break; }
                }
                if (found < 0) continue; /* 模型编造/改写：丢弃 */
                for (m = 0; m < a->nrefs; m++) {
                    if (strcmp(a->refs[m], cands[found].ref_id) == 0) { dup = 1; break; }
                }
                if (dup) continue;
                snprintf(a->refs[a->nrefs], sizeof(a->refs[0]), "%s", cands[found].ref_id);
                a->nrefs++;
            }
        }
        if (a->nrefs == 0) { dropped++; continue; } /* 无可追溯引用：整条丢弃 */

        rc = trim_copy(a->title, sizeof(a->title), jstr(it, "title"), 220);
        if (!rc) rc = trim_copy(a->title, sizeof(a->title), jstr(it, "action"), 220);
        if (!rc) { dropped++; continue; }
        if (!trim_copy(a->reason, sizeof(a->reason), jstr(it, "reason"), 540)) {
            if (!trim_copy(a->reason, sizeof(a->reason), jstr(it, "why"), 540)) {
                /* 无理由：保留标题并以首个真实引用条目的标题作最小说明（不编造库外内容） */
                const char* base_title = "候选记录";
                for (k = 0; k < cand_n; k++) {
                    if (strcmp(cands[k].ref_id, a->refs[0]) == 0) { base_title = cands[k].title; break; }
                }
                snprintf(a->reason, sizeof(a->reason), "依据候选记录：%s", base_title);
            }
        }
        norm_category(jstr(it, "category"), a->category, (int)sizeof(a->category));
        a->urgency_rank = norm_urgency(jstr(it, "urgency"), a->urgency, (int)sizeof(a->urgency));
        a->raw_prio = priority_of(it);
        a->order = nact;
        nact++;
    }

    /* 排序：urgency 高>中>低 -> 模型 priority 升序 -> 原始顺序 */
    for (i = 1; i < nact; i++) {
        Action key = acts[i];
        j = i - 1;
        while (j >= 0) {
            int better = 0;
            if (acts[j].urgency_rank != key.urgency_rank) better = acts[j].urgency_rank > key.urgency_rank;
            else if (acts[j].raw_prio != key.raw_prio) better = acts[j].raw_prio > key.raw_prio;
            else better = acts[j].order > key.order;
            if (!better) break;
            acts[j + 1] = acts[j];
            j--;
        }
        acts[j + 1] = key;
    }
    if (nact > limit) nact = limit;

    out = cJSON_CreateObject();
    jactions = cJSON_CreateArray();
    jnotes = cJSON_CreateArray();
    jcounts = cJSON_CreateObject();
    if (!out || !jactions || !jnotes || !jcounts) goto fail;

    for (i = 0; i < nact; i++) {
        cJSON* o = cJSON_CreateObject();
        cJSON* ra = cJSON_CreateArray();
        if (!o || !ra) { if (o) cJSON_Delete(o); if (ra) cJSON_Delete(ra); goto fail; }
        cJSON_AddNumberToObject(o, "priority", i + 1);
        cJSON_AddStringToObject(o, "title", acts[i].title);
        cJSON_AddStringToObject(o, "reason", acts[i].reason);
        cJSON_AddStringToObject(o, "category", acts[i].category);
        cJSON_AddStringToObject(o, "urgency", acts[i].urgency);
        for (j = 0; j < acts[i].nrefs; j++) {
            cJSON_AddItemToArray(ra, cJSON_CreateString(acts[i].refs[j]));
        }
        cJSON_AddItemToObject(o, "refs", ra);
        cJSON_AddItemToArray(jactions, o);
    }

    {
        cJSON* jn = obj_get(model, "notes");
        int cnt = (jn && cJSON_IsArray(jn)) ? cJSON_GetArraySize(jn) : 0;
        int added = 0;
        for (i = 0; i < cnt && added < MAX_NOTES; i++) {
            cJSON* it = cJSON_GetArrayItem(jn, i);
            char nb[300];
            if (!it || !cJSON_IsString(it) || !it->valuestring || !it->valuestring[0]) continue;
            clip_utf8(nb, sizeof(nb), it->valuestring, 220);
            if (!nb[0]) continue;
            {
                cJSON* s = cJSON_CreateString(nb);
                if (s) { cJSON_AddItemToArray(jnotes, s); added++; }
            }
        }
        if (dropped > 0 && nact == 0) {
            cJSON_AddItemToArray(jnotes, cJSON_CreateString("模型给出的行动建议缺少候选中的真实引用，已全部丢弃；请人工核查或补充录入后再生成。"));
        }
    }

    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "tool", "action_suggest");
    cJSON_AddStringToObject(out, "date", today ? today : "");
    cJSON_AddNumberToObject(out, "candidate_count", cand_n);
    cJSON_AddNumberToObject(jcounts, "deadline", counts[CT_DEADLINE]);
    cJSON_AddNumberToObject(jcounts, "todo", counts[CT_TODO]);
    cJSON_AddNumberToObject(jcounts, "issue", counts[CT_ISSUE]);
    cJSON_AddNumberToObject(jcounts, "clue", counts[CT_CLUE]);
    cJSON_AddNumberToObject(jcounts, "case", counts[CT_CASE]);
    cJSON_AddItemToObject(out, "counts", jcounts);
    jcounts = NULL;
    cJSON_AddItemToObject(out, "top_actions", jactions);
    jactions = NULL;
    {
        char sum[1400];
        clip_utf8(sum, sizeof(sum), jstr(model, "summary"), 1100);
        cJSON_AddStringToObject(out, "summary", sum);
    }
    cJSON_AddItemToObject(out, "notes", jnotes);
    jnotes = NULL;
    cJSON_AddBoolToObject(out, "requires_human_review", 1);

    result = cJSON_PrintUnformatted(out);
fail:
    if (out) cJSON_Delete(out);
    if (jactions) cJSON_Delete(jactions);
    if (jnotes) cJSON_Delete(jnotes);
    if (jcounts) cJSON_Delete(jcounts);
    free(acts);
    return result;
}

/* ================= 入口 ================= */
char* XzActionSuggest(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* jcase = NULL;
    cJSON* jlim = NULL;
    char focus_in[136] = "";
    char real_focus[128] = "";
    char today[24] = "";
    int limit = DEFAULT_LIMIT;
    Cand* cands = NULL;
    int cand_n = 0;
    int counts[CT_N];
    char* user_prompt = NULL;
    char* model_out = NULL;
    char* cleaned = NULL;
    char* result = NULL;
    char merr[512] = "";
    char msg[MSG_CAP];
    int rc = 0;
    int i;

    for (i = 0; i < CT_N; i++) counts[i] = 0;
    if (err && err_cap > 0) err[0] = '\0';

    if (!req_json || !req_json[0])
        return err_json("BAD_REQUEST", "请求体为空", err, err_cap);
    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return err_json("BAD_REQUEST", "请求体不是合法 JSON 对象", err, err_cap);
    }
    jcase = obj_get(root, "case_id");
    if (jcase && !cJSON_IsNull(jcase)) {
        if (!cJSON_IsString(jcase)) {
            cJSON_Delete(root);
            return err_json("BAD_REQUEST", "case_id 必须为字符串", err, err_cap);
        }
        if (jcase->valuestring && jcase->valuestring[0]) {
            /* 聚焦案件可选；给出但空白视为未聚焦 */
            trim_copy(focus_in, sizeof(focus_in), jcase->valuestring, 128);
        }
    }
    jlim = obj_get(root, "limit");
    if (jlim && cJSON_IsNumber(jlim)) {
        limit = (int)jlim->valuedouble;
        if (limit < 1) limit = 1;
        if (limit > MAX_LIMIT) limit = MAX_LIMIT;
    }

    if (!g_db) {
        cJSON_Delete(root);
        return err_json("DB_UNAVAILABLE", "数据库未就绪：无法读取案件数据", err, err_cap);
    }

    today_str(today, (int)sizeof(today));

    /* 1) 只读汇总全局候选（含可选聚焦案件偏置） */
    cands = (Cand*)calloc((size_t)MAX_CAND, sizeof(Cand));
    if (!cands) {
        cJSON_Delete(root);
        return err_json("DB_UNAVAILABLE", "内存不足，无法构建行动候选池", err, err_cap);
    }
    cand_n = build_candidates(focus_in, cands, MAX_CAND, CAND_BYTE_BUDGET, real_focus,
                              (int)sizeof(real_focus), counts);
    if (cand_n == -1) {
        free(cands); cJSON_Delete(root);
        return err_json("DB_UNAVAILABLE", "数据库未就绪：无法读取案件数据", err, err_cap);
    }
    if (cand_n == -2) {
        free(cands); cJSON_Delete(root);
        return err_json("DB_EMPTY", "数据库为空：暂无案件、期限、待办、问题或线索记录", err, err_cap);
    }
    if (cand_n == -3) {
        free(cands); cJSON_Delete(root);
        snprintf(msg, sizeof(msg), "聚焦案件不存在：未在案件库中找到 case_id/案号 %s", focus_in);
        return err_json("BAD_REQUEST", msg, err, err_cap);
    }
    if (cand_n <= 0) {
        free(cands); cJSON_Delete(root);
        return err_json("DB_EMPTY", "暂无可汇总记录：未找到进行中/重点案件、临期期限、未完成待办或开放问题", err, err_cap);
    }
    if (cand_n > MAX_CAND) cand_n = MAX_CAND;

    /* 2) 模型配置检查：未配置直接透明失败，不降级编造 */
    if (!AiHasDeepSeek()) {
        snprintf(msg, sizeof(msg),
                 "大模型未配置：未配置 DeepSeek API Key%s，请在设置中配置大模型/DeepSeek 后重试。",
                 real_focus[0] ? "（已解析聚焦案件）" : "");
        free(cands); cJSON_Delete(root);
        return err_json("LLM_UNAVAILABLE", msg, err, err_cap);
    }

    /* 3) 构造 user prompt：日期 + 聚焦案件 + limit + counts + 候选数据 JSON */
    user_prompt = build_user_prompt(today, real_focus, limit, counts, cands, cand_n);
    if (!user_prompt) {
        free(cands); cJSON_Delete(root);
        return err_json("LLM_ERROR", "构造大模型请求失败（内存不足）", err, err_cap);
    }

    /* 4) 同步调用大模型（JSON 模式，role=chat，max_tokens=4096，输出 64KB） */
    model_out = (char*)malloc(MODEL_OUT_CAP);
    if (!model_out) {
        free(user_prompt); free(cands); cJSON_Delete(root);
        return err_json("LLM_ERROR", "内存不足", err, err_cap);
    }
    model_out[0] = '\0';
    rc = AiJsonSimpleRoleMax("chat", real_focus, SYS_PROMPT, user_prompt,
                             4096, model_out, MODEL_OUT_CAP, merr, (int)sizeof(merr));
    free(user_prompt);
    if (!rc) {
        if (!AiHasDeepSeek() || strstr(merr, "未配置")) {
            snprintf(msg, sizeof(msg),
                     "大模型未配置：%s（请在设置中配置大模型/DeepSeek 后重试）",
                     merr[0] ? merr : "未配置 DeepSeek API Key");
            free(model_out); free(cands); cJSON_Delete(root);
            return err_json("LLM_UNAVAILABLE", msg, err, err_cap);
        }
        snprintf(msg, sizeof(msg),
                 "调用大模型失败：%s（请检查网络连接，并在设置中配置大模型/DeepSeek 后重试）",
                 merr[0] ? merr : "未知错误");
        free(model_out); free(cands); cJSON_Delete(root);
        return err_json("LLM_ERROR", msg, err, err_cap);
    }

    /* 5) 解析模型返回（剥离 ```json / 首尾空白；容错提取首尾花括号） */
    cleaned = strip_code_fence(model_out);
    if (!cleaned[0]) {
        free(model_out); free(cands); cJSON_Delete(root);
        return err_json("LLM_INVALID_JSON",
                        "大模型返回内容为空，无法解析为行动建议；请确认大模型/DeepSeek 可用后重试。",
                        err, err_cap);
    }
    {
        cJSON* parsed = parse_model_json(cleaned);
        cJSON* jta;
        if (!parsed) {
            char snip[220] = "";
            clip_utf8(snip, sizeof(snip), cleaned, 180);
            snprintf(msg, sizeof(msg),
                     "大模型返回内容不是合法 JSON 对象，无法解析（可能被截断或格式不符）；"
                     "请在设置中确认大模型/DeepSeek 可用。返回摘要：%s",
                     snip[0] ? snip : "（空）");
            free(model_out); free(cands); cJSON_Delete(root);
            return err_json("LLM_INVALID_JSON", msg, err, err_cap);
        }
        jta = obj_get(parsed, "top_actions");
        if ((jta && !cJSON_IsArray(jta)) ||
            (!jta && !jstr(parsed, "summary")[0])) {
            cJSON_Delete(parsed);
            free(model_out); free(cands); cJSON_Delete(root);
            return err_json("LLM_INVALID_JSON",
                            "大模型返回 JSON 缺少 top_actions 数组（或内容为空），无法作为今日行动建议。",
                            err, err_cap);
        }
        /* 6) C 侧反幻觉校验（refs 白名单）+ 排序重编号 + 组装响应 */
        result = build_response(today, counts, cand_n, cands, limit, parsed);
        cJSON_Delete(parsed);
    }

    free(model_out);
    free(cands);
    cJSON_Delete(root);
    if (!result)
        return err_json("LLM_ERROR", "行动建议结果序列化失败（内存不足）", err, err_cap);
    return result;
}
