/* xz_evidgaps.c - 犀照「待补证据清单」（只读汇总真实案件数据 + 大模型识别应取未取证据 + 可核对引用）
 *
 * 建议 HTTP 接入（主线程 agent_api.c）：POST /evidence/gaps -> XzEvidGaps（只读计算，不写 DB）
 * 入口：char* XzEvidGaps(const char* req_json, char* err, int err_cap);
 * 请求：{"case_id":"必填（案件 id 或案号）","focus":"可选：特别关注的罪名/方向/阶段"}
 *
 * 流程：
 *   1) 只读扫描本案真实 SQLite（DbLock + S.prepare_v2；绝不写库）：
 *      cases / evidence（含 evidence COUNT 作为 existing_count）/ evidence_items /
 *      documents / deadlines / measures / inquiry_clues（存在则自适应取列）/
 *      case_memory / health_issues / memory_conflicts / case_events /
 *      scene_worlds / case_persons+persons（仅姓名/性别/标签/角色，不读证件号）/
 *      properties。每条候选有唯一 ref_id，摘要按 UTF-8 边界截断；
 *      总量限制（<=100 条 / 候选 JSON 预算 8800 字节）。
 *      绝不读取 app_settings / users / auth_sessions 等密钥/敏感配置表。
 *   2) DB 未就绪 -> DB_UNAVAILABLE；无 cases 表/空库/查询失败 -> DB_ERROR；
 *      案件不存在 -> CASE_NOT_FOUND；绝不伪造。
 *   3) 调用 AiJsonSimpleRoleMax("chat", case_id, system, user, 4096, out, 64KB, ...)。
 *      模型返回无法解析为 JSON 时，自动以 max_tokens=8192 + 压缩候选提示重试 1 次。
 *   4) 失败透明：LLM_UNAVAILABLE / LLM_INVALID_JSON / LLM_ERROR，不降级规则假装成功。
 *   5) C 侧规范化：剥 ```json 围栏（容错提取首尾花括号）；have[].refs 与
 *      gaps[].related_refs 逐字校验候选池（去重）；have 无有效 refs 整条丢弃；
 *      gaps 无有效 related_refs 仍保留（related_refs:[]）；category/priority 白名单归一；
 *      gaps<=8、have<=8、notes<=6；字段 UTF-8 边界截断；回填 citations；
 *      固定 requires_human_review=true。
 *
 * 兼容：C99 / OHOS clang（不出现多字节字符常量；仅普通 UTF-8 字符串字面量）。 */

#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "db.h"
#include "cJSON.h"
#include "ai.h"
#include "xz_evidgaps.h"

#define MODEL_OUT_CAP      (64 * 1024)
#define MSG_CAP            1024
#define MAX_CAND           100
#define CAND_BYTE_BUDGET   8800
#define COMPACT_CAND       60
#define MAX_GAPS           8
#define MAX_HAVE           8
#define MAX_NOTES          6
#define MAX_REFS_PER_ITEM  6
#define MAX_REL_REFS       6
#define N_TYPES            14

/* 候选条目（字段均按 UTF-8 边界截断） */
typedef struct {
    char ref_id[128];
    char type[20];
    char title[160];
    char snippet[280];
} Cand;

typedef struct {
    char real_id[128];
    char case_type[64];
    int existing_count;
    int counts[N_TYPES];
} BuildMeta;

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
    cJSON_AddStringToObject(r, "tool", "evidence_gaps");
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
            else { i++; continue; } /* 非法首字节丢弃 */
            if (j + need > max_bytes) break;
            for (k = 1; k < need; k++) {
                unsigned char cc = (unsigned char)src[i + k];
                if (cc == 0 || (cc & 0xC0) != 0x80) break;
            }
            if (k < need) { i++; continue; } /* 不完整序列丢弃 */
            memcpy(dst + j, src + i, need);
            j += need;
            i += need;
        }
    }
    dst[j] = '\0';
}

/* 从 sqlite 行取文本列（NULL 视为 ""） */
static const char* txt_col(sqlite3_stmt* st, int idx) {
    const unsigned char* v = S.column_text(st, idx);
    return v ? (const char*)v : "";
}

/* 字符串追加（带长度保护） */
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

/* 添加候选：返回 1 成功 / 0 跳过（重复或非法）/ -1 达到总量预算（调用方应停止该表遍历） */
static int cand_add(Cand* cands, int* n, int* used_bytes, int max, int budget,
                    const char* ref, const char* type, const char* title, const char* snippet,
                    int title_cap, int snip_cap) {
    char t[160], s[280];
    int cost, i;
    if (!cands || !n || !used_bytes || *n >= max) return -1;
    if (!ref || !ref[0]) return 0;
    for (i = 0; i < *n; i++) {
        if (strcmp(cands[i].ref_id, ref) == 0) return 0;
    }
    clip_utf8(t, sizeof(t), title, (size_t)title_cap);
    clip_utf8(s, sizeof(s), snippet, (size_t)snip_cap);
    if (!t[0]) snprintf(t, sizeof(t), "%s", (type && type[0]) ? type : "entry");
    cost = 48 + (int)strlen(ref) + (int)strlen(type ? type : "") + (int)strlen(t) + (int)strlen(s);
    if (*used_bytes + cost > budget) return -1;
    memset(&cands[*n], 0, sizeof(cands[*n]));
    snprintf(cands[*n].ref_id, sizeof(cands[*n].ref_id), "%s", ref);
    snprintf(cands[*n].type, sizeof(cands[*n].type), "%s", type ? type : "");
    snprintf(cands[*n].title, sizeof(cands[*n].title), "%s", t);
    snprintf(cands[*n].snippet, sizeof(cands[*n].snippet), "%s", s);
    (*n)++;
    *used_bytes += cost;
    return 1;
}

/* 构建该案件候选池（只读）。返回值：
 *   >=1 候选数（含 case 条目）
 *   -1  DB 未就绪
 *   -2  数据库为空（无 cases 表或没有任何案件）
 *   -3  案件不存在（cases 非空但未匹配 case_id/case_no） */
static int build_candidates(const char* case_in, Cand* cands, int max, int budget,
                            BuildMeta* meta) {
    int n = 0, used = 0, i;
    int cnt[N_TYPES];
    char sql[1024];
    sqlite3_stmt* st = NULL;
    char real_id[128] = "";
    int ok;
    for (i = 0; i < N_TYPES; i++) cnt[i] = 0;
    if (meta) {
        meta->real_id[0] = '\0';
        meta->case_type[0] = '\0';
        meta->existing_count = 0;
        for (i = 0; i < N_TYPES; i++) meta->counts[i] = 0;
    }
    if (!g_db) return -1;

    DbLock();

    /* 0) cases 表存在性 / 是否为空 */
    if (!table_exists_locked("cases")) { DbUnlock(); return -2; }
    ok = 0;
    if (S.prepare_v2(g_db, "SELECT COUNT(*) FROM cases", -1, &st, NULL) == SQLITE_OK) {
        if (S.step(st) == SQLITE_ROW && (int)S.column_int(st, 0) > 0) ok = 1;
        S.finalize(st);
        st = NULL;
    }
    if (!ok) { DbUnlock(); return -2; }

    /* 1) 定位案件（支持 id 或案号），并生成 case:<id> 条目 */
    if (S.prepare_v2(g_db,
        "SELECT id, COALESCE(case_no,''), COALESCE(title,''), COALESCE(type,''), COALESCE(status,''), "
        "COALESCE(severity,''), COALESCE(summary,''), COALESCE(occurred_at,''), COALESCE(created_at,''), "
        "COALESCE(owner,'') "
        "FROM cases WHERE id=? OR case_no=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, case_in, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, case_in, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            const char* id = txt_col(st, 0);
            const char* case_no = txt_col(st, 1);
            const char* title = txt_col(st, 2);
            const char* typ = txt_col(st, 3);
            const char* status = txt_col(st, 4);
            const char* sev = txt_col(st, 5);
            const char* summary = txt_col(st, 6);
            const char* occurred = txt_col(st, 7);
            const char* created = txt_col(st, 8);
            char ref[192], snip[700], tbuf[200];
            if (id[0]) snprintf(real_id, sizeof(real_id), "%s", id);
            if (meta && typ[0]) snprintf(meta->case_type, sizeof(meta->case_type), "%s", typ);
            snprintf(ref, sizeof(ref), "case:%s", real_id);
            snip[0] = 0;
            if (case_no[0]) { sappend(snip, sizeof(snip), "案号 "); sappend(snip, sizeof(snip), case_no); sappend(snip, sizeof(snip), "；"); }
            if (typ[0]) { sappend(snip, sizeof(snip), "类型 "); sappend(snip, sizeof(snip), typ); sappend(snip, sizeof(snip), "；"); }
            if (status[0]) { sappend(snip, sizeof(snip), "状态 "); sappend(snip, sizeof(snip), status); sappend(snip, sizeof(snip), "；"); }
            if (sev[0]) { sappend(snip, sizeof(snip), "严重程度 "); sappend(snip, sizeof(snip), sev); sappend(snip, sizeof(snip), "；"); }
            if (occurred[0]) { sappend(snip, sizeof(snip), "发案时间 "); sappend(snip, sizeof(snip), occurred); sappend(snip, sizeof(snip), "；"); }
            if (summary[0]) { sappend(snip, sizeof(snip), "摘要 "); sappend(snip, sizeof(snip), summary); sappend(snip, sizeof(snip), "；"); }
            if (created[0]) { sappend(snip, sizeof(snip), "登记时间 "); sappend(snip, sizeof(snip), created); }
            if (title[0]) snprintf(tbuf, sizeof(tbuf), "%s", title);
            else if (case_no[0]) snprintf(tbuf, sizeof(tbuf), "%s", case_no);
            else snprintf(tbuf, sizeof(tbuf), "%s", real_id);
            if (cand_add(cands, &n, &used, max, budget, ref, "case", tbuf, snip, 90, 200) == 1) cnt[0]++;
        }
        S.finalize(st);
        st = NULL;
    }
    if (!real_id[0]) { DbUnlock(); return -3; }
    if (meta) snprintf(meta->real_id, sizeof(meta->real_id), "%s", real_id);

    /* existing_count：本案 evidence 表真实条数（COUNT，不受候选上限影响） */
    if (table_exists_locked("evidence")) {
        if (S.prepare_v2(g_db, "SELECT COUNT(*) FROM evidence WHERE case_id=?", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW && meta) meta->existing_count = (int)S.column_int(st, 0);
            S.finalize(st);
        }
        st = NULL;
    }

    if (n >= max || used >= budget) { DbUnlock(); goto done; }

    /* 2) evidence（证据：编号·类型 标题；描述/状态/采集时间/来源 摘要） */
    if (table_exists_locked("evidence")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(code,''), COALESCE(type,''), COALESCE(status,''), COALESCE(description,''), "
            "COALESCE(collected_at,''), COALESCE(source,'') FROM evidence WHERE case_id=? "
            "ORDER BY COALESCE(NULLIF(collected_at,''),'') DESC, id LIMIT 40", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 16) {
                const char* id = txt_col(st, 0);
                const char* code = txt_col(st, 1);
                const char* type = txt_col(st, 2);
                const char* status = txt_col(st, 3);
                const char* desc = txt_col(st, 4);
                const char* collected = txt_col(st, 5);
                const char* source = txt_col(st, 6);
                char ref[192], snip[512], tbuf[200];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "evidence:%s", id);
                snip[0] = 0;
                if (desc[0]) { sappend(snip, sizeof(snip), desc); sappend(snip, sizeof(snip), "；"); }
                if (status[0]) { sappend(snip, sizeof(snip), "状态 "); sappend(snip, sizeof(snip), status); sappend(snip, sizeof(snip), "；"); }
                if (collected[0]) { sappend(snip, sizeof(snip), "采集时间 "); sappend(snip, sizeof(snip), collected); sappend(snip, sizeof(snip), "；"); }
                if (source[0]) { sappend(snip, sizeof(snip), "来源 "); sappend(snip, sizeof(snip), source); }
                if (code[0] && type[0]) snprintf(tbuf, sizeof(tbuf), "%s · %s", code, type);
                else if (code[0]) snprintf(tbuf, sizeof(tbuf), "%s", code);
                else if (type[0]) snprintf(tbuf, sizeof(tbuf), "%s证据", type);
                else snprintf(tbuf, sizeof(tbuf), "证据");
                ar = cand_add(cands, &n, &used, max, budget, ref, "evidence", tbuf, snip, 64, 132);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[1]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 3) evidence_items（证物项） */
    if (table_exists_locked("evidence_items") && col_exists_locked("evidence_items", "case_id")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(kind,''), COALESCE(label,''), COALESCE(note,''), COALESCE(created_at,'') "
            "FROM evidence_items WHERE case_id=? ORDER BY COALESCE(created_at,'') DESC, id LIMIT 8", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 4) {
                const char* id = txt_col(st, 0);
                const char* kind = txt_col(st, 1);
                const char* label = txt_col(st, 2);
                const char* note = txt_col(st, 3);
                const char* created = txt_col(st, 4);
                char ref[192], snip[400], tbuf[160];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "evidence_item:%s", id);
                snip[0] = 0;
                if (kind[0]) { sappend(snip, sizeof(snip), "类别 "); sappend(snip, sizeof(snip), kind); sappend(snip, sizeof(snip), "；"); }
                if (note[0]) { sappend(snip, sizeof(snip), note); sappend(snip, sizeof(snip), "；"); }
                if (created[0]) { sappend(snip, sizeof(snip), "登记 "); sappend(snip, sizeof(snip), created); }
                if (label[0]) snprintf(tbuf, sizeof(tbuf), "%s", label);
                else if (kind[0]) snprintf(tbuf, sizeof(tbuf), "%s", kind);
                else snprintf(tbuf, sizeof(tbuf), "证物项");
                ar = cand_add(cands, &n, &used, max, budget, ref, "evidence_item", tbuf, snip, 60, 96);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[2]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 4) documents（文书：类型/状态/日期/内容摘要） */
    if (table_exists_locked("documents")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(type,''), COALESCE(title,''), COALESCE(status,''), COALESCE(content,''), "
            "COALESCE(created_at,'') FROM documents WHERE case_id=? ORDER BY COALESCE(created_at,'') DESC, id LIMIT 24",
            -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 10) {
                const char* id = txt_col(st, 0);
                const char* type = txt_col(st, 1);
                const char* title = txt_col(st, 2);
                const char* status = txt_col(st, 3);
                const char* content = txt_col(st, 4);
                const char* created = txt_col(st, 5);
                char ref[192], snip[512], tbuf[200];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "document:%s", id);
                snip[0] = 0;
                if (type[0]) { sappend(snip, sizeof(snip), "类型 "); sappend(snip, sizeof(snip), type); sappend(snip, sizeof(snip), "；"); }
                if (status[0]) { sappend(snip, sizeof(snip), "状态 "); sappend(snip, sizeof(snip), status); sappend(snip, sizeof(snip), "；"); }
                if (created[0]) { sappend(snip, sizeof(snip), "日期 "); sappend(snip, sizeof(snip), created); sappend(snip, sizeof(snip), "；"); }
                if (content[0]) { sappend(snip, sizeof(snip), "内容 "); sappend(snip, sizeof(snip), content); }
                if (title[0]) snprintf(tbuf, sizeof(tbuf), "%s", title);
                else if (type[0]) snprintf(tbuf, sizeof(tbuf), "%s", type);
                else snprintf(tbuf, sizeof(tbuf), "文书");
                ar = cand_add(cands, &n, &used, max, budget, ref, "document", tbuf, snip, 64, 108);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[3]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 5) deadlines（期限） */
    if (table_exists_locked("deadlines")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(node_type,''), COALESCE(due_at,''), COALESCE(status,''), "
            "COALESCE(legal_basis,'') FROM deadlines WHERE case_id=? "
            "ORDER BY CASE WHEN UPPER(COALESCE(status,'')) IN ('DONE','CLOSED','COMPLETED','FINISHED') THEN 1 ELSE 0 END, "
            "COALESCE(due_at,'') ASC, id LIMIT 12", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 6) {
                const char* id = txt_col(st, 0);
                const char* node = txt_col(st, 1);
                const char* due = txt_col(st, 2);
                const char* status = txt_col(st, 3);
                const char* basis = txt_col(st, 4);
                char ref[192], snip[512], tbuf[160];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "deadline:%s", id);
                snip[0] = 0;
                if (due[0]) { sappend(snip, sizeof(snip), "到期时间 "); sappend(snip, sizeof(snip), due); sappend(snip, sizeof(snip), "；"); }
                if (status[0]) { sappend(snip, sizeof(snip), "状态 "); sappend(snip, sizeof(snip), status); sappend(snip, sizeof(snip), "；"); }
                if (basis[0]) { sappend(snip, sizeof(snip), "法律依据 "); sappend(snip, sizeof(snip), basis); }
                snprintf(tbuf, sizeof(tbuf), "%s", node[0] ? node : "期限内节点");
                ar = cand_add(cands, &n, &used, max, budget, ref, "deadline", tbuf, snip, 60, 110);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[4]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 6) measures（强制措施/侦查措施） */
    if (table_exists_locked("measures") && col_exists_locked("measures", "case_id")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(type,''), COALESCE(status,''), COALESCE(start_at,''), COALESCE(legal_basis,'') "
            "FROM measures WHERE case_id=? ORDER BY COALESCE(start_at,'') DESC, id LIMIT 8", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 4) {
                const char* id = txt_col(st, 0);
                const char* type = txt_col(st, 1);
                const char* status = txt_col(st, 2);
                const char* start = txt_col(st, 3);
                const char* basis = txt_col(st, 4);
                char ref[192], snip[400], tbuf[160];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "measure:%s", id);
                snip[0] = 0;
                if (status[0]) { sappend(snip, sizeof(snip), "状态 "); sappend(snip, sizeof(snip), status); sappend(snip, sizeof(snip), "；"); }
                if (start[0]) { sappend(snip, sizeof(snip), "开始时间 "); sappend(snip, sizeof(snip), start); sappend(snip, sizeof(snip), "；"); }
                if (basis[0]) { sappend(snip, sizeof(snip), "依据 "); sappend(snip, sizeof(snip), basis); }
                if (type[0]) snprintf(tbuf, sizeof(tbuf), "%s", type);
                else snprintf(tbuf, sizeof(tbuf), "强制措施");
                ar = cand_add(cands, &n, &used, max, budget, ref, "measure", tbuf, snip, 60, 104);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[5]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 7) inquiry_clues（可能尚未建表/列不固定：PRAGMA 自适应，安全跳过） */
    if (table_exists_locked("inquiry_clues") && col_exists_locked("inquiry_clues", "case_id")) {
        static const char* const label_names[] = { "label", "title", "name", "kind", "content", "payload" };
        static const char* const mod_names[] = { "modality", "kind", "source" };
        const char* lcol = pick_col_locked("inquiry_clues", label_names, (int)(sizeof(label_names) / sizeof(label_names[0])));
        const char* mcol = pick_col_locked("inquiry_clues", mod_names, (int)(sizeof(mod_names) / sizeof(mod_names[0])));
        const char* kcol = col_exists_locked("inquiry_clues", "kind") ? "kind" : NULL;
        const char* pcol = col_exists_locked("inquiry_clues", "payload") ? "payload" : NULL;
        const char* tcol = col_exists_locked("inquiry_clues", "ts") ? "ts" : (col_exists_locked("inquiry_clues", "created_at") ? "created_at" : NULL);
        char id_expr[96], l_expr[128], m_expr[128], k_expr[128], p_expr[128], t_expr[128];
        if (col_exists_locked("inquiry_clues", "id"))
            snprintf(id_expr, sizeof(id_expr), "COALESCE(CAST(id AS TEXT),'')");
        else
            snprintf(id_expr, sizeof(id_expr), "COALESCE(CAST(rowid AS TEXT),'')");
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
        if (!tcol) {
            snprintf(sql, sizeof(sql),
                     "SELECT %s, %s, %s, %s, %s, %s FROM inquiry_clues WHERE case_id=? ORDER BY rowid DESC LIMIT 8",
                     id_expr, l_expr, m_expr, k_expr, p_expr, t_expr);
        } else {
            snprintf(sql, sizeof(sql),
                     "SELECT %s, %s, %s, %s, %s, %s FROM inquiry_clues WHERE case_id=? ORDER BY %s DESC, rowid DESC LIMIT 8",
                     id_expr, l_expr, m_expr, k_expr, p_expr, t_expr, t_expr);
        }
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            int added = 0;
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 4) {
                const char* id = txt_col(st, 0);
                const char* label = txt_col(st, 1);
                const char* mod = txt_col(st, 2);
                const char* kind = txt_col(st, 3);
                const char* payload = txt_col(st, 4);
                const char* ts = txt_col(st, 5);
                char ref[192], snip[400], tbuf[160];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "clue:%s", id);
                snip[0] = 0;
                if (mod[0]) { sappend(snip, sizeof(snip), "模态 "); sappend(snip, sizeof(snip), mod); sappend(snip, sizeof(snip), "；"); }
                if (kind[0]) { sappend(snip, sizeof(snip), "类型 "); sappend(snip, sizeof(snip), kind); sappend(snip, sizeof(snip), "；"); }
                if (payload[0]) { sappend(snip, sizeof(snip), payload); sappend(snip, sizeof(snip), "；"); }
                if (ts[0]) { sappend(snip, sizeof(snip), "时间 "); sappend(snip, sizeof(snip), ts); }
                if (label[0]) snprintf(tbuf, sizeof(tbuf), "%s", label);
                else if (kind[0]) snprintf(tbuf, sizeof(tbuf), "%s", kind);
                else snprintf(tbuf, sizeof(tbuf), "询问线索");
                ar = cand_add(cands, &n, &used, max, budget, ref, "clue", tbuf, snip, 55, 96);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[6]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 8) case_memory（案件记忆：事实/复核意见/侦查方向等） */
    if (table_exists_locked("case_memory")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(kind,''), COALESCE(title,''), COALESCE(content,'') FROM case_memory WHERE case_id=? "
            "ORDER BY COALESCE(updated_at, created_at, '') DESC, id LIMIT 16", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 6) {
                const char* id = txt_col(st, 0);
                const char* kind = txt_col(st, 1);
                const char* title = txt_col(st, 2);
                const char* content = txt_col(st, 3);
                char ref[192], snip[400], tbuf[200];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "memory:%s", id);
                snip[0] = 0;
                if (kind[0]) { sappend(snip, sizeof(snip), "["); sappend(snip, sizeof(snip), kind); sappend(snip, sizeof(snip), "] "); }
                if (content[0]) sappend(snip, sizeof(snip), content);
                if (title[0]) snprintf(tbuf, sizeof(tbuf), "%s", title);
                else if (kind[0]) snprintf(tbuf, sizeof(tbuf), "%s", kind);
                else snprintf(tbuf, sizeof(tbuf), "案件记忆");
                ar = cand_add(cands, &n, &used, max, budget, ref, "memory", tbuf, snip, 60, 110);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[7]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 9) health_issues（健康度/缺口问题，仅开放或已转待办） */
    if (table_exists_locked("health_issues")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(severity,''), COALESCE(title,''), COALESCE(detail,''), COALESCE(suggestion,''), "
            "COALESCE(status,'') FROM health_issues WHERE case_id=? AND COALESCE(status,'open') IN ('open','converted') "
            "ORDER BY CASE severity WHEN 'critical' THEN 0 WHEN 'high' THEN 1 WHEN 'medium' THEN 2 ELSE 3 END, id LIMIT 12",
            -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 6) {
                const char* id = txt_col(st, 0);
                const char* sev = txt_col(st, 1);
                const char* title = txt_col(st, 2);
                const char* detail = txt_col(st, 3);
                const char* sug = txt_col(st, 4);
                const char* status = txt_col(st, 5);
                char ref[192], snip[512], tbuf[200];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "issue:%s", id);
                snip[0] = 0;
                if (detail[0]) { sappend(snip, sizeof(snip), detail); sappend(snip, sizeof(snip), "；"); }
                if (sug[0]) { sappend(snip, sizeof(snip), "建议 "); sappend(snip, sizeof(snip), sug); sappend(snip, sizeof(snip), "；"); }
                if (sev[0]) { sappend(snip, sizeof(snip), "严重度 "); sappend(snip, sizeof(snip), sev); sappend(snip, sizeof(snip), "；"); }
                if (status[0]) { sappend(snip, sizeof(snip), "状态 "); sappend(snip, sizeof(snip), status); }
                snprintf(tbuf, sizeof(tbuf), "%s", title[0] ? title : "案件问题");
                ar = cand_add(cands, &n, &used, max, budget, ref, "issue", tbuf, snip, 64, 120);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[8]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 10) memory_conflicts（事实矛盾） */
    if (table_exists_locked("memory_conflicts")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(key,''), COALESCE(field,''), COALESCE(value_a,''), COALESCE(value_b,''), "
            "COALESCE(status,'') FROM memory_conflicts WHERE case_id=? ORDER BY COALESCE(created_at,'') DESC, id LIMIT 8",
            -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 3) {
                const char* id = txt_col(st, 0);
                const char* key = txt_col(st, 1);
                const char* field = txt_col(st, 2);
                const char* va = txt_col(st, 3);
                const char* vb = txt_col(st, 4);
                const char* status = txt_col(st, 5);
                char ref[192], snip[500], tbuf[160];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "conflict:%s", id);
                snip[0] = 0;
                if (va[0]) { sappend(snip, sizeof(snip), "A: "); sappend(snip, sizeof(snip), va); sappend(snip, sizeof(snip), "；"); }
                if (vb[0]) { sappend(snip, sizeof(snip), "B: "); sappend(snip, sizeof(snip), vb); sappend(snip, sizeof(snip), "；"); }
                if (status[0]) { sappend(snip, sizeof(snip), "状态 "); sappend(snip, sizeof(snip), status); }
                if (key[0] || field[0]) snprintf(tbuf, sizeof(tbuf), "矛盾：%s%s%s", key, (key[0] && field[0]) ? "/" : "", field);
                else snprintf(tbuf, sizeof(tbuf), "事实矛盾");
                ar = cand_add(cands, &n, &used, max, budget, ref, "conflict", tbuf, snip, 55, 100);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[9]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 11) case_events（最近事件摘要） */
    if (table_exists_locked("case_events")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT CAST(seq AS TEXT), COALESCE(actor,''), COALESCE(kind,''), COALESCE(detail,''), COALESCE(at,'') "
            "FROM case_events WHERE case_id=? ORDER BY COALESCE(at,'') DESC, seq DESC LIMIT 12", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 6) {
                const char* seq = txt_col(st, 0);
                const char* actor = txt_col(st, 1);
                const char* kind = txt_col(st, 2);
                const char* detail = txt_col(st, 3);
                const char* at = txt_col(st, 4);
                char ref[192], snip[400], tbuf[160];
                int ar;
                if (!seq[0]) continue;
                snprintf(ref, sizeof(ref), "event:%s", seq);
                snip[0] = 0;
                if (actor[0]) { sappend(snip, sizeof(snip), "执行 "); sappend(snip, sizeof(snip), actor); sappend(snip, sizeof(snip), "；"); }
                if (detail[0]) { sappend(snip, sizeof(snip), detail); sappend(snip, sizeof(snip), "；"); }
                if (at[0]) { sappend(snip, sizeof(snip), "时间 "); sappend(snip, sizeof(snip), at); }
                if (kind[0]) snprintf(tbuf, sizeof(tbuf), "事件：%s", kind);
                else snprintf(tbuf, sizeof(tbuf), "案件事件");
                ar = cand_add(cands, &n, &used, max, budget, ref, "event", tbuf, snip, 55, 100);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[10]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 12) scene_worlds（现场世界） */
    if (table_exists_locked("scene_worlds")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(title,''), COALESCE(source,''), COALESCE(updated_at, created_at, '') "
            "FROM scene_worlds WHERE case_id=? ORDER BY COALESCE(updated_at, created_at, '') DESC, id LIMIT 4",
            -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 2) {
                const char* id = txt_col(st, 0);
                const char* title = txt_col(st, 1);
                const char* source = txt_col(st, 2);
                const char* updated = txt_col(st, 3);
                char ref[192], snip[400];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "world:%s", id);
                snip[0] = 0;
                if (source[0]) { sappend(snip, sizeof(snip), "来源 "); sappend(snip, sizeof(snip), source); sappend(snip, sizeof(snip), "；"); }
                if (updated[0]) { sappend(snip, sizeof(snip), "更新 "); sappend(snip, sizeof(snip), updated); }
                ar = cand_add(cands, &n, &used, max, budget, ref, "world", title[0] ? title : "现场世界", snip, 64, 96);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[11]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 13) persons（案件关联人员，仅姓名/性别/标签/角色，不读取证件号） */
    if (table_exists_locked("case_persons") && table_exists_locked("persons")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT p.id, COALESCE(p.name,''), COALESCE(p.gender,''), COALESCE(p.tags,''), COALESCE(cp.role,'') "
            "FROM case_persons cp JOIN persons p ON p.id=cp.person_id WHERE cp.case_id=? ORDER BY cp.rowid LIMIT 10",
            -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 4) {
                const char* id = txt_col(st, 0);
                const char* name = txt_col(st, 1);
                const char* gender = txt_col(st, 2);
                const char* tags = txt_col(st, 3);
                const char* role = txt_col(st, 4);
                char ref[192], snip[300], tbuf[100];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "person:%s", id);
                snip[0] = 0;
                if (role[0]) { sappend(snip, sizeof(snip), "角色 "); sappend(snip, sizeof(snip), role); sappend(snip, sizeof(snip), "；"); }
                if (gender[0]) { sappend(snip, sizeof(snip), "性别 "); sappend(snip, sizeof(snip), gender); sappend(snip, sizeof(snip), "；"); }
                if (tags[0]) { sappend(snip, sizeof(snip), "标签 "); sappend(snip, sizeof(snip), tags); }
                if (name[0] && role[0]) snprintf(tbuf, sizeof(tbuf), "%s（%s）", name, role);
                else if (name[0]) snprintf(tbuf, sizeof(tbuf), "%s", name);
                else if (role[0]) snprintf(tbuf, sizeof(tbuf), "%s", role);
                else snprintf(tbuf, sizeof(tbuf), "关联人员");
                ar = cand_add(cands, &n, &used, max, budget, ref, "person", tbuf, snip, 55, 72);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[12]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 14) properties（涉案财物） */
    if (table_exists_locked("properties")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(code,''), COALESCE(name,''), COALESCE(category,''), COALESCE(status,''), "
            "COALESCE(value,'') FROM properties WHERE case_id=? ORDER BY rowid LIMIT 10", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 3) {
                const char* id = txt_col(st, 0);
                const char* code = txt_col(st, 1);
                const char* name = txt_col(st, 2);
                const char* category = txt_col(st, 3);
                const char* status = txt_col(st, 4);
                const char* value = txt_col(st, 5);
                char ref[192], snip[300], tbuf[160];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "property:%s", id);
                snip[0] = 0;
                if (category[0]) { sappend(snip, sizeof(snip), "类别 "); sappend(snip, sizeof(snip), category); sappend(snip, sizeof(snip), "；"); }
                if (status[0]) { sappend(snip, sizeof(snip), "状态 "); sappend(snip, sizeof(snip), status); sappend(snip, sizeof(snip), "；"); }
                if (value[0]) { sappend(snip, sizeof(snip), "价值 "); sappend(snip, sizeof(snip), value); }
                if (code[0] && name[0]) snprintf(tbuf, sizeof(tbuf), "%s · %s", code, name);
                else if (name[0]) snprintf(tbuf, sizeof(tbuf), "%s", name);
                else snprintf(tbuf, sizeof(tbuf), "涉案财物");
                ar = cand_add(cands, &n, &used, max, budget, ref, "property", tbuf, snip, 55, 74);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[13]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

done:
    DbUnlock();
    if (meta) for (i = 0; i < N_TYPES; i++) meta->counts[i] = cnt[i];
    return n;
}

/* ================= 提示词 ================= */
static const char* const SYS_PROMPT =
    "你是「犀照」待补证据清单助手（仅作办案辅助，须人工复核）。\n"
    "你会收到关注方向（focus，可空）和从真实案件数据库只读汇总的候选数据（candidates）；"
    "每个候选有唯一 ref_id、type（case/evidence/evidence_item/document/deadline/measure/clue/memory/issue/conflict/event/world/person/property）、title、snippet。\n"
    "请只依据 candidates 中的真实数据，归纳现有证据并识别“应取未取”的证据。\n"
    "\n"
    "输出要求（必须严格遵守）：\n"
    "- 只输出一个严格 JSON 对象，紧凑单行，不要 Markdown 代码块，不要任何分析/思考/英文解释，必须直接以 { 开头；总输出控制在 1800 字符以内。\n"
    "- schema："
    "{\"have_summary\":\"现有证据总体归纳(100字内)\","
    "\"have\":[{\"text\":\"已有证据要点(50字内)\",\"refs\":[\"候选ref_id\"]}],"
    "\"gaps\":[{\"evidence_needed\":\"应取未取的证据(40字内)\",\"category\":\"物证|书证|电子数据|证人证言|鉴定意见|勘验检查|视听资料|其他\","
    "\"reason\":\"为什么需要：关联事实/构成要件/薄弱点(60字内)\",\"priority\":\"high|medium|low\","
    "\"basis\":\"依据说明：写明证据规则/证明标准；不确定具体条文号时不要编造条文号，并注明请以现行法律为准\","
    "\"how_to_collect\":\"取证建议与方法(50字内)\",\"related_refs\":[\"已有相关证据/案件候选ref_id，可为空数组\"]}],"
    "\"notes\":[\"风险提示/说明，最多3条\"],\"summary\":\"一句话结论(50字内)\"}\n"
    "\n"
    "护栏（违反即无效）：\n"
    "- 不得编造证据、日期、案号、法条或候选数据中不存在的事实；候选数据中没有的写“待核实”。\n"
    "- 不得作定罪、量刑、情绪测谎等结论；只客观归纳候选数据并指出取证缺口。\n"
    "- have[].refs 与 gaps[].related_refs 只能逐字复制 candidates 中出现的 ref_id，严禁编造或改写；找不到相关候选时 related_refs 用空数组 []。\n"
    "- gaps 数量 4 到 8 条，按优先级 high>medium>low 排列；每条 gap 的 evidence_needed 不得为空。\n"
    "- have 最多 6 条；notes 最多 3 条。\n"
    "- 若候选数据少，就如实指出缺口，不要补全猜测。\n"
    "- 除 ref_id 与 JSON 字段名（含 category/priority 枚举值）外全部用中文。\n";

/* user prompt：focus（可选）+ 候选数据 JSON；compact=1 时压缩候选数量与摘要长度（重试用） */
static char* build_user_prompt(const char* focus, const Cand* cands, int n, int compact) {
    cJSON* u = cJSON_CreateObject();
    cJSON* arr;
    char* s;
    int i, lim;
    if (!u) return NULL;
    if (focus && focus[0]) cJSON_AddStringToObject(u, "focus", focus);
    arr = cJSON_CreateArray();
    if (!arr) { cJSON_Delete(u); return NULL; }
    cJSON_AddItemToObject(u, "candidates", arr);
    lim = (compact && n > COMPACT_CAND) ? COMPACT_CAND : n;
    for (i = 0; i < lim; i++) {
        cJSON* o = cJSON_CreateObject();
        char tbuf[180], sbuf[300];
        if (!o) continue;
        if (compact) {
            clip_utf8(tbuf, sizeof(tbuf), cands[i].title, 50);
            clip_utf8(sbuf, sizeof(sbuf), cands[i].snippet, 72);
        } else {
            snprintf(tbuf, sizeof(tbuf), "%s", cands[i].title);
            snprintf(sbuf, sizeof(sbuf), "%s", cands[i].snippet);
        }
        cJSON_AddStringToObject(o, "ref_id", cands[i].ref_id);
        cJSON_AddStringToObject(o, "type", cands[i].type);
        cJSON_AddStringToObject(o, "title", tbuf);
        cJSON_AddStringToObject(o, "snippet", sbuf);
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

/* 在候选池中查找 ref_id，返回下标或 -1 */
static int find_cand(const Cand* cands, int n, const char* ref) {
    int i;
    if (!ref || !ref[0]) return -1;
    for (i = 0; i < n; i++) {
        if (strcmp(cands[i].ref_id, ref) == 0) return i;
    }
    return -1;
}

/* 记录引用顺序（首次出现时压入 cite_order） */
static void cite_note(int idx, int* cite_used, int* cite_order, int* cite_n) {
    if (idx < 0 || idx >= MAX_CAND) return;
    if (cite_used[idx]) return;
    cite_used[idx] = 1;
    if (*cite_n < MAX_CAND) cite_order[(*cite_n)++] = idx;
}

/* 过滤 refs 数组：只保留候选池逐字存在的 ref_id（去重、最多 max_out 个），并登记 citations */
static int filter_refs(cJSON* jrefs, const Cand* cands, int n, int max_out,
                       int* out_idx, int* cite_used, int* cite_order, int* cite_n) {
    int cnt = 0, k, rc;
    if (!jrefs || !cJSON_IsArray(jrefs)) return 0;
    rc = cJSON_GetArraySize(jrefs);
    for (k = 0; k < rc && cnt < max_out; k++) {
        cJSON* r = cJSON_GetArrayItem(jrefs, k);
        const char* rs = NULL;
        char rbuf[128];
        int idx, d, dup = 0;
        if (cJSON_IsString(r) && r->valuestring) rs = r->valuestring;
        else if (cJSON_IsObject(r)) {
            rs = jstr(r, "ref_id");
            if (!rs[0]) rs = jstr(r, "id");
            if (!rs[0]) rs = jstr(r, "ref");
        }
        if (!rs || !rs[0]) continue;
        if (!trim_copy(rbuf, sizeof(rbuf), rs, 120)) continue;
        idx = find_cand(cands, n, rbuf);
        if (idx < 0) continue; /* 编造/改写 ref_id：剔除 */
        for (d = 0; d < cnt; d++) { if (out_idx[d] == idx) { dup = 1; break; } }
        if (dup) continue;
        out_idx[cnt++] = idx;
        cite_note(idx, cite_used, cite_order, cite_n);
    }
    return cnt;
}

/* 描述转小写拷贝（仅 ASCII） */
static void lower_copy(char* dst, size_t cap, const char* src) {
    size_t i = 0;
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src) return;
    while (src[i] && i + 1 < cap) {
        char c = src[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        dst[i++] = c;
    }
    dst[i] = '\0';
}

/* priority 归一：high / medium / low（缺省或未知按 medium） */
static void norm_priority(const char* raw, char* out, int cap) {
    char t[64];
    char lc[64];
    if (!trim_copy(t, sizeof(t), raw, 48)) { snprintf(out, (size_t)cap, "medium"); return; }
    lower_copy(lc, sizeof(lc), t);
    if (strstr(lc, "high") || strstr(lc, "urgent") || strstr(t, "高")) snprintf(out, (size_t)cap, "high");
    else if (strstr(lc, "low") || strstr(t, "低")) snprintf(out, (size_t)cap, "low");
    else snprintf(out, (size_t)cap, "medium");
}

/* category 归一白名单：物证/书证/电子数据/证人证言/鉴定意见/勘验检查/视听资料/其他 */
static void norm_category(const char* raw, char* out, int cap) {
    char t[120];
    if (!trim_copy(t, sizeof(t), raw, 60)) { snprintf(out, (size_t)cap, "其他"); return; }
    if (strcmp(t, "物证") == 0 || strcmp(t, "书证") == 0 || strcmp(t, "电子数据") == 0 ||
        strcmp(t, "证人证言") == 0 || strcmp(t, "鉴定意见") == 0 || strcmp(t, "勘验检查") == 0 ||
        strcmp(t, "视听资料") == 0 || strcmp(t, "其他") == 0) {
        snprintf(out, (size_t)cap, "%s", t);
        return;
    }
    if (strstr(t, "视听") || strstr(t, "音视频") || strstr(t, "监控") || strstr(t, "视频") || strstr(t, "录音"))
        snprintf(out, (size_t)cap, "视听资料");
    else if (strstr(t, "鉴定") || strstr(t, "检验"))
        snprintf(out, (size_t)cap, "鉴定意见");
    else if (strstr(t, "勘验") || strstr(t, "检查") || strstr(t, "现场"))
        snprintf(out, (size_t)cap, "勘验检查");
    else if (strstr(t, "电子") || strstr(t, "数据") || strstr(t, "电子数据"))
        snprintf(out, (size_t)cap, "电子数据");
    else if (strstr(t, "证言") || strstr(t, "证人") || strstr(t, "陈述") || strstr(t, "供述"))
        snprintf(out, (size_t)cap, "证人证言");
    else if (strstr(t, "物证"))
        snprintf(out, (size_t)cap, "物证");
    else if (strstr(t, "书证") || strstr(t, "书") || strstr(t, "文件"))
        snprintf(out, (size_t)cap, "书证");
    else
        snprintf(out, (size_t)cap, "其他");
}

/* 构造字符串数组引用 JSON */
static cJSON* idxs_to_refs_json(const Cand* cands, const int* idx, int cnt) {
    cJSON* arr = cJSON_CreateArray();
    int k;
    if (!arr) return NULL;
    for (k = 0; k < cnt; k++) {
        cJSON* s = cJSON_CreateString(cands[idx[k]].ref_id);
        if (s) cJSON_AddItemToArray(arr, s);
    }
    return arr;
}

/* 规范化 have 数组：{text, refs[]}；text 空丢弃；refs 过滤后为空整条丢弃；最多 MAX_HAVE 条 */
static void build_have(cJSON* model, const Cand* cands, int n, cJSON* dst,
                       int* cite_used, int* cite_order, int* cite_n, int* dropped) {
    cJSON* ja = obj_get(model, "have");
    int cnt = (ja && cJSON_IsArray(ja)) ? cJSON_GetArraySize(ja) : 0;
    int added = 0, i;
    for (i = 0; i < cnt && added < MAX_HAVE; i++) {
        cJSON* it = cJSON_GetArrayItem(ja, i);
        const char* raw_text = "";
        char text[640];
        cJSON* jrefs = NULL;
        int ref_idx[MAX_REFS_PER_ITEM];
        int nrefs = 0, k;
        cJSON* o;
        if (!it) continue;
        if (cJSON_IsObject(it)) {
            raw_text = jstr(it, "text");
            if (!raw_text[0]) raw_text = jstr(it, "content");
            if (!raw_text[0]) raw_text = jstr(it, "summary");
            jrefs = obj_get(it, "refs");
            if (!jrefs) jrefs = obj_get(it, "ref_ids");
        } else if (cJSON_IsString(it) && it->valuestring) {
            raw_text = it->valuestring;
        } else {
            continue;
        }
        if (!trim_copy(text, sizeof(text), raw_text, 300)) { (*dropped)++; continue; }
        nrefs = filter_refs(jrefs, cands, n, MAX_REFS_PER_ITEM, ref_idx, cite_used, cite_order, cite_n);
        if (nrefs == 0) { (*dropped)++; continue; } /* 无有效 refs：整条丢弃 */
        o = cJSON_CreateObject();
        if (!o) continue;
        cJSON_AddStringToObject(o, "text", text);
        {
            cJSON* jarr = idxs_to_refs_json(cands, ref_idx, nrefs);
            if (!jarr) { cJSON_Delete(o); continue; }
            cJSON_AddItemToObject(o, "refs", jarr);
        }
        cJSON_AddItemToArray(dst, o);
        added++;
        (void)k;
    }
}

/* 规范化 gaps 数组：保留无有效 related_refs 的条目（related_refs:[]），最多 MAX_GAPS 条 */
static void build_gaps(cJSON* model, const Cand* cands, int n, cJSON* dst,
                       int* cite_used, int* cite_order, int* cite_n, int* dropped) {
    cJSON* ja = obj_get(model, "gaps");
    int cnt = (ja && cJSON_IsArray(ja)) ? cJSON_GetArraySize(ja) : 0;
    int added = 0, i;
    for (i = 0; i < cnt && added < MAX_GAPS; i++) {
        cJSON* it = cJSON_GetArrayItem(ja, i);
        char needed[640], reason[1200], category[40], priority[16], basis[1000], how[1200], idbuf[32];
        const char* raw;
        cJSON* jrefs = NULL;
        int ref_idx[MAX_REL_REFS];
        int nrefs, k;
        cJSON* o;
        if (!it || !cJSON_IsObject(it)) continue;
        raw = jstr(it, "evidence_needed");
        if (!raw[0]) raw = jstr(it, "evidence");
        if (!raw[0]) raw = jstr(it, "item");
        if (!trim_copy(needed, sizeof(needed), raw, 300)) { (*dropped)++; continue; }
        norm_category(jstr(it, "category"), category, (int)sizeof(category));
        raw = jstr(it, "reason");
        if (!trim_copy(reason, sizeof(reason), raw, 560)) snprintf(reason, sizeof(reason), "待核实（模型未给出理由）");
        norm_priority(jstr(it, "priority"), priority, (int)sizeof(priority));
        raw = jstr(it, "basis");
        if (!trim_copy(basis, sizeof(basis), raw, 440))
            snprintf(basis, sizeof(basis), "请依据现行法律及办案规范核实（具体条文以现行法律为准）");
        raw = jstr(it, "how_to_collect");
        if (!raw[0]) raw = jstr(it, "how");
        if (!trim_copy(how, sizeof(how), raw, 560))
            snprintf(how, sizeof(how), "待补充取证方法（须办案人员结合实际情况确定）");
        jrefs = obj_get(it, "related_refs");
        if (!jrefs) jrefs = obj_get(it, "refs");
        nrefs = filter_refs(jrefs, cands, n, MAX_REL_REFS, ref_idx, cite_used, cite_order, cite_n);
        o = cJSON_CreateObject();
        if (!o) continue;
        snprintf(idbuf, sizeof(idbuf), "gap_%d", added + 1);
        cJSON_AddStringToObject(o, "id", idbuf);
        cJSON_AddStringToObject(o, "evidence_needed", needed);
        cJSON_AddStringToObject(o, "category", category);
        cJSON_AddStringToObject(o, "reason", reason);
        cJSON_AddStringToObject(o, "priority", priority);
        cJSON_AddStringToObject(o, "basis", basis);
        cJSON_AddStringToObject(o, "how_to_collect", how);
        {
            cJSON* jarr = idxs_to_refs_json(cands, ref_idx, nrefs);
            if (!jarr) { cJSON_Delete(o); continue; }
            cJSON_AddItemToObject(o, "related_refs", jarr);
        }
        cJSON_AddItemToArray(dst, o);
        added++;
        (void)k;
    }
}

/* 规范化 notes：字符串数组，去空/截断，最多 MAX_NOTES 条 */
static void build_notes(cJSON* model, cJSON* dst, int text_cap) {
    cJSON* ja = obj_get(model, "notes");
    int cnt = (ja && cJSON_IsArray(ja)) ? cJSON_GetArraySize(ja) : 0;
    int added = 0, i;
    for (i = 0; i < cnt && added < MAX_NOTES; i++) {
        cJSON* it = cJSON_GetArrayItem(ja, i);
        const char* raw = NULL;
        char text[512];
        cJSON* s;
        if (cJSON_IsString(it) && it->valuestring) raw = it->valuestring;
        else if (cJSON_IsObject(it)) raw = jstr(it, "text");
        if (!raw || !raw[0]) continue;
        if (!trim_copy(text, sizeof(text), raw, (size_t)text_cap)) continue;
        s = cJSON_CreateString(text);
        if (s) { cJSON_AddItemToArray(dst, s); added++; }
    }
}

/* 校验并组装成功响应。*had_content 置 0 表示模型返回对象中没有任何可用字段。 */
static char* build_response(const char* case_id, const char* case_type, int existing_count,
                            int cand_n, const Cand* cands, cJSON* model, int* had_content) {
    cJSON* out = NULL;
    cJSON* gaps = NULL;
    cJSON* have = NULL;
    cJSON* notes = NULL;
    cJSON* cits = NULL;
    char* result = NULL;
    int cite_used[MAX_CAND];
    int cite_order[MAX_CAND];
    char have_summary[1200], summary[640];
    int i, n_final;
    int cite_n = 0, dropped_have = 0, dropped_gaps = 0;
    int n_gaps = 0, n_have = 0, n_notes = 0;

    if (had_content) *had_content = 0;
    n_final = cand_n;
    if (n_final > MAX_CAND) n_final = MAX_CAND;
    if (n_final < 0) n_final = 0;
    memset(cite_used, 0, sizeof(cite_used));

    have_summary[0] = '\0'; summary[0] = '\0';
    if (!trim_copy(have_summary, sizeof(have_summary), jstr(model, "have_summary"), 700)) have_summary[0] = '\0';
    if (!trim_copy(summary, sizeof(summary), jstr(model, "summary"), 360)) summary[0] = '\0';

    gaps = cJSON_CreateArray();
    have = cJSON_CreateArray();
    notes = cJSON_CreateArray();
    cits = cJSON_CreateArray();
    out = cJSON_CreateObject();
    if (!gaps || !have || !notes || !cits || !out) goto cleanup;

    build_have(model, cands, n_final, have, cite_used, cite_order, &cite_n, &dropped_have);
    build_gaps(model, cands, n_final, gaps, cite_used, cite_order, &cite_n, &dropped_gaps);
    build_notes(model, notes, 220);

    n_gaps = cJSON_GetArraySize(gaps);
    n_have = cJSON_GetArraySize(have);
    n_notes = cJSON_GetArraySize(notes);

    if (!have_summary[0] && !summary[0] && n_gaps == 0 && n_have == 0 && n_notes == 0) {
        goto cleanup; /* 无可解析内容：调用方报 LLM_INVALID_JSON */
    }
    if (had_content) *had_content = 1;

    /* 回填 citations：按首次出现顺序去重，元信息来自真实候选 */
    for (i = 0; i < cite_n; i++) {
        int idx = cite_order[i];
        cJSON* c;
        if (idx < 0 || idx >= n_final) continue;
        c = cJSON_CreateObject();
        if (!c) continue;
        cJSON_AddStringToObject(c, "ref_id", cands[idx].ref_id);
        cJSON_AddStringToObject(c, "type", cands[idx].type);
        cJSON_AddStringToObject(c, "title", cands[idx].title);
        cJSON_AddStringToObject(c, "snippet", cands[idx].snippet);
        cJSON_AddItemToArray(cits, c);
    }

    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "tool", "evidence_gaps");
    cJSON_AddStringToObject(out, "case_id", case_id ? case_id : "");
    cJSON_AddStringToObject(out, "case_type", case_type ? case_type : "");
    cJSON_AddNumberToObject(out, "existing_count", existing_count);
    cJSON_AddItemToObject(out, "gaps", gaps); gaps = NULL;
    cJSON_AddItemToObject(out, "have", have); have = NULL;
    cJSON_AddStringToObject(out, "have_summary", have_summary);
    cJSON_AddItemToObject(out, "notes", notes); notes = NULL;
    cJSON_AddStringToObject(out, "summary", summary);
    cJSON_AddItemToObject(out, "citations", cits); cits = NULL;
    cJSON_AddNumberToObject(out, "candidate_count", n_final);
    cJSON_AddBoolToObject(out, "requires_human_review", 1);

    result = cJSON_PrintUnformatted(out);

cleanup:
    if (gaps) cJSON_Delete(gaps);
    if (have) cJSON_Delete(have);
    if (notes) cJSON_Delete(notes);
    if (cits) cJSON_Delete(cits);
    if (out) cJSON_Delete(out);
    if (had_content && !*had_content && result) { free(result); result = NULL; }
    (void)dropped_have; (void)dropped_gaps;
    return result;
}

/* ================= 入口 ================= */
char* XzEvidGaps(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* jcase = NULL;
    cJSON* jfocus = NULL;
    char case_in[136] = "";
    char focus[420] = "";
    char actual_case[136] = "";
    char case_type[64] = "";
    Cand* cands = NULL;
    BuildMeta meta;
    int cand_n = 0;
    char* user_prompt = NULL;
    char* model_out = NULL;
    char* cleaned = NULL;
    char* result = NULL;
    char merr[512] = "";
    char msg[MSG_CAP];
    int rc = 0;
    int had_content = 0;
    int attempt;
    cJSON* parsed = NULL;
    char last_snip[220] = "";

    if (err && err_cap > 0) err[0] = '\0';
    if (!req_json || !req_json[0])
        return err_json("NO_INPUT", "请求体为空：请输入包含 case_id 的 JSON 请求", err, err_cap);

    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return err_json("BAD_REQUEST", "请求体不是合法 JSON 对象", err, err_cap);
    }
    jcase = obj_get(root, "case_id");
    if (!jcase || !cJSON_IsString(jcase) || !jcase->valuestring ||
        !trim_copy(case_in, sizeof(case_in), jcase->valuestring, 128)) {
        cJSON_Delete(root);
        return err_json("BAD_REQUEST", "缺少 case_id 字段或内容为空", err, err_cap);
    }
    jfocus = obj_get(root, "focus");
    if (jfocus && cJSON_IsString(jfocus) && jfocus->valuestring) {
        trim_copy(focus, sizeof(focus), jfocus->valuestring, 360);
    }

    if (!g_db) {
        cJSON_Delete(root);
        return err_json("DB_UNAVAILABLE", "数据库未就绪：无法读取案件数据", err, err_cap);
    }

    /* 1) 只读构建该案件候选池（真实库内条目；不含任何密钥/敏感字段） */
    cands = (Cand*)calloc((size_t)MAX_CAND, sizeof(Cand));
    if (!cands) {
        cJSON_Delete(root);
        return err_json("DB_UNAVAILABLE", "内存不足，无法构建案件候选池", err, err_cap);
    }
    memset(&meta, 0, sizeof(meta));
    cand_n = build_candidates(case_in, cands, MAX_CAND, CAND_BYTE_BUDGET, &meta);
    if (cand_n == -1) {
        free(cands); cJSON_Delete(root);
        return err_json("DB_UNAVAILABLE", "数据库未就绪：无法读取案件数据", err, err_cap);
    }
    if (cand_n == -2) {
        free(cands); cJSON_Delete(root);
        return err_json("DB_ERROR", "数据库中没有案件数据（cases 表为空或不存在），无法生成待补证据清单", err, err_cap);
    }
    if (cand_n == -3) {
        free(cands); cJSON_Delete(root);
        snprintf(msg, sizeof(msg), "案件不存在：未在案件库中找到 case_id/案号 %s", case_in);
        return err_json("CASE_NOT_FOUND", msg, err, err_cap);
    }
    if (cand_n <= 0) {
        free(cands); cJSON_Delete(root);
        return err_json("DB_ERROR", "该案件暂无可汇总的候选数据，无法生成待补证据清单", err, err_cap);
    }
    if (cand_n > MAX_CAND) cand_n = MAX_CAND;
    snprintf(actual_case, sizeof(actual_case), "%s", meta.real_id[0] ? meta.real_id : case_in);
    snprintf(case_type, sizeof(case_type), "%s", meta.case_type);

    /* 2) 模型配置检查：未配置直接透明失败，不降级编造 */
    if (!AiHasDeepSeek()) {
        snprintf(msg, sizeof(msg),
                 "大模型未配置：未配置 DeepSeek API Key（案件 %s），请在设置中配置大模型/DeepSeek 后重试。",
                 actual_case[0] ? actual_case : case_in);
        free(cands); cJSON_Delete(root);
        return err_json("LLM_UNAVAILABLE", msg, err, err_cap);
    }

    /* 3) 调用大模型（JSON 模式，role=chat，按案件记用量）；解析失败时压缩重试 1 次（目标 max_tokens 8192） */
    model_out = (char*)malloc(MODEL_OUT_CAP);
    if (!model_out) {
        free(cands); cJSON_Delete(root);
        return err_json("LLM_ERROR", "内存不足", err, err_cap);
    }
    for (attempt = 0; attempt < 2; attempt++) {
        int compact = (attempt == 1);
        int max_tokens = compact ? 8192 : 4096;
        user_prompt = build_user_prompt(focus, cands, cand_n, compact);
        if (!user_prompt) {
            free(model_out); free(cands); cJSON_Delete(root);
            return err_json("LLM_ERROR", "构造大模型请求失败（内存不足）", err, err_cap);
        }
        model_out[0] = '\0';
        merr[0] = '\0';
        rc = AiJsonSimpleRoleMax("chat", actual_case[0] ? actual_case : case_in, SYS_PROMPT, user_prompt,
                                 max_tokens, model_out, MODEL_OUT_CAP, merr, (int)sizeof(merr));
        free(user_prompt);
        user_prompt = NULL;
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
        cleaned = strip_code_fence(model_out);
        if (cleaned[0]) parsed = parse_model_json(cleaned);
        if (parsed) break;
        /* 记录最后一次返回摘要用于错误信息 */
        clip_utf8(last_snip, sizeof(last_snip), cleaned && cleaned[0] ? cleaned : model_out, 180);
        /* 解析失败：attempt=0 时压缩提示+增大 max_tokens 重试；attempt=1 时透明失败 */
    }
    if (!parsed) {
        snprintf(msg, sizeof(msg),
                 "大模型返回内容不是合法 JSON 对象，无法解析（已自动提高 max_tokens 重试 1 次仍失败；可能被截断或格式不符）；"
                 "请在设置中确认大模型/DeepSeek 可用。返回摘要：%s",
                 last_snip[0] ? last_snip : "（空）");
        free(model_out); free(cands); cJSON_Delete(root);
        return err_json("LLM_INVALID_JSON", msg, err, err_cap);
    }

    /* 4) C 侧规范化 + 反幻觉校验 + 回填 citations + 组装响应 */
    result = build_response(actual_case, case_type, meta.existing_count, cand_n, cands, parsed, &had_content);
    cJSON_Delete(parsed);
    free(model_out);
    free(cands);
    cJSON_Delete(root);
    if (!result && !had_content) {
        return err_json("LLM_INVALID_JSON",
                        "大模型返回 JSON 缺少有效字段（have_summary/have/gaps/notes/summary 均为空或全部无效），无法生成待补证据清单。",
                        err, err_cap);
    }
    if (!result)
        return err_json("LLM_ERROR", "待补证据清单结果序列化失败（内存不足）", err, err_cap);
    return result;
}
