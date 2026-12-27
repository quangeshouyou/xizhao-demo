/* xz_mocktrial.c - 犀照「审查预演 / 质证沙盘」（只读 DB 汇总真实案件数据 + 大模型模拟检方/辩方/法官
 *                   视角质证 + 薄弱点发现与补强建议 + 可核对引用）
 *
 * 建议 HTTP 接入（主线程 agent_api.c）：POST /mocktrial/run -> XzMockTrial（只读计算，可 viewer 放行）
 * 入口：char* XzMockTrial(const char* req_json, char* err, int err_cap);
 * 请求：{"case_id":"必填（id 或案号）","focus":"可选","options":{"max_tokens":8192}}
 *
 * 合规边界：仅作审查/质证演练、证据薄弱点发现与补强建议；不输出定罪/量刑结论；
 *           输出固定标注模拟与须人工复核（requires_human_review=true + disclaimer）。
 *
 * 流程：
 *   1) 只读扫描该案件的真实 SQLite 数据（DbLock + S.prepare_v2；绝不写库），
 *      每条候选有唯一 ref_id，摘要按 UTF-8 边界截断；上限 140 条 / 14000 字节预算；
 *      绝不读取 app_settings / users / auth_sessions 等密钥/敏感配置表。
 *   2) 阶段1（三视角）：一次 AiJsonSimpleRoleMax("chat", case_id, ...) 输出
 *      prosecutor / defense / judge；解析失败或为空 -> 压缩提示（更少候选/更短摘要）
 *      + max_tokens=8192 重试一次；仍失败 -> ok:false（LLM_INVALID_JSON）。
 *   3) 阶段2（薄弱点与补强）：阶段1规范化结果 + 真实候选 -> weaknesses + summary；
 *      失败同样压缩重试一次；仍失败 -> ok:true 保留阶段1真实结果 + ai_enhanced:false
 *      + ai_error，不编造薄弱点或总结。
 *   4) 反幻觉：所有 refs 逐字命中候选池（C 侧过滤去重），无有效 refs 的条目保留文本
 *      但 refs 置空；citations 由 C 侧按保留引用首次出现顺序回填真实 type/title/snippet。
 *   5) 结论字段护栏：仅采纳白名单字段（模型输出 verdict/sentence/guilt 等一律忽略），
 *      响应不定义任何定罪量刑字段。
 *
 * 兼容：C99 / OHOS clang（不出现多字节字符常量；仅普通 UTF-8 字符串字面量）；
 *       除 XzMockTrial 外所有函数均为 static；不依赖 Windows-only API。 */

#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "db.h"
#include "cJSON.h"
#include "ai.h"
#include "xz_mocktrial.h"

#define MT_MODEL_OUT_CAP      (128 * 1024)
#define MT_MSG_CAP            1400
#define MT_MAX_CAND           140
#define MT_CAND_BYTE_BUDGET   13980
#define MT_MAX_REFS_PER_ITEM  8
#define MT_MAX_ARGS           5
#define MT_MAX_WEAKPOINTS     5
#define MT_MAX_CHALLENGES     5
#define MT_MAX_ADMISSIONS     5
#define MT_MAX_ISSUES         5
#define MT_MAX_FINDINGS       5
#define MT_MAX_SUGGESTIONS    5
#define MT_MAX_WEAKNESSES     6
#define MT_DEFAULT_MAX_TOKENS 8192
#define MT_DISCLAIMER         "本预演为 AI 辅助审查演练，不构成法律意见/定罪量刑结论"

/* 候选条目（字段均按 UTF-8 边界截断） */
typedef struct {
    char ref_id[128];
    char type[16];
    char title[160];
    char snippet[280];
} MtCand;

/* 引用顺序记录（最多 MT_MAX_CAND 个） */
typedef struct {
    int used[MT_MAX_CAND];
    int order[MT_MAX_CAND];
    int n;
} MtCites;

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
    cJSON_AddStringToObject(r, "tool", "mocktrial");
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

static int jarr_size(cJSON* a) {
    return (a && cJSON_IsArray(a)) ? cJSON_GetArraySize(a) : 0;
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

static void sappend_clip(char* buf, size_t cap, const char* s, size_t max_bytes) {
    char tmp[512];
    if (!s || !s[0]) return;
    clip_utf8(tmp, sizeof(tmp), s, max_bytes);
    sappend(buf, cap, tmp);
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
static int cand_add(MtCand* cands, int* n, int* used_bytes, int max, int budget,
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

/* 构建该案件候选池（只读，内部加解锁）。返回值：
 *   >=1 候选数（至少含 case 条目）
 *   -1  g_db 未就绪
 *   -2  DB_ERROR：cases 表不存在
 *   -3  CASE_NOT_FOUND：案件库为空或未匹配 case_id/案号
 *   -4  DB_ERROR：cases 主查询准备失败 */
static int build_candidates(const char* case_in, MtCand* cands, int max, int budget,
                            char* out_case, int out_case_cap, int* out_db_err) {
    int n = 0, used = 0;
    char sql[1024];
    sqlite3_stmt* st = NULL;
    char real_id[128] = "";
    int ok;
    if (out_case && out_case_cap > 0) out_case[0] = '\0';
    if (out_db_err) *out_db_err = 0;
    if (!g_db) return -1;

    DbLock();

    /* 0) cases 表存在性 / 是否为空 */
    if (!table_exists_locked("cases")) { DbUnlock(); if (out_db_err) *out_db_err = 1; return -2; }
    ok = 0;
    if (S.prepare_v2(g_db, "SELECT COUNT(*) FROM cases", -1, &st, NULL) == SQLITE_OK) {
        if (S.step(st) == SQLITE_ROW && (int)S.column_int(st, 0) > 0) ok = 1;
        S.finalize(st);
        st = NULL;
    } else {
        DbUnlock();
        if (out_db_err) *out_db_err = 1;
        return -4;
    }
    if (!ok) { DbUnlock(); return -3; }

    /* 1) 定位案件（id 或案号） */
    if (S.prepare_v2(g_db,
        "SELECT id, COALESCE(case_no,''), COALESCE(title,''), COALESCE(type,''), COALESCE(status,''), "
        "COALESCE(severity,''), COALESCE(owner,''), COALESCE(summary,''), COALESCE(occurred_at,''), "
        "COALESCE(created_at,'') FROM cases WHERE id=? OR case_no=? LIMIT 1", -1, &st, NULL) != SQLITE_OK) {
        DbUnlock();
        if (out_db_err) *out_db_err = 1;
        return -4;
    }
    S.bind_text(st, 1, case_in, -1, SQLITE_TRANSIENT);
    S.bind_text(st, 2, case_in, -1, SQLITE_TRANSIENT);
    if (S.step(st) == SQLITE_ROW) {
        const char* id = txt_col(st, 0);
        const char* case_no = txt_col(st, 1);
        const char* title = txt_col(st, 2);
        const char* typ = txt_col(st, 3);
        const char* status = txt_col(st, 4);
        const char* sev = txt_col(st, 5);
        const char* owner = txt_col(st, 6);
        const char* summary = txt_col(st, 7);
        const char* occurred = txt_col(st, 8);
        const char* created = txt_col(st, 9);
        char ref[192], snip[700], tbuf[160];
        if (id[0]) snprintf(real_id, sizeof(real_id), "%s", id);
        snprintf(ref, sizeof(ref), "case:%s", real_id);
        snip[0] = 0;
        if (case_no[0]) { sappend(snip, sizeof(snip), "案号 "); sappend_clip(snip, sizeof(snip), case_no, 40); sappend(snip, sizeof(snip), "；"); }
        if (typ[0]) { sappend(snip, sizeof(snip), "类型 "); sappend_clip(snip, sizeof(snip), typ, 30); sappend(snip, sizeof(snip), "；"); }
        if (status[0]) { sappend(snip, sizeof(snip), "状态 "); sappend_clip(snip, sizeof(snip), status, 30); sappend(snip, sizeof(snip), "；"); }
        if (sev[0]) { sappend(snip, sizeof(snip), "严重程度 "); sappend_clip(snip, sizeof(snip), sev, 30); sappend(snip, sizeof(snip), "；"); }
        if (owner[0]) { sappend(snip, sizeof(snip), "负责人 "); sappend_clip(snip, sizeof(snip), owner, 40); sappend(snip, sizeof(snip), "；"); }
        if (occurred[0]) { sappend(snip, sizeof(snip), "发案时间 "); sappend_clip(snip, sizeof(snip), occurred, 40); sappend(snip, sizeof(snip), "；"); }
        if (summary[0]) { sappend(snip, sizeof(snip), "摘要 "); sappend_clip(snip, sizeof(snip), summary, 150); sappend(snip, sizeof(snip), "；"); }
        if (created[0]) { sappend(snip, sizeof(snip), "登记时间 "); sappend_clip(snip, sizeof(snip), created, 40); }
        if (title[0]) snprintf(tbuf, sizeof(tbuf), "%s", title);
        else if (case_no[0]) snprintf(tbuf, sizeof(tbuf), "%s", case_no);
        else snprintf(tbuf, sizeof(tbuf), "%s", real_id);
        cand_add(cands, &n, &used, max, budget, ref, "case", tbuf, snip, 90, 210);
    }
    S.finalize(st);
    st = NULL;
    if (!real_id[0]) { DbUnlock(); return -3; }
    if (out_case && out_case_cap > 0) snprintf(out_case, (size_t)out_case_cap, "%s", real_id);

    if (n >= max || used >= budget) { DbUnlock(); return n; }

    /* 2) evidence（证据） */
    if (table_exists_locked("evidence")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(code,''), COALESCE(type,''), COALESCE(status,''), COALESCE(description,''), "
            "COALESCE(collected_at,''), COALESCE(source,'') FROM evidence WHERE case_id=? "
            "ORDER BY COALESCE(NULLIF(collected_at,''),'') DESC, id LIMIT 24", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 10) {
                const char* id = txt_col(st, 0);
                const char* code = txt_col(st, 1);
                const char* type = txt_col(st, 2);
                const char* status = txt_col(st, 3);
                const char* desc = txt_col(st, 4);
                const char* collected = txt_col(st, 5);
                const char* source = txt_col(st, 6);
                char ref[192], snip[560], tbuf[200];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "evidence:%s", id);
                snip[0] = 0;
                if (desc[0]) { sappend_clip(snip, sizeof(snip), desc, 110); sappend(snip, sizeof(snip), "；"); }
                if (status[0]) { sappend(snip, sizeof(snip), "状态 "); sappend_clip(snip, sizeof(snip), status, 30); sappend(snip, sizeof(snip), "；"); }
                if (collected[0]) { sappend(snip, sizeof(snip), "采集时间 "); sappend_clip(snip, sizeof(snip), collected, 30); sappend(snip, sizeof(snip), "；"); }
                if (source[0]) { sappend(snip, sizeof(snip), "来源 "); sappend_clip(snip, sizeof(snip), source, 40); }
                if (code[0] && type[0]) snprintf(tbuf, sizeof(tbuf), "%s · %s", code, type);
                else if (code[0]) snprintf(tbuf, sizeof(tbuf), "%s", code);
                else if (type[0]) snprintf(tbuf, sizeof(tbuf), "%s证据", type);
                else snprintf(tbuf, sizeof(tbuf), "证据");
                ar = cand_add(cands, &n, &used, max, budget, ref, "evidence", tbuf, snip, 58, 160);
                if (ar < 0) break;
                if (ar == 1) added++;
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 3) deadlines（期限/程序节点） */
    if (table_exists_locked("deadlines")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(node_type,''), COALESCE(due_at,''), COALESCE(status,''), "
            "COALESCE(legal_basis,''), COALESCE(measure_id,'') FROM deadlines WHERE case_id=? "
            "ORDER BY CASE WHEN UPPER(COALESCE(status,'')) IN ('DONE','CLOSED','COMPLETED','FINISHED','CANCELLED') THEN 1 ELSE 0 END, "
            "COALESCE(due_at,'') ASC, id LIMIT 12", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 5) {
                const char* id = txt_col(st, 0);
                const char* node = txt_col(st, 1);
                const char* due = txt_col(st, 2);
                const char* status = txt_col(st, 3);
                const char* basis = txt_col(st, 4);
                const char* mid = txt_col(st, 5);
                char ref[192], snip[420], tbuf[120];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "deadline:%s", id);
                snip[0] = 0;
                if (due[0]) { sappend(snip, sizeof(snip), "到期时间 "); sappend_clip(snip, sizeof(snip), due, 32); sappend(snip, sizeof(snip), "；"); }
                if (status[0]) { sappend(snip, sizeof(snip), "状态 "); sappend_clip(snip, sizeof(snip), status, 24); sappend(snip, sizeof(snip), "；"); }
                if (basis[0]) { sappend(snip, sizeof(snip), "法律依据 "); sappend_clip(snip, sizeof(snip), basis, 60); sappend(snip, sizeof(snip), "；"); }
                if (mid[0]) { sappend(snip, sizeof(snip), "关联措施 "); sappend_clip(snip, sizeof(snip), mid, 40); }
                snprintf(tbuf, sizeof(tbuf), "%s", node[0] ? node : "期限节点");
                ar = cand_add(cands, &n, &used, max, budget, ref, "deadline", tbuf, snip, 52, 130);
                if (ar < 0) break;
                if (ar == 1) added++;
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 4) health_issues（审查问题/缺口） */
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
                char ref[192], snip[460], tbuf[120];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "issue:%s", id);
                snip[0] = 0;
                if (detail[0]) { sappend_clip(snip, sizeof(snip), detail, 96); sappend(snip, sizeof(snip), "；"); }
                if (sug[0]) { sappend(snip, sizeof(snip), "建议 "); sappend_clip(snip, sizeof(snip), sug, 60); sappend(snip, sizeof(snip), "；"); }
                if (sev[0]) { sappend(snip, sizeof(snip), "严重度 "); sappend_clip(snip, sizeof(snip), sev, 16); sappend(snip, sizeof(snip), "；"); }
                if (status[0]) { sappend(snip, sizeof(snip), "状态 "); sappend_clip(snip, sizeof(snip), status, 16); }
                snprintf(tbuf, sizeof(tbuf), "%s", title[0] ? title : "案件问题");
                ar = cand_add(cands, &n, &used, max, budget, ref, "issue", tbuf, snip, 54, 140);
                if (ar < 0) break;
                if (ar == 1) added++;
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 5) memory_conflicts（事实矛盾） */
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
                char ref[192], snip[420], tbuf[120];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "conflict:%s", id);
                snip[0] = 0;
                if (va[0]) { sappend(snip, sizeof(snip), "A: "); sappend_clip(snip, sizeof(snip), va, 60); sappend(snip, sizeof(snip), "；"); }
                if (vb[0]) { sappend(snip, sizeof(snip), "B: "); sappend_clip(snip, sizeof(snip), vb, 60); sappend(snip, sizeof(snip), "；"); }
                if (status[0]) { sappend(snip, sizeof(snip), "状态 "); sappend_clip(snip, sizeof(snip), status, 16); }
                if (key[0] || field[0]) snprintf(tbuf, sizeof(tbuf), "矛盾：%s%s%s", key, (key[0] && field[0]) ? "/" : "", field);
                else snprintf(tbuf, sizeof(tbuf), "事实矛盾");
                ar = cand_add(cands, &n, &used, max, budget, ref, "conflict", tbuf, snip, 54, 128);
                if (ar < 0) break;
                if (ar == 1) added++;
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 6) documents（文书） */
    if (table_exists_locked("documents")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(type,''), COALESCE(title,''), COALESCE(status,''), COALESCE(content,''), "
            "COALESCE(created_at,'') FROM documents WHERE case_id=? ORDER BY COALESCE(created_at,'') DESC, id LIMIT 16",
            -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 8) {
                const char* id = txt_col(st, 0);
                const char* type = txt_col(st, 1);
                const char* title = txt_col(st, 2);
                const char* status = txt_col(st, 3);
                const char* content = txt_col(st, 4);
                const char* created = txt_col(st, 5);
                char ref[192], snip[460], tbuf[120];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "document:%s", id);
                snip[0] = 0;
                if (type[0]) { sappend(snip, sizeof(snip), "类型 "); sappend_clip(snip, sizeof(snip), type, 30); sappend(snip, sizeof(snip), "；"); }
                if (status[0]) { sappend(snip, sizeof(snip), "状态 "); sappend_clip(snip, sizeof(snip), status, 24); sappend(snip, sizeof(snip), "；"); }
                if (created[0]) { sappend(snip, sizeof(snip), "日期 "); sappend_clip(snip, sizeof(snip), created, 28); sappend(snip, sizeof(snip), "；"); }
                if (content[0]) { sappend(snip, sizeof(snip), "内容 "); sappend_clip(snip, sizeof(snip), content, 96); }
                if (title[0]) snprintf(tbuf, sizeof(tbuf), "%s", title);
                else if (type[0]) snprintf(tbuf, sizeof(tbuf), "%s", type);
                else snprintf(tbuf, sizeof(tbuf), "文书");
                ar = cand_add(cands, &n, &used, max, budget, ref, "document", tbuf, snip, 54, 140);
                if (ar < 0) break;
                if (ar == 1) added++;
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 7) case_events（时间线事件） */
    if (table_exists_locked("case_events")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT COALESCE(seq,0), COALESCE(actor,''), COALESCE(kind,''), COALESCE(detail,''), COALESCE(at,'') "
            "FROM case_events WHERE case_id=? ORDER BY seq DESC LIMIT 10", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 8) {
                int seq = (int)S.column_int(st, 0);
                const char* actor = txt_col(st, 1);
                const char* kind = txt_col(st, 2);
                const char* detail = txt_col(st, 3);
                const char* at = txt_col(st, 4);
                char ref[192], snip[420], tbuf[120];
                int ar;
                if (seq <= 0) continue;
                snprintf(ref, sizeof(ref), "event:%d", seq);
                snip[0] = 0;
                if (detail[0]) { sappend_clip(snip, sizeof(snip), detail, 80); sappend(snip, sizeof(snip), "；"); }
                if (actor[0]) { sappend(snip, sizeof(snip), "操作人 "); sappend_clip(snip, sizeof(snip), actor, 24); sappend(snip, sizeof(snip), "；"); }
                if (at[0]) { sappend(snip, sizeof(snip), "时间 "); sappend_clip(snip, sizeof(snip), at, 28); }
                snprintf(tbuf, sizeof(tbuf), "%s", kind[0] ? kind : "案件事件");
                ar = cand_add(cands, &n, &used, max, budget, ref, "event", tbuf, snip, 48, 122);
                if (ar < 0) break;
                if (ar == 1) added++;
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 8) interrogation_reports（询问/转写摘要报告） */
    if (table_exists_locked("interrogation_reports")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(focus,''), COALESCE(overview,''), COALESCE(contradictions,''), "
            "COALESCE(evidence_gaps,''), COALESCE(created_at,'') FROM interrogation_reports WHERE case_id=? "
            "ORDER BY COALESCE(created_at,'') DESC, id LIMIT 6", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 3) {
                const char* id = txt_col(st, 0);
                const char* focus = txt_col(st, 1);
                const char* overview = txt_col(st, 2);
                const char* contra = txt_col(st, 3);
                const char* gaps = txt_col(st, 4);
                const char* created = txt_col(st, 5);
                char ref[192], snip[460], tbuf[120];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "report:%s", id);
                snip[0] = 0;
                if (overview[0]) { sappend_clip(snip, sizeof(snip), overview, 80); sappend(snip, sizeof(snip), "；"); }
                if (contra[0]) { sappend(snip, sizeof(snip), "矛盾 "); sappend_clip(snip, sizeof(snip), contra, 48); sappend(snip, sizeof(snip), "；"); }
                if (gaps[0]) { sappend(snip, sizeof(snip), "缺口 "); sappend_clip(snip, sizeof(snip), gaps, 44); sappend(snip, sizeof(snip), "；"); }
                if (created[0]) { sappend(snip, sizeof(snip), "时间 "); sappend_clip(snip, sizeof(snip), created, 28); }
                snprintf(tbuf, sizeof(tbuf), "%s", focus[0] ? focus : "询问研判报告");
                ar = cand_add(cands, &n, &used, max, budget, ref, "report", tbuf, snip, 48, 134);
                if (ar < 0) break;
                if (ar == 1) added++;
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 9) inquiry_clues（线索：列不固定，PRAGMA 自适应） */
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
                     "SELECT %s, %s, %s, %s, %s, %s FROM inquiry_clues WHERE case_id=? ORDER BY rowid DESC LIMIT 10",
                     id_expr, l_expr, m_expr, k_expr, p_expr, t_expr);
        } else {
            snprintf(sql, sizeof(sql),
                     "SELECT %s, %s, %s, %s, %s, %s FROM inquiry_clues WHERE case_id=? ORDER BY %s DESC, rowid DESC LIMIT 10",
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
                char ref[192], snip[420], tbuf[120];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "clue:%s", id);
                snip[0] = 0;
                if (mod[0]) { sappend(snip, sizeof(snip), "模态 "); sappend_clip(snip, sizeof(snip), mod, 20); sappend(snip, sizeof(snip), "；"); }
                if (kind[0]) { sappend(snip, sizeof(snip), "类型 "); sappend_clip(snip, sizeof(snip), kind, 20); sappend(snip, sizeof(snip), "；"); }
                if (payload[0]) { sappend_clip(snip, sizeof(snip), payload, 76); sappend(snip, sizeof(snip), "；"); }
                if (ts[0]) { sappend(snip, sizeof(snip), "时间 "); sappend_clip(snip, sizeof(snip), ts, 26); }
                if (label[0]) snprintf(tbuf, sizeof(tbuf), "%s", label);
                else if (kind[0]) snprintf(tbuf, sizeof(tbuf), "%s", kind);
                else snprintf(tbuf, sizeof(tbuf), "询问线索");
                ar = cand_add(cands, &n, &used, max, budget, ref, "clue", tbuf, snip, 46, 120);
                if (ar < 0) break;
                if (ar == 1) added++;
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 10) inquiry_sessions + inquiry_segments（询问转写摘要） */
    if (table_exists_locked("inquiry_sessions")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(title,''), COALESCE(status,''), COALESCE(started_at,''), COALESCE(ended_at,'') "
            "FROM inquiry_sessions WHERE case_id=? ORDER BY COALESCE(created_at,'') DESC, id LIMIT 5",
            -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 3) {
                const char* id = txt_col(st, 0);
                const char* title = txt_col(st, 1);
                const char* status = txt_col(st, 2);
                const char* started = txt_col(st, 3);
                const char* ended = txt_col(st, 4);
                char ref[192], snip[320], tbuf[120];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "session:%s", id);
                snip[0] = 0;
                if (status[0]) { sappend(snip, sizeof(snip), "状态 "); sappend_clip(snip, sizeof(snip), status, 20); sappend(snip, sizeof(snip), "；"); }
                if (started[0]) { sappend(snip, sizeof(snip), "开始 "); sappend_clip(snip, sizeof(snip), started, 28); sappend(snip, sizeof(snip), "；"); }
                if (ended[0]) { sappend(snip, sizeof(snip), "结束 "); sappend_clip(snip, sizeof(snip), ended, 28); }
                snprintf(tbuf, sizeof(tbuf), "%s", title[0] ? title : "询问会话");
                ar = cand_add(cands, &n, &used, max, budget, ref, "session", tbuf, snip, 48, 96);
                if (ar < 0) break;
                if (ar == 1) added++;
            }
            S.finalize(st);
            st = NULL;
        }
    }
    if (table_exists_locked("inquiry_segments")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(speaker,''), COALESCE(text,''), COALESCE(ts,'') FROM inquiry_segments "
            "WHERE case_id=? ORDER BY seq DESC, id DESC LIMIT 10", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 4) {
                const char* id = txt_col(st, 0);
                const char* speaker = txt_col(st, 1);
                const char* text = txt_col(st, 2);
                const char* ts = txt_col(st, 3);
                char ref[192], snip[360], tbuf[100];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "segment:%s", id);
                snip[0] = 0;
                if (text[0]) { sappend_clip(snip, sizeof(snip), text, 96); sappend(snip, sizeof(snip), "；"); }
                if (ts[0]) { sappend(snip, sizeof(snip), "时间 "); sappend_clip(snip, sizeof(snip), ts, 26); }
                snprintf(tbuf, sizeof(tbuf), "%s", speaker[0] ? speaker : "询问发言");
                ar = cand_add(cands, &n, &used, max, budget, ref, "segment", tbuf, snip, 40, 108);
                if (ar < 0) break;
                if (ar == 1) added++;
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 11) interrogation_qc_alerts（询问质检告警） */
    if (table_exists_locked("interrogation_qc_alerts")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(severity,''), COALESCE(title,''), COALESCE(detail,''), COALESCE(suggestion,''), "
            "COALESCE(status,'') FROM interrogation_qc_alerts WHERE case_id=? "
            "ORDER BY COALESCE(created_at,'') DESC, id LIMIT 5", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 2) {
                const char* id = txt_col(st, 0);
                const char* sev = txt_col(st, 1);
                const char* title = txt_col(st, 2);
                const char* detail = txt_col(st, 3);
                const char* sug = txt_col(st, 4);
                const char* status = txt_col(st, 5);
                char ref[192], snip[360], tbuf[120];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "qc:%s", id);
                snip[0] = 0;
                if (detail[0]) { sappend_clip(snip, sizeof(snip), detail, 76); sappend(snip, sizeof(snip), "；"); }
                if (sug[0]) { sappend(snip, sizeof(snip), "建议 "); sappend_clip(snip, sizeof(snip), sug, 48); sappend(snip, sizeof(snip), "；"); }
                if (sev[0]) { sappend(snip, sizeof(snip), "严重度 "); sappend_clip(snip, sizeof(snip), sev, 16); sappend(snip, sizeof(snip), "；"); }
                if (status[0]) { sappend(snip, sizeof(snip), "状态 "); sappend_clip(snip, sizeof(snip), status, 16); }
                snprintf(tbuf, sizeof(tbuf), "%s", title[0] ? title : "询问质检告警");
                ar = cand_add(cands, &n, &used, max, budget, ref, "qc", tbuf, snip, 46, 116);
                if (ar < 0) break;
                if (ar == 1) added++;
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 12) kg_conflicts（知识图谱事实冲突） */
    if (table_exists_locked("kg_conflicts")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(subject,''), COALESCE(predicate,''), COALESCE(old_object,''), "
            "COALESCE(new_object,''), COALESCE(status,'') FROM kg_conflicts WHERE case_id=? "
            "ORDER BY COALESCE(created_at,'') DESC, id LIMIT 5", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 2) {
                const char* id = txt_col(st, 0);
                const char* subject = txt_col(st, 1);
                const char* pred = txt_col(st, 2);
                const char* oldv = txt_col(st, 3);
                const char* newv = txt_col(st, 4);
                const char* status = txt_col(st, 5);
                char ref[192], snip[380], tbuf[140];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "kgconflict:%s", id);
                snip[0] = 0;
                if (oldv[0]) { sappend(snip, sizeof(snip), "旧值 "); sappend_clip(snip, sizeof(snip), oldv, 44); sappend(snip, sizeof(snip), "；"); }
                if (newv[0]) { sappend(snip, sizeof(snip), "新值 "); sappend_clip(snip, sizeof(snip), newv, 44); sappend(snip, sizeof(snip), "；"); }
                if (status[0]) { sappend(snip, sizeof(snip), "状态 "); sappend_clip(snip, sizeof(snip), status, 16); }
                snprintf(tbuf, sizeof(tbuf), "图谱冲突：%s%s%s", subject, (subject[0] && pred[0]) ? "/" : "", pred);
                ar = cand_add(cands, &n, &used, max, budget, ref, "kgconflict", tbuf, snip, 50, 116);
                if (ar < 0) break;
                if (ar == 1) added++;
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 13) case_persons + persons（仅姓名/性别/角色/标签，不读证件号） */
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
                char ref[192], snip[280], tbuf[110];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "person:%s", id);
                snip[0] = 0;
                if (role[0]) { sappend(snip, sizeof(snip), "角色 "); sappend_clip(snip, sizeof(snip), role, 24); sappend(snip, sizeof(snip), "；"); }
                if (gender[0]) { sappend(snip, sizeof(snip), "性别 "); sappend_clip(snip, sizeof(snip), gender, 12); sappend(snip, sizeof(snip), "；"); }
                if (tags[0]) { sappend(snip, sizeof(snip), "标签 "); sappend_clip(snip, sizeof(snip), tags, 44); }
                if (name[0] && role[0]) snprintf(tbuf, sizeof(tbuf), "%s（%s）", name, role);
                else if (name[0]) snprintf(tbuf, sizeof(tbuf), "%s", name);
                else if (role[0]) snprintf(tbuf, sizeof(tbuf), "%s", role);
                else snprintf(tbuf, sizeof(tbuf), "关联人员");
                ar = cand_add(cands, &n, &used, max, budget, ref, "person", tbuf, snip, 48, 80);
                if (ar < 0) break;
                if (ar == 1) added++;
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
            "COALESCE(value,'') FROM properties WHERE case_id=? ORDER BY rowid LIMIT 8", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 3) {
                const char* id = txt_col(st, 0);
                const char* code = txt_col(st, 1);
                const char* name = txt_col(st, 2);
                const char* category = txt_col(st, 3);
                const char* status = txt_col(st, 4);
                const char* value = txt_col(st, 5);
                char ref[192], snip[280], tbuf[140];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "property:%s", id);
                snip[0] = 0;
                if (category[0]) { sappend(snip, sizeof(snip), "类别 "); sappend_clip(snip, sizeof(snip), category, 20); sappend(snip, sizeof(snip), "；"); }
                if (status[0]) { sappend(snip, sizeof(snip), "状态 "); sappend_clip(snip, sizeof(snip), status, 20); sappend(snip, sizeof(snip), "；"); }
                if (value[0]) { sappend(snip, sizeof(snip), "价值 "); sappend_clip(snip, sizeof(snip), value, 24); }
                if (code[0] && name[0]) snprintf(tbuf, sizeof(tbuf), "%s · %s", code, name);
                else if (name[0]) snprintf(tbuf, sizeof(tbuf), "%s", name);
                else snprintf(tbuf, sizeof(tbuf), "涉案财物");
                ar = cand_add(cands, &n, &used, max, budget, ref, "property", tbuf, snip, 48, 80);
                if (ar < 0) break;
                if (ar == 1) added++;
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 15) scene_worlds（现场世界） */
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
                char ref[192], snip[280];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "world:%s", id);
                snip[0] = 0;
                if (source[0]) { sappend(snip, sizeof(snip), "来源 "); sappend_clip(snip, sizeof(snip), source, 36); sappend(snip, sizeof(snip), "；"); }
                if (updated[0]) { sappend(snip, sizeof(snip), "更新 "); sappend_clip(snip, sizeof(snip), updated, 28); }
                ar = cand_add(cands, &n, &used, max, budget, ref, "world", title[0] ? title : "现场世界", snip, 48, 80);
                if (ar < 0) break;
                if (ar == 1) added++;
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 16) case_memory（案件记忆） */
    if (table_exists_locked("case_memory")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(kind,''), COALESCE(title,''), COALESCE(content,'') FROM case_memory WHERE case_id=? "
            "ORDER BY COALESCE(updated_at, created_at, '') DESC, id LIMIT 10", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 4) {
                const char* id = txt_col(st, 0);
                const char* kind = txt_col(st, 1);
                const char* title = txt_col(st, 2);
                const char* content = txt_col(st, 3);
                char ref[192], snip[380], tbuf[120];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "memory:%s", id);
                snip[0] = 0;
                if (kind[0]) { sappend(snip, sizeof(snip), "["); sappend_clip(snip, sizeof(snip), kind, 20); sappend(snip, sizeof(snip), "] "); }
                if (content[0]) sappend_clip(snip, sizeof(snip), content, 88);
                if (title[0]) snprintf(tbuf, sizeof(tbuf), "%s", title);
                else if (kind[0]) snprintf(tbuf, sizeof(tbuf), "%s", kind);
                else snprintf(tbuf, sizeof(tbuf), "案件记忆");
                ar = cand_add(cands, &n, &used, max, budget, ref, "memory", tbuf, snip, 48, 116);
                if (ar < 0) break;
                if (ar == 1) added++;
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 17) review_corrections（审查问题/修正记录） */
    if (table_exists_locked("review_corrections")) {
        int added = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(before_score,-1), COALESCE(after_score,-1), COALESCE(findings_json,''), "
            "COALESCE(status,''), COALESCE(created_at,'') FROM review_corrections WHERE case_id=? "
            "ORDER BY COALESCE(created_at,'') DESC, id LIMIT 5", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 2) {
                const char* id = txt_col(st, 0);
                int bscore = (int)S.column_int(st, 1);
                int ascore = (int)S.column_int(st, 2);
                const char* findings = txt_col(st, 3);
                const char* status = txt_col(st, 4);
                const char* created = txt_col(st, 5);
                char ref[192], snip[400], tbuf[120], nb[96];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "review:%s", id);
                snip[0] = 0;
                if (bscore >= 0 || ascore >= 0) {
                    snprintf(nb, sizeof(nb), "评分 %d->%d；", bscore, ascore);
                    sappend(snip, sizeof(snip), nb);
                }
                if (findings[0]) { sappend(snip, sizeof(snip), "发现 "); sappend_clip(snip, sizeof(snip), findings, 88); sappend(snip, sizeof(snip), "；"); }
                if (status[0]) { sappend(snip, sizeof(snip), "状态 "); sappend_clip(snip, sizeof(snip), status, 16); sappend(snip, sizeof(snip), "；"); }
                if (created[0]) { sappend(snip, sizeof(snip), "时间 "); sappend_clip(snip, sizeof(snip), created, 28); }
                snprintf(tbuf, sizeof(tbuf), "审查修正记录");
                ar = cand_add(cands, &n, &used, max, budget, ref, "review", tbuf, snip, 48, 116);
                if (ar < 0) break;
                if (ar == 1) added++;
            }
            S.finalize(st);
            st = NULL;
        }
    }

    (void)sql;
    DbUnlock();
    return n;
}

/* ================= 提示词 ================= */
static const char* const SYS_P1 =
    "你是「犀照」审查预演/质证沙盘助手（三视角预演，仅作审查演练与办案辅助，须人工复核）。\n"
    "你会收到 focus（关注焦点，可空）和从真实案件数据库只读汇总的候选数据 candidates（每条含 ref_id、type、title、snippet）。\n"
    "请仅依据 candidates 中的真实数据，同时模拟三个视角：\n"
    "1) 检方 prosecutor：基于现有证据列举举证要点，并指出控方证据体系的薄弱点；\n"
    "2) 辩方 defense：对控方举证逐项质证，说明质证依据，并认可其中确实成立的事实（admissions）；\n"
    "3) 法官 judge：归纳争议焦点（issues）、只对证据登记状态/程序进展作事实性归纳（findings），并列出需补充查明或完善的事项（suggestions）。\n"
    "\n"
    "输出要求（必须严格遵守）：\n"
    "- 只输出一个严格 JSON 对象，紧凑单行，不要 Markdown 代码块，不要任何分析/思考/英文解释，必须直接以 { 开头；总输出控制在 7000 字符以内。\n"
    "- schema：{\"prosecutor\":{\"arguments\":[{\"point\":\"举证要点\",\"refs\":[\"候选ref_id\"],\"strength\":\"strong|medium|weak\"}],\"weak_points\":[\"控方薄弱点\"]},"
    "\"defense\":{\"challenges\":[{\"point\":\"质证意见\",\"refs\":[\"候选ref_id\"],\"basis\":\"质证依据（合法性/真实性/关联性/程序等）\",\"strength\":\"strong|medium|weak\"}],\"admissions\":[\"辩方认可的事实\"]},"
    "\"judge\":{\"issues\":[\"争议焦点\"],\"findings\":[{\"text\":\"事实/程序状态归纳\",\"refs\":[\"候选ref_id\"]}],\"suggestions\":[\"需补充查明或完善事项\"]}}\n"
    "- 数量上限：arguments<=5、weak_points<=5、challenges<=5、admissions<=5、issues<=5、findings<=5、suggestions<=5；每条文字简洁（50字内）。\n"
    "- refs 只能逐字复制 candidates 中出现的 ref_id，严禁编造或改写 ref_id；没有依据时 refs 留空数组。\n"
    "\n"
    "护栏（违反即无效）：\n"
    "- 不得给出定罪、量刑、有罪/无罪、罪名认定、刑罚建议等任何结论；本预演仅用于发现证据薄弱点与补强方向。\n"
    "- 不得输出 verdict、sentence、guilt、conviction、量刑、定罪等结论字段。\n"
    "- 不得编造证据、日期、案号、法条或候选数据中不存在的事实；无依据处写“待核实”。\n"
    "- 若候选数据少，就如实指出证据不足/待核实，不要补全猜测。\n"
    "- 除 ref_id 与 JSON 字段名外全部用中文。\n";

static const char* const SYS_P1_COMPACT =
    "你是「犀照」审查预演/质证沙盘助手（三视角预演，紧凑重试，办案辅助，须人工复核）。输入：focus、candidates(ref_id/type/title/snippet)。\n"
    "只输出一个严格 JSON 对象，紧凑单行，不要代码块，直接以 { 开头，总长<=3500字符：\n"
    "{\"prosecutor\":{\"arguments\":[{\"point\":\"举证要点\",\"refs\":[\"ref_id\"],\"strength\":\"strong|medium|weak\"}],\"weak_points\":[\"薄弱点\"]},"
    "\"defense\":{\"challenges\":[{\"point\":\"质证意见\",\"refs\":[\"ref_id\"],\"basis\":\"依据\",\"strength\":\"strong|medium|weak\"}],\"admissions\":[\"认可事实\"]},"
    "\"judge\":{\"issues\":[\"争议焦点\"],\"findings\":[{\"text\":\"归纳\",\"refs\":[\"ref_id\"]}],\"suggestions\":[\"补查事项\"]}}\n"
    "每类<=3条、每条30字内；refs 必须逐字来自 candidates，无依据留空数组；只依据 candidates，无依据写“待核实”；"
    "不得给出定罪量刑结论，不得输出 verdict/sentence/guilt 字段；除 ref_id/字段名外用中文。\n";

static const char* const SYS_P2 =
    "你是「犀照」审查预演/质证沙盘助手（薄弱点与补强层，仅作审查演练与办案辅助，须人工复核）。\n"
    "你会收到 focus（可空）、真实候选数据 candidates（ref_id/type/title/snippet）以及第一阶段三视角预演结果 phase1（JSON）。\n"
    "请汇总前序预演，找出本案证据与程序上的薄弱点，并给出可操作的补强建议。\n"
    "\n"
    "输出要求（必须严格遵守）：\n"
    "- 只输出一个严格 JSON 对象，紧凑单行，不要 Markdown 代码块，不要任何分析/思考/英文解释，必须直接以 { 开头；总输出控制在 3000 字符以内。\n"
    "- schema：{\"weaknesses\":[{\"issue\":\"证据/程序薄弱点\",\"why_weak\":\"为何薄弱\",\"how_to_strengthen\":\"补强建议\",\"priority\":\"high|medium|low\",\"refs\":[\"候选ref_id\"]}],\"summary\":\"总结（仅审查预演，不构成结论）\"}\n"
    "- weaknesses 最多 6 条；issue 40字内、why_weak 60字内、how_to_strengthen 60字内；summary 100字内。\n"
    "- refs 只能逐字复制 candidates 中出现的 ref_id，严禁编造或改写；没有依据时 refs 留空数组。\n"
    "\n"
    "护栏（违反即无效）：\n"
    "- 不得给出定罪、量刑、有罪/无罪、罪名认定、刑罚建议等任何结论；summary 必须明确为审查预演层面的总结。\n"
    "- 不得输出 verdict、sentence、guilt、conviction、量刑、定罪等结论字段。\n"
    "- 不得编造候选数据中不存在的事实；无法判断处写“待核实”。\n"
    "- 除 ref_id 与 JSON 字段名外全部用中文。\n";

static const char* const SYS_P2_COMPACT =
    "你是「犀照」审查预演/质证沙盘助手（薄弱点与补强层，紧凑重试，办案辅助，须人工复核）。输入：focus、candidates、phase1。\n"
    "只输出一个严格 JSON 对象，紧凑单行，不要代码块，直接以 { 开头，总长<=2500字符：\n"
    "{\"weaknesses\":[{\"issue\":\"薄弱点\",\"why_weak\":\"原因\",\"how_to_strengthen\":\"补强建议\",\"priority\":\"high|medium|low\",\"refs\":[\"ref_id\"]}],\"summary\":\"预演总结\"}\n"
    "weaknesses<=3、每条30字内、summary 50字内；refs 必须逐字来自 candidates，无依据留空数组；"
    "不得给出定罪量刑结论，不得输出 verdict/sentence/guilt 字段；除 ref_id/字段名外用中文。\n";

static char* build_p1_user(const char* focus, const MtCand* cands, int cand_n, int compact) {
    cJSON* u = cJSON_CreateObject();
    cJSON* arr;
    char* s;
    int i, lim;
    if (!u) return NULL;
    lim = compact ? 48 : cand_n;
    cJSON_AddStringToObject(u, "focus", (focus && focus[0]) ? focus : "");
    arr = cJSON_CreateArray();
    if (arr) {
        for (i = 0; i < cand_n && i < lim; i++) {
            cJSON* o = cJSON_CreateObject();
            char tbuf[200], sbuf[320];
            if (!o) continue;
            clip_utf8(tbuf, sizeof(tbuf), cands[i].title, compact ? 50 : 160);
            clip_utf8(sbuf, sizeof(sbuf), cands[i].snippet, compact ? 70 : 280);
            cJSON_AddStringToObject(o, "ref_id", cands[i].ref_id);
            cJSON_AddStringToObject(o, "type", cands[i].type);
            cJSON_AddStringToObject(o, "title", compact ? tbuf : cands[i].title);
            cJSON_AddStringToObject(o, "snippet", compact ? sbuf : cands[i].snippet);
            cJSON_AddItemToArray(arr, o);
        }
        cJSON_AddItemToObject(u, "candidates", arr);
    }
    s = cJSON_PrintUnformatted(u);
    cJSON_Delete(u);
    return s;
}

/* 构建阶段1的精简副本用于阶段2提示（compact=1 时进一步压缩） */
static cJSON* p1_for_prompt(cJSON* p, cJSON* d, cJSON* j, int compact) {
    cJSON* root = cJSON_CreateObject();
    cJSON* po = cJSON_CreateObject();
    cJSON* dobj = cJSON_CreateObject();
    cJSON* jo = cJSON_CreateObject();
    char buf[480];
    int i, k, cnt;
    int max_items = compact ? 3 : 6;
    int text_cap = compact ? 70 : 130;
    int ref_cap = compact ? 3 : 4;
    if (!root || !po || !dobj || !jo) {
        if (root) cJSON_Delete(root);
        if (po) cJSON_Delete(po);
        if (dobj) cJSON_Delete(dobj);
        if (jo) cJSON_Delete(jo);
        return NULL;
    }
#define P1_COPY_REFS(dstobj, srcitem) \
    do { \
        cJSON* ra = cJSON_CreateArray(); \
        cJSON* jr = obj_get((srcitem), "refs"); \
        int rc = jarr_size(jr); \
        for (k = 0; k < rc && k < ref_cap; k++) { \
            cJSON* rv = cJSON_GetArrayItem(jr, k); \
            if (rv && cJSON_IsString(rv) && rv->valuestring) { \
                cJSON* cs = cJSON_CreateString(rv->valuestring); \
                if (cs) cJSON_AddItemToArray(ra, cs); \
            } \
        } \
        if (ra) cJSON_AddItemToObject((dstobj), "refs", ra); \
    } while (0)

    /* prosecutor.arguments */
    {
        cJSON* arr = cJSON_CreateArray();
        cJSON* src = obj_get(p, "arguments");
        cnt = jarr_size(src);
        for (i = 0; i < cnt && i < max_items; i++) {
            cJSON* it = cJSON_GetArrayItem(src, i);
            cJSON* o;
            if (!it) continue;
            o = cJSON_CreateObject();
            if (!o) continue;
            clip_utf8(buf, sizeof(buf), jstr(it, "point"), (size_t)text_cap);
            cJSON_AddStringToObject(o, "point", buf);
            cJSON_AddStringToObject(o, "strength", jstr(it, "strength"));
            P1_COPY_REFS(o, it);
            cJSON_AddItemToArray(arr, o);
        }
        cJSON_AddItemToObject(po, "arguments", arr);
    }
    {
        cJSON* arr = cJSON_CreateArray();
        cJSON* src = obj_get(p, "weak_points");
        cnt = jarr_size(src);
        for (i = 0; i < cnt && i < max_items; i++) {
            cJSON* it = cJSON_GetArrayItem(src, i);
            cJSON* cs;
            if (!it || !cJSON_IsString(it) || !it->valuestring) continue;
            clip_utf8(buf, sizeof(buf), it->valuestring, (size_t)text_cap);
            cs = cJSON_CreateString(buf);
            if (cs) cJSON_AddItemToArray(arr, cs);
        }
        cJSON_AddItemToObject(po, "weak_points", arr);
    }
    /* defense.challenges / admissions */
    {
        cJSON* arr = cJSON_CreateArray();
        cJSON* src = obj_get(d, "challenges");
        cnt = jarr_size(src);
        for (i = 0; i < cnt && i < max_items; i++) {
            cJSON* it = cJSON_GetArrayItem(src, i);
            cJSON* o;
            if (!it) continue;
            o = cJSON_CreateObject();
            if (!o) continue;
            clip_utf8(buf, sizeof(buf), jstr(it, "point"), (size_t)text_cap);
            cJSON_AddStringToObject(o, "point", buf);
            clip_utf8(buf, sizeof(buf), jstr(it, "basis"), (size_t)text_cap);
            cJSON_AddStringToObject(o, "basis", buf);
            cJSON_AddStringToObject(o, "strength", jstr(it, "strength"));
            P1_COPY_REFS(o, it);
            cJSON_AddItemToArray(arr, o);
        }
        cJSON_AddItemToObject(dobj, "challenges", arr);
    }
    {
        cJSON* arr = cJSON_CreateArray();
        cJSON* src = obj_get(d, "admissions");
        cnt = jarr_size(src);
        for (i = 0; i < cnt && i < max_items; i++) {
            cJSON* it = cJSON_GetArrayItem(src, i);
            cJSON* cs;
            if (!it || !cJSON_IsString(it) || !it->valuestring) continue;
            clip_utf8(buf, sizeof(buf), it->valuestring, (size_t)text_cap);
            cs = cJSON_CreateString(buf);
            if (cs) cJSON_AddItemToArray(arr, cs);
        }
        cJSON_AddItemToObject(dobj, "admissions", arr);
    }
    /* judge.issues / findings / suggestions */
    {
        cJSON* arr = cJSON_CreateArray();
        cJSON* src = obj_get(j, "issues");
        cnt = jarr_size(src);
        for (i = 0; i < cnt && i < max_items; i++) {
            cJSON* it = cJSON_GetArrayItem(src, i);
            cJSON* cs;
            if (!it || !cJSON_IsString(it) || !it->valuestring) continue;
            clip_utf8(buf, sizeof(buf), it->valuestring, (size_t)text_cap);
            cs = cJSON_CreateString(buf);
            if (cs) cJSON_AddItemToArray(arr, cs);
        }
        cJSON_AddItemToObject(jo, "issues", arr);
    }
    {
        cJSON* arr = cJSON_CreateArray();
        cJSON* src = obj_get(j, "findings");
        cnt = jarr_size(src);
        for (i = 0; i < cnt && i < max_items; i++) {
            cJSON* it = cJSON_GetArrayItem(src, i);
            cJSON* o;
            if (!it) continue;
            o = cJSON_CreateObject();
            if (!o) continue;
            clip_utf8(buf, sizeof(buf), jstr(it, "text"), (size_t)text_cap);
            cJSON_AddStringToObject(o, "text", buf);
            P1_COPY_REFS(o, it);
            cJSON_AddItemToArray(arr, o);
        }
        cJSON_AddItemToObject(jo, "findings", arr);
    }
    {
        cJSON* arr = cJSON_CreateArray();
        cJSON* src = obj_get(j, "suggestions");
        cnt = jarr_size(src);
        for (i = 0; i < cnt && i < max_items; i++) {
            cJSON* it = cJSON_GetArrayItem(src, i);
            cJSON* cs;
            if (!it || !cJSON_IsString(it) || !it->valuestring) continue;
            clip_utf8(buf, sizeof(buf), it->valuestring, (size_t)text_cap);
            cs = cJSON_CreateString(buf);
            if (cs) cJSON_AddItemToArray(arr, cs);
        }
        cJSON_AddItemToObject(jo, "suggestions", arr);
    }
#undef P1_COPY_REFS
    cJSON_AddItemToObject(root, "prosecutor", po);
    cJSON_AddItemToObject(root, "defense", dobj);
    cJSON_AddItemToObject(root, "judge", jo);
    return root;
}

static char* build_p2_user(const char* focus, cJSON* p, cJSON* d, cJSON* j,
                           const MtCand* cands, int cand_n, int compact) {
    cJSON* u = cJSON_CreateObject();
    cJSON* arr;
    cJSON* ph;
    char* s;
    int i, lim;
    if (!u) return NULL;
    lim = compact ? 40 : cand_n;
    cJSON_AddStringToObject(u, "focus", (focus && focus[0]) ? focus : "");
    ph = p1_for_prompt(p, d, j, compact);
    if (ph) cJSON_AddItemToObject(u, "phase1", ph);
    arr = cJSON_CreateArray();
    if (arr) {
        for (i = 0; i < cand_n && i < lim; i++) {
            cJSON* o = cJSON_CreateObject();
            char tbuf[200], sbuf[320];
            if (!o) continue;
            clip_utf8(tbuf, sizeof(tbuf), cands[i].title, compact ? 45 : 160);
            clip_utf8(sbuf, sizeof(sbuf), cands[i].snippet, compact ? 60 : 280);
            cJSON_AddStringToObject(o, "ref_id", cands[i].ref_id);
            cJSON_AddStringToObject(o, "type", cands[i].type);
            cJSON_AddStringToObject(o, "title", compact ? tbuf : cands[i].title);
            cJSON_AddStringToObject(o, "snippet", compact ? sbuf : cands[i].snippet);
            cJSON_AddItemToArray(arr, o);
        }
        cJSON_AddItemToObject(u, "candidates", arr);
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

/* ================= 反幻觉规范化 ================= */
static int find_cand(const MtCand* cands, int n, const char* ref) {
    int i;
    if (!ref || !ref[0]) return -1;
    for (i = 0; i < n; i++) {
        if (strcmp(cands[i].ref_id, ref) == 0) return i;
    }
    return -1;
}

static void cite_note(int idx, const MtCand* cands, int n, MtCites* cs) {
    (void)cands;
    if (!cs || idx < 0 || idx >= n || idx >= MT_MAX_CAND) return;
    if (cs->used[idx]) return;
    cs->used[idx] = 1;
    if (cs->n < MT_MAX_CAND) cs->order[cs->n++] = idx;
}

/* 过滤 refs：只保留候选池逐字命中的 ref_id，去重，最多 max_refs；写入 dst */
static int norm_refs(cJSON* jrefs, const MtCand* cands, int n, cJSON* dst, int max_refs, MtCites* cs) {
    int rc, k, added = 0;
    int idxs[MT_MAX_REFS_PER_ITEM];
    if (!dst || !cJSON_IsArray(jrefs)) return 0;
    rc = cJSON_GetArraySize(jrefs);
    for (k = 0; k < rc && added < max_refs; k++) {
        cJSON* r = cJSON_GetArrayItem(jrefs, k);
        const char* rs = NULL;
        char rbuf[160];
        int idx, d, dup = 0;
        if (cJSON_IsString(r) && r->valuestring) rs = r->valuestring;
        else if (cJSON_IsObject(r)) {
            rs = jstr(r, "ref_id");
            if (!rs[0]) rs = jstr(r, "id");
            if (!rs[0]) rs = jstr(r, "ref");
        }
        if (!rs || !rs[0]) continue;
        if (!trim_copy(rbuf, sizeof(rbuf), rs, 140)) continue;
        idx = find_cand(cands, n, rbuf);
        if (idx < 0) continue; /* 编造/改写 ref_id：剔除 */
        for (d = 0; d < added; d++) { if (idxs[d] == idx) { dup = 1; break; } }
        if (dup) continue;
        {
            cJSON* s = cJSON_CreateString(cands[idx].ref_id);
            if (s) {
                cJSON_AddItemToArray(dst, s);
                idxs[added] = idx;
                added++;
                cite_note(idx, cands, n, cs);
            }
        }
    }
    return added;
}

/* 字符串数组规范化：项可为 string 或 {text|content} */
static int norm_str_array(cJSON* jarr, cJSON* dst, int max_items, int text_cap) {
    int cnt, i, added = 0;
    if (!dst || !cJSON_IsArray(jarr)) return 0;
    cnt = cJSON_GetArraySize(jarr);
    for (i = 0; i < cnt && added < max_items; i++) {
        cJSON* it = cJSON_GetArrayItem(jarr, i);
        const char* raw = NULL;
        char text[640];
        cJSON* s;
        if (cJSON_IsString(it) && it->valuestring) raw = it->valuestring;
        else if (cJSON_IsObject(it)) {
            raw = jstr(it, "text");
            if (!raw[0]) raw = jstr(it, "content");
        }
        if (!raw || !raw[0]) continue;
        if (!trim_copy(text, sizeof(text), raw, (size_t)text_cap)) continue;
        s = cJSON_CreateString(text);
        if (s) { cJSON_AddItemToArray(dst, s); added++; }
    }
    return added;
}

static const char* norm_strength(const char* raw) {
    char low[64];
    size_t i;
    if (!raw || !raw[0]) return "weak";
    for (i = 0; i < sizeof(low) - 1 && raw[i]; i++) low[i] = (char)tolower((unsigned char)raw[i]);
    low[i] = '\0';
    if (strstr(low, "strong") || strstr(raw, "强")) return "strong";
    if (strstr(low, "weak") || strstr(raw, "弱")) return "weak";
    if (strstr(low, "medium") || strstr(low, "mid") || strstr(raw, "中")) return "medium";
    return "weak";
}

static const char* norm_priority(const char* raw) {
    char low[64];
    size_t i;
    if (!raw || !raw[0]) return "medium";
    for (i = 0; i < sizeof(low) - 1 && raw[i]; i++) low[i] = (char)tolower((unsigned char)raw[i]);
    low[i] = '\0';
    if (strstr(low, "high") || strstr(low, "urgent") || strstr(raw, "高")) return "high";
    if (strstr(low, "low") || strstr(raw, "低")) return "low";
    if (strstr(low, "medium") || strstr(low, "mid") || strstr(raw, "中")) return "medium";
    return "medium";
}

/* 规范化 prosecutor.arguments（白名单字段：point/refs/strength；其他字段如 verdict 一律忽略） */
static void norm_args(cJSON* jarr, const MtCand* cands, int n, cJSON* dst, int max_items, MtCites* cs) {
    int cnt = jarr_size(jarr), i, added = 0;
    for (i = 0; i < cnt && added < max_items; i++) {
        cJSON* it = cJSON_GetArrayItem(jarr, i);
        const char* raw = NULL;
        char text[420];
        const char* strength = "weak";
        cJSON* jrefs = NULL;
        cJSON* o;
        cJSON* ra;
        if (cJSON_IsObject(it)) {
            raw = jstr(it, "point");
            if (!raw[0]) raw = jstr(it, "text");
            if (!raw[0]) raw = jstr(it, "content");
            if (!raw[0]) raw = jstr(it, "argument");
            strength = norm_strength(jstr(it, "strength"));
            jrefs = obj_get(it, "refs");
            if (!jrefs) jrefs = obj_get(it, "ref_ids");
        } else if (cJSON_IsString(it) && it->valuestring) {
            raw = it->valuestring;
        }
        if (!raw || !raw[0]) continue;
        if (!trim_copy(text, sizeof(text), raw, 300)) continue;
        o = cJSON_CreateObject();
        if (!o) continue;
        cJSON_AddStringToObject(o, "point", text);
        ra = cJSON_CreateArray();
        if (ra) {
            norm_refs(jrefs, cands, n, ra, MT_MAX_REFS_PER_ITEM, cs);
            cJSON_AddItemToObject(o, "refs", ra);
        } else {
            cJSON_AddItemToObject(o, "refs", cJSON_CreateArray());
        }
        cJSON_AddStringToObject(o, "strength", strength);
        cJSON_AddItemToArray(dst, o);
        added++;
    }
}

/* 规范化 defense.challenges（point/refs/basis/strength） */
static void norm_challenges(cJSON* jarr, const MtCand* cands, int n, cJSON* dst, int max_items, MtCites* cs) {
    int cnt = jarr_size(jarr), i, added = 0;
    for (i = 0; i < cnt && added < max_items; i++) {
        cJSON* it = cJSON_GetArrayItem(jarr, i);
        const char* raw = NULL;
        char text[420], basis[300];
        const char* strength = "weak";
        cJSON* jrefs = NULL;
        cJSON* o;
        cJSON* ra;
        if (cJSON_IsObject(it)) {
            raw = jstr(it, "point");
            if (!raw[0]) raw = jstr(it, "text");
            if (!raw[0]) raw = jstr(it, "challenge");
            if (!raw[0]) raw = jstr(it, "content");
            strength = norm_strength(jstr(it, "strength"));
            jrefs = obj_get(it, "refs");
            if (!jrefs) jrefs = obj_get(it, "ref_ids");
            basis[0] = '\0';
            if (!trim_copy(basis, sizeof(basis), jstr(it, "basis"), 240)) {
                if (!trim_copy(basis, sizeof(basis), jstr(it, "reason"), 240)) basis[0] = '\0';
            }
        } else if (cJSON_IsString(it) && it->valuestring) {
            raw = it->valuestring;
            basis[0] = '\0';
        } else {
            basis[0] = '\0';
        }
        if (!raw || !raw[0]) continue;
        if (!trim_copy(text, sizeof(text), raw, 300)) continue;
        o = cJSON_CreateObject();
        if (!o) continue;
        cJSON_AddStringToObject(o, "point", text);
        ra = cJSON_CreateArray();
        if (ra) {
            norm_refs(jrefs, cands, n, ra, MT_MAX_REFS_PER_ITEM, cs);
            cJSON_AddItemToObject(o, "refs", ra);
        } else {
            cJSON_AddItemToObject(o, "refs", cJSON_CreateArray());
        }
        cJSON_AddStringToObject(o, "basis", basis);
        cJSON_AddStringToObject(o, "strength", strength);
        cJSON_AddItemToArray(dst, o);
        added++;
    }
}

/* 规范化 judge.findings（text/refs） */
static void norm_findings(cJSON* jarr, const MtCand* cands, int n, cJSON* dst, int max_items, MtCites* cs) {
    int cnt = jarr_size(jarr), i, added = 0;
    for (i = 0; i < cnt && added < max_items; i++) {
        cJSON* it = cJSON_GetArrayItem(jarr, i);
        const char* raw = NULL;
        char text[420];
        cJSON* jrefs = NULL;
        cJSON* o;
        cJSON* ra;
        if (cJSON_IsObject(it)) {
            raw = jstr(it, "text");
            if (!raw[0]) raw = jstr(it, "finding");
            if (!raw[0]) raw = jstr(it, "content");
            if (!raw[0]) raw = jstr(it, "point");
            jrefs = obj_get(it, "refs");
            if (!jrefs) jrefs = obj_get(it, "ref_ids");
        } else if (cJSON_IsString(it) && it->valuestring) {
            raw = it->valuestring;
        }
        if (!raw || !raw[0]) continue;
        if (!trim_copy(text, sizeof(text), raw, 300)) continue;
        o = cJSON_CreateObject();
        if (!o) continue;
        cJSON_AddStringToObject(o, "text", text);
        ra = cJSON_CreateArray();
        if (ra) {
            norm_refs(jrefs, cands, n, ra, MT_MAX_REFS_PER_ITEM, cs);
            cJSON_AddItemToObject(o, "refs", ra);
        } else {
            cJSON_AddItemToObject(o, "refs", cJSON_CreateArray());
        }
        cJSON_AddItemToArray(dst, o);
        added++;
    }
}

/* 规范化 weaknesses（issue/why_weak/how_to_strengthen/priority/refs） */
static int norm_weaknesses(cJSON* jarr, const MtCand* cands, int n, cJSON* dst, int max_items, MtCites* cs) {
    int cnt = jarr_size(jarr), i, added = 0;
    for (i = 0; i < cnt && added < max_items; i++) {
        cJSON* it = cJSON_GetArrayItem(jarr, i);
        const char* raw = NULL;
        char issue[300], why[420], how[420];
        const char* prio = "medium";
        cJSON* jrefs = NULL;
        cJSON* o;
        cJSON* ra;
        if (!it || !cJSON_IsObject(it)) continue;
        raw = jstr(it, "issue");
        if (!raw[0]) raw = jstr(it, "weak_point");
        if (!raw[0]) raw = jstr(it, "title");
        if (!raw[0]) raw = jstr(it, "point");
        if (!raw || !raw[0]) continue;
        if (!trim_copy(issue, sizeof(issue), raw, 200)) continue;
        why[0] = '\0';
        if (!trim_copy(why, sizeof(why), jstr(it, "why_weak"), 300)) {
            if (!trim_copy(why, sizeof(why), jstr(it, "why"), 300)) {
                if (!trim_copy(why, sizeof(why), jstr(it, "reason"), 300)) why[0] = '\0';
            }
        }
        how[0] = '\0';
        if (!trim_copy(how, sizeof(how), jstr(it, "how_to_strengthen"), 300)) {
            if (!trim_copy(how, sizeof(how), jstr(it, "how"), 300)) {
                if (!trim_copy(how, sizeof(how), jstr(it, "suggestion"), 300)) {
                    if (!trim_copy(how, sizeof(how), jstr(it, "strengthen"), 300)) how[0] = '\0';
                }
            }
        }
        prio = norm_priority(jstr(it, "priority"));
        jrefs = obj_get(it, "refs");
        if (!jrefs) jrefs = obj_get(it, "ref_ids");
        o = cJSON_CreateObject();
        if (!o) continue;
        cJSON_AddStringToObject(o, "issue", issue);
        cJSON_AddStringToObject(o, "why_weak", why);
        cJSON_AddStringToObject(o, "how_to_strengthen", how);
        cJSON_AddStringToObject(o, "priority", prio);
        ra = cJSON_CreateArray();
        if (ra) {
            norm_refs(jrefs, cands, n, ra, MT_MAX_REFS_PER_ITEM, cs);
            cJSON_AddItemToObject(o, "refs", ra);
        } else {
            cJSON_AddItemToObject(o, "refs", cJSON_CreateArray());
        }
        cJSON_AddItemToArray(dst, o);
        added++;
    }
    return added;
}

/* ================= 阶段1/阶段2 规范化构建 ================= */
/* 返回有效内容条数（0 表示不可用）；成功时 *out_p/*out_d/*out_j 为新建对象 */
static int build_p1(cJSON* model, const MtCand* cands, int n, MtCites* cs,
                    cJSON** out_p, cJSON** out_d, cJSON** out_j) {
    cJSON* jp = obj_get(model, "prosecutor");
    cJSON* jd = obj_get(model, "defense");
    cJSON* jj = obj_get(model, "judge");
    cJSON* p = NULL, *d = NULL, *j = NULL;
    cJSON* arr;
    cJSON* sub;
    int total = 0;
    if (!jp) jp = obj_get(model, "prosecution");
    if (!jp) jp = obj_get(model, "控方");
    if (!jd) jd = obj_get(model, "defence");
    if (!jd) jd = obj_get(model, "辩方");
    if (!jj) jj = obj_get(model, "法官");
    if (out_p) *out_p = NULL;
    if (out_d) *out_d = NULL;
    if (out_j) *out_j = NULL;

    p = cJSON_CreateObject();
    d = cJSON_CreateObject();
    j = cJSON_CreateObject();
    if (!p || !d || !j) goto fail;

    /* prosecutor */
    arr = cJSON_CreateArray();
    if (!arr) goto fail;
    sub = obj_get(jp, "arguments");
    if (!sub) sub = obj_get(jp, "points");
    if (!sub) sub = obj_get(jp, "claims");
    norm_args(sub, cands, n, arr, MT_MAX_ARGS, cs);
    total += jarr_size(arr);
    cJSON_AddItemToObject(p, "arguments", arr);
    arr = cJSON_CreateArray();
    if (!arr) goto fail;
    sub = obj_get(jp, "weak_points");
    if (!sub) sub = obj_get(jp, "weaknesses");
    if (!sub) sub = obj_get(jp, "risks");
    total += norm_str_array(sub, arr, MT_MAX_WEAKPOINTS, 240);
    cJSON_AddItemToObject(p, "weak_points", arr);

    /* defense */
    arr = cJSON_CreateArray();
    if (!arr) goto fail;
    sub = obj_get(jd, "challenges");
    if (!sub) sub = obj_get(jd, "challenge");
    if (!sub) sub = obj_get(jd, "points");
    norm_challenges(sub, cands, n, arr, MT_MAX_CHALLENGES, cs);
    total += jarr_size(arr);
    cJSON_AddItemToObject(d, "challenges", arr);
    arr = cJSON_CreateArray();
    if (!arr) goto fail;
    sub = obj_get(jd, "admissions");
    if (!sub) sub = obj_get(jd, "admitted");
    total += norm_str_array(sub, arr, MT_MAX_ADMISSIONS, 240);
    cJSON_AddItemToObject(d, "admissions", arr);

    /* judge */
    arr = cJSON_CreateArray();
    if (!arr) goto fail;
    sub = obj_get(jj, "issues");
    if (!sub) sub = obj_get(jj, "disputes");
    total += norm_str_array(sub, arr, MT_MAX_ISSUES, 240);
    cJSON_AddItemToObject(j, "issues", arr);
    arr = cJSON_CreateArray();
    if (!arr) goto fail;
    sub = obj_get(jj, "findings");
    norm_findings(sub, cands, n, arr, MT_MAX_FINDINGS, cs);
    total += jarr_size(arr);
    cJSON_AddItemToObject(j, "findings", arr);
    arr = cJSON_CreateArray();
    if (!arr) goto fail;
    sub = obj_get(jj, "suggestions");
    if (!sub) sub = obj_get(jj, "next_steps");
    total += norm_str_array(sub, arr, MT_MAX_SUGGESTIONS, 240);
    cJSON_AddItemToObject(j, "suggestions", arr);

    if (total <= 0) goto fail;
    if (out_p) *out_p = p;
    if (out_d) *out_d = d;
    if (out_j) *out_j = j;
    return total;

fail:
    if (p) cJSON_Delete(p);
    if (d) cJSON_Delete(d);
    if (j) cJSON_Delete(j);
    return 0;
}

/* 阶段2规范化：输出 weaknesses(新建数组，可传 NULL 只探测) + summary；返回有效内容条数 */
static int build_p2(cJSON* model, const MtCand* cands, int n, MtCites* cs,
                    cJSON** out_weak, char* summary, int summary_cap) {
    cJSON* jw = obj_get(model, "weaknesses");
    cJSON* arr = NULL;
    int total = 0;
    if (out_weak) *out_weak = NULL;
    if (summary && summary_cap > 0) summary[0] = '\0';
    if (!jw) jw = obj_get(model, "weak_points");
    if (!jw) jw = obj_get(model, "issues");
    arr = cJSON_CreateArray();
    if (!arr) return 0;
    total += norm_weaknesses(jw, cands, n, arr, MT_MAX_WEAKNESSES, cs);
    if (summary && summary_cap > 0) {
        if (trim_copy(summary, (size_t)summary_cap, jstr(model, "summary"), 560)) total++;
    }
    if (total <= 0) {
        cJSON_Delete(arr);
        return 0;
    }
    if (out_weak) *out_weak = arr;
    else cJSON_Delete(arr);
    return total;
}

/* ================= 两阶段大模型调用 ================= */
/* 阶段1：返回 1 成功 / -1 LLM_UNAVAILABLE / -2 LLM_ERROR / -3 LLM_INVALID_JSON */
static int run_p1_layer(const char* case_id, const char* focus,
                        const MtCand* cands, int cand_n, int max_tokens_opt,
                        cJSON** out_p, cJSON** out_d, cJSON** out_j,
                        MtCites* cs, char* merr, int merr_cap) {
    char* model_out = NULL;
    char bad_snip[240];
    int tier, ret = -3;
    bad_snip[0] = '\0';
    if (merr && merr_cap > 0) merr[0] = '\0';
    model_out = (char*)malloc(MT_MODEL_OUT_CAP);
    if (!model_out) {
        set_err(merr, merr_cap, "内存不足");
        return -2;
    }
    for (tier = 0; tier < 2; tier++) {
        char* user = build_p1_user(focus, cands, cand_n, tier);
        int max_tok = (tier == 0) ? (max_tokens_opt > 0 ? max_tokens_opt : MT_DEFAULT_MAX_TOKENS) : 8192;
        char lerr[512];
        int rc;
        if (!user) { set_err(merr, merr_cap, "构造大模型请求失败（内存不足）"); free(model_out); return -2; }
        model_out[0] = '\0';
        lerr[0] = '\0';
        rc = AiJsonSimpleRoleMax("chat", case_id, tier ? SYS_P1_COMPACT : SYS_P1, user,
                                 max_tok, model_out, MT_MODEL_OUT_CAP, lerr, (int)sizeof(lerr));
        free(user);
        if (!rc) {
            if (!AiHasDeepSeek() || strstr(lerr, "未配置")) {
                set_err(merr, merr_cap, lerr[0] ? lerr : "未配置 DeepSeek API Key");
                free(model_out);
                return -1;
            }
            set_err(merr, merr_cap, lerr[0] ? lerr : "未知错误");
            free(model_out);
            return -2;
        }
        {
            char* cleaned = strip_code_fence(model_out);
            cJSON* parsed = NULL;
            if (cleaned[0]) parsed = parse_model_json(cleaned);
            if (parsed) {
                MtCites trial = *cs;
                cJSON* p = NULL, *d = NULL, *j = NULL;
                int total = build_p1(parsed, cands, cand_n, &trial, &p, &d, &j);
                cJSON_Delete(parsed);
                if (total > 0 && p && d && j) {
                    *cs = trial;
                    *out_p = p;
                    *out_d = d;
                    *out_j = j;
                    free(model_out);
                    return 1;
                }
                if (p) cJSON_Delete(p);
                if (d) cJSON_Delete(d);
                if (j) cJSON_Delete(j);
            }
            clip_utf8(bad_snip, sizeof(bad_snip), cleaned[0] ? cleaned : "（空）", 180);
        }
    }
    if (merr && merr_cap > 0)
        snprintf(merr, (size_t)merr_cap,
                 "大模型返回内容不是有效三视角预演 JSON 对象（可能被截断或格式不符，已用压缩提示重试）；返回摘要：%s",
                 bad_snip[0] ? bad_snip : "（空）");
    free(model_out);
    return ret;
}

/* 阶段2：返回 1 成功 / 0 失败（原因写入 ai_err）；成功时输出新建 weaknesses 数组与 summary */
static int run_p2_layer(const char* case_id, const char* focus,
                        cJSON* p, cJSON* d, cJSON* j,
                        const MtCand* cands, int cand_n, int max_tokens_opt,
                        MtCites* cs, cJSON** out_weak, char* summary, int summary_cap,
                        char* ai_err, int ai_err_cap) {
    char* model_out = NULL;
    char bad_snip[240];
    int tier;
    bad_snip[0] = '\0';
    if (ai_err && ai_err_cap > 0) ai_err[0] = '\0';
    if (summary && summary_cap > 0) summary[0] = '\0';
    if (out_weak) *out_weak = NULL;
    model_out = (char*)malloc(MT_MODEL_OUT_CAP);
    if (!model_out) {
        set_err(ai_err, ai_err_cap, "内存不足，无法调用薄弱点与补强层大模型");
        return 0;
    }
    for (tier = 0; tier < 2; tier++) {
        char* user = build_p2_user(focus, p, d, j, cands, cand_n, tier);
        int max_tok = (tier == 0) ? (max_tokens_opt > 0 ? max_tokens_opt : 4096) : 8192;
        char lerr[512];
        int rc;
        if (!user) { set_err(ai_err, ai_err_cap, "构造薄弱点与补强层大模型请求失败（内存不足）"); free(model_out); return 0; }
        model_out[0] = '\0';
        lerr[0] = '\0';
        rc = AiJsonSimpleRoleMax("chat", case_id, tier ? SYS_P2_COMPACT : SYS_P2, user,
                                 max_tok, model_out, MT_MODEL_OUT_CAP, lerr, (int)sizeof(lerr));
        free(user);
        if (!rc) {
            if (!AiHasDeepSeek() || strstr(lerr, "未配置"))
                snprintf(bad_snip, sizeof(bad_snip), "大模型未配置：%s", lerr[0] ? lerr : "未配置 DeepSeek API Key");
            else
                snprintf(bad_snip, sizeof(bad_snip), "调用大模型失败：%s", lerr[0] ? lerr : "未知错误");
            set_err(ai_err, ai_err_cap, bad_snip);
            free(model_out);
            return 0;
        }
        {
            char* cleaned = strip_code_fence(model_out);
            cJSON* parsed = NULL;
            if (cleaned[0]) parsed = parse_model_json(cleaned);
            if (parsed) {
                MtCites trial = *cs;
                cJSON* weak = NULL;
                char tmp_summary[640];
                int total;
                tmp_summary[0] = '\0';
                total = build_p2(parsed, cands, cand_n, &trial, &weak, tmp_summary, (int)sizeof(tmp_summary));
                cJSON_Delete(parsed);
                if (total > 0 && weak) {
                    *cs = trial;
                    if (out_weak) *out_weak = weak; else cJSON_Delete(weak);
                    if (summary && summary_cap > 0) snprintf(summary, (size_t)summary_cap, "%s", tmp_summary);
                    free(model_out);
                    return 1;
                }
                if (weak) cJSON_Delete(weak);
            }
            clip_utf8(bad_snip, sizeof(bad_snip), cleaned[0] ? cleaned : "（空）", 180);
        }
    }
    {
        char msg[520];
        snprintf(msg, sizeof(msg),
                 "薄弱点与补强层大模型返回内容不是有效 JSON（已用压缩提示重试）；返回摘要：%s",
                 bad_snip[0] ? bad_snip : "（空）");
        set_err(ai_err, ai_err_cap, msg);
    }
    free(model_out);
    return 0;
}

/* ================= 入口 ================= */
char* XzMockTrial(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* jcase = NULL;
    cJSON* jfocus = NULL;
    cJSON* jopts = NULL;
    char case_in[136] = "";
    char focus[420] = "";
    char actual_case[136] = "";
    int max_tokens_opt = 0;
    MtCand* cands = NULL;
    int cand_n = 0;
    int db_err = 0;
    MtCites cites;
    cJSON* prosecutor = NULL;
    cJSON* defense = NULL;
    cJSON* judge = NULL;
    cJSON* weaknesses = NULL;
    char summary[640] = "";
    char ai_err[700] = "";
    char merr[700] = "";
    char msg[MT_MSG_CAP];
    int p2_ok = 0;
    char* result = NULL;
    int i;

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

    /* options.max_tokens（可选，夹 1024~16384） */
    jopts = obj_get(root, "options");
    if (jopts && cJSON_IsObject(jopts)) {
        cJSON* jmt = obj_get(jopts, "max_tokens");
        if (jmt && cJSON_IsNumber(jmt)) {
            int v = (int)jmt->valuedouble;
            if (v < 1024) v = 1024;
            if (v > 16384) v = 16384;
            max_tokens_opt = v;
        }
    }

    if (!g_db) {
        cJSON_Delete(root);
        return err_json("DB_UNAVAILABLE", "数据库未就绪：无法读取案件数据", err, err_cap);
    }

    /* 1) 只读构建候选池（真实库内条目；不含任何密钥/敏感字段） */
    cands = (MtCand*)calloc((size_t)MT_MAX_CAND, sizeof(MtCand));
    if (!cands) {
        cJSON_Delete(root);
        return err_json("DB_UNAVAILABLE", "内存不足，无法构建案件候选池", err, err_cap);
    }
    cand_n = build_candidates(case_in, cands, MT_MAX_CAND, MT_CAND_BYTE_BUDGET,
                              actual_case, (int)sizeof(actual_case), &db_err);
    if (cand_n == -1) {
        free(cands); cJSON_Delete(root);
        return err_json("DB_UNAVAILABLE", "数据库未就绪：无法读取案件数据", err, err_cap);
    }
    if (cand_n == -2) {
        free(cands); cJSON_Delete(root);
        return err_json("DB_ERROR", "数据库结构异常：缺少案件主表 cases，无法进行审查预演", err, err_cap);
    }
    if (cand_n == -3) {
        free(cands); cJSON_Delete(root);
        snprintf(msg, sizeof(msg), "案件不存在：未在案件库中找到 case_id/案号 %s", case_in);
        return err_json("CASE_NOT_FOUND", msg, err, err_cap);
    }
    if (cand_n == -4) {
        free(cands); cJSON_Delete(root);
        return err_json("DB_ERROR", "数据库查询失败：无法读取案件主数据", err, err_cap);
    }
    if (cand_n <= 0) {
        free(cands); cJSON_Delete(root);
        return err_json("DB_ERROR", "该案件暂无可汇总的候选数据，无法进行审查预演", err, err_cap);
    }
    if (cand_n > MT_MAX_CAND) cand_n = MT_MAX_CAND;
    if (!actual_case[0]) snprintf(actual_case, sizeof(actual_case), "%s", case_in);

    /* 2) 模型配置检查：未配置直接透明失败，不降级编造 */
    if (!AiHasDeepSeek()) {
        snprintf(msg, sizeof(msg),
                 "大模型未配置：未配置 DeepSeek API Key（案件 %s），请在设置中配置大模型/DeepSeek 后重试。",
                 actual_case);
        free(cands); cJSON_Delete(root);
        return err_json("LLM_UNAVAILABLE", msg, err, err_cap);
    }

    memset(&cites, 0, sizeof(cites));

    /* 3) 阶段1：检方举证 + 辩方质证 + 法官归纳 */
    {
        int rc = run_p1_layer(actual_case, focus, cands, cand_n, max_tokens_opt,
                              &prosecutor, &defense, &judge, &cites, merr, (int)sizeof(merr));
        if (rc != 1) {
            free(cands); cJSON_Delete(root);
            if (prosecutor) { cJSON_Delete(prosecutor); prosecutor = NULL; }
            if (defense) { cJSON_Delete(defense); defense = NULL; }
            if (judge) { cJSON_Delete(judge); judge = NULL; }
            if (rc == -1) {
                snprintf(msg, sizeof(msg),
                         "大模型未配置：%s（请在设置中配置大模型/DeepSeek 后重试）",
                         merr[0] ? merr : "未配置 DeepSeek API Key");
                return err_json("LLM_UNAVAILABLE", msg, err, err_cap);
            }
            if (rc == -2) {
                snprintf(msg, sizeof(msg),
                         "调用大模型失败：%s（请检查网络连接，并在设置中配置大模型/DeepSeek 后重试）",
                         merr[0] ? merr : "未知错误");
                return err_json("LLM_ERROR", msg, err, err_cap);
            }
            return err_json("LLM_INVALID_JSON",
                            merr[0] ? merr : "大模型返回内容不是合法 JSON，无法解析为审查预演结果",
                            err, err_cap);
        }
    }

    /* 4) 阶段2：薄弱点与补强（失败时保留阶段1真实结果，不编造薄弱点/总结） */
    {
        int arc = run_p2_layer(actual_case, focus, prosecutor, defense, judge,
                               cands, cand_n, max_tokens_opt,
                               &cites, &weaknesses, summary, (int)sizeof(summary),
                               ai_err, (int)sizeof(ai_err));
        p2_ok = (arc == 1) ? 1 : 0;
        if (!p2_ok) {
            if (weaknesses) { cJSON_Delete(weaknesses); weaknesses = NULL; }
            summary[0] = '\0';
            if (!ai_err[0]) snprintf(ai_err, sizeof(ai_err), "薄弱点与补强层未返回有效结果");
        }
        if (!weaknesses) weaknesses = cJSON_CreateArray();
    }

    /* 5) 组装响应（仅白名单字段；不包含任何定罪/量刑字段） */
    {
        cJSON* out = cJSON_CreateObject();
        cJSON* cits = cJSON_CreateArray();
        if (!out || !cits) {
            if (out) cJSON_Delete(out);
            if (cits) cJSON_Delete(cits);
            if (prosecutor) cJSON_Delete(prosecutor);
            if (defense) cJSON_Delete(defense);
            if (judge) cJSON_Delete(judge);
            if (weaknesses) cJSON_Delete(weaknesses);
            free(cands); cJSON_Delete(root);
            return err_json("LLM_ERROR", "审查预演结果序列化失败（内存不足）", err, err_cap);
        }
        for (i = 0; i < cites.n; i++) {
            int idx = cites.order[i];
            cJSON* c;
            if (idx < 0 || idx >= cand_n) continue;
            c = cJSON_CreateObject();
            if (!c) continue;
            cJSON_AddStringToObject(c, "ref_id", cands[idx].ref_id);
            cJSON_AddStringToObject(c, "type", cands[idx].type);
            cJSON_AddStringToObject(c, "title", cands[idx].title);
            cJSON_AddStringToObject(c, "snippet", cands[idx].snippet);
            cJSON_AddItemToArray(cits, c);
        }
        cJSON_AddBoolToObject(out, "ok", 1);
        cJSON_AddStringToObject(out, "tool", "mocktrial");
        cJSON_AddStringToObject(out, "case_id", actual_case);
        cJSON_AddStringToObject(out, "focus", focus);
        cJSON_AddItemToObject(out, "prosecutor", prosecutor); prosecutor = NULL;
        cJSON_AddItemToObject(out, "defense", defense); defense = NULL;
        cJSON_AddItemToObject(out, "judge", judge); judge = NULL;
        cJSON_AddItemToObject(out, "weaknesses", weaknesses); weaknesses = NULL;
        cJSON_AddStringToObject(out, "summary", p2_ok ? summary : "");
        cJSON_AddItemToObject(out, "citations", cits);
        cJSON_AddNumberToObject(out, "candidate_count", cand_n);
        cJSON_AddBoolToObject(out, "ai_enhanced", p2_ok);
        cJSON_AddStringToObject(out, "ai_error", p2_ok ? "" : ai_err);
        cJSON_AddBoolToObject(out, "requires_human_review", 1);
        cJSON_AddStringToObject(out, "disclaimer", MT_DISCLAIMER);
        result = cJSON_PrintUnformatted(out);
        cJSON_Delete(out);
    }

    if (prosecutor) cJSON_Delete(prosecutor);
    if (defense) cJSON_Delete(defense);
    if (judge) cJSON_Delete(judge);
    if (weaknesses) cJSON_Delete(weaknesses);
    free(cands);
    cJSON_Delete(root);
    if (!result)
        return err_json("LLM_ERROR", "审查预演结果序列化失败（内存不足）", err, err_cap);
    return result;
}
