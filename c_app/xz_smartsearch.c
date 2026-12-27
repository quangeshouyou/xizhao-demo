/* xz_smartsearch.c - 犀照「全流程智能语义检索与相似案推荐」（C99 / cJSON + ai）
 *
 * 建议 HTTP 接入（主线程 agent_api.c）：POST /search/smart -> XzSmartSearch
 * 入口：char* XzSmartSearch(const char* req_json, char* err, int err_cap);
 * 请求：{"query":"...","limit":10,"case_id":"可选：检索范围偏置/当前案件"}
 *
 * 流程：
 *   1) 只读扫描真实 SQLite（DbLock + S.prepare_v2；绝不写库），构造紧凑候选池（<=120 条）：
 *      cases / evidence / documents / memory_items / case_memory / inquiry_clues（若表存在则按
 *      PRAGMA table_info 自适应取列，不存在安全跳过）。每条候选有唯一 ref_id（type:rowid 形式）、
 *      type、case_id、title、snippet（均截断清洗）；不读取任何密钥/敏感字段。
 *   2) 若 DB 不可用或候选池为空 -> ok:false + 中文错误，绝不伪造结果。
 *   3) user prompt 只传 {"query", "candidates"}；system prompt 给出严格 JSON 输出契约与反幻觉约束。
 *      调用 AiJsonSimpleRoleMax("chat", case_id, ...) 由已配置大模型做语义筛选/重排与相似案推荐。
 *   4) 失败透明：LLM_UNAVAILABLE / LLM_INVALID_JSON / LLM_ERROR，不降级规则假装成功。
 *   5) C 侧校验模型返回：剥离 ```json 围栏后解析；results 仅保留 ref_id 逐字存在于候选池的条目
 *      （去重、score 截断 0~1、按 score 降序、截断 limit），并从候选池回填
 *      type/case_id/case_title/title/snippet 防止模型改写或编造；related_cases 仅保留 case_id
 *      出现在候选条目中的案件并回填真实标题；filters 做白名单清洗；缺省字段规范化。
 *      若模型返回的 ref_id 全部无效 -> results 为空并在 summary 说明“模型未选出有效库内条目”。
 *
 * 兼容：C99 / OHOS clang（不出现多字节字符常量；仅普通 UTF-8 字符串字面量）。 */

#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "db.h"
#include "cJSON.h"
#include "ai.h"
#include "xz_smartsearch.h"

#define MODEL_OUT_CAP   (64 * 1024)
#define MSG_CAP         1024
#define MAX_CAND        120
#define MAX_KCASES      300
#define MAX_RES_ITEMS   200
#define MAX_REL_ITEMS   32

/* 每类候选的全局上限与每案上限（控制 prompt 长度） */
#define CAP_CASE        20
#define CAP_EVIDENCE    28
#define CAP_EVIDENCE_CASE 6
#define CAP_DOCUMENT    22
#define CAP_DOCUMENT_CASE 5
#define CAP_MEMORY      34
#define CAP_MEMORY_CASE 6
#define CAP_CMEMORY     8
#define CAP_CMEMORY_CASE 4
#define CAP_CLUE        12
#define CAP_CLUE_CASE   4

/* 候选条目（字段均按 UTF-8 边界截断） */
typedef struct {
    char ref_id[192];
    char type[16];
    char case_id[128];
    char title[192];
    char snippet[256];
} Cand;

typedef struct {
    char id[128];
    char title[192];
} KCase;

typedef struct {
    char id[128];
    int n;
} CaseCnt;

typedef struct {
    int ci;                /* 候选下标 */
    double score;
    char reason[600];
} ResItem;

typedef struct {
    char case_id[128];
    char reason[600];
    double score;
} RelItem;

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
    cJSON_AddStringToObject(r, "tool", "smart_search");
    cJSON_AddStringToObject(r, "code", code ? code : "LLM_ERROR");
    cJSON_AddStringToObject(r, "message", msg ? msg : "未知错误");
    /* 兼容旧前端读取 error 字段 */
    cJSON_AddStringToObject(r, "error", msg ? msg : "未知错误");
    out = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return out;
}

static cJSON* obj_get(cJSON* o, const char* k) {
    return (o && cJSON_IsObject(o)) ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
}

/* 取对象字符串字段；非字符串返回 "" */
static const char* jstr(cJSON* o, const char* k) {
    cJSON* v = obj_get(o, k);
    if (v && cJSON_IsString(v) && v->valuestring) return v->valuestring;
    return "";
}

/* 0~1 分数规范化（缺失/非数字/NaN 视为 0） */
static double score_of(cJSON* o) {
    cJSON* s = obj_get(o, "score");
    double v;
    if (!s) return 0.0;
    if (cJSON_IsNumber(s)) v = s->valuedouble;
    else if (cJSON_IsString(s) && s->valuestring && s->valuestring[0]) v = atof(s->valuestring);
    else return 0.0;
    if (v != v) v = 0.0;
    if (v < 0.0) v = 0.0;
    if (v > 1.0) v = 1.0;
    return v;
}

/* UTF-8 安全截断 + 控制字符清洗：最多写 max_bytes 字节（不超过 cap-1），保证不切坏汉字 */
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

/* 在固定白名单列名中挑选第一个在表中存在的列（返回的列名来自静态表，安全） */
static const char* pick_col_locked(const char* table, const char* const* names, int cnt) {
    int i;
    for (i = 0; i < cnt; i++) {
        if (col_exists_locked(table, names[i])) return names[i];
    }
    return NULL;
}

static CaseCnt* cc_get(CaseCnt* arr, int* n, int max, const char* cid) {
    int i;
    const char* key = (cid && cid[0]) ? cid : "";
    for (i = 0; i < *n; i++) {
        if (strcmp(arr[i].id, key) == 0) return &arr[i];
    }
    if (*n >= max) return NULL;
    snprintf(arr[*n].id, sizeof(arr[*n].id), "%s", key);
    arr[*n].n = 0;
    return &arr[(*n)++];
}

static void cand_add(Cand* cands, int* n, int max,
                     const char* ref_id, const char* type, const char* case_id,
                     const char* title, const char* snippet) {
    Cand* c;
    if (!cands || !n || *n >= max) return;
    if (!ref_id || !ref_id[0]) return;
    c = &cands[*n];
    memset(c, 0, sizeof(*c));
    snprintf(c->ref_id, sizeof(c->ref_id), "%s", ref_id);
    snprintf(c->type, sizeof(c->type), "%s", type ? type : "");
    snprintf(c->case_id, sizeof(c->case_id), "%s", case_id ? case_id : "");
    clip_utf8(c->title, sizeof(c->title), title, 150);
    clip_utf8(c->snippet, sizeof(c->snippet), snippet, 160);
    if (!c->title[0]) snprintf(c->title, sizeof(c->title), "%s", c->type[0] ? c->type : "条目");
    (*n)++;
}

static const char* kcase_title(const KCase* kc, int n, const char* id) {
    int i;
    if (!kc || !id || !id[0]) return "";
    for (i = 0; i < n; i++) {
        if (strcmp(kc[i].id, id) == 0) return kc[i].title;
    }
    return "";
}

/* 构建候选池。返回候选数；-1 表示 DB 不可用。调用方持有/释放无锁要求（内部加锁）。
 * 同时解析 case_id 偏置（支持传案号），并回填 kcases（真实案件 id -> 标题）。 */
static int build_candidates(Cand* cands, int max_cand, KCase* kcases, int max_kcases,
                            int* out_kcount, const char* req_case_id, char* eff_case, int eff_cap) {
    int n = 0, kc_n = 0;
    int t_case = 0, t_ev = 0, t_doc = 0, t_mem = 0, t_cm = 0, t_clue = 0;
    CaseCnt cc[64];
    int cc_n = 0;
    sqlite3_stmt* st = NULL;

    if (eff_case && eff_cap > 0) eff_case[0] = '\0';
    if (out_kcount) *out_kcount = 0;
    if (!g_db) return -1;

    DbLock();

    /* 1) cases：全量（最多 300）建 id->标题 映射；前 CAP_CASE 条进入候选 */
    if (table_exists_locked("cases")) {
        /* 先解析偏置案件（id 或案号） */
        if (req_case_id && req_case_id[0] && eff_case && eff_cap > 0) {
            if (S.prepare_v2(g_db, "SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, req_case_id, -1, SQLITE_TRANSIENT);
                S.bind_text(st, 2, req_case_id, -1, SQLITE_TRANSIENT);
                if (S.step(st) == SQLITE_ROW) {
                    const char* v = txt_col(st, 0);
                    if (v && v[0]) snprintf(eff_case, (size_t)eff_cap, "%s", v);
                }
                S.finalize(st);
                st = NULL;
            }
        }
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(case_no,''), COALESCE(title,''), COALESCE(type,''), COALESCE(status,''), "
            "COALESCE(summary,''), COALESCE(occurred_at,''), COALESCE(created_at,'') "
            "FROM cases ORDER BY COALESCE(NULLIF(occurred_at,''), created_at) DESC, id LIMIT 300",
            -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW) {
                const char* id = txt_col(st, 0);
                const char* case_no = txt_col(st, 1);
                const char* title = txt_col(st, 2);
                const char* typ = txt_col(st, 3);
                const char* status = txt_col(st, 4);
                const char* summary = txt_col(st, 5);
                if (!id[0]) continue;
                if (kc_n < max_kcases) {
                    KCase* k = &kcases[kc_n++];
                    memset(k, 0, sizeof(*k));
                    snprintf(k->id, sizeof(k->id), "%s", id);
                    clip_utf8(k->title, sizeof(k->title), title[0] ? title : (case_no[0] ? case_no : id), 150);
                }
                if (t_case < CAP_CASE && n < max_cand) {
                    char ref[192], snip[512];
                    snprintf(ref, sizeof(ref), "case:%s", id);
                    snprintf(snip, sizeof(snip), "%s%s%s%s%s%s%s%s",
                             case_no[0] ? "案号 " : "", case_no,
                             typ[0] ? "；类型 " : "", typ,
                             status[0] ? "；状态 " : "", status,
                             summary[0] ? "；摘要 " : "", summary);
                    cand_add(cands, &n, max_cand, ref, "case", id,
                             title[0] ? title : (case_no[0] ? case_no : id), snip);
                    t_case++;
                }
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 2) evidence：按案最多 CAP_EVIDENCE_CASE 条，全局 CAP_EVIDENCE 条 */
    if (table_exists_locked("evidence") && t_ev < CAP_EVIDENCE && n < max_cand) {
        cc_n = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(case_id,''), COALESCE(code,''), COALESCE(type,''), COALESCE(description,''), "
            "COALESCE(collected_at,'') FROM evidence "
            "ORDER BY COALESCE(NULLIF(collected_at,''),'') DESC, id LIMIT 400",
            -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW) {
                const char* id = txt_col(st, 0);
                const char* cid = txt_col(st, 1);
                const char* code = txt_col(st, 2);
                const char* typ = txt_col(st, 3);
                const char* desc = txt_col(st, 4);
                CaseCnt* cce;
                char ref[192], title[256];
                if (!id[0]) continue;
                if (t_ev >= CAP_EVIDENCE || n >= max_cand) break;
                cce = cc_get(cc, &cc_n, 64, cid);
                if (cce && cce->n >= CAP_EVIDENCE_CASE) continue;
                if (cce) cce->n++;
                if (code[0] && typ[0]) snprintf(title, sizeof(title), "%s · %s", code, typ);
                else if (code[0]) snprintf(title, sizeof(title), "%s", code);
                else if (typ[0]) snprintf(title, sizeof(title), "%s证据", typ);
                else snprintf(title, sizeof(title), "证据");
                snprintf(ref, sizeof(ref), "evidence:%s", id);
                cand_add(cands, &n, max_cand, ref, "evidence", cid, title, desc);
                t_ev++;
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 3) documents：按案最多 CAP_DOCUMENT_CASE 条，全局 CAP_DOCUMENT 条 */
    if (table_exists_locked("documents") && t_doc < CAP_DOCUMENT && n < max_cand) {
        cc_n = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(case_id,''), COALESCE(type,''), COALESCE(title,''), COALESCE(content,''), "
            "COALESCE(created_at,'') FROM documents ORDER BY COALESCE(created_at,'') DESC, id LIMIT 400",
            -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW) {
                const char* id = txt_col(st, 0);
                const char* cid = txt_col(st, 1);
                const char* typ = txt_col(st, 2);
                const char* title = txt_col(st, 3);
                const char* content = txt_col(st, 4);
                CaseCnt* ccd;
                char ref[192];
                if (!id[0]) continue;
                if (t_doc >= CAP_DOCUMENT || n >= max_cand) break;
                ccd = cc_get(cc, &cc_n, 64, cid);
                if (ccd && ccd->n >= CAP_DOCUMENT_CASE) continue;
                if (ccd) ccd->n++;
                snprintf(ref, sizeof(ref), "document:%s", id);
                cand_add(cands, &n, max_cand, ref, "document", cid,
                         title[0] ? title : (typ[0] ? typ : "文书"), content);
                t_doc++;
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 4) memory_items（status=active）：按案最多 CAP_MEMORY_CASE 条，全局 CAP_MEMORY 条 */
    if (table_exists_locked("memory_items") && t_mem < CAP_MEMORY && n < max_cand) {
        cc_n = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(case_id,''), COALESCE(type,''), COALESCE(title,''), COALESCE(summary,''), "
            "COALESCE(content,''), COALESCE(status,'active'), COALESCE(updated_at, created_at, '') "
            "FROM memory_items ORDER BY COALESCE(updated_at, created_at, '') DESC, id LIMIT 600",
            -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW) {
                const char* id = txt_col(st, 0);
                const char* cid = txt_col(st, 1);
                const char* typ = txt_col(st, 2);
                const char* title = txt_col(st, 3);
                const char* summary = txt_col(st, 4);
                const char* content = txt_col(st, 5);
                const char* status = txt_col(st, 6);
                CaseCnt* ccm;
                char ref[192];
                if (!id[0]) continue;
                if (t_mem >= CAP_MEMORY || n >= max_cand) break;
                if (status[0] && strcmp(status, "active") != 0) continue;
                ccm = cc_get(cc, &cc_n, 64, cid);
                if (ccm && ccm->n >= CAP_MEMORY_CASE) continue;
                if (ccm) ccm->n++;
                snprintf(ref, sizeof(ref), "memory:%s", id);
                cand_add(cands, &n, max_cand, ref, "memory", cid,
                         title[0] ? title : (typ[0] ? typ : "记忆"),
                         summary[0] ? summary : content);
                t_mem++;
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 5) case_memory（案件记忆）：按案最多 CAP_CMEMORY_CASE 条，全局 CAP_CMEMORY 条 */
    if (table_exists_locked("case_memory") && t_cm < CAP_CMEMORY && n < max_cand) {
        cc_n = 0;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(case_id,''), COALESCE(kind,''), COALESCE(title,''), COALESCE(content,''), "
            "COALESCE(updated_at, created_at, '') FROM case_memory "
            "ORDER BY COALESCE(updated_at, created_at, '') DESC, id LIMIT 200",
            -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW) {
                const char* id = txt_col(st, 0);
                const char* cid = txt_col(st, 1);
                const char* kind = txt_col(st, 2);
                const char* title = txt_col(st, 3);
                const char* content = txt_col(st, 4);
                CaseCnt* ccc;
                char ref[192];
                if (!id[0]) continue;
                if (t_cm >= CAP_CMEMORY || n >= max_cand) break;
                ccc = cc_get(cc, &cc_n, 64, cid);
                if (ccc && ccc->n >= CAP_CMEMORY_CASE) continue;
                if (ccc) ccc->n++;
                snprintf(ref, sizeof(ref), "case_memory:%s", id);
                cand_add(cands, &n, max_cand, ref, "memory", cid,
                         title[0] ? title : (kind[0] ? kind : "案件记忆"), content);
                t_cm++;
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 6) inquiry_clues（可能尚未建表/列不固定）：按 PRAGMA 自适应取列，安全跳过 */
    if (table_exists_locked("inquiry_clues") && t_clue < CAP_CLUE && n < max_cand) {
        int has_id = col_exists_locked("inquiry_clues", "id");
        int has_case = col_exists_locked("inquiry_clues", "case_id");
        static const char* const title_names[] = { "title", "name", "question", "content", "description", "summary", "detail", "text" };
        static const char* const text_names[] = { "content", "description", "detail", "summary", "answer", "text", "question", "title" };
        const char* tcol = pick_col_locked("inquiry_clues", title_names, (int)(sizeof(title_names) / sizeof(title_names[0])));
        const char* xcol = pick_col_locked("inquiry_clues", text_names, (int)(sizeof(text_names) / sizeof(text_names[0])));
        char sql[1024];
        const char* id_expr = has_id ? "COALESCE(CAST(id AS TEXT),'')" : "COALESCE(CAST(rowid AS TEXT),'')";
        const char* case_expr = has_case ? "COALESCE(case_id,'')" : "''";
        char title_expr[64], text_expr[64];
        if (tcol) snprintf(title_expr, sizeof(title_expr), "COALESCE(CAST(%s AS TEXT),'')", tcol);
        else snprintf(title_expr, sizeof(title_expr), "%s", id_expr);
        if (xcol) snprintf(text_expr, sizeof(text_expr), "COALESCE(CAST(%s AS TEXT),'')", xcol);
        else snprintf(text_expr, sizeof(text_expr), "''");
        snprintf(sql, sizeof(sql), "SELECT %s, %s, %s, %s FROM inquiry_clues ORDER BY rowid DESC LIMIT 200",
                 id_expr, case_expr, title_expr, text_expr);
        cc_n = 0;
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW) {
                const char* id = txt_col(st, 0);
                const char* cid = txt_col(st, 1);
                const char* title = txt_col(st, 2);
                const char* body = txt_col(st, 3);
                CaseCnt* ccl;
                char ref[192];
                if (!id[0]) continue;
                if (t_clue >= CAP_CLUE || n >= max_cand) break;
                ccl = cc_get(cc, &cc_n, 64, cid);
                if (ccl && ccl->n >= CAP_CLUE_CASE) continue;
                if (ccl) ccl->n++;
                snprintf(ref, sizeof(ref), "clue:%s", id);
                cand_add(cands, &n, max_cand, ref, "clue", cid,
                         title[0] ? title : "询问线索", body[0] ? body : title);
                t_clue++;
            }
            S.finalize(st);
            st = NULL;
        }
    }

    DbUnlock();
    if (out_kcount) *out_kcount = kc_n;
    return n;
}

/* 检索范围偏置：把当前案件候选稳定前置（不排除其他案件） */
static void reorder_bias(Cand* cands, int n, const char* bias) {
    int i, k = 0;
    Cand* tmp;
    if (!cands || n <= 1 || !bias || !bias[0]) return;
    tmp = (Cand*)malloc(sizeof(Cand) * (size_t)n);
    if (!tmp) return;
    for (i = 0; i < n; i++) if (strcmp(cands[i].case_id, bias) == 0) tmp[k++] = cands[i];
    for (i = 0; i < n; i++) if (strcmp(cands[i].case_id, bias) != 0) tmp[k++] = cands[i];
    memcpy(cands, tmp, sizeof(Cand) * (size_t)n);
    free(tmp);
}

/* ================= 提示词 ================= */
static const char* const SYS_PROMPT =
    "你是「犀照」刑侦全流程语义检索器，服务于案件、证据、文书、案件记忆与询问线索的统一语义检索与相似案推荐。\n"
    "你会收到用户自然语言查询（query）与一份候选条目列表（candidates）。每个候选条目有唯一 ref_id、"
    "type（case/evidence/document/memory/clue）、case_id、title、snippet。\n"
    "\n"
    "你的任务：\n"
    "1. 理解查询意图，提取过滤条件（关键词 keywords、涉及案件 id case_ids、条目类型 types）。\n"
    "2. 仅从候选列表中做语义筛选与重排：按与查询的相关程度给出 results，最多 8 条（且不超过请求 limit），score 取 0~1。\n"
    "3. 推荐相似案件：基于候选数据中真实存在的案件，给出与查询主题或命中条目相似的其他案件及相似依据。\n"
    "4. 用中文给出总结回答（summary），回答只能引用候选列表中真实存在的信息。\n"
    "\n"
    "硬性约束（必须遵守，违反即无效）：\n"
    "- results[].ref_id 必须逐字复制自候选列表中的 ref_id；严禁编造、改写或猜测任何 ref_id。\n"
    "- related_cases[].case_id 必须是候选列表中出现过的真实 case_id，不得编造候选中不存在的案件。\n"
    "- 不得虚构候选列表以外的案件、证据、文书、记忆、线索、人名或细节。\n"
    "- 如果候选列表中没有与查询相关的条目，results 与 related_cases 返回空数组，并在 summary 中如实说明未在库中找到相关内容。\n"
    "- 相似案件不要重复推荐查询已经明确指向的当前案件本身，除非它与查询主题构成需要另行说明的相似关系。\n"
    "- 相似点（reason）必须来自候选数据的标题、摘要、证据描述或记忆内容。\n"
    "- 信息不足以确定意图时，可在 clarifications 中提出简短的中文追问。\n"
    "\n"
    "输出必须是且仅是一个严格 JSON 对象（不要 Markdown 代码块，不要解释文字，不要注释，不要任何 JSON 之外的字符）；必须紧凑输出（不要缩进与多余换行），results 最多 8 条、related_cases 最多 5 条，reason 与 summary 简短，确保 JSON 完整闭合；schema 如下：\n"
    "{\n"
    "  \"interpretation\": \"对查询的理解\",\n"
    "  \"filters\": {\"keywords\": [\"关键词\"], \"case_ids\": [\"真实案件id\"], \"types\": [\"case|evidence|document|memory|clue\"]},\n"
    "  \"results\": [{\"ref_id\": \"候选中的ref_id\", \"type\": \"case|evidence|document|memory|clue\", \"score\": 0.0, \"reason\": \"为什么相关\"}],\n"
    "  \"related_cases\": [{\"case_id\": \"候选中的真实案件id\", \"title\": \"案件标题\", \"reason\": \"相似点（基于候选数据）\", \"score\": 0.0}],\n"
    "  \"summary\": \"中文总结回答\",\n"
    "  \"clarifications\": [\"可选追问\"]\n"
    "}\n";

static char* build_user_prompt(const char* query, const Cand* cands, int n) {
    cJSON* u = cJSON_CreateObject();
    cJSON* arr;
    char* s;
    int i;
    if (!u) return NULL;
    cJSON_AddStringToObject(u, "query", query ? query : "");
    arr = cJSON_CreateArray();
    cJSON_AddItemToObject(u, "candidates", arr);
    for (i = 0; i < n; i++) {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "ref_id", cands[i].ref_id);
        cJSON_AddStringToObject(o, "type", cands[i].type);
        cJSON_AddStringToObject(o, "case_id", cands[i].case_id);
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

static int cmp_res_desc(const void* a, const void* b) {
    const ResItem* x = (const ResItem*)a;
    const ResItem* y = (const ResItem*)b;
    if (x->score < y->score) return 1;
    if (x->score > y->score) return -1;
    return 0;
}

static int cmp_rel_desc(const void* a, const void* b) {
    const RelItem* x = (const RelItem*)a;
    const RelItem* y = (const RelItem*)b;
    if (x->score < y->score) return 1;
    if (x->score > y->score) return -1;
    return 0;
}

static int case_in_candidates(const Cand* cands, int n, const char* cid) {
    int i;
    if (!cid || !cid[0]) return 0;
    for (i = 0; i < n; i++) {
        if (cands[i].case_id[0] && strcmp(cands[i].case_id, cid) == 0) return 1;
    }
    return 0;
}

static int case_in_list(const KCase* kc, int kn, const char* cid) {
    int i;
    if (!cid || !cid[0]) return 0;
    for (i = 0; i < kn; i++) {
        if (strcmp(kc[i].id, cid) == 0) return 1;
    }
    return 0;
}

/* 真实案件标题回填：优先 cases 表，其次候选池中的 case 条目标题 */
static const char* case_title_lookup(const Cand* cands, int n, const KCase* kc, int kn, const char* cid) {
    const char* t;
    int i;
    t = kcase_title(kc, kn, cid);
    if (t && t[0]) return t;
    for (i = 0; i < n; i++) {
        if (strcmp(cands[i].case_id, cid) == 0 && strcmp(cands[i].type, "case") == 0 && cands[i].title[0])
            return cands[i].title;
    }
    return "";
}

static int type_allowed(const char* t) {
    return t && (!strcmp(t, "case") || !strcmp(t, "evidence") || !strcmp(t, "document") ||
                 !strcmp(t, "memory") || !strcmp(t, "clue"));
}

static cJSON* norm_str_array(cJSON* src) {
    cJSON* out = cJSON_CreateArray();
    int i, n = (src && cJSON_IsArray(src)) ? cJSON_GetArraySize(src) : 0;
    if (!out) return NULL;
    for (i = 0; i < n; i++) {
        cJSON* it = cJSON_GetArrayItem(src, i);
        if (it && cJSON_IsString(it) && it->valuestring && it->valuestring[0]) {
            cJSON* s = cJSON_CreateString(it->valuestring);
            if (s) cJSON_AddItemToArray(out, s);
        }
    }
    return out;
}

/* 校验并组装成功响应；model 为已解析的模型输出对象 */
static char* build_response(const char* query, const Cand* cands, int n,
                            const KCase* kc, int kn, int limit, cJSON* model) {
    cJSON* out = cJSON_CreateObject();
    cJSON* filters = cJSON_CreateObject();
    cJSON* results = cJSON_CreateArray();
    cJSON* related = cJSON_CreateArray();
    cJSON* clar = NULL;
    cJSON* m_filters;
    ResItem* items;
    int ni = 0, invalid_dropped = 0, out_count = 0, i;
    int used[MAX_CAND];
    char* result;
    char* sumbuf = NULL;
    const char* interp;
    const char* summary;

    if (!out || !filters || !results || !related) {
        if (out) cJSON_Delete(out);
        if (filters) cJSON_Delete(filters);
        if (results) cJSON_Delete(results);
        if (related) cJSON_Delete(related);
        return NULL;
    }
    items = (ResItem*)malloc(sizeof(ResItem) * MAX_RES_ITEMS);
    if (!items) {
        cJSON_Delete(out); cJSON_Delete(filters); cJSON_Delete(results); cJSON_Delete(related);
        return NULL;
    }
    memset(used, 0, sizeof(used));
    if (n > MAX_CAND) n = MAX_CAND;

    /* ---- results：只保留 ref_id 逐字存在于候选池的条目 ---- */
    {
        cJSON* mres = obj_get(model, "results");
        int cnt = (mres && cJSON_IsArray(mres)) ? cJSON_GetArraySize(mres) : 0;
        for (i = 0; i < cnt && ni < MAX_RES_ITEMS; i++) {
            cJSON* it = cJSON_GetArrayItem(mres, i);
            cJSON* jref;
            const char* ref;
            int j, found = -1;
            double sc;
            if (!it || !cJSON_IsObject(it)) continue;
            jref = obj_get(it, "ref_id");
            if (!jref || !cJSON_IsString(jref) || !jref->valuestring || !jref->valuestring[0]) {
                invalid_dropped++;
                continue;
            }
            ref = jref->valuestring;
            for (j = 0; j < n; j++) {
                if (strcmp(cands[j].ref_id, ref) == 0) { found = j; break; }
            }
            if (found < 0) { invalid_dropped++; continue; } /* 模型编造/改写：丢弃 */
            if (used[found]) continue;                       /* 重复引用去重 */
            used[found] = 1;
            sc = score_of(it);
            items[ni].ci = found;
            items[ni].score = sc;
            clip_utf8(items[ni].reason, sizeof(items[ni].reason), jstr(it, "reason"), 500);
            ni++;
        }
    }
    if (ni > 1) qsort(items, (size_t)ni, sizeof(ResItem), cmp_res_desc);
    if (limit < 1) limit = 1;
    if (limit > 50) limit = 50;
    for (i = 0; i < ni && i < limit; i++) {
        const Cand* c = &cands[items[i].ci];
        cJSON* r = cJSON_CreateObject();
        if (!r) continue;
        cJSON_AddStringToObject(r, "ref_id", c->ref_id);
        cJSON_AddStringToObject(r, "type", c->type);
        cJSON_AddStringToObject(r, "case_id", c->case_id);
        cJSON_AddStringToObject(r, "case_title", case_title_lookup(cands, n, kc, kn, c->case_id));
        cJSON_AddStringToObject(r, "title", c->title);
        cJSON_AddStringToObject(r, "snippet", c->snippet);
        cJSON_AddNumberToObject(r, "score", items[i].score);
        cJSON_AddStringToObject(r, "reason", items[i].reason);
        cJSON_AddItemToArray(results, r);
        out_count++;
    }

    /* ---- related_cases：只保留候选中真实存在的 case_id，回填真实标题 ---- */
    {
        cJSON* mrel = obj_get(model, "related_cases");
        int cnt = (mrel && cJSON_IsArray(mrel)) ? cJSON_GetArraySize(mrel) : 0;
        RelItem rels[MAX_REL_ITEMS];
        int nr = 0;
        for (i = 0; i < cnt && nr < MAX_REL_ITEMS; i++) {
            cJSON* it = cJSON_GetArrayItem(mrel, i);
            cJSON* jcid;
            const char* cid;
            int j, dup = 0;
            if (!it || !cJSON_IsObject(it)) continue;
            jcid = obj_get(it, "case_id");
            if (!jcid || !cJSON_IsString(jcid) || !jcid->valuestring || !jcid->valuestring[0]) continue;
            cid = jcid->valuestring;
            if (!case_in_candidates(cands, n, cid)) continue; /* 不在候选条目涉及案件内：丢弃 */
            for (j = 0; j < nr; j++) {
                if (strcmp(rels[j].case_id, cid) == 0) { dup = 1; break; }
            }
            if (dup) continue;
            memset(&rels[nr], 0, sizeof(rels[nr]));
            snprintf(rels[nr].case_id, sizeof(rels[nr].case_id), "%s", cid);
            rels[nr].score = score_of(it);
            clip_utf8(rels[nr].reason, sizeof(rels[nr].reason), jstr(it, "reason"), 500);
            nr++;
        }
        if (nr > 1) qsort(rels, (size_t)nr, sizeof(RelItem), cmp_rel_desc);
        for (i = 0; i < nr; i++) {
            cJSON* r = cJSON_CreateObject();
            const char* title = case_title_lookup(cands, n, kc, kn, rels[i].case_id);
            if (!r) continue;
            cJSON_AddStringToObject(r, "case_id", rels[i].case_id);
            cJSON_AddStringToObject(r, "title", title ? title : "");
            cJSON_AddStringToObject(r, "reason", rels[i].reason);
            cJSON_AddNumberToObject(r, "score", rels[i].score);
            cJSON_AddItemToArray(related, r);
        }
    }

    /* ---- filters 规范化：关键词/案件id(白名单真实案件)/类型(白名单) ---- */
    m_filters = obj_get(model, "filters");
    {
        cJSON* kw = norm_str_array(obj_get(m_filters, "keywords"));
        cJSON* cid_arr = cJSON_CreateArray();
        cJSON* typ_arr = cJSON_CreateArray();
        cJSON* src_cid = obj_get(m_filters, "case_ids");
        cJSON* src_typ = obj_get(m_filters, "types");
        int cn = (src_cid && cJSON_IsArray(src_cid)) ? cJSON_GetArraySize(src_cid) : 0;
        int tn = (src_typ && cJSON_IsArray(src_typ)) ? cJSON_GetArraySize(src_typ) : 0;
        if (!kw) kw = cJSON_CreateArray();
        if (!cid_arr) cid_arr = cJSON_CreateArray();
        if (!typ_arr) typ_arr = cJSON_CreateArray();
        for (i = 0; i < cn; i++) {
            cJSON* it = cJSON_GetArrayItem(src_cid, i);
            if (it && cJSON_IsString(it) && it->valuestring && it->valuestring[0] &&
                (case_in_candidates(cands, n, it->valuestring) || case_in_list(kc, kn, it->valuestring))) {
                cJSON* s = cJSON_CreateString(it->valuestring);
                if (s) cJSON_AddItemToArray(cid_arr, s);
            }
        }
        for (i = 0; i < tn; i++) {
            cJSON* it = cJSON_GetArrayItem(src_typ, i);
            if (it && cJSON_IsString(it) && it->valuestring && type_allowed(it->valuestring)) {
                cJSON* s = cJSON_CreateString(it->valuestring);
                if (s) cJSON_AddItemToArray(typ_arr, s);
            }
        }
        cJSON_AddItemToObject(filters, "keywords", kw);
        cJSON_AddItemToObject(filters, "case_ids", cid_arr);
        cJSON_AddItemToObject(filters, "types", typ_arr);
    }

    /* ---- 文本字段 ---- */
    interp = jstr(model, "interpretation");
    summary = jstr(model, "summary");
    if (out_count == 0) {
        /* 模型未选出任何有效库内条目：summary 如实说明，绝不保留编造项 */
        size_t need = strlen(summary) + 320;
        sumbuf = (char*)malloc(need);
        if (sumbuf) {
            if (summary[0]) {
                if (invalid_dropped > 0)
                    snprintf(sumbuf, need, "%s（模型未选出有效库内条目，已丢弃 %d 条不在候选池中的引用）", summary, invalid_dropped);
                else
                    snprintf(sumbuf, need, "%s（模型未选出有效库内条目）", summary);
            } else {
                if (invalid_dropped > 0)
                    snprintf(sumbuf, need, "模型未选出有效库内条目，已丢弃 %d 条不在候选池中的引用。", invalid_dropped);
                else
                    snprintf(sumbuf, need, "模型未选出有效库内条目。");
            }
            summary = sumbuf;
        }
    }
    clar = norm_str_array(obj_get(model, "clarifications"));
    if (!clar) clar = cJSON_CreateArray();

    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "tool", "smart_search");
    cJSON_AddStringToObject(out, "query", query ? query : "");
    cJSON_AddNumberToObject(out, "candidate_count", (double)n);
    cJSON_AddStringToObject(out, "interpretation", interp ? interp : "");
    cJSON_AddItemToObject(out, "filters", filters);
    cJSON_AddItemToObject(out, "results", results);
    cJSON_AddItemToObject(out, "related_cases", related);
    cJSON_AddStringToObject(out, "summary", summary ? summary : "");
    cJSON_AddItemToObject(out, "clarifications", clar);
    cJSON_AddBoolToObject(out, "requires_human_review", 0);

    result = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    free(sumbuf);
    free(items);
    return result;
}

/* ================= 入口 ================= */
char* XzSmartSearch(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* jq = NULL;
    cJSON* jlim = NULL;
    cJSON* jcid = NULL;
    const char* query = NULL;
    const char* req_case_id = "";
    int limit = 10;
    Cand* cands = NULL;
    KCase* kcases = NULL;
    int cand_n = 0, kc_n = 0;
    char eff_case[128] = "";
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
    jq = obj_get(root, "query");
    if (!jq || !cJSON_IsString(jq) || !jq->valuestring || !jq->valuestring[0]) {
        cJSON_Delete(root);
        return err_json("BAD_REQUEST", "缺少 query 字段或内容为空", err, err_cap);
    }
    query = jq->valuestring;
    if (strlen(query) > 4000) {
        cJSON_Delete(root);
        return err_json("BAD_REQUEST", "query 过长（最多 4000 字节）", err, err_cap);
    }
    jlim = obj_get(root, "limit");
    if (jlim && cJSON_IsNumber(jlim)) {
        limit = (int)jlim->valuedouble;
        if (limit < 1) limit = 1;
        if (limit > 50) limit = 50;
    }
    jcid = obj_get(root, "case_id");
    if (jcid && cJSON_IsString(jcid) && jcid->valuestring && jcid->valuestring[0])
        req_case_id = jcid->valuestring;

    /* 1) 只读构建候选池（真实库内条目；不含任何密钥/敏感字段） */
    cands = (Cand*)calloc(MAX_CAND, sizeof(Cand));
    kcases = (KCase*)calloc(MAX_KCASES, sizeof(KCase));
    if (!cands || !kcases) {
        free(cands); free(kcases);
        cJSON_Delete(root);
        return err_json("DB_UNAVAILABLE", "内存不足，无法构建候选池", err, err_cap);
    }
    cand_n = build_candidates(cands, MAX_CAND, kcases, MAX_KCASES, &kc_n, req_case_id, eff_case, (int)sizeof(eff_case));
    if (cand_n < 0) {
        free(cands); free(kcases);
        cJSON_Delete(root);
        return err_json("DB_UNAVAILABLE", "数据库未就绪：无法读取案件/证据/文书/记忆条目", err, err_cap);
    }
    if (cand_n == 0) {
        free(cands); free(kcases);
        cJSON_Delete(root);
        return err_json("DB_EMPTY", "数据库为空：未找到可检索的案件、证据、文书、记忆或线索条目", err, err_cap);
    }
    if (cand_n > MAX_CAND) cand_n = MAX_CAND;
    reorder_bias(cands, cand_n, eff_case[0] ? eff_case : req_case_id);

    /* 2) 模型配置检查：未配置直接透明失败 */
    if (!AiHasDeepSeek()) {
        snprintf(msg, sizeof(msg),
                 "大模型未配置：未配置 DeepSeek API Key，请在设置中配置大模型/DeepSeek 后重试。");
        free(cands); free(kcases);
        cJSON_Delete(root);
        return err_json("LLM_UNAVAILABLE", msg, err, err_cap);
    }

    /* 3) 构造 user prompt：只传 query + 候选列表 JSON（不含本地规则解释） */
    user_prompt = build_user_prompt(query, cands, cand_n);
    if (!user_prompt) {
        free(cands); free(kcases);
        cJSON_Delete(root);
        return err_json("LLM_ERROR", "构造大模型请求失败（内存不足）", err, err_cap);
    }

    /* 4) 同步调用大模型（JSON 模式，role=chat，按案件记用量），max_tokens=2400 */
    model_out = (char*)malloc(MODEL_OUT_CAP);
    if (!model_out) {
        free(user_prompt); free(cands); free(kcases);
        cJSON_Delete(root);
        return err_json("LLM_ERROR", "内存不足", err, err_cap);
    }
    model_out[0] = '\0';
    rc = AiJsonSimpleRoleMax("chat", eff_case[0] ? eff_case : req_case_id, SYS_PROMPT, user_prompt,
                             4096, model_out, MODEL_OUT_CAP, merr, (int)sizeof(merr));
    free(user_prompt);
    if (!rc) {
        if (!AiHasDeepSeek() || strstr(merr, "未配置")) {
            snprintf(msg, sizeof(msg),
                     "大模型未配置：%s（请在设置中配置大模型/DeepSeek 后重试）",
                     merr[0] ? merr : "未配置 DeepSeek API Key");
            free(model_out); free(cands); free(kcases);
            cJSON_Delete(root);
            return err_json("LLM_UNAVAILABLE", msg, err, err_cap);
        }
        snprintf(msg, sizeof(msg),
                 "调用大模型失败：%s（请检查网络连接，并在设置中配置大模型/DeepSeek 后重试）",
                 merr[0] ? merr : "未知错误");
        free(model_out); free(cands); free(kcases);
        cJSON_Delete(root);
        return err_json("LLM_ERROR", msg, err, err_cap);
    }

    /* 5) 解析模型返回（剥离 ```json 代码块/空白后 cJSON_Parse） */
    cleaned = strip_code_fence(model_out);
    if (!cleaned[0]) {
        snprintf(msg, sizeof(msg), "大模型返回内容为空，无法解析为检索结果；请确认大模型/DeepSeek 可用后重试。");
        free(model_out); free(cands); free(kcases);
        cJSON_Delete(root);
        return err_json("LLM_INVALID_JSON", msg, err, err_cap);
    }
    {
        cJSON* parsed = cJSON_Parse(cleaned);
        if (!parsed || !cJSON_IsObject(parsed)) {
            char snip[220] = "";
            if (parsed) cJSON_Delete(parsed);
            clip_utf8(snip, sizeof(snip), cleaned, 180);
            snprintf(msg, sizeof(msg),
                     "大模型返回内容不是合法 JSON 对象，无法解析（可能在输出中被截断或格式不符）；"
                     "请在设置中确认大模型/DeepSeek 可用。返回摘要：%s",
                     snip[0] ? snip : "（空）");
            free(model_out); free(cands); free(kcases);
            cJSON_Delete(root);
            return err_json("LLM_INVALID_JSON", msg, err, err_cap);
        }
        /* 6) C 侧反幻觉校验 + 元信息回填 + 组装响应 */
        result = build_response(query, cands, cand_n, kcases, kc_n, limit, parsed);
        cJSON_Delete(parsed);
    }

    free(model_out);
    free(cands);
    free(kcases);
    cJSON_Delete(root);
    if (!result)
        return err_json("LLM_ERROR", "检索结果序列化失败（内存不足）", err, err_cap);
    return result;
}
