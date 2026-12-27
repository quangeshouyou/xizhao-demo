/* xz_caseqa.c - 犀照「案件全知问答」（只读 DB 汇总真实案件数据 + 大模型回答 + 可核对引用）
 *
 * 建议 HTTP 接入（主线程 agent_api.c）：POST /ask/case -> XzCaseQa
 * 入口：char* XzCaseQa(const char* req_json, char* err, int err_cap);
 * 请求：{"case_id":"必填","question":"必填",
 *        "history":[{"role":"user|assistant","content":"..."}]可选,"limit":6}
 *
 * 流程：
 *   1) 只读扫描该案件的真实 SQLite 数据（DbLock + S.prepare_v2；绝不写库）：
 *      cases / evidence / documents / deadlines / health_issues / case_memory /
 *      scene_worlds（含锚点计数）/ scene_annotations / inquiry_clues（若表存在则按
 *      PRAGMA table_info 自适应取列，不存在安全跳过）/ memory_conflicts / persons /
 *      properties / case_events / swarm_findings / interrogation_reports。
 *      每条候选有唯一 ref_id（case:<id>、evidence:<id>、document:<id>、deadline:<id>、
 *      world:<id>、annotation:<id>、clue:<id>、issue:<id>、memory:<id>、conflict:<id>、
 *      person:<id>、property:<id>、event:<seq>、finding:<id>、report:<id>）。
 *      摘要按 UTF-8 边界截断；总量限制（<=100 条 / 候选字节预算 9000）避免 prompt 过长；
 *      绝不读取 app_settings / users / auth_sessions 等密钥/敏感配置表。
 *   2) DB 不可用 / 案件不存在 / 无数据 -> ok:false + 中文错误码，绝不伪造。
 *   3) user prompt 仅包含 question +（可选 history 最近几轮截断）+ 候选数据 JSON；
 *      system prompt 给出严格 JSON 契约与反幻觉约束。调用
 *      AiJsonSimpleRoleMax("chat", case_id, system, user, 3000, out, 64KB, ...)。
 *   4) 失败透明：LLM_UNAVAILABLE / LLM_INVALID_JSON / LLM_ERROR，不降级规则假装成功。
 *   5) C 侧校验模型返回：剥 ```json 围栏（并容错提取首尾花括号）；citations 只保留 ref_id
 *      逐字存在于候选池的条目（去重、截断 limit、回填 type/title/snippet 来自真实候选）；
 *      若模型给出的引用全部不在候选池（虚构引用），强制 insufficient=true 并在 answer 前
 *      补“根据现有案件数据无法确认：…（需人工核实或补充录入）”，绝不编造。
 *      固定输出 requires_human_review=true（仅作办案辅助，须人工复核）。
 *
 * 兼容：C99 / OHOS clang（不出现多字节字符常量；仅普通 UTF-8 字符串字面量）。 */

#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "db.h"
#include "cJSON.h"
#include "ai.h"
#include "xz_caseqa.h"

#define MODEL_OUT_CAP    (64 * 1024)
#define MSG_CAP          1024
#define MAX_CAND         100
#define CAND_BYTE_BUDGET 8500
#define MAX_CITS         12
#define MAX_FOLLOWUPS    5
#define MAX_HISTORY      6
#define HIST_CLIP_BYTES  380
#define HIST_TOTAL_BYTES 2200

/* 候选条目（字段均按 UTF-8 边界截断） */
typedef struct {
    char ref_id[128];
    char type[16];
    char title[160];
    char snippet[280];
} Cand;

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
    cJSON_AddStringToObject(r, "tool", "case_qa");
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

static int bool_of(cJSON* o, const char* k, int def) {
    cJSON* v = obj_get(o, k);
    if (!v) return def;
    if (cJSON_IsBool(v)) return cJSON_IsTrue(v) ? 1 : 0;
    if (cJSON_IsNumber(v)) return v->valuedouble != 0.0 ? 1 : 0;
    if (cJSON_IsString(v) && v->valuestring) {
        if (!strcmp(v->valuestring, "true") || !strcmp(v->valuestring, "1")) return 1;
        if (!strcmp(v->valuestring, "false") || !strcmp(v->valuestring, "0")) return 0;
    }
    return def;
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

/* 去除首尾空白，UTF-8 安全截断到 cap-1；返回 1 表示结果非空 */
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
 *   -2  数据库为空（无 cases 表或无任何案件）
 *   -3  案件不存在（cases 非空但未匹配 case_id/case_no）
 * 输出 out_case 为规范化后的真实案件 id；out_counts(可选 15 项) 记录各类候选数量。 */
static int build_candidates(const char* case_in, Cand* cands, int max, int budget,
                            char* out_case, int out_case_cap, int* out_counts) {
    int n = 0, used = 0, i;
    int cnt[16];
    char sql[1024];
    sqlite3_stmt* st = NULL;
    char real_id[128] = "";
    int ok;
    for (i = 0; i < 16; i++) cnt[i] = 0;
    if (out_case && out_case_cap > 0) out_case[0] = '\0';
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
        "COALESCE(severity,''), COALESCE(summary,''), COALESCE(occurred_at,''), COALESCE(created_at,'') "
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
            if (cand_add(cands, &n, &used, max, budget, ref, "case", tbuf, snip, 90, 180) == 1) cnt[0]++;
        }
        S.finalize(st);
        st = NULL;
    }
    if (!real_id[0]) { DbUnlock(); return -3; }
    if (out_case && out_case_cap > 0) snprintf(out_case, (size_t)out_case_cap, "%s", real_id);

    if (n >= max || used >= budget) { DbUnlock(); goto done; }

    /* 2) deadlines（期限） */
    if (table_exists_locked("deadlines")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(node_type,''), COALESCE(due_at,''), COALESCE(status,''), "
            "COALESCE(legal_basis,''), COALESCE(measure_id,'') FROM deadlines WHERE case_id=? "
            "ORDER BY COALESCE(due_at,'') ASC, id LIMIT 12", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 6) {
                const char* id = txt_col(st, 0);
                const char* node = txt_col(st, 1);
                const char* due = txt_col(st, 2);
                const char* status = txt_col(st, 3);
                const char* basis = txt_col(st, 4);
                const char* mid = txt_col(st, 5);
                char ref[192], snip[512], tbuf[160];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "deadline:%s", id);
                snip[0] = 0;
                if (due[0]) { sappend(snip, sizeof(snip), "到期时间 "); sappend(snip, sizeof(snip), due); sappend(snip, sizeof(snip), "；"); }
                if (status[0]) { sappend(snip, sizeof(snip), "状态 "); sappend(snip, sizeof(snip), status); sappend(snip, sizeof(snip), "；"); }
                if (basis[0]) { sappend(snip, sizeof(snip), "法律依据 "); sappend(snip, sizeof(snip), basis); sappend(snip, sizeof(snip), "；"); }
                if (mid[0]) { sappend(snip, sizeof(snip), "关联措施 "); sappend(snip, sizeof(snip), mid); }
                snprintf(tbuf, sizeof(tbuf), "%s", node[0] ? node : "期限内节点");
                ar = cand_add(cands, &n, &used, max, budget, ref, "deadline", tbuf, snip, 60, 80);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[1]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 3) evidence（证据） */
    if (table_exists_locked("evidence")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(code,''), COALESCE(type,''), COALESCE(status,''), COALESCE(description,''), "
            "COALESCE(collected_at,''), COALESCE(source,'') FROM evidence WHERE case_id=? "
            "ORDER BY COALESCE(NULLIF(collected_at,''),'') DESC, id LIMIT 30", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 10) {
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
                ar = cand_add(cands, &n, &used, max, budget, ref, "evidence", tbuf, snip, 60, 82);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[2]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 4) documents（文书） */
    if (table_exists_locked("documents")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(type,''), COALESCE(title,''), COALESCE(status,''), COALESCE(content,''), "
            "COALESCE(created_at,'') FROM documents WHERE case_id=? ORDER BY COALESCE(created_at,'') DESC, id LIMIT 20",
            -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 6) {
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
                if (content[0]) { sappend(snip, sizeof(snip), "内容 "); sappend(snip, sizeof(snip), content); sappend(snip, sizeof(snip), "；"); }
                if (created[0]) { sappend(snip, sizeof(snip), "创建 "); sappend(snip, sizeof(snip), created); }
                if (title[0]) snprintf(tbuf, sizeof(tbuf), "%s", title);
                else if (type[0]) snprintf(tbuf, sizeof(tbuf), "%s", type);
                else snprintf(tbuf, sizeof(tbuf), "文书");
                ar = cand_add(cands, &n, &used, max, budget, ref, "document", tbuf, snip, 60, 78);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[3]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 5) health_issues（健康度/缺口问题，仅开放或已转待办） */
    if (table_exists_locked("health_issues")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(severity,''), COALESCE(title,''), COALESCE(detail,''), COALESCE(suggestion,''), "
            "COALESCE(status,'') FROM health_issues WHERE case_id=? AND COALESCE(status,'open') IN ('open','converted') "
            "ORDER BY CASE severity WHEN 'critical' THEN 0 WHEN 'high' THEN 1 WHEN 'medium' THEN 2 ELSE 3 END, code, id LIMIT 12",
            -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 5) {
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
                ar = cand_add(cands, &n, &used, max, budget, ref, "issue", tbuf, snip, 60, 88);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[4]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 6) case_memory（案件记忆：事实/复核意见/侦查方向等） */
    if (table_exists_locked("case_memory")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(kind,''), COALESCE(title,''), COALESCE(content,'') FROM case_memory WHERE case_id=? "
            "ORDER BY COALESCE(updated_at, created_at, '') DESC, id LIMIT 16", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 5) {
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
                ar = cand_add(cands, &n, &used, max, budget, ref, "memory", tbuf, snip, 60, 82);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[5]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 7) scene_worlds（现场世界：标题/来源/锚点计数） */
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
                int ann_n = 0, asset_n = 0;
                char kinds[200] = "";
                char ref[192], snip[600];
                int ar;
                sqlite3_stmt* st2 = NULL;
                if (!id[0]) continue;
                if (table_exists_locked("scene_annotations")) {
                    if (S.prepare_v2(g_db, "SELECT COUNT(*) FROM scene_annotations WHERE case_id=?", -1, &st2, NULL) == SQLITE_OK) {
                        S.bind_text(st2, 1, real_id, -1, SQLITE_TRANSIENT);
                        if (S.step(st2) == SQLITE_ROW) ann_n = (int)S.column_int(st2, 0);
                        S.finalize(st2);
                    }
                    st2 = NULL;
                    if (S.prepare_v2(g_db, "SELECT COALESCE(kind,''), COUNT(*) FROM scene_annotations WHERE case_id=? "
                                           "GROUP BY kind ORDER BY COUNT(*) DESC LIMIT 5", -1, &st2, NULL) == SQLITE_OK) {
                        int first_k = 1;
                        S.bind_text(st2, 1, real_id, -1, SQLITE_TRANSIENT);
                        while (S.step(st2) == SQLITE_ROW) {
                            const char* k = txt_col(st2, 0);
                            char kb[64];
                            if (!k[0]) continue;
                            snprintf(kb, sizeof(kb), "%s%s×%d", first_k ? "" : "/", k, (int)S.column_int(st2, 1));
                            sappend(kinds, sizeof(kinds), kb);
                            first_k = 0;
                        }
                        S.finalize(st2);
                    }
                }
                st2 = NULL;
                if (table_exists_locked("scene_world_assets")) {
                    if (S.prepare_v2(g_db, "SELECT COUNT(*) FROM scene_world_assets WHERE case_id=?", -1, &st2, NULL) == SQLITE_OK) {
                        S.bind_text(st2, 1, real_id, -1, SQLITE_TRANSIENT);
                        if (S.step(st2) == SQLITE_ROW) asset_n = (int)S.column_int(st2, 0);
                        S.finalize(st2);
                    }
                }
                snprintf(ref, sizeof(ref), "world:%s", id);
                snip[0] = 0;
                if (source[0]) { sappend(snip, sizeof(snip), "来源 "); sappend(snip, sizeof(snip), source); sappend(snip, sizeof(snip), "；"); }
                { char nb[64]; snprintf(nb, sizeof(nb), "锚点 %d 个", ann_n); sappend(snip, sizeof(snip), nb); }
                if (kinds[0]) { sappend(snip, sizeof(snip), "（"); sappend(snip, sizeof(snip), kinds); sappend(snip, sizeof(snip), "）"); }
                sappend(snip, sizeof(snip), "；");
                { char nb[64]; snprintf(nb, sizeof(nb), "资源 %d 个；", asset_n); sappend(snip, sizeof(snip), nb); }
                if (updated[0]) { sappend(snip, sizeof(snip), "更新 "); sappend(snip, sizeof(snip), updated); }
                ar = cand_add(cands, &n, &used, max, budget, ref, "world", title[0] ? title : "现场世界", snip, 60, 88);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[6]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 8) scene_annotations（现场锚点/多模态空间线索） */
    if (table_exists_locked("scene_annotations")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(kind,''), COALESCE(label,''), COALESCE(note,''), COALESCE(status,''), "
            "COALESCE(observed_at, created_at, '') FROM scene_annotations WHERE case_id=? "
            "ORDER BY COALESCE(observed_at, created_at, '') DESC, id LIMIT 24", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 6) {
                const char* id = txt_col(st, 0);
                const char* kind = txt_col(st, 1);
                const char* label = txt_col(st, 2);
                const char* note = txt_col(st, 3);
                const char* status = txt_col(st, 4);
                const char* observed = txt_col(st, 5);
                char ref[192], snip[400], tbuf[120];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "annotation:%s", id);
                snip[0] = 0;
                if (kind[0]) { sappend(snip, sizeof(snip), "类型 "); sappend(snip, sizeof(snip), kind); sappend(snip, sizeof(snip), "；"); }
                if (status[0]) { sappend(snip, sizeof(snip), "状态 "); sappend(snip, sizeof(snip), status); sappend(snip, sizeof(snip), "；"); }
                if (note[0]) { sappend(snip, sizeof(snip), note); sappend(snip, sizeof(snip), "；"); }
                if (observed[0]) { sappend(snip, sizeof(snip), "时间 "); sappend(snip, sizeof(snip), observed); }
                if (label[0]) snprintf(tbuf, sizeof(tbuf), "%s", label);
                else if (kind[0]) snprintf(tbuf, sizeof(tbuf), "%s", kind);
                else snprintf(tbuf, sizeof(tbuf), "现场锚点");
                ar = cand_add(cands, &n, &used, max, budget, ref, "annotation", tbuf, snip, 55, 68);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[7]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 9) inquiry_clues（可能尚未建表/列不固定：PRAGMA 自适应，安全跳过） */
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
                     "SELECT %s, %s, %s, %s, %s, %s FROM inquiry_clues WHERE case_id=? ORDER BY rowid DESC LIMIT 24",
                     id_expr, l_expr, m_expr, k_expr, p_expr, t_expr);
        } else {
            snprintf(sql, sizeof(sql),
                     "SELECT %s, %s, %s, %s, %s, %s FROM inquiry_clues WHERE case_id=? ORDER BY %s DESC, rowid DESC LIMIT 24",
                     id_expr, l_expr, m_expr, k_expr, p_expr, t_expr, t_expr);
        }
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            int added = 0;
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 5) {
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
                ar = cand_add(cands, &n, &used, max, budget, ref, "clue", tbuf, snip, 55, 68);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[8]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 10) memory_conflicts（未解决的事实矛盾） */
    if (table_exists_locked("memory_conflicts")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(key,''), COALESCE(field,''), COALESCE(value_a,''), COALESCE(value_b,''), "
            "COALESCE(status,'') FROM memory_conflicts WHERE case_id=? ORDER BY COALESCE(created_at,'') DESC, id LIMIT 8",
            -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 4) {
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
                ar = cand_add(cands, &n, &used, max, budget, ref, "conflict", tbuf, snip, 55, 82);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[9]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 11) persons（案件关联人员，仅姓名/性别/标签/角色，不读取证件号） */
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
                ar = cand_add(cands, &n, &used, max, budget, ref, "person", tbuf, snip, 55, 60);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[10]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 12) properties（涉案财物） */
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
                ar = cand_add(cands, &n, &used, max, budget, ref, "property", tbuf, snip, 55, 62);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[11]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 13) case_events（案件时间线/操作记录，取最近 14 条） */
    if (table_exists_locked("case_events")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT seq, COALESCE(actor,''), COALESCE(kind,''), COALESCE(detail,''), COALESCE(at,'') "
            "FROM case_events WHERE case_id=? ORDER BY seq DESC LIMIT 16", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 6) {
                char idb[32];
                const char* actor = txt_col(st, 1);
                const char* kind = txt_col(st, 2);
                const char* detail = txt_col(st, 3);
                const char* at = txt_col(st, 4);
                char ref[96], snip[300], tbuf[120];
                int ar;
                snprintf(idb, sizeof(idb), "%d", (int)S.column_int(st, 0));
                snprintf(ref, sizeof(ref), "event:%s", idb);
                snip[0] = 0;
                if (at[0]) { sappend(snip, sizeof(snip), at); sappend(snip, sizeof(snip), " "); }
                if (detail[0]) sappend(snip, sizeof(snip), detail);
                if (actor[0]) { sappend(snip, sizeof(snip), "（"); sappend(snip, sizeof(snip), actor); sappend(snip, sizeof(snip), "）"); }
                snprintf(tbuf, sizeof(tbuf), "%s", kind[0] ? kind : "案件事件");
                ar = cand_add(cands, &n, &used, max, budget, ref, "event", tbuf, snip, 50, 66);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[12]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 14) swarm_findings（多智能体巡检发现：矛盾/缺口，仅 active） */
    if (table_exists_locked("swarm_findings")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(category,''), COALESCE(severity,''), COALESCE(title,''), COALESCE(detail,''), "
            "COALESCE(status,'') FROM swarm_findings WHERE case_id=? AND COALESCE(status,'')='active' "
            "ORDER BY COALESCE(created_at,'') DESC, id LIMIT 8", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 4) {
                const char* id = txt_col(st, 0);
                const char* category = txt_col(st, 1);
                const char* sev = txt_col(st, 2);
                const char* title = txt_col(st, 3);
                const char* detail = txt_col(st, 4);
                const char* status = txt_col(st, 5);
                char ref[192], snip[400], tbuf[160];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "finding:%s", id);
                snip[0] = 0;
                if (category[0]) { sappend(snip, sizeof(snip), "类别 "); sappend(snip, sizeof(snip), category); sappend(snip, sizeof(snip), "；"); }
                if (sev[0]) { sappend(snip, sizeof(snip), "严重度 "); sappend(snip, sizeof(snip), sev); sappend(snip, sizeof(snip), "；"); }
                if (detail[0]) { sappend(snip, sizeof(snip), detail); sappend(snip, sizeof(snip), "；"); }
                if (status[0]) { sappend(snip, sizeof(snip), "状态 "); sappend(snip, sizeof(snip), status); }
                snprintf(tbuf, sizeof(tbuf), "%s", title[0] ? title : "巡检发现");
                ar = cand_add(cands, &n, &used, max, budget, ref, "finding", tbuf, snip, 55, 78);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[13]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 15) interrogation_reports（询问/审讯报告：焦点/概述/矛盾） */
    if (table_exists_locked("interrogation_reports")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(focus,''), COALESCE(overview,''), COALESCE(contradictions,'') FROM interrogation_reports "
            "WHERE case_id=? ORDER BY COALESCE(created_at,'') DESC, id LIMIT 4", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 2) {
                const char* id = txt_col(st, 0);
                const char* focus = txt_col(st, 1);
                const char* overview = txt_col(st, 2);
                const char* contra = txt_col(st, 3);
                char ref[192], snip[500], tbuf[160];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "report:%s", id);
                snip[0] = 0;
                if (overview[0]) { sappend(snip, sizeof(snip), overview); sappend(snip, sizeof(snip), "；"); }
                if (contra[0]) { sappend(snip, sizeof(snip), "矛盾点 "); sappend(snip, sizeof(snip), contra); }
                snprintf(tbuf, sizeof(tbuf), "%s", focus[0] ? focus : "询问报告");
                ar = cand_add(cands, &n, &used, max, budget, ref, "report", tbuf, snip, 55, 90);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[14]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

done:
    DbUnlock();
    if (out_counts) for (i = 0; i < 15; i++) out_counts[i] = cnt[i];
    return n;
}

/* ================= 提示词 ================= */
static const char* const SYS_PROMPT =
    "你是「犀照」案件全知问答助手，仅作办案辅助，所有回答必须由办案人员人工复核。\n"
    "你会收到用户问题（question）、可选的最近对话历史（history），以及从真实案件数据库只读汇总的候选数据（candidates）。"
    "每个候选条目有唯一 ref_id、type（case/evidence/document/deadline/world/annotation/clue/issue/memory/conflict/person/property/event/finding/report）、title、snippet。\n"
    "\n"
    "硬性约束（必须遵守，违反即无效）：\n"
    "- 只依据 candidates 中给定的案件数据回答；不得编造库中没有的字段、日期、证据、人员、财物、文书或结论。\n"
    "- citations[].ref_id 必须逐字复制自 candidates 中的 ref_id，严禁编造、改写或猜测任何 ref_id；引用只使用候选中的 ref_id。\n"
    "- 如果 candidates 的数据不足以回答问题，必须设置 insufficient=true，并在 answer 中明确写："
    "“根据现有案件数据无法确认：…（需人工核实或补充录入）”，不得用常识或猜测补全。\n"
    "- 不输出有罪推定、法律定性/量刑结论或情绪测谎结论；只客观陈述库内数据（如证据登记状态、期限时间、标注/线索记录）。\n"
    "- answer 使用中文，分点简洁作答，并尽量在每个要点后标注对应的 ref_id（如 [evidence:ev_xxx]）。\n"
    "- followups 给出 2~4 个基于本案数据的可继续追问的问题。\n"
    "- summary 用一句话给出结论（不足时说明无法确认）。\n"
    "\n"
    "输出必须是且仅是一个严格 JSON 对象（不要 Markdown 代码块，不要解释文字，不要注释，不要任何 JSON 之外的字符）；"
    "必须紧凑输出（不要缩进与多余换行），citations 最多 6 条，followups 最多 4 条，确保 JSON 完整闭合；schema 如下：\n"
    "{\n"
    "  \"answer\": \"中文回答\",\n"
    "  \"citations\": [{\"ref_id\": \"候选中的ref_id\", \"quote\": \"可选要点\"}],\n"
    "  \"followups\": [\"可继续追问的问题\"],\n"
    "  \"insufficient\": false,\n"
    "  \"summary\": \"一句话结论\"\n"
    "}\n";

/* 提取最近几轮 history（role 仅 user/assistant，单条截断、总量截断；保留时间顺序） */
static cJSON* extract_history(cJSON* root) {
    typedef struct { char role[16]; char content[420]; } HistMsg;
    HistMsg msgs[MAX_HISTORY];
    int nm = 0, i, total = 0;
    cJSON* jh = obj_get(root, "history");
    cJSON* arr = cJSON_CreateArray();
    if (!arr) return NULL;
    if (!jh || !cJSON_IsArray(jh)) return arr;
    {
        int cnt = cJSON_GetArraySize(jh);
        for (i = cnt - 1; i >= 0 && nm < MAX_HISTORY; i--) {
            cJSON* it = cJSON_GetArrayItem(jh, i);
            const char* role;
            const char* content;
            char clipped[420];
            int len;
            if (!it || !cJSON_IsObject(it)) continue;
            role = jstr(it, "role");
            content = jstr(it, "content");
            if (strcmp(role, "user") != 0 && strcmp(role, "assistant") != 0) continue;
            if (!content[0]) continue;
            clip_utf8(clipped, sizeof(clipped), content, HIST_CLIP_BYTES);
            len = (int)strlen(clipped);
            if (!len) continue;
            if (total + len > HIST_TOTAL_BYTES) break; /* 更早的消息也放弃 */
            memset(&msgs[nm], 0, sizeof(msgs[nm]));
            snprintf(msgs[nm].role, sizeof(msgs[nm].role), "%s", role);
            snprintf(msgs[nm].content, sizeof(msgs[nm].content), "%s", clipped);
            total += len;
            nm++;
        }
    }
    for (i = nm - 1; i >= 0; i--) {
        cJSON* o = cJSON_CreateObject();
        if (!o) continue;
        cJSON_AddStringToObject(o, "role", msgs[i].role);
        cJSON_AddStringToObject(o, "content", msgs[i].content);
        cJSON_AddItemToArray(arr, o);
    }
    return arr;
}

/* user prompt：仅问题 + 可选 history + 候选数据 JSON */
static char* build_user_prompt(const char* question, cJSON* hist, const Cand* cands, int n) {
    cJSON* u = cJSON_CreateObject();
    cJSON* arr;
    char* s;
    int i;
    if (!u) return NULL;
    cJSON_AddStringToObject(u, "question", question ? question : "");
    if (hist && cJSON_GetArraySize(hist) > 0) {
        cJSON* dup = cJSON_Duplicate(hist, 1);
        if (dup) cJSON_AddItemToObject(u, "history", dup);
    }
    arr = cJSON_CreateArray();
    cJSON_AddItemToObject(u, "candidates", arr);
    for (i = 0; i < n; i++) {
        cJSON* o = cJSON_CreateObject();
        if (!o) continue;
        cJSON_AddStringToObject(o, "ref_id", cands[i].ref_id);
        cJSON_AddStringToObject(o, "type", cands[i].type);
        cJSON_AddStringToObject(o, "title", cands[i].title);
        cJSON_AddStringToObject(o, "snippet", cands[i].snippet);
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

/* 校验并组装成功响应 */
static char* build_response(const char* case_id, const char* question, const Cand* cands, int n,
                            int max_cits, cJSON* model) {
    cJSON* out;
    cJSON* citations;
    cJSON* followups;
    char* result;
    int used[MAX_CAND];
    int i, valid = 0, dropped = 0;
    int insuff;
    int fabricated_all;
    char raw_ans[4000];
    char answer[4600];
    char summary[420];
    const char* a_raw;

    if (n > MAX_CAND) n = MAX_CAND;
    memset(used, 0, sizeof(used));

    citations = cJSON_CreateArray();
    followups = cJSON_CreateArray();
    out = cJSON_CreateObject();
    if (!out || !citations || !followups) {
        if (out) cJSON_Delete(out);
        if (citations) cJSON_Delete(citations);
        if (followups) cJSON_Delete(followups);
        return NULL;
    }

    /* ---- citations：只保留 ref_id 逐字存在于候选池的条目（去重 + 回填真实元信息） ---- */
    {
        cJSON* jc = obj_get(model, "citations");
        int cnt = (jc && cJSON_IsArray(jc)) ? cJSON_GetArraySize(jc) : 0;
        for (i = 0; i < cnt && valid < max_cits; i++) {
            cJSON* it = cJSON_GetArrayItem(jc, i);
            const char* ref = NULL;
            const char* quote = "";
            int j, found = -1;
            char qbuf[220];
            cJSON* c;
            if (!it) continue;
            if (cJSON_IsString(it) && it->valuestring) {
                ref = it->valuestring;
            } else if (cJSON_IsObject(it)) {
                ref = jstr(it, "ref_id");
                quote = jstr(it, "quote");
                if (!quote[0]) quote = jstr(it, "point");
            } else {
                dropped++;
                continue;
            }
            if (!ref || !ref[0]) { dropped++; continue; }
            for (j = 0; j < n; j++) {
                if (strcmp(cands[j].ref_id, ref) == 0) { found = j; break; }
            }
            if (found < 0) { dropped++; continue; } /* 模型编造/改写：丢弃 */
            if (used[found]) continue;               /* 重复引用去重 */
            used[found] = 1;
            clip_utf8(qbuf, sizeof(qbuf), quote, 180);
            c = cJSON_CreateObject();
            if (!c) continue;
            cJSON_AddStringToObject(c, "ref_id", cands[found].ref_id);
            cJSON_AddStringToObject(c, "type", cands[found].type);
            cJSON_AddStringToObject(c, "title", cands[found].title);
            cJSON_AddStringToObject(c, "snippet", cands[found].snippet);
            cJSON_AddStringToObject(c, "quote", qbuf);
            cJSON_AddItemToArray(citations, c);
            valid++;
        }
    }

    /* 若模型给出的引用全部不在候选池（虚构引用）：强制标记数据不足，避免无依据结论 */
    insuff = bool_of(model, "insufficient", 0);
    fabricated_all = (dropped > 0 && valid == 0);
    if (fabricated_all) insuff = 1;

    /* ---- answer：保留模型内容（截断）；数据不足时确保包含规范表述 ---- */
    a_raw = jstr(model, "answer");
    clip_utf8(raw_ans, sizeof(raw_ans), a_raw, 3600);
    if (insuff && strstr(raw_ans, "无法确认") == NULL) {
        snprintf(answer, sizeof(answer),
                 "根据现有案件数据无法确认：%s（需人工核实或补充录入）",
                 raw_ans[0] ? raw_ans : "该问题涉及的内容");
    } else {
        snprintf(answer, sizeof(answer), "%s", raw_ans);
    }

    /* ---- summary：保留模型内容（截断） ---- */
    clip_utf8(summary, sizeof(summary), jstr(model, "summary"), 350);

    /* ---- followups：仅保留非空字符串，最多 5 条，每条截断 ---- */
    {
        cJSON* jf = obj_get(model, "followups");
        int cnt = (jf && cJSON_IsArray(jf)) ? cJSON_GetArraySize(jf) : 0;
        int added = 0;
        for (i = 0; i < cnt && added < MAX_FOLLOWUPS; i++) {
            cJSON* it = cJSON_GetArrayItem(jf, i);
            char fb[160];
            if (!it || !cJSON_IsString(it) || !it->valuestring || !it->valuestring[0]) continue;
            clip_utf8(fb, sizeof(fb), it->valuestring, 120);
            if (!fb[0]) continue;
            {
                cJSON* s = cJSON_CreateString(fb);
                if (s) { cJSON_AddItemToArray(followups, s); added++; }
            }
        }
    }

    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "tool", "case_qa");
    cJSON_AddStringToObject(out, "case_id", case_id ? case_id : "");
    cJSON_AddStringToObject(out, "question", question ? question : "");
    cJSON_AddStringToObject(out, "answer", answer);
    cJSON_AddItemToObject(out, "citations", citations);
    cJSON_AddItemToObject(out, "followups", followups);
    cJSON_AddBoolToObject(out, "insufficient", insuff ? 1 : 0);
    cJSON_AddStringToObject(out, "summary", summary);
    cJSON_AddBoolToObject(out, "requires_human_review", 1);

    result = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    return result;
}

/* ================= 入口 ================= */
char* XzCaseQa(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* jcase = NULL;
    cJSON* jq = NULL;
    cJSON* jlim = NULL;
    cJSON* hist = NULL;
    char case_in[136] = "";
    char question[4096] = "";
    char actual_case[136] = "";
    int limit = 6;
    Cand* cands = NULL;
    int cand_n = 0;
    int counts[16];
    char* user_prompt = NULL;
    char* model_out = NULL;
    char* cleaned = NULL;
    char* result = NULL;
    char merr[512] = "";
    char msg[MSG_CAP];
    int rc = 0;

    if (err && err_cap > 0) err[0] = '\0';

    if (!req_json || !req_json[0])
        return err_json("BAD_REQUEST", "请求体为空", err, err_cap);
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
    jq = obj_get(root, "question");
    if (!jq || !cJSON_IsString(jq) || !jq->valuestring ||
        !trim_copy(question, sizeof(question), jq->valuestring, 3800)) {
        cJSON_Delete(root);
        return err_json("BAD_REQUEST", "缺少 question 字段或内容为空", err, err_cap);
    }
    jlim = obj_get(root, "limit");
    if (jlim && cJSON_IsNumber(jlim)) {
        limit = (int)jlim->valuedouble;
        if (limit < 1) limit = 1;
        if (limit > MAX_CITS) limit = MAX_CITS;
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
    cand_n = build_candidates(case_in, cands, MAX_CAND, CAND_BYTE_BUDGET, actual_case, (int)sizeof(actual_case), counts);
    if (cand_n == -1) {
        free(cands); cJSON_Delete(root);
        return err_json("DB_UNAVAILABLE", "数据库未就绪：无法读取案件数据", err, err_cap);
    }
    if (cand_n == -2) {
        free(cands); cJSON_Delete(root);
        return err_json("DB_EMPTY", "数据库为空：未找到任何案件数据", err, err_cap);
    }
    if (cand_n == -3) {
        free(cands); cJSON_Delete(root);
        snprintf(msg, sizeof(msg), "案件不存在：未在案件库中找到 case_id/案号 %s", case_in);
        return err_json("CASE_NOT_FOUND", msg, err, err_cap);
    }
    if (cand_n <= 0) {
        free(cands); cJSON_Delete(root);
        return err_json("DB_EMPTY", "数据库为空：该案件暂无可读数据", err, err_cap);
    }
    if (cand_n > MAX_CAND) cand_n = MAX_CAND;

    /* 2) 模型配置检查：未配置直接透明失败，不降级编造 */
    if (!AiHasDeepSeek()) {
        snprintf(msg, sizeof(msg),
                 "大模型未配置：未配置 DeepSeek API Key（案件 %s），请在设置中配置大模型/DeepSeek 后重试。",
                 actual_case[0] ? actual_case : case_in);
        free(cands); cJSON_Delete(root);
        return err_json("LLM_UNAVAILABLE", msg, err, err_cap);
    }

    /* 3) 构造 user prompt：question + 可选 history（最近几轮截断）+ 候选数据 JSON */
    hist = extract_history(root);
    user_prompt = build_user_prompt(question, hist, cands, cand_n);
    if (hist) cJSON_Delete(hist);
    if (!user_prompt) {
        free(cands); cJSON_Delete(root);
        return err_json("LLM_ERROR", "构造大模型请求失败（内存不足）", err, err_cap);
    }

    /* 4) 同步调用大模型（JSON 模式，role=chat，按案件记用量），max_tokens=3000，输出 64KB */
    model_out = (char*)malloc(MODEL_OUT_CAP);
    if (!model_out) {
        free(user_prompt); free(cands); cJSON_Delete(root);
        return err_json("LLM_ERROR", "内存不足", err, err_cap);
    }
    model_out[0] = '\0';
    rc = AiJsonSimpleRoleMax("chat", actual_case[0] ? actual_case : case_in, SYS_PROMPT, user_prompt,
                             3000, model_out, MODEL_OUT_CAP, merr, (int)sizeof(merr));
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
                        "大模型返回内容为空，无法解析为案件问答结果；请确认大模型/DeepSeek 可用后重试。",
                        err, err_cap);
    }
    {
        cJSON* parsed = parse_model_json(cleaned);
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
        if (!jstr(parsed, "answer")[0]) {
            cJSON_Delete(parsed);
            free(model_out); free(cands); cJSON_Delete(root);
            return err_json("LLM_INVALID_JSON",
                            "大模型返回 JSON 缺少 answer 字段或内容为空，无法作为案件问答结果。",
                            err, err_cap);
        }
        /* 6) C 侧反幻觉校验（citations 白名单）+ 元信息回填 + 组装响应 */
        result = build_response(actual_case[0] ? actual_case : case_in, question, cands, cand_n, limit, parsed);
        cJSON_Delete(parsed);
    }

    free(model_out);
    free(cands);
    cJSON_Delete(root);
    if (!result)
        return err_json("LLM_ERROR", "案件问答结果序列化失败（内存不足）", err, err_cap);
    return result;
}
