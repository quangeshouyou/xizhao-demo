/* xz_graphreason.c - 犀照「关系/资金图谱推理」
 * 只读构建真实图谱候选（DB 真实人员/关联/财产/账户/事件 + 请求内手动节点/边），
 * 调用真实大模型做团伙结构/中心节点/路径/异常闭环推理，C 侧做反幻觉过滤与引用回填。
 *
 * 建议 HTTP 接入（主线程 agent_api.c）：POST /graph/reason -> XzGraphReason（只读计算）
 * 入口：char* XzGraphReason(const char* req_json, char* err, int err_cap);
 * 详见 xz_graphreason.h。
 *
 * 兼容：C99 / OHOS clang（不出现多字节字符常量；仅普通 UTF-8 字符串字面量；不写库）。 */

#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "db.h"
#include "cJSON.h"
#include "ai.h"
#include "xz_graphreason.h"

#define MODEL_OUT_CAP    (64 * 1024)
#define MSG_CAP          1024
#define MAX_NODES        80
#define MAX_EDGES        160
#define MAX_MAP          128
#define MAX_KG_ALIAS     80
#define MAX_WARNS        8
#define MAX_CLUSTERS     8
#define MAX_CENTRAL      8
#define MAX_PATHS        6
#define MAX_ANOM         8
#define MAX_STEPS        8
#define MAX_MEMBERS      12
#define MAX_AEDGES       12
#define PROMPT_BUDGET    12000
#define PROMPT_BUDGET_C  9000

typedef struct {
    char id[128];
    char kind[24];
    char type[16];
    char label[120];
    char detail[260];
} GNode;

typedef struct {
    char from[128];
    char to[128];
    char relation[48];
    char detail[160];
    double weight;
} GEdge;

typedef struct {
    char raw[128];
    char canon[128];
} MapEnt;

typedef struct {
    char items[MAX_WARNS][120];
    int n;
} Warns;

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
    cJSON_AddStringToObject(r, "tool", "graph_reason");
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

/* UTF-8 安全截断 + 控制字符清洗：最多写 max_bytes 字节（不切坏汉字） */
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

/* 去除首尾空白，UTF-8 安全截断到 max_bytes；返回 1 表示结果非空 */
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

static void warn_add(Warns* w, const char* msg) {
    int i;
    if (!w || !msg || !msg[0]) return;
    for (i = 0; i < w->n; i++) {
        if (strcmp(w->items[i], msg) == 0) return;
    }
    if (w->n >= MAX_WARNS) return;
    snprintf(w->items[w->n], sizeof(w->items[w->n]), "%s", msg);
    w->n++;
}

/* ================= 图谱节点/边 ================= */
static const char* norm_node_type(const char* t) {
    if (!t) return "other";
    if (strcmp(t, "person") == 0 || strcmp(t, "phone") == 0 || strcmp(t, "account") == 0 ||
        strcmp(t, "property") == 0 || strcmp(t, "place") == 0 || strcmp(t, "other") == 0)
        return t;
    return "other";
}

static const char* map_kg_type(const char* kt) {
    if (!kt) return "other";
    if (strcmp(kt, "person") == 0) return "person";
    if (strcmp(kt, "phone") == 0) return "phone";
    if (strcmp(kt, "account") == 0) return "account";
    if (strcmp(kt, "property") == 0) return "property";
    if (strcmp(kt, "place") == 0) return "place";
    return "other";
}

static int node_find(const GNode* nodes, int nn, const char* id) {
    int i;
    if (!id || !id[0]) return -1;
    for (i = 0; i < nn; i++) {
        if (strcmp(nodes[i].id, id) == 0) return i;
    }
    return -1;
}

/* 返回 1 新增 / 0 已存在 / -1 超上限 */
static int node_add(GNode* nodes, int* np, int max, const char* id, const char* kind,
                    const char* type, const char* label, const char* detail, Warns* w) {
    int idx;
    if (!nodes || !np) return -1;
    if (!id || !id[0]) return 0;
    idx = node_find(nodes, *np, id);
    if (idx >= 0) {
        if (nodes[idx].detail[0] == '\0' && detail && detail[0])
            clip_utf8(nodes[idx].detail, sizeof(nodes[idx].detail), detail, sizeof(nodes[idx].detail) - 1);
        return 0;
    }
    if (*np >= max) {
        warn_add(w, "节点数超过上限 80，已按要求截断");
        return -1;
    }
    memset(&nodes[*np], 0, sizeof(nodes[*np]));
    snprintf(nodes[*np].id, sizeof(nodes[*np].id), "%s", id);
    clip_utf8(nodes[*np].kind, sizeof(nodes[*np].kind), (kind && kind[0]) ? kind : "other", sizeof(nodes[*np].kind) - 1);
    snprintf(nodes[*np].type, sizeof(nodes[*np].type), "%s", norm_node_type(type));
    clip_utf8(nodes[*np].label, sizeof(nodes[*np].label), (label && label[0]) ? label : id, sizeof(nodes[*np].label) - 1);
    if (!nodes[*np].label[0]) snprintf(nodes[*np].label, sizeof(nodes[*np].label), "%s", id);
    clip_utf8(nodes[*np].detail, sizeof(nodes[*np].detail), detail ? detail : "", sizeof(nodes[*np].detail) - 1);
    (*np)++;
    return 1;
}

static int edge_find(const GEdge* edges, int ne, const char* from, const char* to) {
    int i;
    if (!from || !to) return -1;
    for (i = 0; i < ne; i++) {
        if (strcmp(edges[i].from, from) == 0 && strcmp(edges[i].to, to) == 0) return i;
    }
    return -1;
}

static int edge_add(GEdge* edges, int* ep, int max, const GNode* nodes, int nn,
                    const char* from, const char* to, const char* relation, const char* detail,
                    double weight, Warns* w) {
    int i;
    if (!edges || !ep || !from || !from[0] || !to || !to[0]) return 0;
    if (strcmp(from, to) == 0) return 0;
    if (node_find(nodes, nn, from) < 0 || node_find(nodes, nn, to) < 0) return 0;
    for (i = 0; i < *ep; i++) {
        if (strcmp(edges[i].from, from) == 0 && strcmp(edges[i].to, to) == 0 &&
            strcmp(edges[i].relation, relation ? relation : "关联") == 0)
            return 0;
    }
    if (*ep >= max) {
        warn_add(w, "边数超过上限 160，已按要求截断");
        return -1;
    }
    memset(&edges[*ep], 0, sizeof(edges[*ep]));
    snprintf(edges[*ep].from, sizeof(edges[*ep].from), "%s", from);
    snprintf(edges[*ep].to, sizeof(edges[*ep].to), "%s", to);
    clip_utf8(edges[*ep].relation, sizeof(edges[*ep].relation),
              (relation && relation[0]) ? relation : "关联", sizeof(edges[*ep].relation) - 1);
    if (!edges[*ep].relation[0]) snprintf(edges[*ep].relation, sizeof(edges[*ep].relation), "%s", "关联");
    clip_utf8(edges[*ep].detail, sizeof(edges[*ep].detail), detail ? detail : "", sizeof(edges[*ep].detail) - 1);
    edges[*ep].weight = (weight > 0.0) ? weight : 1.0;
    (*ep)++;
    return 1;
}

/* ================= DB 只读辅助 ================= */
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

static int is_system_actor(const char* a) {
    if (!a || !a[0]) return 1;
    if (strcmp(a, "admin") == 0 || strcmp(a, "system") == 0 || strcmp(a, "ingest") == 0 ||
        strcmp(a, "operator") == 0 || strcmp(a, "user") == 0 || strcmp(a, "plugin") == 0 ||
        strcmp(a, "unknown") == 0 || strcmp(a, "-") == 0) return 1;
    if (strcmp(a, "系统") == 0 || strcmp(a, "闻简") == 0 || strcmp(a, "取证插件") == 0 ||
        strcmp(a, "桌面") == 0 || strcmp(a, "监控分析") == 0 || strcmp(a, "无") == 0) return 1;
    return 0;
}

/* 只读构建 DB 图谱。返回 0 成功 / -2 DB 未就绪 / -3 案件不存在 / -4 DB 错误 */
static int build_db_graph(const char* case_in, GNode* nodes, int* np, GEdge* edges, int* ep,
                          char* real_case, int rcap, Warns* w, int max_nodes, int max_edges) {
    sqlite3_stmt* st = NULL;
    char real_id[128] = "";
    char case_node[160] = "";
    char c_no[128] = "", c_title[200] = "", c_type[64] = "", c_status[64] = "", c_sev[64] = "", c_sum[600] = "";
    char sql[1024];
    int rc = 0;

    if (!g_db) return -2;
    DbLock();

    /* 0) cases 表必须存在（结构异常 -> DB_ERROR） */
    if (!table_exists_locked("cases")) { rc = -4; goto db_done; }

    /* 1) 定位案件（支持 id 或案号） */
    if (S.prepare_v2(g_db,
        "SELECT id, COALESCE(case_no,''), COALESCE(title,''), COALESCE(type,''), COALESCE(status,''), "
        "COALESCE(severity,''), COALESCE(summary,'') FROM cases WHERE id=? OR case_no=? LIMIT 1",
        -1, &st, NULL) != SQLITE_OK) { rc = -4; goto db_done; }
    S.bind_text(st, 1, case_in, -1, SQLITE_TRANSIENT);
    S.bind_text(st, 2, case_in, -1, SQLITE_TRANSIENT);
    if (S.step(st) == SQLITE_ROW) {
        snprintf(real_id, sizeof(real_id), "%s", txt_col(st, 0));
        clip_utf8(c_no, sizeof(c_no), txt_col(st, 1), sizeof(c_no) - 1);
        clip_utf8(c_title, sizeof(c_title), txt_col(st, 2), sizeof(c_title) - 1);
        clip_utf8(c_type, sizeof(c_type), txt_col(st, 3), sizeof(c_type) - 1);
        clip_utf8(c_status, sizeof(c_status), txt_col(st, 4), sizeof(c_status) - 1);
        clip_utf8(c_sev, sizeof(c_sev), txt_col(st, 5), sizeof(c_sev) - 1);
        clip_utf8(c_sum, sizeof(c_sum), txt_col(st, 6), sizeof(c_sum) - 1);
    }
    S.finalize(st);
    st = NULL;
    if (!real_id[0]) { rc = -3; goto db_done; }
    if (real_case && rcap > 0) snprintf(real_case, (size_t)rcap, "%s", real_id);

    /* 案件节点：case:<id> */
    {
        char det[512];
        char lab[220];
        det[0] = '\0';
        if (c_no[0]) { sappend(det, sizeof(det), "案号 "); sappend(det, sizeof(det), c_no); sappend(det, sizeof(det), "；"); }
        if (c_type[0]) { sappend(det, sizeof(det), "类型 "); sappend(det, sizeof(det), c_type); sappend(det, sizeof(det), "；"); }
        if (c_status[0]) { sappend(det, sizeof(det), "状态 "); sappend(det, sizeof(det), c_status); sappend(det, sizeof(det), "；"); }
        if (c_sev[0]) { sappend(det, sizeof(det), "严重程度 "); sappend(det, sizeof(det), c_sev); sappend(det, sizeof(det), "；"); }
        if (c_sum[0]) { sappend(det, sizeof(det), "摘要 "); sappend(det, sizeof(det), c_sum); }
        if (c_title[0]) snprintf(lab, sizeof(lab), "%s", c_title);
        else if (c_no[0]) snprintf(lab, sizeof(lab), "%s", c_no);
        else snprintf(lab, sizeof(lab), "%s", real_id);
        snprintf(case_node, sizeof(case_node), "case:%s", real_id);
        node_add(nodes, np, max_nodes, case_node, "case", "other", lab, det, w);
    }

    /* 2) 人员：case_persons + persons（仅姓名/性别/标签/角色，不读证件号） */
    if (table_exists_locked("case_persons") && table_exists_locked("persons") &&
        col_exists_locked("case_persons", "case_id") && col_exists_locked("case_persons", "person_id") &&
        col_exists_locked("persons", "id") && col_exists_locked("persons", "name")) {
        if (S.prepare_v2(g_db,
            "SELECT p.id, COALESCE(p.name,''), COALESCE(p.gender,''), COALESCE(p.tags,''), COALESCE(cp.role,'') "
            "FROM case_persons cp JOIN persons p ON p.id=cp.person_id WHERE cp.case_id=? ORDER BY cp.rowid LIMIT 20",
            -1, &st, NULL) != SQLITE_OK) { rc = -4; goto db_done; }
        S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            const char* pid = txt_col(st, 0);
            const char* nm = txt_col(st, 1);
            const char* gender = txt_col(st, 2);
            const char* tags = txt_col(st, 3);
            const char* role = txt_col(st, 4);
            char nid[160], lab[200], det[300];
            if (!pid[0]) continue;
            snprintf(nid, sizeof(nid), "person:%s", pid);
            if (nm[0] && role[0]) snprintf(lab, sizeof(lab), "%s（%s）", nm, role);
            else if (nm[0]) snprintf(lab, sizeof(lab), "%s", nm);
            else if (role[0]) snprintf(lab, sizeof(lab), "%s", role);
            else snprintf(lab, sizeof(lab), "%s", pid);
            det[0] = '\0';
            if (role[0]) { sappend(det, sizeof(det), "角色 "); sappend(det, sizeof(det), role); sappend(det, sizeof(det), "；"); }
            if (gender[0]) { sappend(det, sizeof(det), "性别 "); sappend(det, sizeof(det), gender); sappend(det, sizeof(det), "；"); }
            if (tags[0]) { sappend(det, sizeof(det), "标签 "); sappend(det, sizeof(det), tags); }
            node_add(nodes, np, max_nodes, nid, "person", "person", lab, det, w);
            edge_add(edges, ep, max_edges, nodes, *np, case_node, nid, "涉案人员", role, 1.0, w);
        }
        S.finalize(st);
        st = NULL;
    }

    /* 3) 涉案财物：properties */
    if (table_exists_locked("properties") && col_exists_locked("properties", "id") &&
        col_exists_locked("properties", "case_id")) {
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(code,''), COALESCE(name,''), COALESCE(category,''), COALESCE(status,''), "
            "COALESCE(value,'') FROM properties WHERE case_id=? ORDER BY rowid LIMIT 12",
            -1, &st, NULL) != SQLITE_OK) { rc = -4; goto db_done; }
        S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            const char* id = txt_col(st, 0);
            const char* code = txt_col(st, 1);
            const char* name = txt_col(st, 2);
            const char* cat = txt_col(st, 3);
            const char* status = txt_col(st, 4);
            const char* val = txt_col(st, 5);
            char nid[160], lab[220], det[300];
            if (!id[0]) continue;
            snprintf(nid, sizeof(nid), "property:%s", id);
            if (code[0] && name[0]) snprintf(lab, sizeof(lab), "%s · %s", code, name);
            else if (name[0]) snprintf(lab, sizeof(lab), "%s", name);
            else if (code[0]) snprintf(lab, sizeof(lab), "%s", code);
            else snprintf(lab, sizeof(lab), "涉案财物");
            det[0] = '\0';
            if (cat[0]) { sappend(det, sizeof(det), "类别 "); sappend(det, sizeof(det), cat); sappend(det, sizeof(det), "；"); }
            if (status[0]) { sappend(det, sizeof(det), "状态 "); sappend(det, sizeof(det), status); sappend(det, sizeof(det), "；"); }
            if (val[0]) { sappend(det, sizeof(det), "价值 "); sappend(det, sizeof(det), val); }
            node_add(nodes, np, max_nodes, nid, "property", "property", lab, det, w);
            edge_add(edges, ep, max_edges, nodes, *np, case_node, nid, "涉案财物", cat, 1.0, w);
        }
        S.finalize(st);
        st = NULL;
    }

    /* 4) 物证/证据：evidence */
    if (table_exists_locked("evidence") && col_exists_locked("evidence", "id") &&
        col_exists_locked("evidence", "case_id")) {
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(code,''), COALESCE(type,''), COALESCE(status,''), COALESCE(description,'') "
            "FROM evidence WHERE case_id=? ORDER BY rowid LIMIT 12",
            -1, &st, NULL) != SQLITE_OK) { rc = -4; goto db_done; }
        S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            const char* id = txt_col(st, 0);
            const char* code = txt_col(st, 1);
            const char* typ = txt_col(st, 2);
            const char* status = txt_col(st, 3);
            const char* desc = txt_col(st, 4);
            char nid[160], lab[200], det[300];
            if (!id[0]) continue;
            snprintf(nid, sizeof(nid), "evidence:%s", id);
            if (code[0] && typ[0]) snprintf(lab, sizeof(lab), "%s · %s", code, typ);
            else if (code[0]) snprintf(lab, sizeof(lab), "%s", code);
            else if (typ[0]) snprintf(lab, sizeof(lab), "%s证据", typ);
            else snprintf(lab, sizeof(lab), "证据");
            det[0] = '\0';
            if (desc[0]) { sappend(det, sizeof(det), desc); sappend(det, sizeof(det), "；"); }
            if (status[0]) { sappend(det, sizeof(det), "状态 "); sappend(det, sizeof(det), status); }
            node_add(nodes, np, max_nodes, nid, "evidence", "other", lab, det, w);
            edge_add(edges, ep, max_edges, nodes, *np, case_node, nid, "关联证据", typ, 1.0, w);
        }
        S.finalize(st);
        st = NULL;
    }

    /* 5) 资金流水：finance_transactions（账户节点 + 转账边；表存在但为空则自然跳过） */
    if (table_exists_locked("finance_transactions") &&
        col_exists_locked("finance_transactions", "case_id") &&
        col_exists_locked("finance_transactions", "account_from") &&
        col_exists_locked("finance_transactions", "account_to")) {
        const char* has_amount = col_exists_locked("finance_transactions", "amount") ? "COALESCE(CAST(amount AS TEXT),'')" : "''";
        const char* has_at = col_exists_locked("finance_transactions", "at") ? "COALESCE(at,'')" : "''";
        const char* has_src = col_exists_locked("finance_transactions", "source") ? "COALESCE(source,'')" : "''";
        snprintf(sql, sizeof(sql),
                 "SELECT COALESCE(CAST(account_from AS TEXT),''), COALESCE(CAST(account_to AS TEXT),''), %s, %s, %s "
                 "FROM finance_transactions WHERE case_id=? ORDER BY rowid LIMIT 30",
                 has_amount, has_at, has_src);
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) { rc = -4; goto db_done; }
        S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            const char* af = txt_col(st, 0);
            const char* at = txt_col(st, 1);
            const char* amt = txt_col(st, 2);
            const char* tm = txt_col(st, 3);
            const char* src = txt_col(st, 4);
            char nf[180], nt[180], det[300];
            if (!af[0] || !at[0]) continue;
            snprintf(nf, sizeof(nf), "account:%.150s", af);
            snprintf(nt, sizeof(nt), "account:%.150s", at);
            node_add(nodes, np, max_nodes, nf, "account", "account", af, "涉案资金账户", w);
            node_add(nodes, np, max_nodes, nt, "account", "account", at, "涉案资金账户", w);
            det[0] = '\0';
            if (amt[0]) { sappend(det, sizeof(det), "金额 "); sappend(det, sizeof(det), amt); sappend(det, sizeof(det), "；"); }
            if (tm[0]) { sappend(det, sizeof(det), "时间 "); sappend(det, sizeof(det), tm); sappend(det, sizeof(det), "；"); }
            if (src[0]) { sappend(det, sizeof(det), "来源 "); sappend(det, sizeof(det), src); }
            edge_add(edges, ep, max_edges, nodes, *np, nf, nt, "转账", det, 1.0, w);
        }
        S.finalize(st);
        st = NULL;
    }

    /* 6) 案件事件与其中非系统参与人：case_events */
    if (table_exists_locked("case_events") &&
        col_exists_locked("case_events", "case_id") &&
        col_exists_locked("case_events", "seq") &&
        col_exists_locked("case_events", "actor") &&
        col_exists_locked("case_events", "kind") &&
        col_exists_locked("case_events", "detail")) {
        const char* at_expr = col_exists_locked("case_events", "at") ? "COALESCE(at,'')" : "''";
        snprintf(sql, sizeof(sql),
                 "SELECT COALESCE(CAST(seq AS TEXT),''), COALESCE(actor,''), COALESCE(kind,''), COALESCE(detail,''), %s "
                 "FROM case_events WHERE case_id=? ORDER BY seq DESC LIMIT 10", at_expr);
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) { rc = -4; goto db_done; }
        S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            const char* seq = txt_col(st, 0);
            const char* actor = txt_col(st, 1);
            const char* kind = txt_col(st, 2);
            const char* det0 = txt_col(st, 3);
            const char* tm = txt_col(st, 4);
            char evid[160], lab[160], det[300], aid[150];
            if (!seq[0]) continue;
            snprintf(evid, sizeof(evid), "event:%s", seq);
            snprintf(lab, sizeof(lab), "%s", kind[0] ? kind : "案件事件");
            det[0] = '\0';
            if (actor[0]) { sappend(det, sizeof(det), actor); sappend(det, sizeof(det), "："); }
            if (det0[0]) sappend(det, sizeof(det), det0);
            if (tm[0]) { sappend(det, sizeof(det), "（"); sappend(det, sizeof(det), tm); sappend(det, sizeof(det), "）"); }
            node_add(nodes, np, max_nodes, evid, "event", "other", lab, det, w);
            edge_add(edges, ep, max_edges, nodes, *np, case_node, evid, "发生事件", kind, 1.0, w);
            if (!is_system_actor(actor)) {
                snprintf(aid, sizeof(aid), "actor:%.120s", actor);
                node_add(nodes, np, max_nodes, aid, "actor", "person", actor, "事件参与人", w);
                edge_add(edges, ep, max_edges, nodes, *np, aid, evid, "参与", kind, 1.0, w);
            }
        }
        S.finalize(st);
        st = NULL;
    }

    /* 7) 询问线索：inquiry_clues（自适应列；缺失则跳过） */
    if (table_exists_locked("inquiry_clues") &&
        col_exists_locked("inquiry_clues", "id") &&
        col_exists_locked("inquiry_clues", "case_id") &&
        col_exists_locked("inquiry_clues", "label") &&
        col_exists_locked("inquiry_clues", "payload")) {
        const char* k_expr = col_exists_locked("inquiry_clues", "kind") ? "COALESCE(kind,'')" : "''";
        snprintf(sql, sizeof(sql),
                 "SELECT COALESCE(CAST(id AS TEXT),''), COALESCE(label,''), %s, COALESCE(payload,'') "
                 "FROM inquiry_clues WHERE case_id=? ORDER BY rowid DESC LIMIT 6", k_expr);
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) { rc = -4; goto db_done; }
        S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            const char* id = txt_col(st, 0);
            const char* label = txt_col(st, 1);
            const char* kind = txt_col(st, 2);
            const char* payload = txt_col(st, 3);
            char nid[160], lab[160], det[300];
            if (!id[0]) continue;
            snprintf(nid, sizeof(nid), "clue:%s", id);
            if (label[0]) snprintf(lab, sizeof(lab), "%s", label);
            else if (kind[0]) snprintf(lab, sizeof(lab), "%s", kind);
            else snprintf(lab, sizeof(lab), "询问线索");
            det[0] = '\0';
            if (kind[0]) { sappend(det, sizeof(det), "类型 "); sappend(det, sizeof(det), kind); sappend(det, sizeof(det), "；"); }
            if (payload[0]) sappend(det, sizeof(det), payload);
            node_add(nodes, np, max_nodes, nid, "clue", "other", lab, det, w);
            edge_add(edges, ep, max_edges, nodes, *np, case_node, nid, "线索", kind, 1.0, w);
        }
        S.finalize(st);
        st = NULL;
    }

    /* 8) 既有知识图谱：kg_nodes / kg_edges（ref_id 可映射到既有实体时复用规范节点 id） */
    if (table_exists_locked("kg_nodes") && table_exists_locked("kg_edges") &&
        col_exists_locked("kg_nodes", "id") && col_exists_locked("kg_nodes", "case_id") &&
        col_exists_locked("kg_edges", "src") && col_exists_locked("kg_edges", "dst") &&
        col_exists_locked("kg_edges", "case_id")) {
        char alias_from[MAX_KG_ALIAS][96];
        char alias_to[MAX_KG_ALIAS][128];
        int na = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(type,''), COALESCE(label,''), COALESCE(subtitle,''), COALESCE(ref_id,'') "
            "FROM kg_nodes WHERE case_id=? ORDER BY CASE type WHEN 'person' THEN 0 WHEN 'account' THEN 1 "
            "WHEN 'property' THEN 2 WHEN 'place' THEN 3 WHEN 'phone' THEN 4 WHEN 'case' THEN 5 ELSE 6 END, id LIMIT 60",
            -1, &st, NULL) != SQLITE_OK) { rc = -4; goto db_done; }
        S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW && *np < max_nodes) {
            const char* kid = txt_col(st, 0);
            const char* ktype = txt_col(st, 1);
            const char* klabel = txt_col(st, 2);
            const char* ksub = txt_col(st, 3);
            const char* kref = txt_col(st, 4);
            char canon[160], det[300];
            if (!kid[0]) continue;
            if (kref[0] && (strcmp(ktype, "person") == 0 || strcmp(ktype, "property") == 0 ||
                            strcmp(ktype, "account") == 0 || strcmp(ktype, "phone") == 0 ||
                            strcmp(ktype, "place") == 0 || strcmp(ktype, "case") == 0 ||
                            strcmp(ktype, "evidence") == 0)) {
                snprintf(canon, sizeof(canon), "%s:%.120s", ktype, kref);
            } else {
                snprintf(canon, sizeof(canon), "kg:%.120s", kid);
            }
            det[0] = '\0';
            if (ksub[0]) sappend(det, sizeof(det), ksub);
            if (!det[0]) sappend(det, sizeof(det), ktype[0] ? ktype : "kg_node");
            node_add(nodes, np, max_nodes, canon, ktype[0] ? ktype : "kg", map_kg_type(ktype),
                     klabel[0] ? klabel : canon, det, w);
            if (na < MAX_KG_ALIAS) {
                snprintf(alias_from[na], sizeof(alias_from[na]), "%s", kid);
                snprintf(alias_to[na], sizeof(alias_to[na]), "%s", canon);
                na++;
            }
        }
        S.finalize(st);
        st = NULL;

        if (S.prepare_v2(g_db,
            "SELECT COALESCE(src,''), COALESCE(dst,''), COALESCE(type,''), COALESCE(label,''), "
            "COALESCE(CAST(confidence AS TEXT),''), COALESCE(source,'') FROM kg_edges WHERE case_id=? LIMIT 140",
            -1, &st, NULL) != SQLITE_OK) { rc = -4; goto db_done; }
        S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            const char* src = txt_col(st, 0);
            const char* dst = txt_col(st, 1);
            const char* etype = txt_col(st, 2);
            const char* elabel = txt_col(st, 3);
            const char* conf = txt_col(st, 4);
            const char* esrc = txt_col(st, 5);
            const char* cfrom = NULL;
            const char* cto = NULL;
            char det[240];
            double wgt = 1.0;
            int k;
            if (!src[0] || !dst[0]) continue;
            for (k = 0; k < na; k++) {
                if (strcmp(alias_from[k], src) == 0) { cfrom = alias_to[k]; break; }
            }
            for (k = 0; k < na; k++) {
                if (strcmp(alias_from[k], dst) == 0) { cto = alias_to[k]; break; }
            }
            if (!cfrom || !cto) continue;
            det[0] = '\0';
            if (esrc[0]) { sappend(det, sizeof(det), "来源 "); sappend(det, sizeof(det), esrc); }
            if (conf[0]) { sappend(det, sizeof(det), det[0] ? " · 置信度 " : "置信度 "); sappend(det, sizeof(det), conf); }
            if (conf[0]) {
                double v = atof(conf);
                if (v > 0.0 && v <= 100.0) wgt = v;
            }
            if (edge_add(edges, ep, max_edges, nodes, *np, cfrom, cto,
                         elabel[0] ? elabel : (etype[0] ? etype : "关联"), det, wgt, w) < 0) break;
        }
        S.finalize(st);
        st = NULL;
    }

db_done:
    if (st) { S.finalize(st); st = NULL; }
    DbUnlock();
    return rc;
}

/* ================= 手动节点/边解析 ================= */
static int has_known_prefix(const char* id) {
    const char* p;
    size_t n;
    if (!id) return 0;
    p = strchr(id, ':');
    if (!p || p == id) return 0;
    n = (size_t)(p - id);
    if (n == 4 && strncmp(id, "case", 4) == 0) return 1;
    if (n == 6 && strncmp(id, "person", 6) == 0) return 1;
    if (n == 8 && strncmp(id, "evidence", 8) == 0) return 1;
    if (n == 8 && strncmp(id, "property", 8) == 0) return 1;
    if (n == 7 && strncmp(id, "account", 7) == 0) return 1;
    if (n == 5 && strncmp(id, "phone", 5) == 0) return 1;
    if (n == 5 && strncmp(id, "place", 5) == 0) return 1;
    if (n == 5 && strncmp(id, "event", 5) == 0) return 1;
    if (n == 2 && strncmp(id, "kg", 2) == 0) return 1;
    if (n == 4 && strncmp(id, "clue", 4) == 0) return 1;
    if (n == 5 && strncmp(id, "actor", 5) == 0) return 1;
    if (n == 6 && strncmp(id, "manual", 6) == 0) return 1;
    return 0;
}

static int manual_canon(const char* raw, char* out, size_t cap) {
    char tmp[160];
    if (!raw || !raw[0] || !out || cap == 0) return 0;
    if (!trim_copy(tmp, sizeof(tmp), raw, 120)) return 0;
    if (has_known_prefix(tmp)) snprintf(out, cap, "%s", tmp);
    else snprintf(out, cap, "manual:%s", tmp);
    return out[0] ? 1 : 0;
}

static const char* manual_resolve(const MapEnt* mm, int nm, const GNode* nodes, int nn,
                                  const char* raw, char* buf, size_t bcap) {
    char tmp[160];
    int i;
    if (!raw || !raw[0] || !trim_copy(tmp, sizeof(tmp), raw, 120)) return NULL;
    for (i = 0; i < nm; i++) {
        if (strcmp(mm[i].raw, tmp) == 0) return mm[i].canon;
    }
    if (node_find(nodes, nn, tmp) >= 0) { snprintf(buf, bcap, "%s", tmp); return buf; }
    if (manual_canon(tmp, buf, bcap) && node_find(nodes, nn, buf) >= 0) return buf;
    return NULL;
}

/* ================= 提示词 ================= */
static char* build_prompt_json(const char* case_id, const GNode* nodes, int nn, const GEdge* edges, int ne,
                               int compact, int budget) {
    cJSON* u = cJSON_CreateObject();
    cJSON* jn;
    cJSON* je;
    int i, included[MAX_NODES];
    int used = 260 + (int)strlen(case_id ? case_id : "");
    int lab_cap = compact ? 26 : 64;
    int det_cap = compact ? 44 : 140;
    int edet_cap = compact ? 20 : 56;
    int reserve = compact ? 1100 : 1600;
    int n_inc = 0, e_inc = 0;
    char* s;
    if (!u) return NULL;
    cJSON_AddStringToObject(u, "case_id", case_id ? case_id : "");
    jn = cJSON_CreateArray();
    je = cJSON_CreateArray();
    if (!jn || !je) { if (jn) cJSON_Delete(jn); if (je) cJSON_Delete(je); cJSON_Delete(u); return NULL; }
    cJSON_AddItemToObject(u, "nodes", jn);
    cJSON_AddItemToObject(u, "edges", je);
    memset(included, 0, sizeof(included));

    for (i = 0; i < nn; i++) {
        char lb[200], dt[300];
        int cost;
        cJSON* o;
        clip_utf8(lb, sizeof(lb), nodes[i].label, (size_t)lab_cap);
        clip_utf8(dt, sizeof(dt), nodes[i].detail, (size_t)det_cap);
        cost = 48 + (int)strlen(nodes[i].id) + (int)strlen(nodes[i].type) + (int)strlen(lb) + (int)strlen(dt);
        if (n_inc > 0 && used + cost > budget - reserve) break;
        o = cJSON_CreateObject();
        if (!o) break;
        cJSON_AddStringToObject(o, "id", nodes[i].id);
        cJSON_AddStringToObject(o, "type", nodes[i].type);
        cJSON_AddStringToObject(o, "label", lb);
        cJSON_AddStringToObject(o, "detail", dt);
        cJSON_AddItemToArray(jn, o);
        included[i] = 1;
        n_inc++;
        used += cost;
    }
    for (i = 0; i < ne; i++) {
        int fi = node_find(nodes, nn, edges[i].from);
        int ti = node_find(nodes, nn, edges[i].to);
        char rel[64], dt[200];
        int cost;
        cJSON* o;
        if (fi < 0 || ti < 0 || !included[fi] || !included[ti]) continue;
        clip_utf8(rel, sizeof(rel), edges[i].relation, 40);
        clip_utf8(dt, sizeof(dt), edges[i].detail, (size_t)edet_cap);
        cost = 64 + (int)strlen(edges[i].from) + (int)strlen(edges[i].to) + (int)strlen(rel) + (int)strlen(dt);
        if (used + cost > budget) break;
        o = cJSON_CreateObject();
        if (!o) break;
        cJSON_AddStringToObject(o, "from", edges[i].from);
        cJSON_AddStringToObject(o, "to", edges[i].to);
        cJSON_AddStringToObject(o, "relation", rel);
        cJSON_AddStringToObject(o, "detail", dt);
        cJSON_AddNumberToObject(o, "weight", edges[i].weight);
        cJSON_AddItemToArray(je, o);
        e_inc++;
        used += cost;
    }
    cJSON_AddNumberToObject(u, "total_node_count", nn);
    cJSON_AddNumberToObject(u, "total_edge_count", ne);
    cJSON_AddNumberToObject(u, "listed_node_count", n_inc);
    cJSON_AddNumberToObject(u, "listed_edge_count", e_inc);
    s = cJSON_PrintUnformatted(u);
    cJSON_Delete(u);
    return s;
}

static const char* const SYS_PROMPT =
    "你是「犀照」关系/资金图谱推理助手（仅作办案辅助，须人工复核）。\n"
    "你会收到一张真实图谱候选 JSON：nodes 每个节点有 id、type（person/phone/account/property/place/other）、label、detail；"
    "edges 每条边有 from、to、relation、detail、weight；节点与边均来自案件真实库或用户手动录入。\n"
    "请仅依据 nodes/edges 做关系与资金图谱推理：识别团伙/聚类结构、中心节点、关键路径和异常闭环（如资金回流、循环担保、闭环通话/同行、多人异常关联等）。\n"
    "\n"
    "输出要求（必须严格遵守）：\n"
    "- 只输出一个严格 JSON 对象，紧凑单行，不要 Markdown 代码块，不要任何分析/思考/英文解释，必须直接以 { 开头；总输出控制在 1800 字符以内。\n"
    "- schema："
    "{\"clusters\":[{\"name\":\"结构名称\",\"members\":[\"节点id\"],\"evidence\":\"依据\",\"confidence\":\"high|medium|low\"}],"
    "\"central_nodes\":[{\"id\":\"节点id\",\"reason\":\"中心性依据\"}],"
    "\"paths\":[{\"from\":\"节点id\",\"to\":\"节点id\",\"steps\":[\"节点id1\",\"节点id2\"],\"relation_chain\":\"关系链描述\",\"significance\":\"意义\"}],"
    "\"anomalies\":[{\"description\":\"异常闭环描述\",\"nodes\":[\"节点id\"],\"edges\":[{\"from\":\"节点id\",\"to\":\"节点id\"}],\"risk\":\"high|medium|low\",\"suggestion\":\"核查建议\"}],"
    "\"summary\":\"一句话总述\"}\n"
    "\n"
    "护栏（违反即无效）：\n"
    "- 只能使用 nodes 中逐字出现的节点 id 和 edges 中逐字出现的 from/to；严禁编造、改写、缩写或臆造节点 id/边。\n"
    "- paths.steps 必须首尾相接且相邻两节点之间在 edges 中存在对应边；anomalies.edges 的 from/to 必须命中已有的边。\n"
    "- 不得编造证据、金额、时间或人物关系；依据不足处写“待核实”。\n"
    "- 不得作定罪、量刑、测谎等结论；graph reasoning 仅为辅助线索。\n"
    "- clusters 最多 5 条、central_nodes 最多 5 条、paths 最多 4 条、anomalies 最多 5 条；每条 members 不超过 8 个节点；summary 60 字以内。\n"
    "- 若图谱过小或数据不足，就据实给出可验证的最小结论，不要补全猜测。\n"
    "- 除节点 id、边端点和 JSON 字段名外全部用中文。\n";

/* ================= 模型输出清洗/校验 ================= */
static char* trim_ws(char* s) {
    size_t n;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) s[--n] = '\0';
    return s;
}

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

static const char* norm_conf(const char* raw, const char* def) {
    char b[24];
    int i;
    if (!raw || !raw[0]) return def;
    for (i = 0; i < 23 && raw[i]; i++) {
        char c = raw[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        b[i] = c;
    }
    b[i] = '\0';
    if (strncmp(b, "high", 4) == 0 || strncmp(b, "高", 3) == 0) return "high";
    if (strncmp(b, "medium", 6) == 0 || strncmp(b, "mid", 3) == 0 || strncmp(b, "中", 3) == 0) return "medium";
    if (strncmp(b, "low", 3) == 0 || strncmp(b, "低", 3) == 0) return "low";
    return def;
}

static void cite_note_node(int idx, int nn, int* cite_used, int* cite_order, int* cite_n) {
    if (idx < 0 || idx >= nn || idx >= MAX_NODES) return;
    if (cite_used[idx]) return;
    cite_used[idx] = 1;
    if (*cite_n < MAX_NODES) cite_order[(*cite_n)++] = idx;
}

/* 从数组元素解析节点 id（支持字符串 / {id|node_id|member}） */
static int extract_node_idx(cJSON* it, const GNode* nodes, int nn) {
    const char* raw = NULL;
    char buf[160];
    if (cJSON_IsString(it) && it->valuestring) raw = it->valuestring;
    else if (cJSON_IsObject(it)) {
        raw = jstr(it, "id");
        if (!raw[0]) raw = jstr(it, "node_id");
        if (!raw[0]) raw = jstr(it, "member");
        if (!raw[0]) raw = jstr(it, "node");
    }
    if (!raw || !raw[0]) return -1;
    if (!trim_copy(buf, sizeof(buf), raw, 120)) return -1;
    return node_find(nodes, nn, buf);
}

/* 解析并规范化模型输出；返回 cJSON 响应字符串，*had_content 置 0 表示无任何有效内容 */
static char* build_response(const char* case_id, const GNode* nodes, int nn, const GEdge* edges, int ne,
                            cJSON* model, const Warns* w, int manual_mode, int max_rounds, int* had_content) {
    cJSON* out = NULL;
    cJSON* jclusters = NULL;
    cJSON* jcentral = NULL;
    cJSON* jpaths = NULL;
    cJSON* janom = NULL;
    cJSON* jcits = NULL;
    char* result = NULL;
    int cite_used[MAX_NODES];
    int cite_order[MAX_NODES];
    int cite_n = 0;
    int i, cnt, added;
    char summary[720] = "";

    if (had_content) *had_content = 0;
    memset(cite_used, 0, sizeof(cite_used));
    memset(cite_order, 0, sizeof(cite_order));

    jclusters = cJSON_CreateArray();
    jcentral = cJSON_CreateArray();
    jpaths = cJSON_CreateArray();
    janom = cJSON_CreateArray();
    jcits = cJSON_CreateArray();
    out = cJSON_CreateObject();
    if (!jclusters || !jcentral || !jpaths || !janom || !jcits || !out) goto cleanup;

    /* clusters */
    {
        cJSON* ja = obj_get(model, "clusters");
        cnt = (ja && cJSON_IsArray(ja)) ? cJSON_GetArraySize(ja) : 0;
        added = 0;
        for (i = 0; i < cnt && added < MAX_CLUSTERS; i++) {
            cJSON* it = cJSON_GetArrayItem(ja, i);
            char name[120], ev[300];
            const char* conf;
            int mids[MAX_MEMBERS];
            int nm = 0, k;
            cJSON* jm;
            cJSON* arr;
            cJSON* o;
            if (!it || !cJSON_IsObject(it)) continue;
            if (!trim_copy(name, sizeof(name), jstr(it, "name"), 80)) snprintf(name, sizeof(name), "%s", "聚类");
            jm = obj_get(it, "members");
            if (jm && cJSON_IsArray(jm)) {
                int mc = cJSON_GetArraySize(jm);
                for (k = 0; k < mc && nm < MAX_MEMBERS; k++) {
                    int idx = extract_node_idx(cJSON_GetArrayItem(jm, k), nodes, nn);
                    int d, dup = 0;
                    if (idx < 0) continue;
                    for (d = 0; d < nm; d++) { if (mids[d] == idx) { dup = 1; break; } }
                    if (dup) continue;
                    mids[nm++] = idx;
                }
            }
            if (nm == 0) continue; /* 反幻觉：无有效成员整条丢弃 */
            ev[0] = '\0';
            trim_copy(ev, sizeof(ev), jstr(it, "evidence"), 200);
            if (!ev[0]) trim_copy(ev, sizeof(ev), jstr(it, "basis"), 200);
            conf = norm_conf(jstr(it, "confidence"), "low");
            o = cJSON_CreateObject();
            if (!o) continue;
            cJSON_AddStringToObject(o, "name", name);
            arr = cJSON_CreateArray();
            if (arr) {
                for (k = 0; k < nm; k++) {
                    cJSON_AddItemToArray(arr, cJSON_CreateString(nodes[mids[k]].id));
                    cite_note_node(mids[k], nn, cite_used, cite_order, &cite_n);
                }
                cJSON_AddItemToObject(o, "members", arr);
            }
            cJSON_AddStringToObject(o, "evidence", ev);
            cJSON_AddStringToObject(o, "confidence", conf);
            cJSON_AddItemToArray(jclusters, o);
            added++;
        }
    }

    /* central_nodes */
    {
        cJSON* ja = obj_get(model, "central_nodes");
        int used_ids[MAX_CENTRAL];
        int nu = 0;
        cnt = (ja && cJSON_IsArray(ja)) ? cJSON_GetArraySize(ja) : 0;
        added = 0;
        for (i = 0; i < cnt && added < MAX_CENTRAL; i++) {
            cJSON* it = cJSON_GetArrayItem(ja, i);
            int idx = -1, d, dup = 0;
            char reason[260];
            cJSON* o;
            if (!it) continue;
            idx = extract_node_idx(it, nodes, nn);
            if (idx < 0) continue;
            for (d = 0; d < nu; d++) { if (used_ids[d] == idx) { dup = 1; break; } }
            if (dup) continue;
            reason[0] = '\0';
            if (cJSON_IsObject(it))
                trim_copy(reason, sizeof(reason), jstr(it, "reason"), 200);
            if (!reason[0] && cJSON_IsObject(it))
                trim_copy(reason, sizeof(reason), jstr(it, "why"), 200);
            o = cJSON_CreateObject();
            if (!o) continue;
            cJSON_AddStringToObject(o, "id", nodes[idx].id);
            cJSON_AddStringToObject(o, "reason", reason);
            cJSON_AddItemToArray(jcentral, o);
            used_ids[nu++] = idx;
            cite_note_node(idx, nn, cite_used, cite_order, &cite_n);
            added++;
        }
    }

    /* paths */
    {
        cJSON* ja = obj_get(model, "paths");
        cnt = (ja && cJSON_IsArray(ja)) ? cJSON_GetArraySize(ja) : 0;
        added = 0;
        for (i = 0; i < cnt && added < MAX_PATHS; i++) {
            cJSON* it = cJSON_GetArrayItem(ja, i);
            cJSON* js;
            int sids[MAX_STEPS];
            int ns = 0, k, ok = 1;
            char rchain[260], sig[300];
            cJSON* o;
            cJSON* arr;
            if (!it || !cJSON_IsObject(it)) continue;
            js = obj_get(it, "steps");
            if (js && cJSON_IsArray(js)) {
                int sc = cJSON_GetArraySize(js);
                for (k = 0; k < sc && ns < MAX_STEPS; k++) {
                    int idx = extract_node_idx(cJSON_GetArrayItem(js, k), nodes, nn);
                    if (idx < 0) { ok = 0; break; }
                    sids[ns++] = idx;
                }
            }
            if (!ok) continue;
            if (ns < 2) {
                int fi = extract_node_idx(obj_get(it, "from"), nodes, nn);
                int ti = extract_node_idx(obj_get(it, "to"), nodes, nn);
                if (fi < 0 || ti < 0 || fi == ti || edge_find(edges, ne, nodes[fi].id, nodes[ti].id) < 0) continue;
                sids[0] = fi; sids[1] = ti; ns = 2;
            }
            ok = 1;
            for (k = 0; k + 1 < ns; k++) {
                if (edge_find(edges, ne, nodes[sids[k]].id, nodes[sids[k + 1]].id) < 0) { ok = 0; break; }
            }
            if (!ok) continue; /* 相邻步必须命中真实边 */
            rchain[0] = '\0';
            trim_copy(rchain, sizeof(rchain), jstr(it, "relation_chain"), 180);
            sig[0] = '\0';
            trim_copy(sig, sizeof(sig), jstr(it, "significance"), 220);
            o = cJSON_CreateObject();
            if (!o) continue;
            cJSON_AddStringToObject(o, "from", nodes[sids[0]].id);
            cJSON_AddStringToObject(o, "to", nodes[sids[ns - 1]].id);
            arr = cJSON_CreateArray();
            if (arr) {
                for (k = 0; k < ns; k++) {
                    cJSON_AddItemToArray(arr, cJSON_CreateString(nodes[sids[k]].id));
                    cite_note_node(sids[k], nn, cite_used, cite_order, &cite_n);
                }
                cJSON_AddItemToObject(o, "steps", arr);
            }
            cJSON_AddStringToObject(o, "relation_chain", rchain);
            cJSON_AddStringToObject(o, "significance", sig);
            cJSON_AddItemToArray(jpaths, o);
            added++;
        }
    }

    /* anomalies */
    {
        cJSON* ja = obj_get(model, "anomalies");
        cnt = (ja && cJSON_IsArray(ja)) ? cJSON_GetArraySize(ja) : 0;
        added = 0;
        for (i = 0; i < cnt && added < MAX_ANOM; i++) {
            cJSON* it = cJSON_GetArrayItem(ja, i);
            char desc[320], sug[280];
            const char* risk;
            int nids[MAX_MEMBERS];
            int nnodes = 0, k;
            int ef[MAX_AEDGES], et[MAX_AEDGES];
            int ned = 0;
            cJSON* jn;
            cJSON* je;
            cJSON* o;
            cJSON* arr;
            if (!it || !cJSON_IsObject(it)) continue;
            if (!trim_copy(desc, sizeof(desc), jstr(it, "description"), 240)) continue;
            jn = obj_get(it, "nodes");
            if (jn && cJSON_IsArray(jn)) {
                int nc = cJSON_GetArraySize(jn);
                for (k = 0; k < nc && nnodes < MAX_MEMBERS; k++) {
                    int idx = extract_node_idx(cJSON_GetArrayItem(jn, k), nodes, nn);
                    int d, dup = 0;
                    if (idx < 0) continue;
                    for (d = 0; d < nnodes; d++) { if (nids[d] == idx) { dup = 1; break; } }
                    if (dup) continue;
                    nids[nnodes++] = idx;
                }
            }
            je = obj_get(it, "edges");
            if (je && cJSON_IsArray(je)) {
                int ec = cJSON_GetArraySize(je);
                for (k = 0; k < ec && ned < MAX_AEDGES; k++) {
                    cJSON* eo = cJSON_GetArrayItem(je, k);
                    int fi, ti, d, dup = 0;
                    if (!eo || !cJSON_IsObject(eo)) continue;
                    fi = extract_node_idx(obj_get(eo, "from"), nodes, nn);
                    ti = extract_node_idx(obj_get(eo, "to"), nodes, nn);
                    if (fi < 0 || ti < 0) continue;
                    if (edge_find(edges, ne, nodes[fi].id, nodes[ti].id) < 0) continue;
                    for (d = 0; d < ned; d++) {
                        if (ef[d] == fi && et[d] == ti) { dup = 1; break; }
                    }
                    if (dup) continue;
                    ef[ned] = fi; et[ned] = ti; ned++;
                    /* 边端点也纳入该异常的节点依据（真实节点） */
                    {
                        int endpoints[2];
                        int e;
                        endpoints[0] = fi; endpoints[1] = ti;
                        for (e = 0; e < 2; e++) {
                            int idx = endpoints[e], d2, dup2 = 0;
                            if (nnodes >= MAX_MEMBERS) break;
                            for (d2 = 0; d2 < nnodes; d2++) { if (nids[d2] == idx) { dup2 = 1; break; } }
                            if (!dup2) nids[nnodes++] = idx;
                        }
                    }
                }
            }
            if (nnodes == 0 && ned == 0) continue; /* 无可追溯节点/边 -> 丢弃 */
            risk = norm_conf(jstr(it, "risk"), "medium");
            sug[0] = '\0';
            trim_copy(sug, sizeof(sug), jstr(it, "suggestion"), 200);
            if (!sug[0]) trim_copy(sug, sizeof(sug), jstr(it, "advice"), 200);
            o = cJSON_CreateObject();
            if (!o) continue;
            cJSON_AddStringToObject(o, "description", desc);
            arr = cJSON_CreateArray();
            if (arr) {
                for (k = 0; k < nnodes; k++) {
                    cJSON_AddItemToArray(arr, cJSON_CreateString(nodes[nids[k]].id));
                    cite_note_node(nids[k], nn, cite_used, cite_order, &cite_n);
                }
                cJSON_AddItemToObject(o, "nodes", arr);
            }
            arr = cJSON_CreateArray();
            if (arr) {
                for (k = 0; k < ned; k++) {
                    cJSON* eo = cJSON_CreateObject();
                    if (!eo) continue;
                    cJSON_AddStringToObject(eo, "from", nodes[ef[k]].id);
                    cJSON_AddStringToObject(eo, "to", nodes[et[k]].id);
                    cJSON_AddItemToArray(arr, eo);
                }
                cJSON_AddItemToObject(o, "edges", arr);
            }
            cJSON_AddStringToObject(o, "risk", risk);
            cJSON_AddStringToObject(o, "suggestion", sug);
            cJSON_AddItemToArray(janom, o);
            added++;
        }
    }

    summary[0] = '\0';
    trim_copy(summary, sizeof(summary), jstr(model, "summary"), 600);

    if (!summary[0] && cJSON_GetArraySize(jclusters) == 0 && cJSON_GetArraySize(jcentral) == 0 &&
        cJSON_GetArraySize(jpaths) == 0 && cJSON_GetArraySize(janom) == 0) {
        goto cleanup; /* 无可解析内容：调用方按无效 JSON 处理（并触发重试） */
    }
    if (had_content) *had_content = 1;

    /* 顶层 citations：按保留条目的引用顺序去重回填真实节点元信息 */
    for (i = 0; i < cite_n; i++) {
        int idx = cite_order[i];
        cJSON* c;
        char ref[160];
        if (idx < 0 || idx >= nn) continue;
        snprintf(ref, sizeof(ref), "node:%s", nodes[idx].id);
        c = cJSON_CreateObject();
        if (!c) continue;
        cJSON_AddStringToObject(c, "ref_id", ref);
        cJSON_AddStringToObject(c, "type", nodes[idx].kind[0] ? nodes[idx].kind : nodes[idx].type);
        cJSON_AddStringToObject(c, "title", nodes[idx].label);
        cJSON_AddStringToObject(c, "snippet", nodes[idx].detail);
        cJSON_AddItemToArray(jcits, c);
    }

    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "tool", "graph_reason");
    cJSON_AddStringToObject(out, "case_id", case_id ? case_id : "");
    cJSON_AddNumberToObject(out, "node_count", nn);
    cJSON_AddNumberToObject(out, "edge_count", ne);
    cJSON_AddItemToObject(out, "clusters", jclusters); jclusters = NULL;
    cJSON_AddItemToObject(out, "central_nodes", jcentral); jcentral = NULL;
    cJSON_AddItemToObject(out, "paths", jpaths); jpaths = NULL;
    cJSON_AddItemToObject(out, "anomalies", janom); janom = NULL;
    cJSON_AddStringToObject(out, "summary", summary);

    {
        cJSON* prev = cJSON_CreateArray();
        int lim = nn < 50 ? nn : 50;
        if (prev) {
            for (i = 0; i < lim; i++) {
                cJSON* o = cJSON_CreateObject();
                if (!o) continue;
                cJSON_AddStringToObject(o, "id", nodes[i].id);
                cJSON_AddStringToObject(o, "label", nodes[i].label);
                cJSON_AddStringToObject(o, "type", nodes[i].type);
                cJSON_AddStringToObject(o, "detail", nodes[i].detail);
                cJSON_AddItemToArray(prev, o);
            }
            cJSON_AddItemToObject(out, "nodes_preview", prev);
        }
    }
    {
        cJSON* prev = cJSON_CreateArray();
        int lim = ne < 80 ? ne : 80;
        if (prev) {
            for (i = 0; i < lim; i++) {
                cJSON* o = cJSON_CreateObject();
                if (!o) continue;
                cJSON_AddStringToObject(o, "from", edges[i].from);
                cJSON_AddStringToObject(o, "to", edges[i].to);
                cJSON_AddStringToObject(o, "relation", edges[i].relation);
                cJSON_AddStringToObject(o, "detail", edges[i].detail);
                cJSON_AddNumberToObject(o, "weight", edges[i].weight);
                cJSON_AddItemToArray(prev, o);
            }
            cJSON_AddItemToObject(out, "edges_preview", prev);
        }
    }
    cJSON_AddItemToObject(out, "citations", jcits); jcits = NULL;
    cJSON_AddNumberToObject(out, "candidate_count", nn + ne);
    cJSON_AddBoolToObject(out, "manual_mode", manual_mode ? 1 : 0);
    cJSON_AddNumberToObject(out, "max_rounds", max_rounds);
    cJSON_AddBoolToObject(out, "ai_enhanced", 1);
    cJSON_AddStringToObject(out, "ai_error", "");
    {
        cJSON* jw = cJSON_CreateArray();
        if (jw) {
            for (i = 0; i < (w ? w->n : 0); i++) cJSON_AddItemToArray(jw, cJSON_CreateString(w->items[i]));
            cJSON_AddItemToObject(out, "warnings", jw);
        }
    }
    cJSON_AddBoolToObject(out, "requires_human_review", 1);

    result = cJSON_PrintUnformatted(out);

cleanup:
    if (jclusters) cJSON_Delete(jclusters);
    if (jcentral) cJSON_Delete(jcentral);
    if (jpaths) cJSON_Delete(jpaths);
    if (janom) cJSON_Delete(janom);
    if (jcits) cJSON_Delete(jcits);
    if (out) cJSON_Delete(out);
    if (had_content && !*had_content && result) { free(result); result = NULL; }
    return result;
}

/* ================= 入口 ================= */
char* XzGraphReason(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* jcase;
    cJSON* jnodes;
    cJSON* jedges;
    cJSON* jopts;
    char case_in[136] = "";
    char actual_case[136] = "";
    GNode* nodes = NULL;
    GEdge* edges = NULL;
    MapEnt* mm = NULL;
    int nn = 0, ne = 0;
    int manual_mode = 0;
    int input_edge_entries = 0;
    int max_rounds = 1;
    Warns warns;
    char* user_prompt = NULL;
    char* model_out = NULL;
    char* result = NULL;
    char merr[512] = "";
    char msg[MSG_CAP];
    msg[0] = 0;
    int attempt;
    int rc;

    if (err && err_cap > 0) err[0] = '\0';
    if (!req_json || !req_json[0])
        return err_json("NO_INPUT", "请求体为空：请输入包含 case_id 或 nodes/edges 的 JSON 请求", err, err_cap);

    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return err_json("BAD_REQUEST", "请求体不是合法 JSON 对象", err, err_cap);
    }
    jcase = obj_get(root, "case_id");
    if (jcase && cJSON_IsString(jcase) && jcase->valuestring)
        trim_copy(case_in, sizeof(case_in), jcase->valuestring, 128);

    jopts = obj_get(root, "options");
    if (jopts && cJSON_IsObject(jopts)) {
        cJSON* jmr = obj_get(jopts, "max_rounds");
        if (jmr && cJSON_IsNumber(jmr)) {
            max_rounds = jmr->valueint;
            if (max_rounds < 1) max_rounds = 1;
            if (max_rounds > 3) max_rounds = 3;
        }
    }

    jnodes = obj_get(root, "nodes");
    jedges = obj_get(root, "edges");
    if (jnodes && !cJSON_IsArray(jnodes)) {
        cJSON_Delete(root);
        return err_json("BAD_REQUEST", "nodes 字段必须为数组", err, err_cap);
    }
    if (jedges && !cJSON_IsArray(jedges)) {
        cJSON_Delete(root);
        return err_json("BAD_REQUEST", "edges 字段必须为数组", err, err_cap);
    }

    nodes = (GNode*)calloc((size_t)MAX_NODES, sizeof(GNode));
    edges = (GEdge*)calloc((size_t)MAX_EDGES, sizeof(GEdge));
    mm = (MapEnt*)calloc((size_t)MAX_MAP, sizeof(MapEnt));
    if (!nodes || !edges || !mm) {
        if (nodes) free(nodes);
        if (edges) free(edges);
        if (mm) free(mm);
        cJSON_Delete(root);
        return err_json("DB_UNAVAILABLE", "内存不足，无法构建图谱候选", err, err_cap);
    }
    warns.n = 0;
    manual_mode = case_in[0] ? 0 : 1;

    /* 1) 手动节点 */
    if (jnodes) {
        int cnt = cJSON_GetArraySize(jnodes);
        int i, nm = 0;
        for (i = 0; i < cnt && i < 200; i++) {
            cJSON* it = cJSON_GetArrayItem(jnodes, i);
            char raw[160], canon[160], lab[200], det[300];
            const char* idraw;
            const char* typ;
            if (!it || !cJSON_IsObject(it)) continue;
            idraw = jstr(it, "id");
            if (!idraw[0]) idraw = jstr(it, "node_id");
            if (!trim_copy(raw, sizeof(raw), idraw, 120)) continue;
            if (!manual_canon(raw, canon, sizeof(canon))) continue;
            if (!trim_copy(lab, sizeof(lab), jstr(it, "label"), 100) || !lab[0])
                snprintf(lab, sizeof(lab), "%s", raw);
            det[0] = '\0';
            trim_copy(det, sizeof(det), jstr(it, "detail"), 220);
            if (!det[0]) trim_copy(det, sizeof(det), jstr(it, "desc"), 220);
            typ = norm_node_type(jstr(it, "type"));
            node_add(nodes, &nn, MAX_NODES, canon, "manual", typ, lab, det, &warns);
            if (nm < MAX_MAP) {
                snprintf(mm[nm].raw, sizeof(mm[nm].raw), "%s", raw);
                snprintf(mm[nm].canon, sizeof(mm[nm].canon), "%s", canon);
                nm++;
            }
        }
    }

    /* 2) 手动边 */
    if (jedges) {
        int cnt = cJSON_GetArraySize(jedges);
        int i;
        input_edge_entries = cnt;
        for (i = 0; i < cnt && i < 400; i++) {
            cJSON* it = cJSON_GetArrayItem(jedges, i);
            char fb[160], tb[160];
            const char* from;
            const char* to;
            const char* rel;
            char det[240];
            double wgt = 1.0;
            cJSON* jw;
            if (!it || !cJSON_IsObject(it)) continue;
            from = manual_resolve(mm, MAX_MAP, nodes, nn, jstr(it, "from"), fb, sizeof(fb));
            to = manual_resolve(mm, MAX_MAP, nodes, nn, jstr(it, "to"), tb, sizeof(tb));
            if (!from || !to) { warn_add(&warns, "手动边端点不存在，已丢弃该边"); continue; }
            rel = jstr(it, "relation");
            if (!rel[0]) rel = jstr(it, "rel");
            if (!rel[0]) rel = "关联";
            det[0] = '\0';
            trim_copy(det, sizeof(det), jstr(it, "detail"), 180);
            jw = obj_get(it, "weight");
            if (jw && cJSON_IsNumber(jw)) wgt = jw->valuedouble;
            edge_add(edges, &ne, MAX_EDGES, nodes, nn, from, to, rel, det, wgt, &warns);
        }
    }

    /* 3) DB 候选（纯手动模式不访问 DB） */
    if (!manual_mode) {
        int brc = build_db_graph(case_in, nodes, &nn, edges, &ne, actual_case, (int)sizeof(actual_case),
                                 &warns, MAX_NODES, MAX_EDGES);
        if (brc == -2) {
            free(nodes); free(edges); free(mm); cJSON_Delete(root);
            return err_json("DB_UNAVAILABLE", "数据库未就绪：无法读取案件图谱数据", err, err_cap);
        }
        if (brc == -3) {
            snprintf(msg, sizeof(msg), "案件不存在：未在案件库中找到 case_id/案号 %s", case_in);
            free(nodes); free(edges); free(mm); cJSON_Delete(root);
            return err_json("CASE_NOT_FOUND", msg, err, err_cap);
        }
        if (brc == -4) {
            free(nodes); free(edges); free(mm); cJSON_Delete(root);
            return err_json("DB_ERROR", "读取案件图谱数据失败：数据库查询异常", err, err_cap);
        }
    } else if (nn == 0 && input_edge_entries == 0) {
        free(nodes); free(edges); free(mm); cJSON_Delete(root);
        return err_json("BAD_REQUEST", "缺少 case_id 且未提供节点/边：请传入 case_id 或 nodes/edges", err, err_cap);
    }

    if (nn <= 0) {
        free(nodes); free(edges); free(mm); cJSON_Delete(root);
        return err_json("NO_INPUT", "未构建到任何有效图谱节点（手动与案件库均无数据）", err, err_cap);
    }
    if (nn > MAX_NODES) nn = MAX_NODES;
    if (ne > MAX_EDGES) ne = MAX_EDGES;

    /* 4) 模型配置检查：未配置直接透明失败，不降级编造 */
    if (!AiHasDeepSeek()) {
        snprintf(msg, sizeof(msg),
                 "大模型未配置：未配置 DeepSeek API Key，请在设置中配置大模型/DeepSeek 后重试。");
        free(nodes); free(edges); free(mm); cJSON_Delete(root);
        return err_json("LLM_UNAVAILABLE", msg, err, err_cap);
    }

    {
        const char* use_case = actual_case[0] ? actual_case : (case_in[0] ? case_in : "manual");
        const char* out_case = actual_case[0] ? actual_case : case_in;
        int had_content = 0;
        int last_parse_fail = 0;

        model_out = (char*)malloc(MODEL_OUT_CAP);
        if (!model_out) {
            free(nodes); free(edges); free(mm); cJSON_Delete(root);
            return err_json("LLM_ERROR", "内存不足", err, err_cap);
        }

        /* 5) 两次尝试：首次正常清单 max_tokens=4096；截断/无效时压缩清单 + max_tokens=8192 重试 1 次 */
        for (attempt = 0; attempt < 2; attempt++) {
            int compact = (attempt == 1);
            int max_tokens = compact ? 8192 : 4096;
            int budget = compact ? PROMPT_BUDGET_C : PROMPT_BUDGET;
            cJSON* parsed = NULL;
            char* cleaned;

            user_prompt = build_prompt_json(use_case, nodes, nn, edges, ne, compact, budget);
            if (!user_prompt) {
                free(model_out);
                free(nodes); free(edges); free(mm); cJSON_Delete(root);
                return err_json("LLM_ERROR", "构造大模型请求失败（内存不足）", err, err_cap);
            }
            model_out[0] = '\0';
            merr[0] = '\0';
            rc = AiJsonSimpleRoleMax("chat", use_case, SYS_PROMPT, user_prompt, max_tokens,
                                     model_out, MODEL_OUT_CAP, merr, (int)sizeof(merr));
            free(user_prompt);
            user_prompt = NULL;

            if (!rc) {
                if (!AiHasDeepSeek() || strstr(merr, "未配置")) {
                    snprintf(msg, sizeof(msg),
                             "大模型未配置：%s（请在设置中配置大模型/DeepSeek 后重试）",
                             merr[0] ? merr : "未配置 DeepSeek API Key");
                    free(model_out); free(nodes); free(edges); free(mm); cJSON_Delete(root);
                    return err_json("LLM_UNAVAILABLE", msg, err, err_cap);
                }
                snprintf(msg, sizeof(msg),
                         "调用大模型失败：%s（请检查网络连接，并在设置中配置大模型/DeepSeek 后重试）",
                         merr[0] ? merr : "未知错误");
                free(model_out); free(nodes); free(edges); free(mm); cJSON_Delete(root);
                return err_json("LLM_ERROR", msg, err, err_cap);
            }

            cleaned = strip_code_fence(model_out);
            if (!cleaned[0]) {
                last_parse_fail = 1;
                if (attempt == 0) continue;
                break;
            }
            parsed = parse_model_json(cleaned);
            if (!parsed) {
                last_parse_fail = 1;
                if (attempt == 0) continue;
                {
                    char snip[220] = "";
                    clip_utf8(snip, sizeof(snip), cleaned, 180);
                    snprintf(msg, sizeof(msg),
                             "大模型返回内容不是合法 JSON 对象，无法解析（已压缩清单重试 1 次仍失败）；返回摘要：%s",
                             snip[0] ? snip : "（空）");
                    last_parse_fail = 2;
                }
                break;
            }
            result = build_response(out_case, nodes, nn, edges, ne, parsed, &warns,
                                    manual_mode, max_rounds, &had_content);
            cJSON_Delete(parsed);
            if (result && had_content) break;
            if (result) { free(result); result = NULL; }
            last_parse_fail = 1;
            if (attempt == 0) continue;
            snprintf(msg, sizeof(msg),
                     "大模型返回 JSON 缺少有效图谱推理字段（clusters/central_nodes/paths/anomalies/summary 均为空或全部未命中候选节点/边），无法生成图谱推理结果。");
            break;
        }

        free(model_out);
        model_out = NULL;

        if (result && had_content) {
            free(nodes); free(edges); free(mm); cJSON_Delete(root);
            return result;
        }
        free(nodes); free(edges); free(mm); cJSON_Delete(root);
        if (last_parse_fail == 2 && msg[0]) return err_json("LLM_INVALID_JSON", msg, err, err_cap);
        return err_json("LLM_INVALID_JSON",
                        msg[0] ? msg : "大模型返回内容无法解析为有效图谱推理结果（已重试 1 次仍失败）。",
                        err, err_cap);
    }
}
