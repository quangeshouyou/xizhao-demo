/* xz_casebrief.c - 犀照「案件一页纸简报」（只读 DB 汇总真实案件数据 + 大模型生成结构化简报 + 可核对引用）
 *
 * 建议 HTTP 接入（主线程 agent_api.c）：POST /brief/generate -> XzCaseBrief（只读计算）
 * 入口：char* XzCaseBrief(const char* req_json, char* err, int err_cap);
 * 请求：{"case_id":"必填","focus":"可选（如 汇报/研判重点）"}
 *
 * 流程：
 *   1) 只读扫描该案件的真实 SQLite 数据（DbLock + S.prepare_v2；绝不写库）：
 *      cases / deadlines / evidence / documents / health_issues / case_memory /
 *      scene_worlds（含锚点计数）/ inquiry_clues（若表存在则按 PRAGMA 自适应取列）/
 *      case_persons+persons（仅姓名/性别/角色/标签，不读证件号）/ properties /
 *      memory_conflicts。每条候选有唯一 ref_id（case:/evidence:/document:/deadline:/
 *      clue:/person:/property:/world:/issue:/memory:/conflict:<id>），摘要按 UTF-8
 *      边界截断；总量限制（<=100 条 / 候选 JSON 预算 9000 字节）。
 *      绝不读取 app_settings / users / auth_sessions 等密钥/敏感配置表。
 *   2) DB 不可用 / 案件不存在 / 无数据 -> ok:false + 中文错误码，绝不伪造。
 *   3) 调用 AiJsonSimpleRoleMax("chat", case_id, system, user, 4096, out, 64KB, ...)，
 *      system prompt 要求紧凑 JSON、总输出 <=1500 字符、只依据真实候选。
 *   4) 失败透明：LLM_UNAVAILABLE / LLM_INVALID_JSON / LLM_ERROR，不降级规则假装成功。
 *   5) C 侧规范化：剥 ```json 围栏（容错提取首尾花括号）；refs 只保留候选池中逐字存在的
 *      ref_id（去重）；无有效 refs 的 key_points/risks/pending 条目整条丢弃；
 *      截断数组（key_points<=8、risks<=6、pending<=6、next_steps<=6）；title/overview/
 *      summary 截断；按保留条目的 refs 顺序回填 citations（type/title/snippet 来自真实候选）；
 *      C 侧拼 Markdown 简报；固定 requires_human_review=true。
 *
 * 兼容：C99 / OHOS clang（不出现多字节字符常量；仅普通 UTF-8 字符串字面量）。 */

#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "db.h"
#include "cJSON.h"
#include "ai.h"
#include "xz_casebrief.h"

#define MODEL_OUT_CAP    (64 * 1024)
#define MSG_CAP          1024
#define MAX_CAND         100
#define CAND_BYTE_BUDGET 8800
#define MAX_KP           8
#define MAX_RISKS        6
#define MAX_PENDING      6
#define MAX_NEXT         6
#define MAX_REFS_PER_ITEM 8
#define MD_BUF_CAP       (128 * 1024)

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
    cJSON_AddStringToObject(r, "tool", "case_brief");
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
 *   -3  案件不存在（cases 非空但未匹配 case_id/case_no）
 * 输出 out_case 为规范化后的真实案件 id；out_counts(可选 12 项) 记录各类候选数量。 */
static int build_candidates(const char* case_in, Cand* cands, int max, int budget,
                            char* out_case, int out_case_cap, int* out_counts) {
    int n = 0, used = 0, i;
    int cnt[12];
    char sql[1024];
    sqlite3_stmt* st = NULL;
    char real_id[128] = "";
    int ok;
    for (i = 0; i < 12; i++) cnt[i] = 0;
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
            if (cand_add(cands, &n, &used, max, budget, ref, "case", tbuf, snip, 90, 200) == 1) cnt[0]++;
        }
        S.finalize(st);
        st = NULL;
    }
    if (!real_id[0]) { DbUnlock(); return -3; }
    if (out_case && out_case_cap > 0) snprintf(out_case, (size_t)out_case_cap, "%s", real_id);

    if (n >= max || used >= budget) { DbUnlock(); goto done; }

    /* 2) deadlines（期限：未完成优先、按到期时间升序；摘要含到期/状态/依据） */
    if (table_exists_locked("deadlines")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(node_type,''), COALESCE(due_at,''), COALESCE(status,''), "
            "COALESCE(legal_basis,''), COALESCE(measure_id,'') FROM deadlines WHERE case_id=? "
            "ORDER BY CASE WHEN UPPER(COALESCE(status,'')) IN ('DONE','CLOSED','COMPLETED','FINISHED') THEN 1 ELSE 0 END, "
            "COALESCE(due_at,'') ASC, id LIMIT 12", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 5) {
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
                ar = cand_add(cands, &n, &used, max, budget, ref, "deadline", tbuf, snip, 60, 100);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[1]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 3) evidence（证据：编号·类型 标题；描述/状态/采集时间/来源 摘要） */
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
                ar = cand_add(cands, &n, &used, max, budget, ref, "evidence", tbuf, snip, 64, 120);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[2]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 4) documents（文书：标题/类型/日期/状态） */
    if (table_exists_locked("documents")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(type,''), COALESCE(title,''), COALESCE(status,''), COALESCE(content,''), "
            "COALESCE(created_at,'') FROM documents WHERE case_id=? ORDER BY COALESCE(created_at,'') DESC, id LIMIT 24",
            -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 8) {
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
                ar = cand_add(cands, &n, &used, max, budget, ref, "document", tbuf, snip, 64, 96);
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
                ar = cand_add(cands, &n, &used, max, budget, ref, "issue", tbuf, snip, 64, 116);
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
            while (S.step(st) == SQLITE_ROW && added < 4) {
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
                ar = cand_add(cands, &n, &used, max, budget, ref, "memory", tbuf, snip, 60, 108);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[5]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 7) scene_worlds（现场世界：标题/来源/锚点计数/资源计数） */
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
                ar = cand_add(cands, &n, &used, max, budget, ref, "world", title[0] ? title : "现场世界", snip, 64, 116);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[6]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 8) inquiry_clues（可能尚未建表/列不固定：PRAGMA 自适应，安全跳过） */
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
                     "SELECT %s, %s, %s, %s, %s, %s FROM inquiry_clues WHERE case_id=? ORDER BY rowid DESC LIMIT 16",
                     id_expr, l_expr, m_expr, k_expr, p_expr, t_expr);
        } else {
            snprintf(sql, sizeof(sql),
                     "SELECT %s, %s, %s, %s, %s, %s FROM inquiry_clues WHERE case_id=? ORDER BY %s DESC, rowid DESC LIMIT 16",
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
                if (ar == 1) { added++; cnt[7]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 9) persons（案件关联人员，仅姓名/性别/标签/角色，不读取证件号） */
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
                if (ar == 1) { added++; cnt[8]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 10) properties（涉案财物） */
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
                if (ar == 1) { added++; cnt[9]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 11) memory_conflicts（事实矛盾） */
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
                ar = cand_add(cands, &n, &used, max, budget, ref, "conflict", tbuf, snip, 55, 96);
                if (ar < 0) break;
                if (ar == 1) { added++; cnt[10]++; }
            }
            S.finalize(st);
            st = NULL;
        }
    }

done:
    DbUnlock();
    if (out_counts) for (i = 0; i < 12; i++) out_counts[i] = cnt[i];
    return n;
}

/* ================= 提示词 ================= */
static const char* const SYS_PROMPT =
    "你是「犀照」案件简报助手（仅作办案辅助，须人工复核）。\n"
    "你会收到聚焦重点（focus，可空）和从真实案件数据库只读汇总的候选数据（candidates）；"
    "每个候选有唯一 ref_id、type（case/evidence/document/deadline/clue/person/property/world/issue/memory/conflict）、title、snippet。\n"
    "请只依据 candidates 中的真实数据生成一页纸案件简报。\n"
    "\n"
    "输出要求（必须严格遵守）：\n"
    "- 只输出一个严格 JSON 对象，紧凑单行，不要 Markdown 代码块，不要任何分析/思考/英文解释，必须直接以 { 开头；总输出控制在 1500 字符以内。\n"
    "- schema："
    "{\"title\":\"简报标题\",\"overview\":\"案情概述(120字内)\","
    "\"key_points\":[{\"text\":\"关键要点\",\"refs\":[\"候选ref_id\"]}],"
    "\"risks\":[{\"text\":\"风险/缺口\",\"refs\":[\"候选ref_id\"]}],"
    "\"pending\":[{\"text\":\"待处理/待核实\",\"refs\":[\"候选ref_id\"]}],"
    "\"next_steps\":[\"下一步建议\"],\"summary\":\"一句话总述\"}\n"
    "\n"
    "护栏（违反即无效）：\n"
    "- 不得编造证据、日期、案号、法条或候选数据中不存在的事实；无依据处写“待核实”。\n"
    "- 不得作定罪、量刑、情绪测谎等结论，只客观归纳候选数据（如证据登记状态、期限时间、缺口提示）。\n"
    "- 每条 key_points/risks/pending 的 refs 只能逐字复制 candidates 中出现的 ref_id，严禁编造或改写 ref_id；每条至少 1 个有效 refs。\n"
    "- key_points 最多 6 条，risks 最多 5 条，pending 最多 5 条，next_steps 最多 4 条；每条 text 简洁（60字以内）。\n"
    "- 若候选数据少，就如实简述，不要补全猜测。\n"
    "- 除 ref_id 与 JSON 字段名外全部用中文。\n";

/* user prompt：focus（可选）+ 候选数据 JSON */
static char* build_user_prompt(const char* focus, const Cand* cands, int n) {
    cJSON* u = cJSON_CreateObject();
    cJSON* arr;
    char* s;
    int i;
    if (!u) return NULL;
    if (focus && focus[0]) cJSON_AddStringToObject(u, "focus", focus);
    arr = cJSON_CreateArray();
    if (!arr) { cJSON_Delete(u); return NULL; }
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

/* 规范化 key_points / risks / pending 数组：
 *   - text 去空白截断；空文本丢弃
 *   - refs 支持 ["ref_id"] 或 [{"ref_id":"..."}]，只保留候选池逐字存在的 ref_id 并去重
 *   - 无有效 refs 的条目整条丢弃（不可追溯不保留）
 *   - 最多 max_items 条，每条 refs 最多 MAX_REFS_PER_ITEM 个 */
static void add_item_array(cJSON* model, const char* key, const Cand* cands, int n,
                           cJSON* dst, int max_items, int text_cap,
                           int* cite_used, int* cite_order, int* cite_n, int* dropped) {
    cJSON* ja = obj_get(model, key);
    int cnt = (ja && cJSON_IsArray(ja)) ? cJSON_GetArraySize(ja) : 0;
    int added = 0, i;
    for (i = 0; i < cnt && added < max_items; i++) {
        cJSON* it = cJSON_GetArrayItem(ja, i);
        const char* raw_text = "";
        char text[640];
        cJSON* jrefs = NULL;
        int ref_idx[MAX_REFS_PER_ITEM];
        int nrefs = 0, k;
        cJSON* o;
        cJSON* jarr;
        if (!it) continue;
        if (cJSON_IsObject(it)) {
            raw_text = jstr(it, "text");
            if (!raw_text[0]) raw_text = jstr(it, "content");
            if (!raw_text[0]) raw_text = jstr(it, "point");
            jrefs = obj_get(it, "refs");
            if (!jrefs) jrefs = obj_get(it, "ref_ids");
        } else if (cJSON_IsString(it) && it->valuestring) {
            raw_text = it->valuestring;
        } else {
            continue;
        }
        if (!trim_copy(text, sizeof(text), raw_text, (size_t)text_cap)) { (*dropped)++; continue; }
        if (jrefs && cJSON_IsArray(jrefs)) {
            int rc = cJSON_GetArraySize(jrefs);
            for (k = 0; k < rc && nrefs < MAX_REFS_PER_ITEM; k++) {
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
                for (d = 0; d < nrefs; d++) { if (ref_idx[d] == idx) { dup = 1; break; } }
                if (dup) continue;
                ref_idx[nrefs++] = idx;
                cite_note(idx, cite_used, cite_order, cite_n);
            }
        }
        if (nrefs == 0) { (*dropped)++; continue; } /* 无有效 refs：整条丢弃 */
        o = cJSON_CreateObject();
        if (!o) continue;
        cJSON_AddStringToObject(o, "text", text);
        jarr = cJSON_CreateArray();
        if (!jarr) { cJSON_Delete(o); continue; }
        for (k = 0; k < nrefs; k++) {
            cJSON* s = cJSON_CreateString(cands[ref_idx[k]].ref_id);
            if (s) cJSON_AddItemToArray(jarr, s);
        }
        cJSON_AddItemToObject(o, "refs", jarr);
        cJSON_AddItemToArray(dst, o);
        added++;
    }
}

/* 规范化 next_steps：字符串数组（或 {text} 对象），去空/截断，最多 MAX_NEXT 条 */
static void build_next_steps(cJSON* model, cJSON* dst, int text_cap) {
    cJSON* ja = obj_get(model, "next_steps");
    int cnt = (ja && cJSON_IsArray(ja)) ? cJSON_GetArraySize(ja) : 0;
    int added = 0, i;
    for (i = 0; i < cnt && added < MAX_NEXT; i++) {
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

/* 从 cJSON 字符串数组取出文本，拼接 Markdown 的 [ref] 标记 */
static void append_refs_md(char* buf, size_t cap, cJSON* refs) {
    int rc = (refs && cJSON_IsArray(refs)) ? cJSON_GetArraySize(refs) : 0;
    int i;
    for (i = 0; i < rc; i++) {
        cJSON* r = cJSON_GetArrayItem(refs, i);
        if (r && cJSON_IsString(r) && r->valuestring && r->valuestring[0]) {
            sappend(buf, cap, " [");
            sappend(buf, cap, r->valuestring);
            sappend(buf, cap, "]");
        }
    }
}

/* C 侧生成 Markdown 一页纸简报（不信任模型自带的 markdown） */
static char* build_markdown(const char* title, const char* overview, const char* summary,
                            cJSON* kp, cJSON* rk, cJSON* pd, cJSON* ns, cJSON* cits) {
    char* buf = (char*)malloc(MD_BUF_CAP);
    int i, cnt;
    if (!buf) return NULL;
    buf[0] = '\0';

    sappend(buf, MD_BUF_CAP, "# ");
    sappend(buf, MD_BUF_CAP, (title && title[0]) ? title : "案件一页纸简报");
    sappend(buf, MD_BUF_CAP, "\n\n## 概述\n");
    sappend(buf, MD_BUF_CAP, (overview && overview[0]) ? overview : "（待核实）");
    sappend(buf, MD_BUF_CAP, "\n");
    if (summary && summary[0]) {
        sappend(buf, MD_BUF_CAP, "\n一句话总述：");
        sappend(buf, MD_BUF_CAP, summary);
        sappend(buf, MD_BUF_CAP, "\n");
    }

    sappend(buf, MD_BUF_CAP, "\n## 关键要点\n");
    cnt = (kp && cJSON_IsArray(kp)) ? cJSON_GetArraySize(kp) : 0;
    if (cnt <= 0) sappend(buf, MD_BUF_CAP, "- （无）\n");
    for (i = 0; i < cnt; i++) {
        cJSON* it = cJSON_GetArrayItem(kp, i);
        sappend(buf, MD_BUF_CAP, "- ");
        sappend(buf, MD_BUF_CAP, jstr(it, "text"));
        append_refs_md(buf, MD_BUF_CAP, obj_get(it, "refs"));
        sappend(buf, MD_BUF_CAP, "\n");
    }

    sappend(buf, MD_BUF_CAP, "\n## 风险与缺口\n");
    cnt = (rk && cJSON_IsArray(rk)) ? cJSON_GetArraySize(rk) : 0;
    if (cnt <= 0) sappend(buf, MD_BUF_CAP, "- （无）\n");
    for (i = 0; i < cnt; i++) {
        cJSON* it = cJSON_GetArrayItem(rk, i);
        sappend(buf, MD_BUF_CAP, "- ");
        sappend(buf, MD_BUF_CAP, jstr(it, "text"));
        append_refs_md(buf, MD_BUF_CAP, obj_get(it, "refs"));
        sappend(buf, MD_BUF_CAP, "\n");
    }

    sappend(buf, MD_BUF_CAP, "\n## 待处理\n");
    cnt = (pd && cJSON_IsArray(pd)) ? cJSON_GetArraySize(pd) : 0;
    if (cnt <= 0) sappend(buf, MD_BUF_CAP, "- （无）\n");
    for (i = 0; i < cnt; i++) {
        cJSON* it = cJSON_GetArrayItem(pd, i);
        sappend(buf, MD_BUF_CAP, "- ");
        sappend(buf, MD_BUF_CAP, jstr(it, "text"));
        append_refs_md(buf, MD_BUF_CAP, obj_get(it, "refs"));
        sappend(buf, MD_BUF_CAP, "\n");
    }

    sappend(buf, MD_BUF_CAP, "\n## 下一步\n");
    cnt = (ns && cJSON_IsArray(ns)) ? cJSON_GetArraySize(ns) : 0;
    if (cnt <= 0) sappend(buf, MD_BUF_CAP, "- （无）\n");
    for (i = 0; i < cnt; i++) {
        cJSON* it = cJSON_GetArrayItem(ns, i);
        if (it && cJSON_IsString(it) && it->valuestring && it->valuestring[0]) {
            sappend(buf, MD_BUF_CAP, "- ");
            sappend(buf, MD_BUF_CAP, it->valuestring);
            sappend(buf, MD_BUF_CAP, "\n");
        }
    }

    sappend(buf, MD_BUF_CAP, "\n## 引用\n");
    cnt = (cits && cJSON_IsArray(cits)) ? cJSON_GetArraySize(cits) : 0;
    if (cnt <= 0) sappend(buf, MD_BUF_CAP, "- （无）\n");
    for (i = 0; i < cnt; i++) {
        cJSON* c = cJSON_GetArrayItem(cits, i);
        const char* rid = jstr(c, "ref_id");
        const char* typ = jstr(c, "type");
        const char* ttl = jstr(c, "title");
        const char* snp = jstr(c, "snippet");
        sappend(buf, MD_BUF_CAP, "- [");
        sappend(buf, MD_BUF_CAP, typ);
        sappend(buf, MD_BUF_CAP, "] ");
        sappend(buf, MD_BUF_CAP, ttl);
        sappend(buf, MD_BUF_CAP, "（");
        sappend(buf, MD_BUF_CAP, rid);
        sappend(buf, MD_BUF_CAP, "）");
        if (snp[0]) { sappend(buf, MD_BUF_CAP, "："); sappend(buf, MD_BUF_CAP, snp); }
        sappend(buf, MD_BUF_CAP, "\n");
    }

    sappend(buf, MD_BUF_CAP, "\n> 本简报为 AI 辅助生成，须人工复核\n");
    return buf;
}

/* 校验并组装成功响应。*had_content 置 0 表示模型返回对象中没有任何可用简报字段。 */
static char* build_response(const char* case_id, int cand_n, const Cand* cands, cJSON* model,
                            int* had_content) {
    cJSON* out = NULL;
    cJSON* kp = NULL;
    cJSON* rk = NULL;
    cJSON* pd = NULL;
    cJSON* ns = NULL;
    cJSON* cits = NULL;
    char* markdown = NULL;
    char* result = NULL;
    int cite_used[MAX_CAND];
    int cite_order[MAX_CAND];
    char title[300], overview[900], summary[600];
    int i, n_final;
    int cite_n = 0, dropped = 0;
    int total_items = 0;

    if (had_content) *had_content = 0;
    n_final = cand_n;
    if (n_final > MAX_CAND) n_final = MAX_CAND;
    if (n_final < 0) n_final = 0;
    memset(cite_used, 0, sizeof(cite_used));

    title[0] = '\0'; overview[0] = '\0'; summary[0] = '\0';
    if (!trim_copy(title, sizeof(title), jstr(model, "title"), 150)) title[0] = '\0';
    if (!trim_copy(overview, sizeof(overview), jstr(model, "overview"), 560)) overview[0] = '\0';
    if (!trim_copy(summary, sizeof(summary), jstr(model, "summary"), 360)) summary[0] = '\0';

    kp = cJSON_CreateArray();
    rk = cJSON_CreateArray();
    pd = cJSON_CreateArray();
    ns = cJSON_CreateArray();
    cits = cJSON_CreateArray();
    out = cJSON_CreateObject();
    if (!kp || !rk || !pd || !ns || !cits || !out) goto cleanup;

    add_item_array(model, "key_points", cands, n_final, kp, MAX_KP, 360, cite_used, cite_order, &cite_n, &dropped);
    add_item_array(model, "risks", cands, n_final, rk, MAX_RISKS, 360, cite_used, cite_order, &cite_n, &dropped);
    add_item_array(model, "pending", cands, n_final, pd, MAX_PENDING, 360, cite_used, cite_order, &cite_n, &dropped);
    build_next_steps(model, ns, 220);

    total_items = cJSON_GetArraySize(kp) + cJSON_GetArraySize(rk) + cJSON_GetArraySize(pd) +
                  cJSON_GetArraySize(ns);
    if (!title[0] && !overview[0] && !summary[0] && total_items == 0) {
        goto cleanup; /* 无可解析内容：调用方报 LLM_INVALID_JSON */
    }
    if (had_content) *had_content = 1;

    /* 回填 citations：基于保留条目的 refs 顺序去重，元信息来自真实候选 */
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

    markdown = build_markdown(title, overview, summary, kp, rk, pd, ns, cits);
    if (!markdown) goto cleanup;

    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "tool", "case_brief");
    cJSON_AddStringToObject(out, "case_id", case_id ? case_id : "");
    cJSON_AddStringToObject(out, "title", title);
    cJSON_AddStringToObject(out, "overview", overview);
    cJSON_AddItemToObject(out, "key_points", kp); kp = NULL;
    cJSON_AddItemToObject(out, "risks", rk); rk = NULL;
    cJSON_AddItemToObject(out, "pending", pd); pd = NULL;
    cJSON_AddItemToObject(out, "next_steps", ns); ns = NULL;
    cJSON_AddStringToObject(out, "summary", summary);
    cJSON_AddItemToObject(out, "citations", cits); cits = NULL;
    cJSON_AddStringToObject(out, "markdown", markdown);
    cJSON_AddNumberToObject(out, "candidate_count", n_final);
    cJSON_AddBoolToObject(out, "requires_human_review", 1);

    result = cJSON_PrintUnformatted(out);

cleanup:
    if (markdown) free(markdown);
    if (kp) cJSON_Delete(kp);
    if (rk) cJSON_Delete(rk);
    if (pd) cJSON_Delete(pd);
    if (ns) cJSON_Delete(ns);
    if (cits) cJSON_Delete(cits);
    if (out) cJSON_Delete(out);
    if (had_content && !*had_content && result) { free(result); result = NULL; }
    return result;
}

/* ================= 入口 ================= */
char* XzCaseBrief(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* jcase = NULL;
    cJSON* jfocus = NULL;
    char case_in[136] = "";
    char focus[420] = "";
    char actual_case[136] = "";
    Cand* cands = NULL;
    int cand_n = 0;
    int counts[12];
    char* user_prompt = NULL;
    char* model_out = NULL;
    char* cleaned = NULL;
    char* result = NULL;
    char merr[512] = "";
    char msg[MSG_CAP];
    int rc = 0;
    int had_content = 0;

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
        return err_json("NO_INPUT", "该案件暂无可汇总的候选数据，无法生成简报", err, err_cap);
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

    /* 3) 构造 user prompt：focus（可选）+ 候选数据 JSON */
    user_prompt = build_user_prompt(focus, cands, cand_n);
    if (!user_prompt) {
        free(cands); cJSON_Delete(root);
        return err_json("LLM_ERROR", "构造大模型请求失败（内存不足）", err, err_cap);
    }

    /* 4) 同步调用大模型（JSON 模式，role=chat，按案件记用量），max_tokens=4096，输出 64KB */
    model_out = (char*)malloc(MODEL_OUT_CAP);
    if (!model_out) {
        free(user_prompt); free(cands); cJSON_Delete(root);
        return err_json("LLM_ERROR", "内存不足", err, err_cap);
    }
    model_out[0] = '\0';
    rc = AiJsonSimpleRoleMax("chat", actual_case[0] ? actual_case : case_in, SYS_PROMPT, user_prompt,
                             4096, model_out, MODEL_OUT_CAP, merr, (int)sizeof(merr));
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

    /* 5) 解析模型返回（剥离 ```json / 首尾空白；容错提取首尾花括号） */
    cleaned = strip_code_fence(model_out);
    if (!cleaned[0]) {
        free(model_out); free(cands); cJSON_Delete(root);
        return err_json("LLM_INVALID_JSON",
                        "大模型返回内容为空，无法解析为案件简报结果；请确认大模型/DeepSeek 可用后重试。",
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
        /* 6) C 侧规范化 + 反幻觉校验 + 回填 citations + 生成 Markdown + 组装响应 */
        result = build_response(actual_case[0] ? actual_case : case_in, cand_n, cands, parsed, &had_content);
        cJSON_Delete(parsed);
        if (!result && !had_content) {
            free(model_out); free(cands); cJSON_Delete(root);
            return err_json("LLM_INVALID_JSON",
                            "大模型返回 JSON 缺少有效的简报字段（title/overview/key_points/risks/pending/next_steps/summary 均为空），无法生成简报。",
                            err, err_cap);
        }
    }

    free(model_out);
    free(cands);
    cJSON_Delete(root);
    if (!result)
        return err_json("LLM_ERROR", "案件简报结果序列化失败（内存不足）", err, err_cap);
    return result;
}
