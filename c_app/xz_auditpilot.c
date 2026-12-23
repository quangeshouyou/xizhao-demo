/* xz_auditpilot.c - 犀照「案卷矛盾与缺口自动巡检」（C99 / SQLite 只读 + cJSON + 大模型）
 *
 * 建议 HTTP 接入（主线程 agent_api.c）：POST /audit/pilot -> XzAuditPilot
 * 入口：char* XzAuditPilot(const char* req_json, char* err, int err_cap);
 * 请求：{"case_id":"必填（案件 id 或案号）","focus":["evidence","deadline","consistency"]可选}
 *
 * 流程：
 *   1) 只读扫描该案件的真实 SQLite 记录（DbLock + S.prepare_v2；绝不写库、不读密钥）：
 *      案件字段、证据（含 hash/source/时间/保管链等字段存在性与保管链条数）、保管链、
 *      文书、期限、强制措施、人员、财物、涉案记忆、已有冲突记录、询问质检告警、
 *      现场世界/模型/标注/扫描会话摘要、case_events、 ingested_files、
 *      以及可用的多模态/言景线索（inquiry_clues、voice_analyses、多模态 memory_items 等，
 *      表不存在或无数据则跳过并在 data_notes 中注明）。
 *      每条候选有唯一 ref_id（如 evidence:<id>），字段截断，候选总数上限 120。
 *   2) 调用 AiJsonSimpleRoleMax("chat", case_id, system, user, 3000, out, 64KB, err, ecap)。
 *   3) 反幻觉规范化：剥离 ```json 围栏后容错解析；issues[].refs 只保留候选池中逐字存在的
 *      ref_id（去重）；issues 必须有至少一个有效引用，否则丢弃并计数；missing_items 的 refs
 *      同样过滤（可为空）；按 priority + severity 排序；补全缺省字段；程序维度自动附
 *      “按当地规范执行，待核实”；观察线索（clue/qc_alert）不得作为说谎/情绪结论；
 *      强制 requires_human_review=true。
 *   4) 失败透明：BAD_REQUEST / DB_UNAVAILABLE / CASE_NOT_FOUND / DB_EMPTY /
 *      LLM_UNAVAILABLE / LLM_INVALID_JSON / LLM_ERROR，不降级伪造结果。
 *
 * 兼容：C99 / OHOS clang（不出现多字节字符常量；仅普通 UTF-8 字符串字面量）。 */

#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdarg.h>
#include "db.h"
#include "cJSON.h"
#include "ai.h"
#include "xz_auditpilot.h"

#define MODEL_OUT_CAP    (64 * 1024)
#define MAX_CAND         120
#define MAX_REFS_PER     8
#define MAX_ISSUES       40
#define MAX_MISSING      30
#define MAX_TODOS        24

/* 各类候选上限（控制 prompt 长度；先重要后次要，满额后后续类别跳过） */
#define CAP_EVIDENCE     16
#define CAP_DOCUMENT     12
#define CAP_DEADLINE     10
#define CAP_MEASURE      6
#define CAP_CONFLICT     8
#define CAP_QC           6
#define CAP_INTERVIEW    3
#define CAP_CLUE         10
#define CAP_WORLD        2
#define CAP_MODEL        4
#define CAP_ANNOT        10
#define CAP_SCAN         3
#define CAP_EVENT        10
#define CAP_PERSON       6
#define CAP_PROPERTY     6
#define CAP_INGEST       6
#define CAP_VOICE        4
#define CAP_MEMMULTI     4
#define CAP_EVITEM       4
#define CAP_CAPTURE      2
#define CAP_SURVEIL      4
#define CAP_CMEMORY      5

typedef struct {
    char ref_id[192];
    char type[24];
} CRef;

typedef struct {
    CRef refs[MAX_CAND];
    int n;
} Pool;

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
    cJSON_AddStringToObject(r, "tool", "audit_pilot");
    cJSON_AddStringToObject(r, "code", code ? code : "LLM_ERROR");
    cJSON_AddStringToObject(r, "message", msg ? msg : "未知错误");
    cJSON_AddStringToObject(r, "error", msg ? msg : "未知错误");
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

/* 多字段回退取字符串 */
static const char* jstr_any(cJSON* o, const char* k1, const char* k2, const char* k3) {
    const char* s = jstr(o, k1);
    if (s && s[0]) return s;
    s = jstr(o, k2);
    if (s && s[0]) return s;
    s = jstr(o, k3);
    if (s && s[0]) return s;
    return "";
}

/* UTF-8 安全截断 + 控制字符清洗 */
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

static void trim_copy(char* dst, size_t cap, const char* src) {
    size_t n;
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src) return;
    while (*src == ' ' || *src == '\t' || *src == '\r' || *src == '\n') src++;
    n = strlen(src);
    while (n > 0 && (src[n - 1] == ' ' || src[n - 1] == '\t' || src[n - 1] == '\r' || src[n - 1] == '\n')) n--;
    if (n > cap - 1) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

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

static const char* txt_col(sqlite3_stmt* st, int idx) {
    const unsigned char* v = S.column_text(st, idx);
    return v ? (const char*)v : "";
}

/* ================= 候选池 ================= */
static int pool_find(const Pool* p, const char* ref) {
    int i;
    if (!p || !ref || !ref[0]) return -1;
    for (i = 0; i < p->n; i++) {
        if (strcmp(p->refs[i].ref_id, ref) == 0) return i;
    }
    return -1;
}

/* 新建候选并登记到池；池满/重复/内存不足返回 NULL（调用方应跳过该条） */
static cJSON* cand_new(cJSON* arr, Pool* pool, const char* ref_id, const char* type) {
    cJSON* o;
    if (!arr || !pool || pool->n >= MAX_CAND) return NULL;
    if (!ref_id || !ref_id[0]) return NULL;
    if (pool_find(pool, ref_id) >= 0) return NULL;
    o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddStringToObject(o, "ref_id", ref_id);
    cJSON_AddStringToObject(o, "type", type ? type : "record");
    cJSON_AddItemToArray(arr, o);
    memset(&pool->refs[pool->n], 0, sizeof(CRef));
    snprintf(pool->refs[pool->n].ref_id, sizeof(pool->refs[pool->n].ref_id), "%s", ref_id);
    snprintf(pool->refs[pool->n].type, sizeof(pool->refs[pool->n].type), "%s", type ? type : "record");
    pool->n++;
    return o;
}

/* 向候选对象添加截断后的字符串字段 */
static void add_s(cJSON* o, const char* k, const char* v, size_t max_bytes) {
    char tmp[2048];
    if (!o) return;
    if (max_bytes > sizeof(tmp) - 1) max_bytes = sizeof(tmp) - 1;
    clip_utf8(tmp, sizeof(tmp), v ? v : "", max_bytes);
    cJSON_AddStringToObject(o, k, tmp);
}

static void add_b(cJSON* o, const char* k, int v) {
    if (o) cJSON_AddBoolToObject(o, k, v ? 1 : 0);
}

static void note_add(cJSON* notes, const char* fmt, ...) {
    char tmp[512];
    va_list ap;
    if (!notes || !fmt) return;
    va_start(ap, fmt);
    _vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    tmp[sizeof(tmp) - 1] = 0;
    if (tmp[0]) cJSON_AddItemToArray(notes, cJSON_CreateString(tmp));
}

/* ================= 只读 DB 辅助（调用方持有 DbLock） ================= */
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
    char sql[160];
    sqlite3_stmt* st = NULL;
    int found = 0;
    if (!g_db || !table || !col) return 0;
    _snprintf(sql, sizeof(sql), "PRAGMA table_info(%s)", table);
    sql[sizeof(sql) - 1] = 0;
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        while (S.step(st) == SQLITE_ROW) {
            const char* nm = txt_col(st, 1);
            if (nm && strcmp(nm, col) == 0) { found = 1; break; }
        }
        S.finalize(st);
    }
    return found;
}

static int table_has_case(const char* table) {
    return table_exists_locked(table) && col_exists_locked(table, "case_id");
}

/* 追加 "COALESCE(CAST(col AS TEXT),'')" 或 '' 到 SELECT 列表（列名来自静态白名单） */
static void app_col(char* sql, size_t cap, const char* table, const char* col) {
    char part[128];
    if (col_exists_locked(table, col))
        _snprintf(part, sizeof(part), ",COALESCE(CAST(%s AS TEXT),'')", col);
    else
        _snprintf(part, sizeof(part), ",''");
    part[sizeof(part) - 1] = 0;
    if (strlen(sql) + strlen(part) < cap) strcat(sql, part);
}

/* ================= 各类候选采集（只读） ================= */

static void add_case_row(cJSON* arr, Pool* pool, const char* cid) {
    sqlite3_stmt* st = NULL;
    char sql[512];
    static const char* const cols[] = {
        "case_no", "title", "type", "status", "severity", "owner", "summary", "occurred_at", "created_at"
    };
    int i;
    _snprintf(sql, sizeof(sql), "SELECT COALESCE(CAST(id AS TEXT),'')");
    sql[sizeof(sql) - 1] = 0;
    for (i = 0; i < 9; i++) app_col(sql, sizeof(sql), "cases", cols[i]);
    strncat(sql, " FROM cases WHERE id=? LIMIT 1", sizeof(sql) - strlen(sql) - 1);
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) return;
    S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
    if (S.step(st) == SQLITE_ROW) {
        char ref[192];
        cJSON* o;
        _snprintf(ref, sizeof(ref), "case:%s", cid);
        ref[sizeof(ref) - 1] = 0;
        o = cand_new(arr, pool, ref, "case");
        if (o) {
            cJSON_AddStringToObject(o, "case_id", cid);
            add_s(o, "case_no", txt_col(st, 1), 64);
            add_s(o, "title", txt_col(st, 2), 140);
            add_s(o, "case_type", txt_col(st, 3), 32);
            add_s(o, "status", txt_col(st, 4), 32);
            add_s(o, "severity", txt_col(st, 5), 24);
            add_s(o, "owner", txt_col(st, 6), 64);
            add_s(o, "summary", txt_col(st, 7), 300);
            add_s(o, "occurred_at", txt_col(st, 8), 32);
            add_s(o, "created_at", txt_col(st, 9), 32);
        }
    }
    S.finalize(st);
}

typedef struct { char eid[128]; int cnt; int miss; } CustStat;

static void add_evidence(cJSON* arr, Pool* pool, cJSON* notes, const char* cid) {
    sqlite3_stmt* st = NULL;
    char sql[768];
    static const char* const cols[] = { "code", "type", "status", "source", "hash", "description", "collected_at" };
    int have[7], i, n = 0;
    CustStat cust[64];
    int cust_n = 0;
    if (!table_has_case("evidence") || !col_exists_locked("evidence", "id")) return;
    for (i = 0; i < 7; i++) have[i] = col_exists_locked("evidence", cols[i]);
    _snprintf(sql, sizeof(sql), "SELECT COALESCE(CAST(id AS TEXT),'')");
    sql[sizeof(sql) - 1] = 0;
    for (i = 0; i < 7; i++) app_col(sql, sizeof(sql), "evidence", cols[i]);
    strncat(sql, " FROM evidence WHERE case_id=? ORDER BY rowid DESC LIMIT 150", sizeof(sql) - strlen(sql) - 1);

    /* 保管链统计（若表/列存在） */
    if (table_exists_locked("evidence_custody") && col_exists_locked("evidence_custody", "evidence_id")) {
        sqlite3_stmt* cs = NULL;
        int has_hash = col_exists_locked("evidence_custody", "hash");
        const char* csql = has_hash
            ? "SELECT COALESCE(evidence_id,''),COUNT(*),SUM(CASE WHEN COALESCE(hash,'')='' THEN 1 ELSE 0 END) FROM evidence_custody GROUP BY evidence_id LIMIT 200"
            : "SELECT COALESCE(evidence_id,''),COUNT(*),0 FROM evidence_custody GROUP BY evidence_id LIMIT 200";
        if (S.prepare_v2(g_db, csql, -1, &cs, NULL) == SQLITE_OK) {
            while (S.step(cs) == SQLITE_ROW && cust_n < 64) {
                memset(&cust[cust_n], 0, sizeof(CustStat));
                snprintf(cust[cust_n].eid, sizeof(cust[cust_n].eid), "%s", txt_col(cs, 0));
                cust[cust_n].cnt = S.column_int(cs, 1);
                cust[cust_n].miss = S.column_int(cs, 2);
                cust_n++;
            }
            S.finalize(cs);
        }
    } else {
        note_add(notes, "evidence_custody 表不存在：无法核对保管链条数与哈希完整性");
    }

    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW && n < CAP_EVIDENCE) {
            const char* eid = txt_col(st, 0);
            const char* v[7];
            char ref[192];
            cJSON* o;
            int k, cidx;
            if (!eid[0]) continue;
            for (i = 0; i < 7; i++) v[i] = txt_col(st, i + 1);
            _snprintf(ref, sizeof(ref), "evidence:%s", eid);
            ref[sizeof(ref) - 1] = 0;
            o = cand_new(arr, pool, ref, "evidence");
            if (!o) break;
            cJSON_AddStringToObject(o, "id", eid);
            add_s(o, "code", v[0], 48);
            add_s(o, "evidence_type", v[1], 32);
            add_s(o, "status", v[2], 32);
            add_s(o, "source", v[3], 72);
            add_s(o, "description", v[5], 200);
            add_s(o, "collected_at", v[6], 32);
            add_b(o, "has_hash", have[4] && v[4][0] != 0);
            add_b(o, "has_source", have[3] && v[3][0] != 0);
            add_b(o, "has_time", have[6] && v[6][0] != 0);
            add_b(o, "has_description", have[5] && v[5][0] != 0);
            if (have[4] && v[4][0]) {
                char hp[20];
                clip_utf8(hp, sizeof(hp), v[4], 12);
                cJSON_AddStringToObject(o, "hash_prefix", hp);
            }
            cidx = -1;
            for (k = 0; k < cust_n; k++) if (strcmp(cust[k].eid, eid) == 0) { cidx = k; break; }
            cJSON_AddNumberToObject(o, "custody_events", cidx >= 0 ? cust[cidx].cnt : 0);
            cJSON_AddNumberToObject(o, "custody_hash_missing", cidx >= 0 ? cust[cidx].miss : 0);
            n++;
        }
        S.finalize(st);
    }
    if (n == 0) note_add(notes, "evidence 表中本案无证据记录");
}

static void add_documents(cJSON* arr, Pool* pool, cJSON* notes, const char* cid) {
    sqlite3_stmt* st = NULL;
    char sql[640];
    static const char* const cols[] = { "type", "title", "status", "content", "version", "seal_hash", "created_at" };
    int i, n = 0;
    if (!table_has_case("documents") || !col_exists_locked("documents", "id")) return;
    _snprintf(sql, sizeof(sql), "SELECT COALESCE(CAST(id AS TEXT),'')");
    sql[sizeof(sql) - 1] = 0;
    for (i = 0; i < 7; i++) app_col(sql, sizeof(sql), "documents", cols[i]);
    strncat(sql, " FROM documents WHERE case_id=? ORDER BY rowid DESC LIMIT 150", sizeof(sql) - strlen(sql) - 1);
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW && n < CAP_DOCUMENT) {
            const char* did = txt_col(st, 0);
            const char* content = txt_col(st, 4);
            char ref[192];
            cJSON* o;
            if (!did[0]) continue;
            _snprintf(ref, sizeof(ref), "document:%s", did);
            ref[sizeof(ref) - 1] = 0;
            o = cand_new(arr, pool, ref, "document");
            if (!o) break;
            cJSON_AddStringToObject(o, "id", did);
            add_s(o, "doc_type", txt_col(st, 1), 40);
            add_s(o, "title", txt_col(st, 2), 120);
            add_s(o, "status", txt_col(st, 3), 24);
            add_s(o, "content_snippet", content, 180);
            cJSON_AddNumberToObject(o, "content_len", (double)strlen(content));
            add_s(o, "version", txt_col(st, 5), 12);
            add_b(o, "has_seal_hash", txt_col(st, 6)[0] != 0);
            add_s(o, "created_at", txt_col(st, 7), 32);
            n++;
        }
        S.finalize(st);
    }
    if (n == 0) note_add(notes, "documents 表中本案无文书记录");
}

static void add_deadlines(cJSON* arr, Pool* pool, cJSON* notes, const char* cid) {
    sqlite3_stmt* st = NULL;
    char sql[1024];
    int has_measure = col_exists_locked("deadlines", "measure_id");
    int has_node = col_exists_locked("deadlines", "node_type");
    int has_due = col_exists_locked("deadlines", "due_at");
    int has_status = col_exists_locked("deadlines", "status");
    int has_basis = col_exists_locked("deadlines", "legal_basis");
    int n = 0;
    if (!table_has_case("deadlines") || !col_exists_locked("deadlines", "id")) return;
    _snprintf(sql, sizeof(sql), "SELECT COALESCE(CAST(id AS TEXT),'')");
    sql[sizeof(sql) - 1] = 0;
    app_col(sql, sizeof(sql), "deadlines", "node_type");
    app_col(sql, sizeof(sql), "deadlines", "due_at");
    app_col(sql, sizeof(sql), "deadlines", "status");
    app_col(sql, sizeof(sql), "deadlines", "legal_basis");
    app_col(sql, sizeof(sql), "deadlines", "measure_id");
    if (has_due && has_status) {
        strncat(sql, ",CASE WHEN COALESCE(status,'') NOT IN ('DONE','CANCELLED','COMPLETED','CLOSED') AND COALESCE(due_at,'')<>'' AND due_at < datetime('now','localtime') THEN 1 ELSE 0 END", sizeof(sql) - strlen(sql) - 1);
        strncat(sql, ",CASE WHEN COALESCE(status,'') NOT IN ('DONE','CANCELLED','COMPLETED','CLOSED') AND COALESCE(due_at,'')<>'' AND due_at >= datetime('now','localtime') AND due_at <= datetime('now','localtime','+7 days') THEN 1 ELSE 0 END", sizeof(sql) - strlen(sql) - 1);
    } else {
        strncat(sql, ",0,0", sizeof(sql) - strlen(sql) - 1);
    }
    strncat(sql, " FROM deadlines WHERE case_id=? ORDER BY COALESCE(due_at,''), id LIMIT 100", sizeof(sql) - strlen(sql) - 1);
    (void)has_measure; (void)has_node; (void)has_basis;
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW && n < CAP_DEADLINE) {
            const char* did = txt_col(st, 0);
            char ref[192];
            cJSON* o;
            if (!did[0]) continue;
            _snprintf(ref, sizeof(ref), "deadline:%s", did);
            ref[sizeof(ref) - 1] = 0;
            o = cand_new(arr, pool, ref, "deadline");
            if (!o) break;
            cJSON_AddStringToObject(o, "id", did);
            add_s(o, "node_type", txt_col(st, 1), 60);
            add_s(o, "due_at", txt_col(st, 2), 32);
            add_s(o, "status", txt_col(st, 3), 24);
            add_s(o, "legal_basis", txt_col(st, 4), 80);
            add_s(o, "measure_id", txt_col(st, 5), 64);
            add_b(o, "overdue", S.column_int(st, 6) != 0);
            add_b(o, "due_soon_7d", S.column_int(st, 7) != 0);
            n++;
        }
        S.finalize(st);
    }
    if (n == 0) note_add(notes, "deadlines 表中本案无期限节点记录");
}

static void add_measures(cJSON* arr, Pool* pool, const char* cid) {
    sqlite3_stmt* st = NULL;
    char sql[512];
    int n = 0;
    if (!table_has_case("measures") || !col_exists_locked("measures", "id")) return;
    _snprintf(sql, sizeof(sql), "SELECT COALESCE(CAST(id AS TEXT),'')");
    sql[sizeof(sql) - 1] = 0;
    app_col(sql, sizeof(sql), "measures", "type");
    app_col(sql, sizeof(sql), "measures", "status");
    app_col(sql, sizeof(sql), "measures", "start_at");
    app_col(sql, sizeof(sql), "measures", "legal_basis");
    app_col(sql, sizeof(sql), "measures", "person_id");
    strncat(sql, " FROM measures WHERE case_id=? ORDER BY rowid DESC LIMIT 50", sizeof(sql) - strlen(sql) - 1);
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW && n < CAP_MEASURE) {
            const char* mid = txt_col(st, 0);
            char ref[192];
            cJSON* o;
            if (!mid[0]) continue;
            _snprintf(ref, sizeof(ref), "measure:%s", mid);
            ref[sizeof(ref) - 1] = 0;
            o = cand_new(arr, pool, ref, "measure");
            if (!o) break;
            cJSON_AddStringToObject(o, "id", mid);
            add_s(o, "measure_type", txt_col(st, 1), 60);
            add_s(o, "status", txt_col(st, 2), 24);
            add_s(o, "start_at", txt_col(st, 3), 32);
            add_s(o, "legal_basis", txt_col(st, 4), 80);
            add_s(o, "person_id", txt_col(st, 5), 64);
            n++;
        }
        S.finalize(st);
    }
}

static void add_conflicts(cJSON* arr, Pool* pool, cJSON* notes, const char* cid) {
    int n = 0;
    sqlite3_stmt* st = NULL;
    char sql[640];
    if (table_has_case("memory_conflicts") && col_exists_locked("memory_conflicts", "id")) {
        _snprintf(sql, sizeof(sql), "SELECT COALESCE(CAST(id AS TEXT),'')");
        sql[sizeof(sql) - 1] = 0;
        app_col(sql, sizeof(sql), "memory_conflicts", "key");
        app_col(sql, sizeof(sql), "memory_conflicts", "field");
        app_col(sql, sizeof(sql), "memory_conflicts", "value_a");
        app_col(sql, sizeof(sql), "memory_conflicts", "value_b");
        app_col(sql, sizeof(sql), "memory_conflicts", "status");
        app_col(sql, sizeof(sql), "memory_conflicts", "resolution");
        strncat(sql, " FROM memory_conflicts WHERE case_id=? ORDER BY rowid DESC LIMIT 30", sizeof(sql) - strlen(sql) - 1);
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && n < CAP_CONFLICT) {
                const char* xid = txt_col(st, 0);
                char ref[192];
                cJSON* o;
                if (!xid[0]) continue;
                _snprintf(ref, sizeof(ref), "conflict:%s", xid);
                ref[sizeof(ref) - 1] = 0;
                o = cand_new(arr, pool, ref, "conflict");
                if (!o) break;
                cJSON_AddStringToObject(o, "id", xid);
                add_s(o, "key", txt_col(st, 1), 80);
                add_s(o, "field", txt_col(st, 2), 60);
                add_s(o, "value_a", txt_col(st, 3), 120);
                add_s(o, "value_b", txt_col(st, 4), 120);
                add_s(o, "status", txt_col(st, 5), 24);
                add_s(o, "resolution", txt_col(st, 6), 100);
                n++;
            }
            S.finalize(st);
        }
    }
    if (table_has_case("kg_conflicts") && col_exists_locked("kg_conflicts", "id")) {
        _snprintf(sql, sizeof(sql), "SELECT COALESCE(CAST(id AS TEXT),'')");
        sql[sizeof(sql) - 1] = 0;
        app_col(sql, sizeof(sql), "kg_conflicts", "subject");
        app_col(sql, sizeof(sql), "kg_conflicts", "predicate");
        app_col(sql, sizeof(sql), "kg_conflicts", "old_object");
        app_col(sql, sizeof(sql), "kg_conflicts", "new_object");
        app_col(sql, sizeof(sql), "kg_conflicts", "status");
        strncat(sql, " FROM kg_conflicts WHERE case_id=? ORDER BY rowid DESC LIMIT 20", sizeof(sql) - strlen(sql) - 1);
        st = NULL;
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && n < CAP_CONFLICT) {
                const char* xid = txt_col(st, 0);
                char ref[192];
                cJSON* o;
                if (!xid[0]) continue;
                _snprintf(ref, sizeof(ref), "kg_conflict:%s", xid);
                ref[sizeof(ref) - 1] = 0;
                o = cand_new(arr, pool, ref, "conflict");
                if (!o) break;
                cJSON_AddStringToObject(o, "id", xid);
                add_s(o, "subject", txt_col(st, 1), 80);
                add_s(o, "predicate", txt_col(st, 2), 60);
                add_s(o, "old_object", txt_col(st, 3), 120);
                add_s(o, "new_object", txt_col(st, 4), 120);
                add_s(o, "status", txt_col(st, 5), 24);
                n++;
            }
            S.finalize(st);
        }
    }
    if (n == 0) note_add(notes, "未发现已有的 memory_conflicts/kg_conflicts 冲突记录");
}

static void add_interrogation(cJSON* arr, Pool* pool, const char* cid) {
    sqlite3_stmt* st = NULL;
    char sql[640];
    int n = 0;
    if (table_has_case("interrogation_qc_alerts") && col_exists_locked("interrogation_qc_alerts", "id")) {
        _snprintf(sql, sizeof(sql), "SELECT COALESCE(CAST(id AS TEXT),'')");
        sql[sizeof(sql) - 1] = 0;
        app_col(sql, sizeof(sql), "interrogation_qc_alerts", "rule_name");
        app_col(sql, sizeof(sql), "interrogation_qc_alerts", "severity");
        app_col(sql, sizeof(sql), "interrogation_qc_alerts", "title");
        app_col(sql, sizeof(sql), "interrogation_qc_alerts", "detail");
        app_col(sql, sizeof(sql), "interrogation_qc_alerts", "suggestion");
        app_col(sql, sizeof(sql), "interrogation_qc_alerts", "status");
        strncat(sql, " FROM interrogation_qc_alerts WHERE case_id=? ORDER BY rowid DESC LIMIT 20", sizeof(sql) - strlen(sql) - 1);
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && n < CAP_QC) {
                const char* xid = txt_col(st, 0);
                char ref[192];
                cJSON* o;
                if (!xid[0]) continue;
                _snprintf(ref, sizeof(ref), "qc_alert:%s", xid);
                ref[sizeof(ref) - 1] = 0;
                o = cand_new(arr, pool, ref, "qc_alert");
                if (!o) break;
                cJSON_AddStringToObject(o, "id", xid);
                add_s(o, "rule_name", txt_col(st, 1), 80);
                add_s(o, "severity", txt_col(st, 2), 24);
                add_s(o, "title", txt_col(st, 3), 120);
                add_s(o, "detail", txt_col(st, 4), 180);
                add_s(o, "suggestion", txt_col(st, 5), 180);
                add_s(o, "status", txt_col(st, 6), 24);
                cJSON_AddStringToObject(o, "note", "多模态/询问质检告警：仅作待核实线索，不得作为说谎或情绪结论");
                n++;
            }
            S.finalize(st);
        }
    }
    if (table_has_case("interrogation_reports") && col_exists_locked("interrogation_reports", "id")) {
        _snprintf(sql, sizeof(sql), "SELECT COALESCE(CAST(id AS TEXT),'')");
        sql[sizeof(sql) - 1] = 0;
        app_col(sql, sizeof(sql), "interrogation_reports", "focus");
        app_col(sql, sizeof(sql), "interrogation_reports", "overview");
        app_col(sql, sizeof(sql), "interrogation_reports", "contradictions");
        app_col(sql, sizeof(sql), "interrogation_reports", "evidence_gaps");
        strncat(sql, " FROM interrogation_reports WHERE case_id=? ORDER BY rowid DESC LIMIT 6", sizeof(sql) - strlen(sql) - 1);
        st = NULL;
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            int k = 0;
            while (S.step(st) == SQLITE_ROW && k < CAP_INTERVIEW) {
                const char* xid = txt_col(st, 0);
                char ref[192];
                cJSON* o;
                if (!xid[0]) continue;
                _snprintf(ref, sizeof(ref), "interview_report:%s", xid);
                ref[sizeof(ref) - 1] = 0;
                o = cand_new(arr, pool, ref, "interview_report");
                if (!o) break;
                cJSON_AddStringToObject(o, "id", xid);
                add_s(o, "focus", txt_col(st, 1), 80);
                add_s(o, "overview", txt_col(st, 2), 220);
                add_s(o, "contradictions", txt_col(st, 3), 220);
                add_s(o, "evidence_gaps", txt_col(st, 4), 220);
                k++;
            }
            S.finalize(st);
        }
    }
}

static void add_inquiry_clues(cJSON* arr, Pool* pool, cJSON* notes, const char* cid) {
    sqlite3_stmt* st = NULL;
    char sql[768];
    int n = 0;
    if (!table_exists_locked("inquiry_clues")) {
        note_add(notes, "inquiry_clues 表不存在：已跳过多模态询问线索");
        return;
    }
    if (!col_exists_locked("inquiry_clues", "case_id")) {
        note_add(notes, "inquiry_clues 表无 case_id 列：已跳过询问线索");
        return;
    }
    _snprintf(sql, sizeof(sql), "SELECT COALESCE(CAST(rowid AS TEXT),'')");
    sql[sizeof(sql) - 1] = 0;
    app_col(sql, sizeof(sql), "inquiry_clues", "id");
    app_col(sql, sizeof(sql), "inquiry_clues", "ts");
    app_col(sql, sizeof(sql), "inquiry_clues", "modality");
    app_col(sql, sizeof(sql), "inquiry_clues", "kind");
    app_col(sql, sizeof(sql), "inquiry_clues", "label");
    app_col(sql, sizeof(sql), "inquiry_clues", "confidence");
    app_col(sql, sizeof(sql), "inquiry_clues", "source");
    app_col(sql, sizeof(sql), "inquiry_clues", "payload");
    strncat(sql, " FROM inquiry_clues WHERE case_id=? ORDER BY rowid DESC LIMIT 20", sizeof(sql) - strlen(sql) - 1);
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW && n < CAP_CLUE) {
            const char* rid = txt_col(st, 1);
            char ref[192];
            cJSON* o;
            if (!rid[0]) rid = txt_col(st, 0);
            if (!rid[0]) continue;
            _snprintf(ref, sizeof(ref), "clue:%s", rid);
            ref[sizeof(ref) - 1] = 0;
            o = cand_new(arr, pool, ref, "clue");
            if (!o) break;
            cJSON_AddStringToObject(o, "id", rid);
            add_s(o, "ts", txt_col(st, 2), 32);
            add_s(o, "modality", txt_col(st, 3), 24);
            add_s(o, "kind", txt_col(st, 4), 40);
            add_s(o, "label", txt_col(st, 5), 120);
            add_s(o, "confidence", txt_col(st, 6), 12);
            add_s(o, "source", txt_col(st, 7), 60);
            add_s(o, "payload", txt_col(st, 8), 140);
            cJSON_AddStringToObject(o, "note", "观察线索：仅作待核实线索，不得作为说谎或情绪结论");
            n++;
        }
        S.finalize(st);
    }
    if (n == 0) note_add(notes, "inquiry_clues 表本案无记录（已跳过）");
}

static void add_scene(cJSON* arr, Pool* pool, cJSON* notes, const char* cid) {
    /* 现场世界 + 锚点/结构摘要 */
    sqlite3_stmt* st = NULL;
    char sql[512];
    int wn = 0;
    if (table_has_case("scene_worlds") && col_exists_locked("scene_worlds", "id")) {
        _snprintf(sql, sizeof(sql), "SELECT COALESCE(CAST(id AS TEXT),'')");
        sql[sizeof(sql) - 1] = 0;
        app_col(sql, sizeof(sql), "scene_worlds", "title");
        app_col(sql, sizeof(sql), "scene_worlds", "source");
        app_col(sql, sizeof(sql), "scene_worlds", "scene_json");
        strncat(sql, " FROM scene_worlds WHERE case_id=? ORDER BY rowid DESC LIMIT 8", sizeof(sql) - strlen(sql) - 1);
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && wn < CAP_WORLD) {
                const char* wid = txt_col(st, 0);
                char ref[192];
                cJSON* o;
                cJSON* sj;
                if (!wid[0]) continue;
                _snprintf(ref, sizeof(ref), "scene_world:%s", wid);
                ref[sizeof(ref) - 1] = 0;
                o = cand_new(arr, pool, ref, "scene_world");
                if (!o) break;
                cJSON_AddStringToObject(o, "id", wid);
                add_s(o, "title", txt_col(st, 1), 120);
                add_s(o, "source", txt_col(st, 2), 80);
                sj = cJSON_Parse(txt_col(st, 3));
                if (sj && cJSON_IsObject(sj)) {
                    cJSON* src = obj_get(sj, "source");
                    cJSON* bounds = obj_get(sj, "bounds");
                    cJSON* anchors = obj_get(sj, "anchors");
                    cJSON* evs = obj_get(sj, "events");
                    cJSON* media = obj_get(sj, "media");
                    cJSON* structs = obj_get(sj, "structures");
                    cJSON* actors = obj_get(sj, "actors");
                    cJSON* notesArr = obj_get(sj, "notes");
                    cJSON* indoor = obj_get(sj, "indoor");
                    if (src && cJSON_IsObject(src)) add_s(o, "source_mode", jstr(src, "mode"), 40);
                    if (bounds && cJSON_IsObject(bounds)) {
                        char* bj = cJSON_PrintUnformatted(bounds);
                        if (bj) { add_s(o, "bounds", bj, 100); free(bj); }
                    }
                    if (indoor && cJSON_IsBool(indoor)) add_b(o, "indoor", cJSON_IsTrue(indoor));
                    cJSON_AddNumberToObject(o, "media_count", media && cJSON_IsArray(media) ? cJSON_GetArraySize(media) : 0);
                    cJSON_AddNumberToObject(o, "structures_count", structs && cJSON_IsArray(structs) ? cJSON_GetArraySize(structs) : 0);
                    cJSON_AddNumberToObject(o, "actors_count", actors && cJSON_IsArray(actors) ? cJSON_GetArraySize(actors) : 0);
                    cJSON_AddNumberToObject(o, "events_count", evs && cJSON_IsArray(evs) ? cJSON_GetArraySize(evs) : 0);
                    add_s(o, "summary", jstr(sj, "summary"), 320);
                    if (anchors && cJSON_IsArray(anchors)) {
                        cJSON* aout = cJSON_CreateArray();
                        int ai, ac = cJSON_GetArraySize(anchors);
                        cJSON_AddNumberToObject(o, "anchors_count", ac);
                        for (ai = 0; ai < ac && ai < 10; ai++) {
                            cJSON* a = cJSON_GetArrayItem(anchors, ai);
                            cJSON* ao;
                            if (!a || !cJSON_IsObject(a)) continue;
                            ao = cJSON_CreateObject();
                            if (!ao) continue;
                            add_s(ao, "label", jstr(a, "label"), 80);
                            add_s(ao, "kind", jstr(a, "kind"), 30);
                            add_s(ao, "note", jstr(a, "note"), 80);
                            {
                                cJSON* x = obj_get(a, "x"); cJSON* y = obj_get(a, "y"); cJSON* z = obj_get(a, "z");
                                if (x && cJSON_IsNumber(x)) cJSON_AddNumberToObject(ao, "x", x->valuedouble);
                                if (y && cJSON_IsNumber(y)) cJSON_AddNumberToObject(ao, "y", y->valuedouble);
                                if (z && cJSON_IsNumber(z)) cJSON_AddNumberToObject(ao, "z", z->valuedouble);
                            }
                            cJSON_AddItemToArray(aout, ao);
                        }
                        cJSON_AddItemToObject(o, "anchors", aout);
                    }
                    if (notesArr && cJSON_IsArray(notesArr)) {
                        cJSON* nout = cJSON_CreateArray();
                        int ni, nc = cJSON_GetArraySize(notesArr);
                        for (ni = 0; ni < nc && ni < 4; ni++) {
                            cJSON* nv = cJSON_GetArrayItem(notesArr, ni);
                            char tmp[180];
                            if (!nv || !cJSON_IsString(nv) || !nv->valuestring) continue;
                            clip_utf8(tmp, sizeof(tmp), nv->valuestring, 150);
                            if (tmp[0]) cJSON_AddItemToArray(nout, cJSON_CreateString(tmp));
                        }
                        cJSON_AddItemToObject(o, "scene_notes", nout);
                    }
                } else {
                    cJSON_AddBoolToObject(o, "scene_json_unparsed", 1);
                }
                if (sj) cJSON_Delete(sj);
                wn++;
            }
            S.finalize(st);
        }
    }
    if (wn == 0) note_add(notes, "scene_worlds 表中本案无现场世界记录");

    /* 现场模型 */
    {
        int mn = 0;
        st = NULL;
        if (table_has_case("scene_models") && col_exists_locked("scene_models", "id")) {
            _snprintf(sql, sizeof(sql), "SELECT COALESCE(CAST(id AS TEXT),'')");
            sql[sizeof(sql) - 1] = 0;
            app_col(sql, sizeof(sql), "scene_models", "name");
            app_col(sql, sizeof(sql), "scene_models", "source");
            app_col(sql, sizeof(sql), "scene_models", "real_length");
            app_col(sql, sizeof(sql), "scene_models", "real_width");
            app_col(sql, sizeof(sql), "scene_models", "real_height");
            app_col(sql, sizeof(sql), "scene_models", "model_path");
            app_col(sql, sizeof(sql), "scene_models", "environment");
            app_col(sql, sizeof(sql), "scene_models", "weather");
            strncat(sql, " FROM scene_models WHERE case_id=? ORDER BY rowid DESC LIMIT 30", sizeof(sql) - strlen(sql) - 1);
            if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                while (S.step(st) == SQLITE_ROW && mn < CAP_MODEL) {
                    const char* mid = txt_col(st, 0);
                    char ref[192];
                    cJSON* o;
                    if (!mid[0]) continue;
                    _snprintf(ref, sizeof(ref), "scene_model:%s", mid);
                    ref[sizeof(ref) - 1] = 0;
                    o = cand_new(arr, pool, ref, "scene_model");
                    if (!o) break;
                    cJSON_AddStringToObject(o, "id", mid);
                    add_s(o, "name", txt_col(st, 1), 80);
                    add_s(o, "source", txt_col(st, 2), 32);
                    add_s(o, "real_length", txt_col(st, 3), 16);
                    add_s(o, "real_width", txt_col(st, 4), 16);
                    add_s(o, "real_height", txt_col(st, 5), 16);
                    add_b(o, "has_model_path", txt_col(st, 6)[0] != 0);
                    add_s(o, "environment", txt_col(st, 7), 32);
                    add_s(o, "weather", txt_col(st, 8), 32);
                    mn++;
                }
                S.finalize(st);
            }
        }
    }

    /* 现场标注 */
    {
        int an = 0;
        st = NULL;
        if (table_has_case("scene_annotations") && col_exists_locked("scene_annotations", "id")) {
            _snprintf(sql, sizeof(sql), "SELECT COALESCE(CAST(id AS TEXT),'')");
            sql[sizeof(sql) - 1] = 0;
            app_col(sql, sizeof(sql), "scene_annotations", "kind");
            app_col(sql, sizeof(sql), "scene_annotations", "label");
            app_col(sql, sizeof(sql), "scene_annotations", "status");
            app_col(sql, sizeof(sql), "scene_annotations", "note");
            app_col(sql, sizeof(sql), "scene_annotations", "evidence_id");
            app_col(sql, sizeof(sql), "scene_annotations", "x");
            app_col(sql, sizeof(sql), "scene_annotations", "y");
            app_col(sql, sizeof(sql), "scene_annotations", "z");
            strncat(sql, " FROM scene_annotations WHERE case_id=? ORDER BY rowid DESC LIMIT 60", sizeof(sql) - strlen(sql) - 1);
            if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                while (S.step(st) == SQLITE_ROW && an < CAP_ANNOT) {
                    const char* aid = txt_col(st, 0);
                    char ref[192];
                    cJSON* o;
                    if (!aid[0]) continue;
                    _snprintf(ref, sizeof(ref), "annotation:%s", aid);
                    ref[sizeof(ref) - 1] = 0;
                    o = cand_new(arr, pool, ref, "annotation");
                    if (!o) break;
                    cJSON_AddStringToObject(o, "id", aid);
                    add_s(o, "kind", txt_col(st, 1), 30);
                    add_s(o, "label", txt_col(st, 2), 100);
                    add_s(o, "status", txt_col(st, 3), 24);
                    add_s(o, "note", txt_col(st, 4), 140);
                    add_s(o, "evidence_id", txt_col(st, 5), 64);
                    add_s(o, "x", txt_col(st, 6), 16);
                    add_s(o, "y", txt_col(st, 7), 16);
                    add_s(o, "z", txt_col(st, 8), 16);
                    an++;
                }
                S.finalize(st);
            }
        }
    }

    /* 现场扫描会话（锚点摘要） */
    {
        int sn = 0;
        st = NULL;
        if (table_has_case("scan_sessions") && col_exists_locked("scan_sessions", "id")) {
            _snprintf(sql, sizeof(sql), "SELECT COALESCE(CAST(id AS TEXT),'')");
            sql[sizeof(sql) - 1] = 0;
            app_col(sql, sizeof(sql), "scan_sessions", "title");
            app_col(sql, sizeof(sql), "scan_sessions", "status");
            app_col(sql, sizeof(sql), "scan_sessions", "anchors_json");
            strncat(sql, " FROM scan_sessions WHERE case_id=? ORDER BY rowid DESC LIMIT 6", sizeof(sql) - strlen(sql) - 1);
            if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                while (S.step(st) == SQLITE_ROW && sn < CAP_SCAN) {
                    const char* sid = txt_col(st, 0);
                    char ref[192];
                    cJSON* o;
                    cJSON* aj;
                    if (!sid[0]) continue;
                    _snprintf(ref, sizeof(ref), "scan:%s", sid);
                    ref[sizeof(ref) - 1] = 0;
                    o = cand_new(arr, pool, ref, "scan_session");
                    if (!o) break;
                    cJSON_AddStringToObject(o, "id", sid);
                    add_s(o, "title", txt_col(st, 1), 80);
                    add_s(o, "status", txt_col(st, 2), 20);
                    aj = cJSON_Parse(txt_col(st, 3));
                    if (aj && cJSON_IsArray(aj)) {
                        cJSON_AddNumberToObject(o, "anchors_count", cJSON_GetArraySize(aj));
                    } else {
                        cJSON_AddNumberToObject(o, "anchors_count", 0);
                    }
                    if (aj) cJSON_Delete(aj);
                    sn++;
                }
                S.finalize(st);
            }
        }
    }

    /* 移动采集会话 */
    {
        int cn = 0;
        st = NULL;
        if (table_has_case("capture_sessions") && col_exists_locked("capture_sessions", "id")) {
            _snprintf(sql, sizeof(sql), "SELECT COALESCE(CAST(id AS TEXT),'')");
            sql[sizeof(sql) - 1] = 0;
            app_col(sql, sizeof(sql), "capture_sessions", "title");
            app_col(sql, sizeof(sql), "capture_sessions", "status");
            app_col(sql, sizeof(sql), "capture_sessions", "created_at");
            app_col(sql, sizeof(sql), "capture_sessions", "closed_at");
            strncat(sql, " FROM capture_sessions WHERE case_id=? ORDER BY rowid DESC LIMIT 6", sizeof(sql) - strlen(sql) - 1);
            if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                while (S.step(st) == SQLITE_ROW && cn < CAP_CAPTURE) {
                    const char* cid2 = txt_col(st, 0);
                    char ref[192];
                    cJSON* o;
                    if (!cid2[0]) continue;
                    _snprintf(ref, sizeof(ref), "capture:%s", cid2);
                    ref[sizeof(ref) - 1] = 0;
                    o = cand_new(arr, pool, ref, "capture_session");
                    if (!o) break;
                    cJSON_AddStringToObject(o, "id", cid2);
                    add_s(o, "title", txt_col(st, 1), 80);
                    add_s(o, "status", txt_col(st, 2), 20);
                    add_s(o, "created_at", txt_col(st, 3), 32);
                    add_s(o, "closed_at", txt_col(st, 4), 32);
                    cn++;
                }
                S.finalize(st);
            }
        }
    }
}

static void add_case_events(cJSON* arr, Pool* pool, const char* cid) {
    sqlite3_stmt* st = NULL;
    int n = 0;
    if (!table_has_case("case_events") || !col_exists_locked("case_events", "seq")) return;
    if (S.prepare_v2(g_db,
        "SELECT COALESCE(CAST(seq AS TEXT),''),COALESCE(kind,''),COALESCE(detail,''),COALESCE(at,''),COALESCE(actor,'') "
        "FROM case_events WHERE case_id=? ORDER BY seq DESC LIMIT 60", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW && n < CAP_EVENT) {
            const char* seq = txt_col(st, 0);
            char ref[192];
            cJSON* o;
            if (!seq[0]) continue;
            _snprintf(ref, sizeof(ref), "event:%s", seq);
            ref[sizeof(ref) - 1] = 0;
            o = cand_new(arr, pool, ref, "event");
            if (!o) break;
            add_s(o, "kind", txt_col(st, 1), 40);
            add_s(o, "detail", txt_col(st, 2), 140);
            add_s(o, "at", txt_col(st, 3), 32);
            add_s(o, "actor", txt_col(st, 4), 40);
            n++;
        }
        S.finalize(st);
    }
}

static void add_persons(cJSON* arr, Pool* pool, const char* cid) {
    sqlite3_stmt* st = NULL;
    int n = 0;
    if (!table_has_case("case_persons") || !table_exists_locked("persons")) return;
    if (S.prepare_v2(g_db,
        "SELECT COALESCE(CAST(cp.id AS TEXT),''),COALESCE(CAST(cp.person_id AS TEXT),''),COALESCE(p.name,''),"
        "COALESCE(cp.role,''),CASE WHEN COALESCE(p.id_no,'')<>'' THEN 1 ELSE 0 END,COALESCE(p.tags,'') "
        "FROM case_persons cp LEFT JOIN persons p ON p.id=cp.person_id WHERE cp.case_id=? ORDER BY cp.rowid DESC LIMIT 30",
        -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW && n < CAP_PERSON) {
            const char* pid = txt_col(st, 0);
            char ref[192];
            cJSON* o;
            if (!pid[0]) continue;
            _snprintf(ref, sizeof(ref), "person:%s", pid);
            ref[sizeof(ref) - 1] = 0;
            o = cand_new(arr, pool, ref, "person");
            if (!o) break;
            cJSON_AddStringToObject(o, "id", pid);
            add_s(o, "person_id", txt_col(st, 1), 64);
            add_s(o, "name", txt_col(st, 2), 60);
            add_s(o, "role", txt_col(st, 3), 30);
            add_b(o, "has_id_no", S.column_int(st, 4) != 0);
            add_s(o, "tags", txt_col(st, 5), 80);
            n++;
        }
        S.finalize(st);
    }
}

static void add_properties(cJSON* arr, Pool* pool, const char* cid) {
    sqlite3_stmt* st = NULL;
    int n = 0;
    if (!table_has_case("properties") || !col_exists_locked("properties", "id")) return;
    if (S.prepare_v2(g_db,
        "SELECT COALESCE(CAST(id AS TEXT),''),COALESCE(code,''),COALESCE(name,''),COALESCE(category,''),"
        "COALESCE(status,''),COALESCE(value,'') FROM properties WHERE case_id=? ORDER BY rowid DESC LIMIT 30",
        -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW && n < CAP_PROPERTY) {
            const char* pid = txt_col(st, 0);
            char ref[192];
            cJSON* o;
            if (!pid[0]) continue;
            _snprintf(ref, sizeof(ref), "property:%s", pid);
            ref[sizeof(ref) - 1] = 0;
            o = cand_new(arr, pool, ref, "property");
            if (!o) break;
            cJSON_AddStringToObject(o, "id", pid);
            add_s(o, "code", txt_col(st, 1), 40);
            add_s(o, "name", txt_col(st, 2), 80);
            add_s(o, "category", txt_col(st, 3), 40);
            add_s(o, "status", txt_col(st, 4), 30);
            add_s(o, "value", txt_col(st, 5), 40);
            n++;
        }
        S.finalize(st);
    }
}

static void add_ingested(cJSON* arr, Pool* pool, const char* cid) {
    sqlite3_stmt* st = NULL;
    int n = 0;
    if (!table_has_case("ingested_files") || !col_exists_locked("ingested_files", "id")) return;
    if (S.prepare_v2(g_db,
        "SELECT COALESCE(CAST(id AS TEXT),''),COALESCE(name,''),COALESCE(mime,''),COALESCE(kind,''),COALESCE(status,''),"
        "COALESCE(summary,''),LENGTH(COALESCE(extracted_text,'')),LENGTH(COALESCE(sha256,'')) "
        "FROM ingested_files WHERE case_id=? ORDER BY rowid DESC LIMIT 30", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW && n < CAP_INGEST) {
            const char* fid = txt_col(st, 0);
            char ref[192];
            cJSON* o;
            if (!fid[0]) continue;
            _snprintf(ref, sizeof(ref), "ingest:%s", fid);
            ref[sizeof(ref) - 1] = 0;
            o = cand_new(arr, pool, ref, "ingested_file");
            if (!o) break;
            cJSON_AddStringToObject(o, "id", fid);
            add_s(o, "name", txt_col(st, 1), 100);
            add_s(o, "mime", txt_col(st, 2), 60);
            add_s(o, "kind", txt_col(st, 3), 24);
            add_s(o, "status", txt_col(st, 4), 20);
            add_s(o, "summary", txt_col(st, 5), 140);
            cJSON_AddNumberToObject(o, "extracted_text_len", (double)S.column_int(st, 6));
            add_b(o, "has_sha256", S.column_int(st, 7) > 0);
            n++;
        }
        S.finalize(st);
    }
}

static void add_clue_sources(cJSON* arr, Pool* pool, cJSON* notes, const char* cid) {
    sqlite3_stmt* st = NULL;
    int n = 0;

    /* evidence_items（多模态证据条目） */
    if (table_has_case("evidence_items") && col_exists_locked("evidence_items", "id")) {
        if (S.prepare_v2(g_db,
            "SELECT COALESCE(CAST(id AS TEXT),''),COALESCE(kind,''),COALESCE(label,''),COALESCE(note,''),"
            "CASE WHEN COALESCE(model_path,'')<>'' THEN 1 ELSE 0 END,COALESCE(metadata,''),COALESCE(created_at,'') "
            "FROM evidence_items WHERE case_id=? ORDER BY rowid DESC LIMIT 10", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && n < CAP_EVITEM) {
                const char* eid = txt_col(st, 0);
                char ref[192];
                cJSON* o;
                if (!eid[0]) continue;
                _snprintf(ref, sizeof(ref), "evidence_item:%s", eid);
                ref[sizeof(ref) - 1] = 0;
                o = cand_new(arr, pool, ref, "evidence_item");
                if (!o) break;
                cJSON_AddStringToObject(o, "id", eid);
                add_s(o, "kind", txt_col(st, 1), 30);
                add_s(o, "label", txt_col(st, 2), 100);
                add_s(o, "note", txt_col(st, 3), 140);
                add_b(o, "has_model_path", S.column_int(st, 4) != 0);
                add_s(o, "metadata", txt_col(st, 5), 120);
                add_s(o, "created_at", txt_col(st, 6), 32);
                n++;
            }
            S.finalize(st);
        }
    }

    /* voice_analyses（语音/声纹分析摘要） */
    {
        int vn = 0;
        st = NULL;
        if (table_has_case("voice_analyses") && col_exists_locked("voice_analyses", "id")) {
            if (S.prepare_v2(g_db,
                "SELECT COALESCE(CAST(id AS TEXT),''),COALESCE(result_json,''),COALESCE(created_at,'') "
                "FROM voice_analyses WHERE case_id=? ORDER BY rowid DESC LIMIT 10", -1, &st, NULL) == SQLITE_OK) {
                    S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                while (S.step(st) == SQLITE_ROW && vn < CAP_VOICE) {
                    const char* vid = txt_col(st, 0);
                    char ref[192];
                    cJSON* o;
                    cJSON* rj;
                    if (!vid[0]) continue;
                    _snprintf(ref, sizeof(ref), "voice:%s", vid);
                    ref[sizeof(ref) - 1] = 0;
                    o = cand_new(arr, pool, ref, "voice");
                    if (!o) break;
                    cJSON_AddStringToObject(o, "id", vid);
                    rj = cJSON_Parse(txt_col(st, 1));
                    if (rj && cJSON_IsObject(rj)) {
                        cJSON* sp = obj_get(rj, "speakers");
                        cJSON* mt = obj_get(rj, "matches");
                        cJSON* okv = obj_get(rj, "ok");
                        cJSON_AddNumberToObject(o, "speakers_count", sp && cJSON_IsArray(sp) ? cJSON_GetArraySize(sp) : 0);
                        cJSON_AddNumberToObject(o, "matches_count", mt && cJSON_IsArray(mt) ? cJSON_GetArraySize(mt) : 0);
                        add_s(o, "transcript", jstr(rj, "transcript_text"), 180);
                        add_s(o, "disclaimer", jstr(rj, "disclaimer"), 120);
                        if (okv && cJSON_IsBool(okv)) add_b(o, "analysis_ok", cJSON_IsTrue(okv));
                    }
                    if (rj) cJSON_Delete(rj);
                    add_s(o, "created_at", txt_col(st, 2), 32);
                    vn++;
                }
                S.finalize(st);
            }
        }
        if (vn == 0) note_add(notes, "voice_analyses 表不存在或本案无语音分析记录（已跳过）");
    }

    /* 多模态 memory_items（audio/image/scene3d） */
    {
        int mn = 0;
        st = NULL;
        if (table_has_case("memory_items") && col_exists_locked("memory_items", "id")) {
            if (S.prepare_v2(g_db,
                "SELECT COALESCE(CAST(id AS TEXT),''),COALESCE(type,''),COALESCE(subtype,''),COALESCE(title,''),"
                "COALESCE(summary,''),COALESCE(content,''),COALESCE(created_at,'') "
                "FROM memory_items WHERE case_id=? AND COALESCE(type,'') IN ('audio','image','scene3d') "
                "ORDER BY rowid DESC LIMIT 12", -1, &st, NULL) == SQLITE_OK) {
                    S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                while (S.step(st) == SQLITE_ROW && mn < CAP_MEMMULTI) {
                    const char* mid = txt_col(st, 0);
                    char ref[192];
                    cJSON* o;
                    if (!mid[0]) continue;
                    _snprintf(ref, sizeof(ref), "memory:%s", mid);
                    ref[sizeof(ref) - 1] = 0;
                    o = cand_new(arr, pool, ref, "memory_multimodal");
                    if (!o) break;
                    cJSON_AddStringToObject(o, "id", mid);
                    add_s(o, "memory_type", txt_col(st, 1), 20);
                    add_s(o, "subtype", txt_col(st, 2), 30);
                    add_s(o, "title", txt_col(st, 3), 100);
                    add_s(o, "summary", txt_col(st, 4), 160);
                    add_s(o, "content", txt_col(st, 5), 160);
                    add_s(o, "created_at", txt_col(st, 6), 32);
                    mn++;
                }
                S.finalize(st);
            }
        }
        if (mn == 0) note_add(notes, "本案无多模态 memory_items（audio/image/scene3d）记录（已跳过）");
    }

    /* 案件记忆摘要（含研判复核结论） */
    {
        int cn = 0;
        st = NULL;
        if (table_has_case("case_memory") && col_exists_locked("case_memory", "id")) {
            if (S.prepare_v2(g_db,
                "SELECT COALESCE(CAST(id AS TEXT),''),COALESCE(kind,''),COALESCE(title,''),COALESCE(content,''),"
                "COALESCE(updated_at,'') FROM case_memory WHERE case_id=? ORDER BY rowid DESC LIMIT 20",
                -1, &st, NULL) == SQLITE_OK) {
                    S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                while (S.step(st) == SQLITE_ROW && cn < CAP_CMEMORY) {
                    const char* mid = txt_col(st, 0);
                    char ref[192];
                    cJSON* o;
                    if (!mid[0]) continue;
                    _snprintf(ref, sizeof(ref), "case_memory:%s", mid);
                    ref[sizeof(ref) - 1] = 0;
                    o = cand_new(arr, pool, ref, "case_memory");
                    if (!o) break;
                    cJSON_AddStringToObject(o, "id", mid);
                    add_s(o, "kind", txt_col(st, 1), 30);
                    add_s(o, "title", txt_col(st, 2), 100);
                    add_s(o, "content", txt_col(st, 3), 200);
                    add_s(o, "updated_at", txt_col(st, 4), 32);
                    cn++;
                }
                S.finalize(st);
            }
        }
    }

    /* 监控视频/分析摘要（若有） */
    {
        int sn = 0;
        st = NULL;
        if (table_has_case("surveil_videos") && col_exists_locked("surveil_videos", "id")) {
            if (S.prepare_v2(g_db,
                "SELECT COALESCE(CAST(id AS TEXT),''),COALESCE(name,''),COALESCE(status,''),COALESCE(duration,''),"
                "CASE WHEN COALESCE(sha256,'')<>'' THEN 1 ELSE 0 END "
                "FROM surveil_videos WHERE case_id=? ORDER BY rowid DESC LIMIT 8", -1, &st, NULL) == SQLITE_OK) {
                    S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                while (S.step(st) == SQLITE_ROW && sn < 2) {
                    const char* vid = txt_col(st, 0);
                    char ref[192];
                    cJSON* o;
                    if (!vid[0]) continue;
                    _snprintf(ref, sizeof(ref), "surveil_video:%s", vid);
                    ref[sizeof(ref) - 1] = 0;
                    o = cand_new(arr, pool, ref, "surveil_video");
                    if (!o) break;
                    cJSON_AddStringToObject(o, "id", vid);
                    add_s(o, "name", txt_col(st, 1), 100);
                    add_s(o, "status", txt_col(st, 2), 24);
                    add_s(o, "duration", txt_col(st, 3), 16);
                    add_b(o, "has_sha256", S.column_int(st, 4) != 0);
                    sn++;
                }
                S.finalize(st);
            }
        }
        st = NULL;
        if (table_has_case("surveil_analyses") && col_exists_locked("surveil_analyses", "id")) {
            int an = 0;
            if (S.prepare_v2(g_db,
                "SELECT COALESCE(CAST(id AS TEXT),''),COALESCE(video_name,''),COALESCE(status,''),COALESCE(summary,''),"
                "COALESCE(risk_level,''),COALESCE(keywords,'') "
                "FROM surveil_analyses WHERE case_id=? ORDER BY rowid DESC LIMIT 8", -1, &st, NULL) == SQLITE_OK) {
                    S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                while (S.step(st) == SQLITE_ROW && an < 2) {
                    const char* aid = txt_col(st, 0);
                    char ref[192];
                    cJSON* o;
                    if (!aid[0]) continue;
                    _snprintf(ref, sizeof(ref), "surveil_analysis:%s", aid);
                    ref[sizeof(ref) - 1] = 0;
                    o = cand_new(arr, pool, ref, "surveil_analysis");
                    if (!o) break;
                    cJSON_AddStringToObject(o, "id", aid);
                    add_s(o, "video_name", txt_col(st, 1), 100);
                    add_s(o, "status", txt_col(st, 2), 24);
                    add_s(o, "summary", txt_col(st, 3), 200);
                    add_s(o, "risk_level", txt_col(st, 4), 24);
                    add_s(o, "keywords", txt_col(st, 5), 100);
                    an++;
                }
                S.finalize(st);
            }
        }
    }
}

/* 汇总案件上下文（只读）。返回候选数；-1 表示 DB 不可用。 */
static int gather_context(const char* cid, cJSON* user, Pool* pool, char* err, int err_cap) {
    cJSON* cand;
    cJSON* notes;
    if (!g_db) {
        set_err(err, err_cap, "数据库未就绪");
        return -1;
    }
    cand = cJSON_CreateArray();
    notes = cJSON_CreateArray();
    if (!cand || !notes) {
        if (cand) cJSON_Delete(cand);
        if (notes) cJSON_Delete(notes);
        set_err(err, err_cap, "内存不足");
        return -1;
    }
    DbLock();
    if (!table_exists_locked("cases") || !col_exists_locked("cases", "id")) {
        DbUnlock();
        cJSON_Delete(cand);
        cJSON_Delete(notes);
        set_err(err, err_cap, "数据库为空：尚未初始化 cases 案件表");
        return -2;
    }
    add_case_row(cand, pool, cid);
    if (pool->n == 0) {
        DbUnlock();
        cJSON_Delete(cand);
        cJSON_Delete(notes);
        set_err(err, err_cap, "数据库不可用：读取案件主数据失败");
        return -1;
    }
    add_evidence(cand, pool, notes, cid);
    add_documents(cand, pool, notes, cid);
    add_deadlines(cand, pool, notes, cid);
    add_measures(cand, pool, cid);
    add_conflicts(cand, pool, notes, cid);
    add_interrogation(cand, pool, cid);
    add_inquiry_clues(cand, pool, notes, cid);
    add_scene(cand, pool, notes, cid);
    add_case_events(cand, pool, cid);
    add_persons(cand, pool, cid);
    add_properties(cand, pool, cid);
    add_ingested(cand, pool, cid);
    add_clue_sources(cand, pool, notes, cid);
    DbUnlock();

    cJSON_AddItemToObject(user, "candidates", cand);
    if (cJSON_GetArraySize(notes) > 0) cJSON_AddItemToObject(user, "data_notes", notes);
    else cJSON_Delete(notes);
    return pool->n;
}

/* ================= 提示词 ================= */
static const char* const SYS_PROMPT =
    "你是「犀照」案卷矛盾与缺口巡检助手（仅办案辅助，结论与建议必须由办案人员人工复核）。\n"
    "你会收到一个案件的只读汇总数据 JSON：case_id、focus（用户关注维度，可为空）、data_notes（数据缺失说明）、"
    "candidates（真实数据库候选记录，每条有唯一 ref_id、type 及字段；type 含 case/evidence/document/deadline/measure/"
    "conflict/qc_alert/interview_report/clue/scene_world/annotation/event/person/property/ingest/voice/memory_multimodal 等）。\n"
    "\n"
    "你的任务：通读全部候选，自动巡检并找出：\n"
    "1) 跨记录矛盾：时间/地点/人物/数量/金额/状态/说法不一致（例如案件状态与文书状态、证据时间与事件时间、冲突记录未处置等）；\n"
    "2) 缺失环节与材料：证据缺哈希/来源/时间/保管链、文书草稿未签章、关键文书缺失、期限未登记或超期、现场/人员/财物缺口等；\n"
    "3) 风险与可补查线索：尚未核实的矛盾、需要补证或补录的材料、程序节点风险。\n"
    "\n"
    "硬性约束（必须遵守，违反即无效）：\n"
    "- 只能使用 candidates 中真实存在的内容；严禁编造任何记录、编号、姓名、金额、日期、法条或库外事实。\n"
    "- 每个 issue 的 refs 必须是 candidates 中逐字存在的 ref_id（至少一个）；找不到依据时不要编造 issue，可把该缺失放入 missing_items（refs 可为空数组）。\n"
    "- basis 必须写明依据来自哪条记录（ref_id）的哪个字段或内容，例如“evidence:ev_xxx 的 has_hash=false 且 custody_events=0”。\n"
    "- 表情、微表情、手势、语音、唇语、心理等观察线索（type 为 clue 或 qc_alert，或字段 note 含“观察线索/待核实”）只能作为“待核实线索”，"
    "不得据此下“说谎/撒谎/紧张/情绪/心理/心虚”等结论，必须写明“待核实”。\n"
    "- 涉及法律程序、期限、强制措施、证据规则的表述必须注明“按当地规范执行，待核实”，不得自行解释或引用法条。\n"
    "- focus 非空时优先检查 focus 指定维度（evidence/document/deadline/consistency/procedure/clue），其余维度仅在明显问题时输出。\n"
    "- severity 只能取 high/medium/low；dimension 只能取 evidence/document/deadline/consistency/procedure/clue；"
    "priority 为 1-5 的整数（1 最高）；suggested_todos[].priority 只能取 high/medium/low。\n"
    "- 没有发现问题的维度不要强行编造；确有发现时按严重度与优先级排序输出。\n"
    "\n"
    "严禁输出任何分析、思考过程、英文解释或开场白；必须直接以 { 开头，只输出一个严格 JSON 对象（不要 Markdown 代码块，不要解释文字，不要注释，不要任何 JSON 之外的字符）；"
    "必须紧凑输出（不要缩进与多余换行），issues 最多 4 条、missing_items 最多 3 条、suggested_todos 最多 3 条；每条 summary/basis/suggestion 均不超过 40 个汉字，总输出控制在 1200 字符以内，宁可少而精也要保证 JSON 完整闭合，确保 JSON 完整闭合；schema 如下：\n"
    "{\n"
    "  \"issues\": [{\"severity\": \"high|medium|low\", \"dimension\": \"evidence|document|deadline|consistency|procedure|clue\", "
    "\"summary\": \"问题一句话\", \"basis\": \"依据（引用输入数据中的记录/字段；无依据写 待核实）\", "
    "\"refs\": [\"候选中的ref_id\"], \"suggestion\": \"整改/补证建议\", \"priority\": 1}],\n"
    "  \"missing_items\": [{\"item\": \"缺失环节/材料\", \"why\": \"为何重要\", \"refs\": [\"候选中的ref_id（可为空）\"]}],\n"
    "  \"suggested_todos\": [{\"title\": \"可写给办案待办的文本\", \"reason\": \"...\", \"priority\": \"high|medium|low\"}],\n"
    "  \"summary\": \"巡检总述\",\n"
    "  \"requires_human_review\": true\n"
    "}\n";

/* ================= 模型输出规范化 ================= */
static int ci_contains(const char* hay, const char* needle) {
    size_t nl;
    const char* p;
    if (!hay || !needle) return 0;
    nl = strlen(needle);
    if (nl == 0) return 1;
    for (p = hay; *p; p++) {
        size_t i;
        for (i = 0; i < nl; i++) {
            if (!p[i]) return 0;
            if (tolower((unsigned char)p[i]) != tolower((unsigned char)needle[i])) break;
        }
        if (i == nl) return 1;
    }
    return 0;
}

static int norm_severity(const char* s, const char** out_str) {
    char t[32];
    trim_copy(t, sizeof(t), s ? s : "");
    if (ci_contains(t, "high") || ci_contains(t, "critical") || ci_contains(t, "严重") || ci_contains(t, "高")) {
        *out_str = "high";
        return 0;
    }
    if (ci_contains(t, "low") || ci_contains(t, "info") || ci_contains(t, "低")) {
        *out_str = "low";
        return 2;
    }
    *out_str = "medium";
    return 1;
}

static const char* norm_dimension(const char* s) {
    char t[64];
    trim_copy(t, sizeof(t), s ? s : "");
    if (ci_contains(t, "evidence") || ci_contains(t, "证据")) return "evidence";
    if (ci_contains(t, "document") || ci_contains(t, "doc") || ci_contains(t, "文书")) return "document";
    if (ci_contains(t, "deadline") || ci_contains(t, "due") || ci_contains(t, "期限")) return "deadline";
    if (ci_contains(t, "procedure") || ci_contains(t, "legal") || ci_contains(t, "程序") || ci_contains(t, "法律")) return "procedure";
    if (ci_contains(t, "clue") || ci_contains(t, "multimodal") || ci_contains(t, "线索") || ci_contains(t, "多模态")) return "clue";
    return "consistency";
}

static int norm_priority(cJSON* it) {
    cJSON* v = obj_get(it, "priority");
    const char* s;
    int n = 3;
    if (!v) return 3;
    if (cJSON_IsNumber(v)) {
        n = (int)(v->valuedouble + 0.5);
    } else if (cJSON_IsString(v) && v->valuestring) {
        s = v->valuestring;
        if (ci_contains(s, "high") || ci_contains(s, "critical") || ci_contains(s, "高")) return 1;
        if (ci_contains(s, "medium") || ci_contains(s, "mid") || ci_contains(s, "中")) return 3;
        if (ci_contains(s, "low") || ci_contains(s, "低")) return 4;
        n = atoi(s);
        if (n <= 0) n = 3;
    }
    if (n < 1) n = 1;
    if (n > 5) n = 5;
    return n;
}

static const char* norm_todo_priority(cJSON* it) {
    cJSON* v = obj_get(it, "priority");
    if (!v) return "medium";
    if (cJSON_IsString(v) && v->valuestring) {
        const char* s = v->valuestring;
        if (ci_contains(s, "high") || ci_contains(s, "critical") || ci_contains(s, "urgent") || ci_contains(s, "高")) return "high";
        if (ci_contains(s, "low") || ci_contains(s, "info") || ci_contains(s, "低")) return "low";
        return "medium";
    }
    if (cJSON_IsNumber(v)) {
        double d = v->valuedouble;
        if (d <= 2.0) return "high";
        if (d >= 4.0) return "low";
        return "medium";
    }
    return "medium";
}

/* 收集并过滤 refs：仅保留候选池中存在的 ref_id，去重；返回保留数，invalid_out 累加无效引用数 */
static int collect_refs(cJSON* it, const Pool* pool, char out[][192], int max_out, int* invalid_out) {
    cJSON* arr = obj_get(it, "refs");
    cJSON* single = NULL;
    int n = 0, i, cnt;
    if (!arr) arr = obj_get(it, "ref_ids");
    if (!arr) arr = obj_get(it, "evidence_refs");
    if (!arr) {
        single = obj_get(it, "ref_id");
        if (!single) single = obj_get(it, "ref");
    }
    if (arr) {
        if (cJSON_IsArray(arr)) {
            cnt = cJSON_GetArraySize(arr);
            for (i = 0; i < cnt; i++) {
                cJSON* v = cJSON_GetArrayItem(arr, i);
                char tmp[192];
                int dup = 0, k;
                if (!v || !cJSON_IsString(v) || !v->valuestring) {
                    if (invalid_out) (*invalid_out)++;
                    continue;
                }
                trim_copy(tmp, sizeof(tmp), v->valuestring);
                if (!tmp[0]) continue;
                if (pool_find(pool, tmp) < 0) {
                    if (invalid_out) (*invalid_out)++;
                    continue;
                }
                for (k = 0; k < n; k++) if (strcmp(out[k], tmp) == 0) { dup = 1; break; }
                if (dup) continue;
                if (n < max_out) {
                    snprintf(out[n], 192, "%s", tmp);
                    n++;
                }
            }
        } else if (cJSON_IsString(arr) && arr->valuestring) {
            single = arr;
        }
    }
    if (n == 0 && single && cJSON_IsString(single) && single->valuestring) {
        char tmp[192];
        trim_copy(tmp, sizeof(tmp), single->valuestring);
        if (tmp[0]) {
            if (pool_find(pool, tmp) >= 0) {
                snprintf(out[0], 192, "%s", tmp);
                n = 1;
            } else if (invalid_out) {
                (*invalid_out)++;
            }
        }
    }
    return n;
}

typedef struct {
    int orig;
    int prio;
    int sev_rank;
    char sev[8];
    char dim[16];
    char summary[280];
    char basis[460];
    char suggestion[520];
    char refs[MAX_REFS_PER][192];
    int ref_n;
} IssueItem;

typedef struct {
    char item[240];
    char why[340];
    char refs[MAX_REFS_PER][192];
    int ref_n;
} MissingItem;

typedef struct {
    char title[240];
    char reason[340];
    char priority[12];
} TodoItem;

static int cmp_issue(const void* a, const void* b) {
    const IssueItem* x = (const IssueItem*)a;
    const IssueItem* y = (const IssueItem*)b;
    if (x->prio != y->prio) return x->prio - y->prio;
    if (x->sev_rank != y->sev_rank) return x->sev_rank - y->sev_rank;
    return x->orig - y->orig;
}

static int refs_all_observation(const Pool* pool, char refs[][192], int n) {
    int i;
    if (n <= 0) return 0;
    for (i = 0; i < n; i++) {
        int idx = pool_find(pool, refs[i]);
        const char* tp = idx >= 0 ? pool->refs[idx].type : "";
        if (strcmp(tp, "clue") != 0 && strcmp(tp, "qc_alert") != 0) return 0;
    }
    return 1;
}

static void append_note(char* dst, size_t cap, const char* note) {
    size_t cur, need;
    if (!dst || cap == 0 || !note || !note[0]) return;
    cur = strlen(dst);
    need = strlen(note);
    if (cur + need + 1 > cap) return;
    memcpy(dst + cur, note, need);
    dst[cur + need] = '\0';
}

/* 校验并组装成功响应 */
static char* build_response(const char* cid, const Pool* pool, cJSON* model) {
    IssueItem* issues = NULL;
    MissingItem* missing = NULL;
    TodoItem* todos = NULL;
    int ni = 0, nm = 0, nt = 0;
    int dropped_issues = 0, dropped_refs = 0;
    cJSON* out = NULL;
    cJSON* arr = NULL;
    cJSON* mit = NULL;
    cJSON* tit = NULL;
    char summary[1200];
    char filt_note[256];
    const char* msum;
    int i, cnt;

    issues = (IssueItem*)calloc(MAX_ISSUES, sizeof(IssueItem));
    missing = (MissingItem*)calloc(MAX_MISSING, sizeof(MissingItem));
    todos = (TodoItem*)calloc(MAX_TODOS, sizeof(TodoItem));
    if (!issues || !missing || !todos) {
        free(issues); free(missing); free(todos);
        return NULL;
    }

    /* ---- issues ---- */
    arr = obj_get(model, "issues");
    cnt = (arr && cJSON_IsArray(arr)) ? cJSON_GetArraySize(arr) : 0;
    for (i = 0; i < cnt && ni < MAX_ISSUES; i++) {
        cJSON* it = cJSON_GetArrayItem(arr, i);
        IssueItem* x;
        const char* sev_s = "medium";
        const char* dim;
        const char* sum;
        const char* basis;
        const char* sug;
        int rn, before_inv = dropped_refs;
        if (!it || !cJSON_IsObject(it)) continue;
        sum = jstr_any(it, "summary", "title", "problem");
        if (!sum[0]) sum = jstr_any(it, "issue", "description", "detail");
        trim_copy(summary, sizeof(summary), sum);
        if (!summary[0]) continue;
        x = &issues[ni];
        memset(x, 0, sizeof(*x));
        x->orig = i;
        x->sev_rank = norm_severity(jstr_any(it, "severity", "level", "risk"), &sev_s);
        snprintf(x->sev, sizeof(x->sev), "%s", sev_s);
        dim = norm_dimension(jstr_any(it, "dimension", "dim", "category"));
        snprintf(x->dim, sizeof(x->dim), "%s", dim);
        clip_utf8(x->summary, sizeof(x->summary), summary, 240);
        basis = jstr_any(it, "basis", "reason", "evidence");
        if (!basis[0]) basis = "待核实";
        clip_utf8(x->basis, sizeof(x->basis), basis, 400);
        sug = jstr_any(it, "suggestion", "advice", "recommendation");
        clip_utf8(x->suggestion, sizeof(x->suggestion), sug, 440);
        x->prio = norm_priority(it);
        rn = collect_refs(it, pool, x->refs, MAX_REFS_PER, &dropped_refs);
        if (rn <= 0) {
            /* issues 必须有候选池内依据；无有效引用的一律丢弃并计数 */
            dropped_issues++;
            continue;
        }
        x->ref_n = rn;
        /* 程序/法律表述必须注明按当地规范执行，待核实 */
        if (strcmp(x->dim, "procedure") == 0) {
            if (!strstr(x->suggestion, "待核实")) {
                if (!x->suggestion[0]) {
                    snprintf(x->suggestion, sizeof(x->suggestion), "按当地规范执行，待核实");
                } else {
                    append_note(x->suggestion, sizeof(x->suggestion), "（按当地规范执行，待核实）");
                }
            }
        }
        /* 观察线索护栏：不得作为说谎/情绪结论 */
        if (refs_all_observation(pool, x->refs, x->ref_n)) {
            static const char* const banned[] = { "说谎", "撒谎", "不诚实", "情绪", "紧张", "心虚", "心理", "焦虑", "攻击性", "不自然" };
            int b, hit = 0;
            for (b = 0; b < (int)(sizeof(banned) / sizeof(banned[0])); b++) {
                if (strstr(x->summary, banned[b]) || strstr(x->suggestion, banned[b])) { hit = 1; break; }
            }
            if (!strstr(x->summary, "待核实") && !strstr(x->suggestion, "待核实")) hit = 1;
            if (hit && !strstr(x->suggestion, "仅作待核实线索")) {
                append_note(x->suggestion, sizeof(x->suggestion), "（观察线索仅作待核实线索，不得作为说谎或情绪结论，须人工核实）");
            }
        }
        (void)before_inv;
        ni++;
    }
    if (ni > 1) qsort(issues, (size_t)ni, sizeof(IssueItem), cmp_issue);

    /* ---- missing_items ---- */
    arr = obj_get(model, "missing_items");
    if (!arr) arr = obj_get(model, "gaps");
    cnt = (arr && cJSON_IsArray(arr)) ? cJSON_GetArraySize(arr) : 0;
    for (i = 0; i < cnt && nm < MAX_MISSING; i++) {
        cJSON* it = cJSON_GetArrayItem(arr, i);
        const char* item;
        char tmp[240];
        if (!it || !cJSON_IsObject(it)) continue;
        item = jstr_any(it, "item", "title", "name");
        if (!item[0]) item = jstr_any(it, "gap", "missing", "description");
        trim_copy(tmp, sizeof(tmp), item);
        if (!tmp[0]) continue;
        clip_utf8(missing[nm].item, sizeof(missing[nm].item), tmp, 200);
        clip_utf8(missing[nm].why, sizeof(missing[nm].why), jstr_any(it, "why", "reason", "importance"), 300);
        missing[nm].ref_n = collect_refs(it, pool, missing[nm].refs, MAX_REFS_PER, &dropped_refs);
        nm++;
    }

    /* ---- suggested_todos ---- */
    arr = obj_get(model, "suggested_todos");
    if (!arr) arr = obj_get(model, "todos");
    cnt = (arr && cJSON_IsArray(arr)) ? cJSON_GetArraySize(arr) : 0;
    for (i = 0; i < cnt && nt < MAX_TODOS; i++) {
        cJSON* it = cJSON_GetArrayItem(arr, i);
        const char* title;
        char tmp[240];
        if (!it || !cJSON_IsObject(it)) continue;
        title = jstr_any(it, "title", "text", "content");
        if (!title[0]) title = jstr_any(it, "todo", "task", "action");
        trim_copy(tmp, sizeof(tmp), title);
        if (!tmp[0]) continue;
        clip_utf8(todos[nt].title, sizeof(todos[nt].title), tmp, 200);
        clip_utf8(todos[nt].reason, sizeof(todos[nt].reason), jstr_any(it, "reason", "why", "detail"), 300);
        snprintf(todos[nt].priority, sizeof(todos[nt].priority), "%s", norm_todo_priority(it));
        nt++;
    }

    /* ---- summary + 透明说明 ---- */
    msum = jstr_any(model, "summary", "overview", "conclusion");
    clip_utf8(summary, sizeof(summary), msum, 800);
    if (dropped_refs > 0 || dropped_issues > 0) {
        _snprintf(filt_note, sizeof(filt_note),
                  "（已过滤 %d 处不在候选池中的引用，丢弃 %d 条无有效候选依据的问题）",
                  dropped_refs, dropped_issues);
        filt_note[sizeof(filt_note) - 1] = 0;
        append_note(summary, sizeof(summary), filt_note);
    }
    if (ni == 0 && nm == 0 && nt == 0) {
        append_note(summary, sizeof(summary),
                    "（模型未返回任何有效巡检条目：可能未发现问题或输出不符合约定；请人工核查案卷，本结果不构成无问题的结论。）");
        if (!summary[0]) {
            /* append_note 在空串上也能追加，但确保逻辑完整 */
            snprintf(summary, sizeof(summary), "%s",
                     "模型未返回任何有效巡检条目：可能未发现问题或输出不符合约定；请人工核查案卷，本结果不构成无问题的结论。");
        }
    }
    if (!summary[0]) snprintf(summary, sizeof(summary), "巡检完成，未获得模型总述；请以 issues/missing_items 为准并人工复核。");

    /* ---- 组装 ---- */
    out = cJSON_CreateObject();
    if (!out) {
        free(issues); free(missing); free(todos);
        return NULL;
    }
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "tool", "audit_pilot");
    cJSON_AddStringToObject(out, "case_id", cid);

    arr = cJSON_CreateArray();
    cJSON_AddItemToObject(out, "issues", arr);
    for (i = 0; i < ni; i++) {
        cJSON* o = cJSON_CreateObject();
        cJSON* ra = cJSON_CreateArray();
        int k;
        if (!o) continue;
        cJSON_AddStringToObject(o, "severity", issues[i].sev);
        cJSON_AddStringToObject(o, "dimension", issues[i].dim);
        cJSON_AddStringToObject(o, "summary", issues[i].summary);
        cJSON_AddStringToObject(o, "basis", issues[i].basis);
        for (k = 0; k < issues[i].ref_n; k++) cJSON_AddItemToArray(ra, cJSON_CreateString(issues[i].refs[k]));
        cJSON_AddItemToObject(o, "refs", ra);
        cJSON_AddStringToObject(o, "suggestion", issues[i].suggestion);
        cJSON_AddNumberToObject(o, "priority", issues[i].prio);
        cJSON_AddItemToArray(arr, o);
    }

    arr = cJSON_CreateArray();
    cJSON_AddItemToObject(out, "missing_items", arr);
    for (i = 0; i < nm; i++) {
        cJSON* o = cJSON_CreateObject();
        cJSON* ra = cJSON_CreateArray();
        int k;
        if (!o) continue;
        cJSON_AddStringToObject(o, "item", missing[i].item);
        cJSON_AddStringToObject(o, "why", missing[i].why);
        for (k = 0; k < missing[i].ref_n; k++) cJSON_AddItemToArray(ra, cJSON_CreateString(missing[i].refs[k]));
        cJSON_AddItemToObject(o, "refs", ra);
        cJSON_AddItemToArray(arr, o);
    }

    arr = cJSON_CreateArray();
    cJSON_AddItemToObject(out, "suggested_todos", arr);
    for (i = 0; i < nt; i++) {
        cJSON* o = cJSON_CreateObject();
        if (!o) continue;
        cJSON_AddStringToObject(o, "title", todos[i].title);
        cJSON_AddStringToObject(o, "reason", todos[i].reason);
        cJSON_AddStringToObject(o, "priority", todos[i].priority);
        cJSON_AddItemToArray(arr, o);
    }

    cJSON_AddStringToObject(out, "summary", summary);
    cJSON_AddNumberToObject(out, "candidate_count", (double)pool->n);
    cJSON_AddBoolToObject(out, "requires_human_review", 1);

    {
        char* result = cJSON_PrintUnformatted(out);
        cJSON_Delete(out);
        free(issues);
        free(missing);
        free(todos);
        (void)mit; (void)tit;
        return result;
    }
}

static int focus_allowed(const char* s) {
    return s && (!strcmp(s, "evidence") || !strcmp(s, "document") || !strcmp(s, "deadline") ||
                 !strcmp(s, "consistency") || !strcmp(s, "procedure") || !strcmp(s, "clue"));
}

/* ================= 入口 ================= */
char* XzAuditPilot(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* jcid = NULL;
    cJSON* jfocus = NULL;
    const char* req_case = NULL;
    char* cid = NULL;
    char eff_case[128] = "";
    cJSON* user = NULL;
    cJSON* focus_arr = NULL;
    Pool* pool = NULL;
    char* user_prompt = NULL;
    char* model_out = NULL;
    char* cleaned = NULL;
    char* result = NULL;
    char merr[512] = "";
    char msg[1024];
    int rc = 0, cand_n = 0;

    if (err && err_cap > 0) err[0] = '\0';

    if (!req_json || !req_json[0])
        return err_json("BAD_REQUEST", "请求体为空", err, err_cap);
    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return err_json("BAD_REQUEST", "请求体不是合法 JSON 对象", err, err_cap);
    }
    jcid = obj_get(root, "case_id");
    if (!jcid || !cJSON_IsString(jcid) || !jcid->valuestring) {
        cJSON_Delete(root);
        return err_json("BAD_REQUEST", "缺少 case_id 字段或类型错误", err, err_cap);
    }
    req_case = jcid->valuestring;
    {
        char tmp[160];
        trim_copy(tmp, sizeof(tmp), req_case);
        if (!tmp[0]) {
            cJSON_Delete(root);
            return err_json("BAD_REQUEST", "case_id 不能为空", err, err_cap);
        }
        if (strlen(tmp) > 128) {
            cJSON_Delete(root);
            return err_json("BAD_REQUEST", "case_id 过长（最多 128 字节）", err, err_cap);
        }
        snprintf(eff_case, sizeof(eff_case), "%s", tmp);
    }
    jfocus = obj_get(root, "focus");
    focus_arr = cJSON_CreateArray();
    if (jfocus) {
        if (!cJSON_IsArray(jfocus)) {
            if (focus_arr) cJSON_Delete(focus_arr);
            cJSON_Delete(root);
            return err_json("BAD_REQUEST", "focus 字段应为字符串数组", err, err_cap);
        }
        {
            int i, fc = cJSON_GetArraySize(jfocus);
            for (i = 0; i < fc && i < 12; i++) {
                cJSON* fv = cJSON_GetArrayItem(jfocus, i);
                char tmp[32];
                const char* norm = NULL;
                if (!fv || !cJSON_IsString(fv) || !fv->valuestring) continue;
                trim_copy(tmp, sizeof(tmp), fv->valuestring);
                if (!tmp[0]) continue;
                if (ci_contains(tmp, "evidence") || ci_contains(tmp, "证据")) norm = "evidence";
                else if (ci_contains(tmp, "doc") || ci_contains(tmp, "文书")) norm = "document";
                else if (ci_contains(tmp, "deadline") || ci_contains(tmp, "期限")) norm = "deadline";
                else if (ci_contains(tmp, "consistency") || ci_contains(tmp, "一致性")) norm = "consistency";
                else if (ci_contains(tmp, "procedure") || ci_contains(tmp, "legal") || ci_contains(tmp, "程序")) norm = "procedure";
                else if (ci_contains(tmp, "clue") || ci_contains(tmp, "线索")) norm = "clue";
                if (norm && focus_allowed(norm)) {
                    cJSON* dup = NULL;
                    cJSON* it;
                    cJSON_ArrayForEach(it, focus_arr) {
                        if (it && cJSON_IsString(it) && it->valuestring && strcmp(it->valuestring, norm) == 0) { dup = it; break; }
                    }
                    if (!dup) cJSON_AddItemToArray(focus_arr, cJSON_CreateString(norm));
                }
            }
        }
    }
    if (!focus_arr) focus_arr = cJSON_CreateArray();

    /* 1) DB 就绪与案件解析（只读） */
    if (!g_db) {
        cJSON_Delete(root); cJSON_Delete(focus_arr);
        return err_json("DB_UNAVAILABLE", "数据库未就绪：无法读取案件记录", err, err_cap);
    }
    {
        const char* ps[2];
        sqlite3_stmt* st = NULL;
        int ok = 0;
        DbLock();
        if (!table_exists_locked("cases")) {
            DbUnlock();
            cJSON_Delete(root); cJSON_Delete(focus_arr);
            return err_json("DB_EMPTY", "数据库为空：尚未初始化案件数据", err, err_cap);
        }
        if (S.prepare_v2(g_db, "SELECT COUNT(*) FROM cases", -1, &st, NULL) == SQLITE_OK) {
            if (S.step(st) == SQLITE_ROW && S.column_int(st, 0) > 0) ok = 1;
            S.finalize(st);
        }
        if (!ok) {
            DbUnlock();
            cJSON_Delete(root); cJSON_Delete(focus_arr);
            return err_json("DB_EMPTY", "数据库为空：尚未登记任何案件", err, err_cap);
        }
        st = NULL;
        ps[0] = eff_case; ps[1] = eff_case;
        if (S.prepare_v2(g_db, "SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, ps[0], -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, ps[1], -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                const char* v = txt_col(st, 0);
                if (v && v[0]) cid = _strdup(v);
            }
            S.finalize(st);
        }
        DbUnlock();
    }
    if (!cid || !cid[0]) {
        size_t need = strlen(eff_case) + 128;
        char* em = (char*)malloc(need);
        if (em) snprintf(em, need, "案件不存在：未找到 case_id=「%s」对应的案件", eff_case);
        free(cid);
        cJSON_Delete(root); cJSON_Delete(focus_arr);
        {
            char* out = err_json("CASE_NOT_FOUND", em ? em : "案件不存在", err, err_cap);
            free(em);
            return out;
        }
    }

    /* 2) 只读汇总真实案件上下文 */
    pool = (Pool*)calloc(1, sizeof(Pool));
    user = cJSON_CreateObject();
    if (!pool || !user) {
        free(cid); if (pool) free(pool); if (user) cJSON_Delete(user);
        cJSON_Delete(root); cJSON_Delete(focus_arr);
        return err_json("DB_UNAVAILABLE", "内存不足，无法构建案件上下文", err, err_cap);
    }
    cJSON_AddStringToObject(user, "case_id", cid);
    cJSON_AddItemToObject(user, "focus", focus_arr);
    focus_arr = NULL;
    cand_n = gather_context(cid, user, pool, msg, (int)sizeof(msg));
    if (cand_n < 0) {
        char code[32];
        snprintf(code, sizeof(code), "%s", (cand_n == -2) ? "DB_EMPTY" : "DB_UNAVAILABLE");
        free(cid); free(pool); cJSON_Delete(user); cJSON_Delete(root);
        return err_json(code, msg[0] ? msg : "数据库不可用", err, err_cap);
    }

    /* 3) 模型配置检查 */
    if (!AiHasDeepSeek()) {
        free(cid); free(pool); cJSON_Delete(user); cJSON_Delete(root);
        return err_json("LLM_UNAVAILABLE",
                        "大模型未配置：未配置 DeepSeek API Key，请在设置中配置大模型/DeepSeek 后重试。",
                        err, err_cap);
    }

    /* 4) 构造 user prompt 并调用大模型（role=chat, max_tokens=3000, 输出缓冲 64KB） */
    cJSON_AddNumberToObject(user, "candidate_count", (double)pool->n);
    user_prompt = cJSON_PrintUnformatted(user);
    cJSON_Delete(user);
    user = NULL;
    if (!user_prompt) {
        free(cid); free(pool); cJSON_Delete(root);
        return err_json("LLM_ERROR", "构造大模型请求失败（内存不足）", err, err_cap);
    }
    model_out = (char*)malloc(MODEL_OUT_CAP);
    if (!model_out) {
        free(user_prompt); free(cid); free(pool); cJSON_Delete(root);
        return err_json("LLM_ERROR", "内存不足", err, err_cap);
    }
    model_out[0] = '\0';
    rc = AiJsonSimpleRoleMax("chat", cid, SYS_PROMPT, user_prompt, 8192, model_out, MODEL_OUT_CAP, merr, (int)sizeof(merr));
    free(user_prompt);
    if (!rc) {
        if (!AiHasDeepSeek() || strstr(merr, "未配置")) {
            snprintf(msg, sizeof(msg),
                     "大模型未配置：%s（请在设置中配置大模型/DeepSeek 后重试）",
                     merr[0] ? merr : "未配置 DeepSeek API Key");
            free(model_out); free(cid); free(pool); cJSON_Delete(root);
            return err_json("LLM_UNAVAILABLE", msg, err, err_cap);
        }
        snprintf(msg, sizeof(msg),
                 "调用大模型失败：%s（请检查网络连接，并在设置中配置大模型/DeepSeek 后重试）",
                 merr[0] ? merr : "未知错误");
        free(model_out); free(cid); free(pool); cJSON_Delete(root);
        return err_json("LLM_ERROR", msg, err, err_cap);
    }

    /* 5) 解析模型输出（剥围栏 + 容错） */
    cleaned = strip_code_fence(model_out);
    if (!cleaned[0]) {
        free(model_out); free(cid); free(pool); cJSON_Delete(root);
        return err_json("LLM_INVALID_JSON", "大模型返回内容为空，无法解析为巡检结果；请确认大模型/DeepSeek 可用后重试。", err, err_cap);
    }
    {
        cJSON* parsed = cJSON_Parse(cleaned);
        if (!parsed || !cJSON_IsObject(parsed)) {
            char snip[220] = "";
            if (parsed) cJSON_Delete(parsed);
            /* 容错：尝试截取第一个 { 到最后一个 } 再解析 */
            {
                char* lb = strchr(cleaned, '{');
                char* rb = strrchr(cleaned, '}');
                if (lb && rb && rb > lb) {
                    size_t len = (size_t)(rb - lb + 1);
                    char* sub = (char*)malloc(len + 1);
                    if (sub) {
                        memcpy(sub, lb, len);
                        sub[len] = '\0';
                        parsed = cJSON_Parse(sub);
                        free(sub);
                    }
                }
            }
            if (!parsed || !cJSON_IsObject(parsed)) {
                if (parsed) cJSON_Delete(parsed);
                clip_utf8(snip, sizeof(snip), cleaned, 180);
                snprintf(msg, sizeof(msg),
                         "大模型返回内容不是合法 JSON 对象，无法解析（可能在输出中被截断或格式不符）；"
                         "请在设置中确认大模型/DeepSeek 可用。返回摘要：%s",
                         snip[0] ? snip : "（空）");
                free(model_out); free(cid); free(pool); cJSON_Delete(root);
                return err_json("LLM_INVALID_JSON", msg, err, err_cap);
            }
        }
        result = build_response(cid, pool, parsed);
        cJSON_Delete(parsed);
    }

    free(model_out);
    free(cid);
    free(pool);
    cJSON_Delete(root);
    if (!result)
        return err_json("LLM_ERROR", "巡检结果序列化失败（内存不足）", err, err_cap);
    return result;
}
