/* xz_patternlink.c - 犀照「跨案相似手法 / 人·物特征碰撞」（C99 / cJSON + ai）
 *
 * 建议 HTTP 接入（主线程 agent_api.c）：POST /pattern/link -> XzPatternLink
 * 入口：char* XzPatternLink(const char* req_json, char* err, int err_cap);
 * 请求：{"case_id":"可选：聚焦案件（id 或案号，保证包含并偏置）","limit":8}
 *
 * 流程：
 *   1) 只读扫描真实 SQLite（DbLock + S.prepare_v2；绝不写库、不读密钥表）：
 *      读取案件（最多 20 个：优先聚焦案 + 最近更新案），每案汇总字段：
 *      case_id（真实主键）、case_no、title、type/status/severity/occurred_at/created_at/summary、
 *      evidence（类型/编号/描述截断）、documents（标题）、persons（姓名/角色，不读证件号）、
 *      properties（名称/类别）、case_memory（标题/内容截断）、memory_items（标题/摘要截断）、
 *      inquiry_clues（线索摘录）。表/列缺失时按 PRAGMA 自适应安全跳过。
 *      候选案件共 0 个 -> DB_EMPTY；<2 个 -> NO_CANDIDATES（不调用模型）。
 *   2) user prompt 为紧凑 JSON {"focus_case_id","limit","cases":[...]}，总字符数 <= 10000
 *      （按 UTF-8 字符均分预算，低优先级字段先裁剪）。
 *   3) 调用 AiJsonSimpleRoleMax("chat", 聚焦 id, system, user, 4096, out, 64KB, ...)；
 *      失败透明：LLM_UNAVAILABLE / LLM_INVALID_JSON / LLM_ERROR，不降级规则假装成功。
 *   4) C 侧反幻觉校验：剥离 ```json 围栏后解析；pairs 只保留 a/b_case_id 均逐字存在于
 *      候选案件且 a!=b 的对；按 id 字典序规范化 a/b（对称对去重，保留一次、取较高分）；
 *      score clamp 0~1；按 score 降序截断 limit(<=12)；回填真实 a/b 案号与标题；
 *      shared_features / differences 去重截断（<=8）；notes 保留（去重截断）；
 *      强制 requires_human_review=true。
 *
 * 兼容：C99 / OHOS clang（不出现多字节字符常量；仅普通 UTF-8 字符串字面量）。 */

#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "db.h"
#include "cJSON.h"
#include "ai.h"
#include "xz_patternlink.h"

#define MODEL_OUT_CAP       (64 * 1024)
#define MSG_CAP             1024
#define MAX_CASES           20
#define PROMPT_USABLE_CHARS 9000     /* 为 JSON 外层结构预留 1000 字符，总量 <= 10000 */
#define MAX_PAIRS           12
#define MAX_RAW_PAIRS       64
#define MAX_LIST            8        /* shared_features / differences 每对最多 8 条 */
#define NOTE_MAX            10

/* 单个案件摘要（字段均按 UTF-8 边界截断） */
typedef struct {
    char id[128];
    char case_no[96];
    char title[192];
    char type[64];
    char status[64];
    char severity[32];
    char occurred[40];
    char created[32];
    char summary[640];
    char evidence[1600];
    char documents[700];
    char persons[500];
    char props[500];
    char memories[1600];
    char clues[400];
} PLinkCase;

/* 规范化后的案对 */
typedef struct {
    int ai;                 /* 候选下标（规范化后 a 的 id 字典序较小） */
    int bi;
    char aid[128];
    char bid[128];
    double score;
    int nshared;
    char shared[MAX_LIST][160];
    int ndiffs;
    char diffs[MAX_LIST][160];
    char reason[600];
} PairItem;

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
    cJSON_AddStringToObject(r, "tool", "pattern_link");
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

/* UTF-8 字符数（按首字节计数） */
static int u8_chars(const char* s) {
    int n = 0;
    if (!s) return 0;
    while (*s) {
        unsigned char c = (unsigned char)*s;
        if ((c & 0xC0) != 0x80) n++;
        s++;
    }
    return n;
}

/* 按字节上限安全截断（不切坏汉字），控制字符替换为空格 */
static void clip_utf8(char* dst, size_t cap, const char* src, size_t max_bytes) {
    size_t i = 0, j = 0;
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src) return;
    if (max_bytes > cap - 1) max_bytes = cap - 1;
    while (src[i] && j < max_bytes) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x20 || c == 0x7f) { dst[j++] = ' '; i++; continue; }
        if (c < 0x80) { dst[j++] = (char)c; i++; continue; }
        {
            size_t need = 0, k;
            int ok = 1;
            if ((c & 0xE0) == 0xC0) need = 2;
            else if ((c & 0xF0) == 0xE0) need = 3;
            else if ((c & 0xF8) == 0xF0) need = 4;
            else { i++; continue; }
            if (j + need > max_bytes) break;
            for (k = 1; k < need; k++) {
                unsigned char cc = (unsigned char)src[i + k];
                if (cc == 0 || (cc & 0xC0) != 0x80) { ok = 0; break; }
            }
            if (!ok) { i++; continue; }
            memcpy(dst + j, src + i, need);
            j += need;
            i += need;
        }
    }
    dst[j] = '\0';
}

/* 按字符数安全截断（UTF-8 字符） */
static void clip_chars(char* dst, size_t cap, const char* src, int max_chars) {
    size_t i = 0, j = 0;
    int cnt = 0;
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src || max_chars <= 0) return;
    while (src[i] && j + 1 < cap) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x20 || c == 0x7f) {
            if (cnt >= max_chars) break;
            dst[j++] = ' '; i++; cnt++; continue;
        }
        if (c < 0x80) {
            if (cnt >= max_chars) break;
            dst[j++] = (char)c; i++; cnt++; continue;
        }
        {
            size_t need = 0, k;
            int ok = 1;
            if ((c & 0xE0) == 0xC0) need = 2;
            else if ((c & 0xF0) == 0xE0) need = 3;
            else if ((c & 0xF8) == 0xF0) need = 4;
            else { i++; continue; }
            if (cnt >= max_chars) break;
            if (j + need >= cap) break;
            for (k = 1; k < need; k++) {
                unsigned char cc = (unsigned char)src[i + k];
                if (cc == 0 || (cc & 0xC0) != 0x80) { ok = 0; break; }
            }
            if (!ok) { i++; continue; }
            memcpy(dst + j, src + i, need);
            j += need; i += need; cnt++;
        }
    }
    dst[j] = '\0';
}

static void sappend(char* dst, size_t cap, const char* s) {
    size_t n;
    if (!dst || cap == 0 || !s || !s[0]) return;
    n = strlen(dst);
    if (n + 1 >= cap) return;
    snprintf(dst + n, cap - n, "%s", s);
}

static const char* txt_col(sqlite3_stmt* st, int idx) {
    const unsigned char* v = S.column_text(st, idx);
    return v ? (const char*)v : "";
}

/* ================= DB 只读辅助（调用方持有 DbLock） ================= */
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

/* ================= 单案明细汇总 ================= */
static void load_case_details_locked(PLinkCase* c) {
    sqlite3_stmt* st = NULL;
    char sql[512];
    char item[420];
    char tmp[520];

    /* 1) evidence：类型/编号/描述（描述截断），最近 6 条 */
    if (table_exists_locked("evidence") && col_exists_locked("evidence", "case_id") &&
        col_exists_locked("evidence", "description")) {
        int ht = col_exists_locked("evidence", "type");
        int hc = col_exists_locked("evidence", "code");
        snprintf(sql, sizeof(sql),
                 "SELECT %s, %s, COALESCE(description,'') FROM evidence WHERE case_id=? ORDER BY rowid DESC LIMIT 6",
                 ht ? "COALESCE(type,'')" : "''", hc ? "COALESCE(code,'')" : "''");
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, c->id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                const char* typ = txt_col(st, 0);
                const char* code = txt_col(st, 1);
                const char* desc = txt_col(st, 2);
                item[0] = '\0';
                if (typ[0]) sappend(item, sizeof(item), typ);
                if (code[0]) {
                    if (item[0]) sappend(item, sizeof(item), "·");
                    sappend(item, sizeof(item), code);
                }
                if (desc[0]) {
                    char d[240];
                    clip_chars(d, sizeof(d), desc, 64);
                    if (item[0] && d[0]) snprintf(tmp, sizeof(tmp), "%s：%s", item, d);
                    else snprintf(tmp, sizeof(tmp), "%s", d[0] ? d : item);
                    clip_chars(item, sizeof(item), tmp, 92);
                }
                if (!item[0]) continue;
                if (c->evidence[0]) sappend(c->evidence, sizeof(c->evidence), "；");
                sappend(c->evidence, sizeof(c->evidence), item);
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 2) documents：文书标题，最近 6 条 */
    if (table_exists_locked("documents") && col_exists_locked("documents", "case_id") &&
        col_exists_locked("documents", "title")) {
        int htt = col_exists_locked("documents", "type");
        snprintf(sql, sizeof(sql),
                 "SELECT COALESCE(title,''), %s FROM documents WHERE case_id=? ORDER BY rowid DESC LIMIT 6",
                 htt ? "COALESCE(type,'')" : "''");
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, c->id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                const char* title = txt_col(st, 0);
                const char* typ = txt_col(st, 1);
                if (!title[0]) continue;
                clip_chars(item, sizeof(item), title, 44);
                (void)typ;
                if (c->documents[0]) sappend(c->documents, sizeof(c->documents), "；");
                sappend(c->documents, sizeof(c->documents), item);
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 3) persons：关联人员姓名/角色（不读取证件号等敏感字段），最多 5 人 */
    if (table_exists_locked("case_persons") && table_exists_locked("persons") &&
        col_exists_locked("case_persons", "case_id") && col_exists_locked("case_persons", "person_id") &&
        col_exists_locked("persons", "id") && col_exists_locked("persons", "name")) {
        int hr = col_exists_locked("case_persons", "role");
        snprintf(sql, sizeof(sql),
                 "SELECT COALESCE(p.name,''), %s FROM case_persons cp JOIN persons p ON p.id=cp.person_id "
                 "WHERE cp.case_id=? ORDER BY cp.rowid LIMIT 5",
                 hr ? "COALESCE(cp.role,'')" : "''");
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, c->id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                const char* name = txt_col(st, 0);
                const char* role = txt_col(st, 1);
                char nm[80], rl[64];
                if (!name[0] && !role[0]) continue;
                clip_chars(nm, sizeof(nm), name, 18);
                clip_chars(rl, sizeof(rl), role, 14);
                if (nm[0] && rl[0]) snprintf(item, sizeof(item), "%s（%s）", nm, rl);
                else snprintf(item, sizeof(item), "%s%s", nm, rl);
                if (c->persons[0]) sappend(c->persons, sizeof(c->persons), "、");
                sappend(c->persons, sizeof(c->persons), item);
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 4) properties：涉案财物名称/类别，最多 5 项 */
    if (table_exists_locked("properties") && col_exists_locked("properties", "case_id") &&
        col_exists_locked("properties", "name")) {
        int hc = col_exists_locked("properties", "category");
        snprintf(sql, sizeof(sql),
                 "SELECT COALESCE(name,''), %s FROM properties WHERE case_id=? ORDER BY rowid LIMIT 5",
                 hc ? "COALESCE(category,'')" : "''");
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, c->id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                const char* name = txt_col(st, 0);
                const char* cat = txt_col(st, 1);
                char nm[96], ct[48];
                if (!name[0] && !cat[0]) continue;
                clip_chars(nm, sizeof(nm), name, 20);
                clip_chars(ct, sizeof(ct), cat, 12);
                if (nm[0] && ct[0]) snprintf(item, sizeof(item), "%s（%s）", nm, ct);
                else snprintf(item, sizeof(item), "%s%s", nm, ct);
                if (c->props[0]) sappend(c->props, sizeof(c->props), "、");
                sappend(c->props, sizeof(c->props), item);
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 5) case_memory：案件记忆摘要（标题：内容截断），最近 5 条 */
    if (table_exists_locked("case_memory") && col_exists_locked("case_memory", "case_id")) {
        int ht = col_exists_locked("case_memory", "title");
        int hc = col_exists_locked("case_memory", "content");
        if (ht || hc) {
            snprintf(sql, sizeof(sql),
                     "SELECT %s, %s FROM case_memory WHERE case_id=? ORDER BY rowid DESC LIMIT 5",
                     ht ? "COALESCE(title,'')" : "''", hc ? "COALESCE(content,'')" : "''");
            if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, c->id, -1, SQLITE_TRANSIENT);
                while (S.step(st) == SQLITE_ROW) {
                    const char* title = txt_col(st, 0);
                    const char* content = txt_col(st, 1);
                    char t1[150], c1[240];
                    if (!title[0] && !content[0]) continue;
                    clip_chars(t1, sizeof(t1), title, 24);
                    clip_chars(c1, sizeof(c1), content, 74);
                    if (t1[0] && c1[0]) snprintf(item, sizeof(item), "%s：%s", t1, c1);
                    else snprintf(item, sizeof(item), "%s%s", t1, c1);
                    clip_chars(item, sizeof(item), item, 96);
                    if (c->memories[0]) sappend(c->memories, sizeof(c->memories), "；");
                    sappend(c->memories, sizeof(c->memories), item);
                }
                S.finalize(st);
                st = NULL;
            }
        }
    }

    /* 6) memory_items（active）：标题/摘要截断，最近 4 条 */
    if (table_exists_locked("memory_items") && col_exists_locked("memory_items", "case_id")) {
        int ht = col_exists_locked("memory_items", "title");
        int hs = col_exists_locked("memory_items", "summary");
        int hst = col_exists_locked("memory_items", "status");
        if (ht || hs) {
            snprintf(sql, sizeof(sql),
                     "SELECT %s, %s FROM memory_items WHERE case_id=?%s ORDER BY rowid DESC LIMIT 4",
                     ht ? "COALESCE(title,'')" : "''", hs ? "COALESCE(summary,'')" : "''",
                     hst ? " AND COALESCE(status,'active')='active'" : "");
            if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, c->id, -1, SQLITE_TRANSIENT);
                while (S.step(st) == SQLITE_ROW) {
                    const char* title = txt_col(st, 0);
                    const char* summary = txt_col(st, 1);
                    char t1[150], s1[240];
                    if (!title[0] && !summary[0]) continue;
                    clip_chars(t1, sizeof(t1), title, 22);
                    clip_chars(s1, sizeof(s1), summary, 60);
                    if (t1[0] && s1[0] && strcmp(t1, s1) != 0) snprintf(item, sizeof(item), "%s：%s", t1, s1);
                    else snprintf(item, sizeof(item), "%s%s", t1, s1);
                    clip_chars(item, sizeof(item), item, 80);
                    if (c->memories[0]) sappend(c->memories, sizeof(c->memories), "；");
                    sappend(c->memories, sizeof(c->memories), item);
                }
                S.finalize(st);
                st = NULL;
            }
        }
    }

    /* 7) inquiry_clues：询问线索摘录（表可能为空/列不固定），最多 4 条 */
    if (table_exists_locked("inquiry_clues") && col_exists_locked("inquiry_clues", "case_id")) {
        int hl = col_exists_locked("inquiry_clues", "label");
        int hk = col_exists_locked("inquiry_clues", "kind");
        int hp = col_exists_locked("inquiry_clues", "payload");
        if (hl || hk) {
            snprintf(sql, sizeof(sql),
                     "SELECT %s, %s, %s FROM inquiry_clues WHERE case_id=? ORDER BY rowid DESC LIMIT 4",
                     hl ? "COALESCE(label,'')" : "''", hk ? "COALESCE(kind,'')" : "''",
                     hp ? "COALESCE(payload,'')" : "''");
            if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, c->id, -1, SQLITE_TRANSIENT);
                while (S.step(st) == SQLITE_ROW) {
                    const char* label = txt_col(st, 0);
                    const char* kind = txt_col(st, 1);
                    const char* payload = txt_col(st, 2);
                    char l1[90], k1[48], p1[140];
                    if (!label[0] && !kind[0] && !payload[0]) continue;
                    clip_chars(l1, sizeof(l1), label, 20);
                    clip_chars(k1, sizeof(k1), kind, 12);
                    clip_chars(p1, sizeof(p1), payload, 44);
                    item[0] = '\0';
                    if (l1[0]) sappend(item, sizeof(item), l1);
                    else if (k1[0]) sappend(item, sizeof(item), k1);
                    if (p1[0] && strcmp(p1, "null") != 0 && strcmp(p1, "\"\"") != 0) {
                        if (item[0]) sappend(item, sizeof(item), "：");
                        sappend(item, sizeof(item), p1);
                    }
                    if (!item[0]) continue;
                    if (c->clues[0]) sappend(c->clues, sizeof(c->clues), "；");
                    sappend(c->clues, sizeof(c->clues), item);
                }
                S.finalize(st);
                st = NULL;
            }
        }
    }
}

/* ================= 案件候选读取（只读，调用方持有 DbLock） ================= */
static void scomma(char* dst, size_t cap, const char* expr) {
    if (dst[0]) sappend(dst, cap, ",");
    sappend(dst, cap, expr);
}

static void cases_select_cols(char* cols, size_t cap) {
    cols[0] = '\0';
    scomma(cols, cap, "COALESCE(id,'')");
    scomma(cols, cap, col_exists_locked("cases", "case_no") ? "COALESCE(case_no,'')" : "''");
    scomma(cols, cap, col_exists_locked("cases", "title") ? "COALESCE(title,'')" : "''");
    scomma(cols, cap, col_exists_locked("cases", "type") ? "COALESCE(type,'')" : "''");
    scomma(cols, cap, col_exists_locked("cases", "status") ? "COALESCE(status,'')" : "''");
    scomma(cols, cap, col_exists_locked("cases", "severity") ? "COALESCE(severity,'')" : "''");
    scomma(cols, cap, col_exists_locked("cases", "summary") ? "COALESCE(summary,'')" : "''");
    scomma(cols, cap, col_exists_locked("cases", "occurred_at") ? "COALESCE(occurred_at,'')" : "''");
    scomma(cols, cap, col_exists_locked("cases", "created_at") ? "COALESCE(created_at,'')" : "''");
}

static void add_case_row(PLinkCase* arr, int* n, int max, sqlite3_stmt* st, int load_detail) {
    const char* id = txt_col(st, 0);
    PLinkCase* c;
    int i;
    if (!id || !id[0] || *n >= max) return;
    for (i = 0; i < *n; i++) {
        if (strcmp(arr[i].id, id) == 0) return; /* 去重 */
    }
    c = &arr[*n];
    memset(c, 0, sizeof(*c));
    snprintf(c->id, sizeof(c->id), "%s", id);
    clip_chars(c->case_no, sizeof(c->case_no), txt_col(st, 1), 40);
    clip_chars(c->title, sizeof(c->title), txt_col(st, 2), 64);
    if (!c->title[0]) snprintf(c->title, sizeof(c->title), "%s", c->case_no[0] ? c->case_no : c->id);
    clip_chars(c->type, sizeof(c->type), txt_col(st, 3), 24);
    clip_chars(c->status, sizeof(c->status), txt_col(st, 4), 24);
    clip_chars(c->severity, sizeof(c->severity), txt_col(st, 5), 16);
    clip_utf8(c->summary, sizeof(c->summary), txt_col(st, 6), 360);
    clip_chars(c->occurred, sizeof(c->occurred), txt_col(st, 7), 20);
    clip_chars(c->created, sizeof(c->created), txt_col(st, 8), 20);
    (*n)++;
    if (load_detail) load_case_details_locked(c);
}

/* 读取案件候选：优先聚焦案（id 或案号，保证包含），其余按最近更新排序，最多 max 个。
 * 返回候选数；调用方需已持有 DbLock。 */
static int load_cases_locked(PLinkCase* arr, int max, const char* req_case,
                             char* eff_focus, int focus_cap) {
    sqlite3_stmt* st = NULL;
    char cols[384];
    char sql[768];
    char order[160];
    int n = 0;

    if (eff_focus && focus_cap > 0) eff_focus[0] = '\0';
    if (!g_db || max <= 0) return 0;
    if (!table_exists_locked("cases") || !col_exists_locked("cases", "id")) return 0;

    cases_select_cols(cols, sizeof(cols));
    if (col_exists_locked("cases", "occurred_at") && col_exists_locked("cases", "created_at"))
        snprintf(order, sizeof(order), "COALESCE(NULLIF(occurred_at,''), created_at) DESC, id");
    else if (col_exists_locked("cases", "created_at"))
        snprintf(order, sizeof(order), "created_at DESC, id");
    else
        snprintf(order, sizeof(order), "rowid DESC");

    /* 1) 解析聚焦案（id 或案号）并优先加入 */
    if (req_case && req_case[0] && col_exists_locked("cases", "case_no")) {
        if (S.prepare_v2(g_db, "SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, req_case, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, req_case, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                const char* v = txt_col(st, 0);
                if (v && v[0] && eff_focus && focus_cap > 0) snprintf(eff_focus, (size_t)focus_cap, "%s", v);
            }
            S.finalize(st);
            st = NULL;
        }
    } else if (req_case && req_case[0] && eff_focus && focus_cap > 0) {
        snprintf(eff_focus, (size_t)focus_cap, "%s", req_case);
    }
    if (eff_focus && eff_focus[0]) {
        snprintf(sql, sizeof(sql), "SELECT %s FROM cases WHERE id=? LIMIT 1", cols);
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, eff_focus, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) add_case_row(arr, &n, max, st, 1);
            S.finalize(st);
            st = NULL;
        }
        if (n == 0 && eff_focus && focus_cap > 0) eff_focus[0] = '\0';
    }

    /* 2) 其余案件按最近更新排序补齐 */
    if (n < max) {
        if (eff_focus && eff_focus[0]) {
            snprintf(sql, sizeof(sql), "SELECT %s FROM cases WHERE id<>? ORDER BY %s LIMIT %d", cols, order, max);
            if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, eff_focus, -1, SQLITE_TRANSIENT);
                while (n < max && S.step(st) == SQLITE_ROW) add_case_row(arr, &n, max, st, 1);
                S.finalize(st);
                st = NULL;
            }
        } else {
            snprintf(sql, sizeof(sql), "SELECT %s FROM cases ORDER BY %s LIMIT %d", cols, order, max);
            if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
                while (n < max && S.step(st) == SQLITE_ROW) add_case_row(arr, &n, max, st, 1);
                S.finalize(st);
                st = NULL;
            }
        }
    }
    return n;
}

/* ================= 提示词 ================= */
static const char* const SYS_PROMPT =
    "你是「犀照」跨案串并研判助手（仅作办案辅助，所有结论必须由办案人员人工复核）。\n"
    "你会收到一份 JSON：focus_case_id（可选：需要重点关注的案件 id，可能为空字符串）、limit（最多输出的案对数）、cases（真实案件摘要列表）。\n"
    "每个案件摘要包含 case_id（真实案件 id）、case_no、title、type、status、summary，以及 evidence（证据）、documents（文书标题）、persons（人员）、properties（财物）、memories（记忆）、clues（线索）等字段；部分案件可能缺少某些字段。\n"
    "\n"
    "你的任务：\n"
    "1. 只在给定的 cases 之间两两比较，找出 2 个及以上案件之间的作案手法/特征相似点，例如：侵入方式、作案工具、时间规律、目标物/财物类型、地点类型、涉案人员特征、联系方式、车牌、物品特征、监控或痕迹特征等。\n"
    "2. 若 focus_case_id 非空且存在于 cases 中，优先评估包含该案件的案对；也可以给出其他案件之间的相似案对。\n"
    "3. 每一对输出：a_case_id、b_case_id（必须逐字复制自 cases 中的 case_id）、score（0.0-1.0 的相似度，越高越相似）、shared_features（至少 1 条共享手法/特征）、differences（差异点数组，可为空数组）、reason（中文依据，必须引用摘要中的具体内容）。\n"
    "4. pairs 按 score 从高到低排序，最多输出 limit 对（最多 12 对）。\n"
    "5. summary 用中文总述本次跨案碰撞的主要发现；notes 记录数据缺口、无法判断之处或需人工核实事项（数组）。\n"
    "\n"
    "硬性约束（必须遵守，违反即无效）：\n"
    "- 只能使用 cases 中真实出现的 case_id；严禁编造案件 id、案号、姓名、电话、车牌、证据、财物或任何摘要中没有的信息。\n"
    "- 同一个案件不得与自身配对（a_case_id 不得等于 b_case_id）；同一对案件只输出一次。\n"
    "- 不得把候选数据以外的推测写成事实；shared_features 与 reason 必须能在给定摘要中找到依据。\n"
    "- 如果没有发现足够相似的手法，pairs 返回空数组 []，不得为凑数而编造相似，并在 summary 中如实说明。\n"
    "- 只输出严格 JSON，紧凑输出（不要缩进、不要换行、不要 Markdown 代码块）；不要输出任何分析、思考过程或 JSON 以外的文字；直接以 { 开头。\n"
    "\n"
    "输出 schema：\n"
    "{\"summary\":\"总述\",\"pairs\":[{\"a_case_id\":\"候选案件id\",\"b_case_id\":\"候选案件id\",\"score\":0.0,\"shared_features\":[\"共享手法/特征\"],\"differences\":[\"差异\"],\"reason\":\"中文依据（引用摘要内容）\"}],\"notes\":[\"数据缺口等\"]}\n";

static int json_chars(cJSON* o) {
    char* s = cJSON_PrintUnformatted(o);
    int n;
    if (!s) return 0;
    n = u8_chars(s);
    cJSON_free(s);
    return n;
}

static void add_opt_base(cJSON* o, const char* key, const char* val, int max_chars) {
    char tmp[256];
    if (!val || !val[0]) return;
    clip_chars(tmp, sizeof(tmp), val, max_chars);
    if (!tmp[0]) return;
    cJSON_AddStringToObject(o, key, tmp);
}

static void add_budget_field(cJSON* o, int* cur, int share, const char* key,
                             const char* val, int max_chars) {
    char tmp[2048];
    int rem = share - (*cur) - ((int)strlen(key) + 10);
    int mc;
    if (!val || !val[0] || rem < 16) return;
    mc = rem - 2;
    if (mc > max_chars) mc = max_chars;
    if (mc < 6) return;
    clip_chars(tmp, sizeof(tmp), val, mc);
    if (!tmp[0]) return;
    cJSON_AddStringToObject(o, key, tmp);
    *cur = json_chars(o);
}

/* 构造 user prompt（紧凑 JSON，总字符数 <= 10000） */
static char* build_user_prompt(const PLinkCase* cs, int n, const char* focus, int limit) {
    cJSON* root = cJSON_CreateObject();
    cJSON* arr;
    char* s;
    int i, used = 0;
    if (!root) return NULL;
    cJSON_AddStringToObject(root, "focus_case_id", focus ? focus : "");
    cJSON_AddNumberToObject(root, "limit", (double)limit);
    arr = cJSON_CreateArray();
    if (!arr) { cJSON_Delete(root); return NULL; }
    cJSON_AddItemToObject(root, "cases", arr);

    for (i = 0; i < n; i++) {
        const PLinkCase* c = &cs[i];
        int left = n - i;
        int share = (PROMPT_USABLE_CHARS - used) / (left > 0 ? left : 1);
        int cur;
        int rem;
        cJSON* o = cJSON_CreateObject();
        if (!o) break;
        if (share > 2400) share = 2400;
        if (share < 260) share = 260;
        cJSON_AddStringToObject(o, "case_id", c->id);
        cJSON_AddStringToObject(o, "case_no", c->case_no);
        add_opt_base(o, "title", c->title, 48);
        add_opt_base(o, "type", c->type, 20);
        add_opt_base(o, "status", c->status, 20);
        add_opt_base(o, "severity", c->severity, 14);
        add_opt_base(o, "occurred_at", c->occurred, 20);
        add_opt_base(o, "created_at", c->created, 20);
        cur = json_chars(o);
        /* 基础字段超出份额时，按低优先级依次剔除（case_id 恒保留） */
        if (cur > share) { cJSON_DeleteItemFromObjectCaseSensitive(o, "created_at"); cur = json_chars(o); }
        if (cur > share) { cJSON_DeleteItemFromObjectCaseSensitive(o, "severity"); cur = json_chars(o); }
        if (cur > share) { cJSON_DeleteItemFromObjectCaseSensitive(o, "occurred_at"); cur = json_chars(o); }
        if (cur > share) { cJSON_DeleteItemFromObjectCaseSensitive(o, "type"); cur = json_chars(o); }
        if (cur > share) { cJSON_DeleteItemFromObjectCaseSensitive(o, "status"); cur = json_chars(o); }
        if (cur > share) { cJSON_DeleteItemFromObjectCaseSensitive(o, "case_no"); cur = json_chars(o); }
        if (cur > share) { cJSON_DeleteItemFromObjectCaseSensitive(o, "title"); cur = json_chars(o); }

        rem = share - cur - 14;
        if (rem >= 24 && c->summary[0]) {
            char stmp[640];
            int mc = rem - 2;
            if (mc > 160) mc = 160;
            clip_chars(stmp, sizeof(stmp), c->summary, mc);
            if (stmp[0]) {
                cJSON_AddStringToObject(o, "summary", stmp);
                cur = json_chars(o);
            }
        }
        add_budget_field(o, &cur, share, "evidence", c->evidence, 220);
        add_budget_field(o, &cur, share, "documents", c->documents, 110);
        add_budget_field(o, &cur, share, "persons", c->persons, 70);
        add_budget_field(o, &cur, share, "properties", c->props, 70);
        add_budget_field(o, &cur, share, "memories", c->memories, 190);
        add_budget_field(o, &cur, share, "clues", c->clues, 90);
        cJSON_AddItemToArray(arr, o);
        used += cur + 1;
    }
    s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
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

static int find_case(const PLinkCase* cs, int n, const char* id) {
    int i;
    if (!cs || !id || !id[0]) return -1;
    for (i = 0; i < n; i++) {
        if (strcmp(cs[i].id, id) == 0) return i;
    }
    return -1;
}

/* 字符串数组规范化：去空、去控制字符、按字节截断、去重、最多 max_items 条 */
static int norm_list(cJSON* it, const char* key, char dst[][160], int max_items, int max_bytes) {
    cJSON* a = obj_get(it, key);
    int cnt = (a && cJSON_IsArray(a)) ? cJSON_GetArraySize(a) : 0;
    int added = 0, i, j;
    for (i = 0; i < cnt && added < max_items; i++) {
        cJSON* e = cJSON_GetArrayItem(a, i);
        char buf[160];
        char* t;
        int dup = 0;
        if (!e || !cJSON_IsString(e) || !e->valuestring || !e->valuestring[0]) continue;
        clip_utf8(buf, sizeof(buf), e->valuestring, (size_t)max_bytes);
        t = trim_ws(buf);
        if (!t[0]) continue;
        if (t != buf) memmove(buf, t, strlen(t) + 1);
        buf[sizeof(buf) - 1] = '\0';
        for (j = 0; j < added; j++) {
            if (strcmp(dst[j], buf) == 0) { dup = 1; break; }
        }
        if (dup) continue;
        memcpy(dst[added], buf, sizeof(buf));
        added++;
    }
    return added;
}

static int cmp_pair_desc(const void* x, const void* y) {
    const PairItem* a = (const PairItem*)x;
    const PairItem* b = (const PairItem*)y;
    int r;
    if (a->score < b->score) return 1;
    if (a->score > b->score) return -1;
    r = strcmp(a->aid, b->aid);
    if (r != 0) return r;
    return strcmp(a->bid, b->bid);
}

/* 校验并组装成功响应 */
static char* build_response(const PLinkCase* cs, int n, int limit, cJSON* model) {
    cJSON* out = cJSON_CreateObject();
    cJSON* pairs = cJSON_CreateArray();
    cJSON* notes = cJSON_CreateArray();
    PairItem* arr;
    int np = 0, invalid_dropped = 0, dup_dropped = 0;
    int out_count = 0, i, j;
    char summary[1200];
    char* result;
    char note_seen[NOTE_MAX][240];
    int note_n = 0;

    if (!out || !pairs || !notes) {
        if (out) cJSON_Delete(out);
        if (pairs) cJSON_Delete(pairs);
        if (notes) cJSON_Delete(notes);
        return NULL;
    }
    arr = (PairItem*)calloc(MAX_RAW_PAIRS, sizeof(PairItem));
    if (!arr) { cJSON_Delete(out); cJSON_Delete(pairs); cJSON_Delete(notes); return NULL; }

    /* ---- pairs：只保留 a/b 均存在于候选案件且 a!=b，对称去重（保留一次、取较高分） ---- */
    {
        cJSON* mpairs = obj_get(model, "pairs");
        int cnt = (mpairs && cJSON_IsArray(mpairs)) ? cJSON_GetArraySize(mpairs) : 0;
        for (i = 0; i < cnt; i++) {
            cJSON* it = cJSON_GetArrayItem(mpairs, i);
            const char* a;
            const char* b;
            int ia, ib, lo, hi, found = -1;
            double sc;
            char lo_id[128], hi_id[128];
            if (!it || !cJSON_IsObject(it)) continue;
            a = jstr(it, "a_case_id");
            b = jstr(it, "b_case_id");
            if (!a[0] || !b[0]) { invalid_dropped++; continue; }
            if (strcmp(a, b) == 0) { invalid_dropped++; continue; }       /* 同案自配：丢弃 */
            ia = find_case(cs, n, a);
            ib = find_case(cs, n, b);
            if (ia < 0 || ib < 0) { invalid_dropped++; continue; }        /* 编造/非候选案件 id：丢弃 */
            if (strcmp(cs[ia].id, cs[ib].id) <= 0) {
                lo = ia; hi = ib;
            } else {
                lo = ib; hi = ia;
            }
            /* a/b 排序规范化：按真实 id 字典序确定顺序 */
            snprintf(lo_id, sizeof(lo_id), "%s", cs[lo].id);
            snprintf(hi_id, sizeof(hi_id), "%s", cs[hi].id);
            sc = score_of(it);
            for (j = 0; j < np; j++) {
                if (strcmp(arr[j].aid, lo_id) == 0 && strcmp(arr[j].bid, hi_id) == 0) { found = j; break; }
            }
            if (found >= 0) {
                dup_dropped++;
                if (sc <= arr[found].score) continue; /* 对称重复：保留较高分的一条 */
            } else {
                if (np >= MAX_RAW_PAIRS) { dup_dropped++; continue; }
                found = np++;
                memset(&arr[found], 0, sizeof(PairItem));
                arr[found].ai = lo;
                arr[found].bi = hi;
                snprintf(arr[found].aid, sizeof(arr[found].aid), "%s", lo_id);
                snprintf(arr[found].bid, sizeof(arr[found].bid), "%s", hi_id);
            }
            arr[found].score = sc;
            clip_utf8(arr[found].reason, sizeof(arr[found].reason), jstr(it, "reason"), 560);
            arr[found].nshared = norm_list(it, "shared_features", arr[found].shared, MAX_LIST, 150);
            arr[found].ndiffs = norm_list(it, "differences", arr[found].diffs, MAX_LIST, 150);
        }
    }
    if (np > 1) qsort(arr, (size_t)np, sizeof(PairItem), cmp_pair_desc);
    if (limit < 1) limit = 1;
    if (limit > MAX_PAIRS) limit = MAX_PAIRS;

    for (i = 0; i < np && out_count < limit; i++) {
        const PLinkCase* ca = &cs[arr[i].ai];
        const PLinkCase* cb = &cs[arr[i].bi];
        cJSON* r = cJSON_CreateObject();
        cJSON* sf;
        cJSON* df;
        int k;
        if (!r) continue;
        cJSON_AddStringToObject(r, "a_case_id", ca->id);
        cJSON_AddStringToObject(r, "a_case_no", ca->case_no);
        cJSON_AddStringToObject(r, "a_case_title", ca->title);
        cJSON_AddStringToObject(r, "b_case_id", cb->id);
        cJSON_AddStringToObject(r, "b_case_no", cb->case_no);
        cJSON_AddStringToObject(r, "b_case_title", cb->title);
        cJSON_AddNumberToObject(r, "score", arr[i].score);
        sf = cJSON_CreateArray();
        for (k = 0; k < arr[i].nshared; k++) {
            cJSON* s = cJSON_CreateString(arr[i].shared[k]);
            if (s) cJSON_AddItemToArray(sf, s);
        }
        df = cJSON_CreateArray();
        for (k = 0; k < arr[i].ndiffs; k++) {
            cJSON* s = cJSON_CreateString(arr[i].diffs[k]);
            if (s) cJSON_AddItemToArray(df, s);
        }
        cJSON_AddItemToObject(r, "shared_features", sf);
        cJSON_AddItemToObject(r, "differences", df);
        cJSON_AddStringToObject(r, "reason", arr[i].reason);
        cJSON_AddItemToArray(pairs, r);
        out_count++;
    }

    /* ---- summary：总述；无案对且模型未给总述时如实说明 ---- */
    clip_utf8(summary, sizeof(summary), jstr(model, "summary"), 1000);
    if (!summary[0] && out_count == 0)
        snprintf(summary, sizeof(summary), "%s", "模型未发现足够相似手法。");

    /* ---- notes：保留模型 notes（去重截断），并透明补充被丢弃的无效案对数量 ---- */
    {
        cJSON* mn = obj_get(model, "notes");
        int cnt = (mn && cJSON_IsArray(mn)) ? cJSON_GetArraySize(mn) : 0;
        for (i = 0; i < cnt && note_n < NOTE_MAX; i++) {
            cJSON* it = cJSON_GetArrayItem(mn, i);
            char buf[240];
            char* t;
            int dup = 0;
            if (!it || !cJSON_IsString(it) || !it->valuestring || !it->valuestring[0]) continue;
            clip_utf8(buf, sizeof(buf), it->valuestring, 180);
            t = trim_ws(buf);
            if (!t[0]) continue;
            if (t != buf) memmove(buf, t, strlen(t) + 1);
            for (j = 0; j < note_n; j++) {
                if (strcmp(note_seen[j], buf) == 0) { dup = 1; break; }
            }
            if (dup) continue;
            memcpy(note_seen[note_n], buf, sizeof(buf));
            {
                cJSON* s = cJSON_CreateString(buf);
                if (s) { cJSON_AddItemToArray(notes, s); }
            }
            note_n++;
        }
        if (invalid_dropped + dup_dropped > 0) {
            char nb[240];
            snprintf(nb, sizeof(nb),
                     "已丢弃 %d 条无效或重复的案对引用（非候选案件 id、同案自配或对称重复），仅保留库内真实案件对。",
                     invalid_dropped + dup_dropped);
            {
                cJSON* s = cJSON_CreateString(nb);
                if (s) cJSON_AddItemToArray(notes, s);
            }
        }
    }

    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "tool", "pattern_link");
    cJSON_AddNumberToObject(out, "case_count", (double)n);
    cJSON_AddItemToObject(out, "pairs", pairs);
    cJSON_AddStringToObject(out, "summary", summary);
    cJSON_AddItemToObject(out, "notes", notes);
    cJSON_AddBoolToObject(out, "requires_human_review", 1);

    result = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    free(arr);
    return result;
}

/* ================= 入口 ================= */
char* XzPatternLink(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* jlim = NULL;
    cJSON* jcid = NULL;
    const char* req_case = "";
    char req_case_buf[160] = "";
    int limit = 8;
    PLinkCase* cases = NULL;
    int n = 0;
    char focus[128] = "";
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
    jlim = obj_get(root, "limit");
    if (jlim && cJSON_IsNumber(jlim)) {
        limit = (int)jlim->valuedouble;
        if (limit < 1) limit = 1;
        if (limit > MAX_PAIRS) limit = MAX_PAIRS;
    }
    jcid = obj_get(root, "case_id");
    if (jcid && cJSON_IsString(jcid) && jcid->valuestring && jcid->valuestring[0]) {
        if (strlen(jcid->valuestring) > 150) {
            cJSON_Delete(root);
            return err_json("BAD_REQUEST", "case_id 过长（最多 150 字节）", err, err_cap);
        }
        snprintf(req_case_buf, sizeof(req_case_buf), "%s", jcid->valuestring);
        req_case = req_case_buf;
    }

    /* 1) 只读读取真实案件候选（优先聚焦案 + 最近更新案，最多 20 个；不读密钥表） */
    if (!g_db) {
        cJSON_Delete(root);
        return err_json("DB_UNAVAILABLE", "数据库未就绪：无法读取案件数据", err, err_cap);
    }
    cases = (PLinkCase*)calloc(MAX_CASES, sizeof(PLinkCase));
    if (!cases) {
        cJSON_Delete(root);
        return err_json("DB_UNAVAILABLE", "内存不足，无法读取案件摘要", err, err_cap);
    }
    DbLock();
    n = load_cases_locked(cases, MAX_CASES, req_case, focus, (int)sizeof(focus));
    DbUnlock();
    if (n > MAX_CASES) n = MAX_CASES;

    if (n == 0) {
        free(cases);
        cJSON_Delete(root);
        return err_json("DB_EMPTY", "数据库为空：未找到任何案件，无法进行跨案碰撞", err, err_cap);
    }
    if (n < 2) {
        free(cases);
        cJSON_Delete(root);
        return err_json("NO_CANDIDATES", "库内案件不足 2 个，无法跨案碰撞", err, err_cap);
    }

    /* 2) 模型配置检查：未配置直接透明失败（不降级规则） */
    if (!AiHasDeepSeek()) {
        snprintf(msg, sizeof(msg),
                 "大模型未配置：未配置 DeepSeek API Key，请在设置中配置大模型/DeepSeek 后重试。");
        free(cases);
        cJSON_Delete(root);
        return err_json("LLM_UNAVAILABLE", msg, err, err_cap);
    }

    /* 3) 构造 user prompt（紧凑 JSON，总字符 <= 10000） */
    user_prompt = build_user_prompt(cases, n, focus, limit);
    if (!user_prompt) {
        free(cases);
        cJSON_Delete(root);
        return err_json("LLM_ERROR", "构造大模型请求失败（内存不足）", err, err_cap);
    }

    /* 4) 同步调用大模型（JSON 模式，role=chat，按案件记用量），max_tokens=4096 */
    model_out = (char*)malloc(MODEL_OUT_CAP);
    if (!model_out) {
        free(user_prompt); free(cases);
        cJSON_Delete(root);
        return err_json("LLM_ERROR", "内存不足", err, err_cap);
    }
    model_out[0] = '\0';
    rc = AiJsonSimpleRoleMax("chat", focus[0] ? focus : "", SYS_PROMPT, user_prompt,
                             4096, model_out, MODEL_OUT_CAP, merr, (int)sizeof(merr));
    free(user_prompt);
    if (!rc) {
        if (!AiHasDeepSeek() || strstr(merr, "未配置")) {
            snprintf(msg, sizeof(msg),
                     "大模型未配置：%s（请在设置中配置大模型/DeepSeek 后重试）",
                     merr[0] ? merr : "未配置 DeepSeek API Key");
            free(model_out); free(cases);
            cJSON_Delete(root);
            return err_json("LLM_UNAVAILABLE", msg, err, err_cap);
        }
        snprintf(msg, sizeof(msg),
                 "调用大模型失败：%s（请检查网络连接，并在设置中配置大模型/DeepSeek 后重试）",
                 merr[0] ? merr : "未知错误");
        free(model_out); free(cases);
        cJSON_Delete(root);
        return err_json("LLM_ERROR", msg, err, err_cap);
    }

    /* 5) 解析模型返回（剥离 ```json 代码块/空白后 cJSON_Parse） */
    cleaned = strip_code_fence(model_out);
    if (!cleaned[0]) {
        free(model_out); free(cases);
        cJSON_Delete(root);
        return err_json("LLM_INVALID_JSON", "大模型返回内容为空，无法解析为跨案碰撞结果；请确认大模型可用后重试。", err, err_cap);
    }
    {
        cJSON* parsed = cJSON_Parse(cleaned);
        if (!parsed || !cJSON_IsObject(parsed)) {
            char snip[220] = "";
            if (parsed) cJSON_Delete(parsed);
            clip_utf8(snip, sizeof(snip), cleaned, 180);
            snprintf(msg, sizeof(msg),
                     "大模型返回内容不是合法 JSON 对象，无法解析（可能被截断或格式不符）；"
                     "请在设置中确认大模型可用。返回摘要：%s",
                     snip[0] ? snip : "（空）");
            free(model_out); free(cases);
            cJSON_Delete(root);
            return err_json("LLM_INVALID_JSON", msg, err, err_cap);
        }
        /* 6) C 侧反幻觉校验 + 元信息回填 + 组装响应 */
        result = build_response(cases, n, limit, parsed);
        cJSON_Delete(parsed);
    }

    free(model_out);
    free(cases);
    cJSON_Delete(root);
    if (!result)
        return err_json("LLM_ERROR", "跨案碰撞结果序列化失败（内存不足）", err, err_cap);
    return result;
}
