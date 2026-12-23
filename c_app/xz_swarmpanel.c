/* xz_swarmpanel.c - 犀照「蜂群专案组」多角色协同研判裁决
 * 只读 DB 汇总真实候选 + 两阶段真实大模型（角色层 + 裁决层）+ C 侧反幻觉引用过滤。
 * 详见 xz_swarmpanel.h。C99 / OHOS clang 兼容，不使用多字节字符常量。 */
#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "db.h"
#include "cJSON.h"
#include "ai.h"
#include "xz_swarmpanel.h"

#define SWP_MODEL_OUT_CAP      (128 * 1024)
#define SWP_MSG_CAP            1400
#define SWP_MAX_CAND           140
#define SWP_CAND_BYTE_BUDGET   14000
#define SWP_MAX_ROLES          6
#define SWP_MIN_ROLES          2
#define SWP_MAX_POINTS         6
#define SWP_MAX_CONCERNS       6
#define SWP_MAX_REFS_PER_ITEM  8
#define SWP_MAX_DISPUTES       6
#define SWP_MAX_POSITIONS      6
#define SWP_MAX_CONSENSUS      8
#define SWP_MAX_VERIFY         8
#define SWP_MAX_NEXT           8
#define SWP_DEFAULT_Q          "综合本案现有证据与程序进展，各角色独立研判并形成裁决建议"

/* 候选条目 */
typedef struct {
    char ref_id[160];
    char type[16];
    char title[180];
    char snippet[300];
} SwpCand;

/* 引用收集状态（去重、保持首次出现顺序） */
typedef struct {
    int used[SWP_MAX_CAND];
    int order[SWP_MAX_CAND];
    int n;
} SwpCites;

static const char* const SWP_DEFAULT_ROLES[SWP_MAX_ROLES] = {
    "侦查员", "法医", "痕检技术员", "法制审核", "检察官视角", "辩护律师视角"
};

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
    cJSON_AddStringToObject(r, "tool", "swarm_debate");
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

/* UTF-8 安全截断后追加 */
static void sappend_clip(char* buf, size_t cap, const char* s, size_t max_bytes) {
    char tmp[1024];
    if (!s || !s[0]) return;
    clip_utf8(tmp, sizeof(tmp), s, max_bytes < sizeof(tmp) - 1 ? max_bytes : sizeof(tmp) - 1);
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

/* 添加候选：1 成功 / 0 跳过（重复或非法）/ -1 预算或总量已满 */
static int cand_add(SwpCand* cands, int* n, int* used_bytes, int max, int budget,
                    const char* ref, const char* type, const char* title, const char* snippet,
                    int title_cap, int snip_cap) {
    char t[180], s[300];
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

/* 构建候选池（只读，调用方需持有 DbLock 由本函数内部加解锁）。返回：
 *   >=1 候选数（至少含 case 条目）
 *   -1  DB 未就绪 / 内存
 *   -2  DB 为空（无 cases 表或没有任何案件）
 *   -3  案件不存在
 *   -4  DB 错误（cases 主查询准备失败） */
static int build_candidates(const char* case_in, SwpCand* cands, int max, int budget,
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
    if (!table_exists_locked("cases")) { DbUnlock(); return -2; }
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
    if (!ok) { DbUnlock(); return -2; }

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
        if (summary[0]) { sappend(snip, sizeof(snip), "摘要 "); sappend_clip(snip, sizeof(snip), summary, 120); sappend(snip, sizeof(snip), "；"); }
        if (created[0]) { sappend(snip, sizeof(snip), "登记时间 "); sappend_clip(snip, sizeof(snip), created, 40); }
        if (title[0]) snprintf(tbuf, sizeof(tbuf), "%s", title);
        else if (case_no[0]) snprintf(tbuf, sizeof(tbuf), "%s", case_no);
        else snprintf(tbuf, sizeof(tbuf), "%s", real_id);
        cand_add(cands, &n, &used, max, budget, ref, "case", tbuf, snip, 90, 190);
    }
    S.finalize(st);
    st = NULL;
    if (!real_id[0]) { DbUnlock(); return -3; }
    if (out_case && out_case_cap > 0) snprintf(out_case, (size_t)out_case_cap, "%s", real_id);

    if (n >= max || used >= budget) { DbUnlock(); return n; }

    /* 2) evidence */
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
                if (desc[0]) { sappend_clip(snip, sizeof(snip), desc, 96); sappend(snip, sizeof(snip), "；"); }
                if (status[0]) { sappend(snip, sizeof(snip), "状态 "); sappend_clip(snip, sizeof(snip), status, 30); sappend(snip, sizeof(snip), "；"); }
                if (collected[0]) { sappend(snip, sizeof(snip), "采集时间 "); sappend_clip(snip, sizeof(snip), collected, 30); sappend(snip, sizeof(snip), "；"); }
                if (source[0]) { sappend(snip, sizeof(snip), "来源 "); sappend_clip(snip, sizeof(snip), source, 36); }
                if (code[0] && type[0]) snprintf(tbuf, sizeof(tbuf), "%s · %s", code, type);
                else if (code[0]) snprintf(tbuf, sizeof(tbuf), "%s", code);
                else if (type[0]) snprintf(tbuf, sizeof(tbuf), "%s证据", type);
                else snprintf(tbuf, sizeof(tbuf), "证据");
                ar = cand_add(cands, &n, &used, max, budget, ref, "evidence", tbuf, snip, 58, 150);
                if (ar < 0) break;
                if (ar == 1) added++;
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 3) deadlines */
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

    /* 4) health_issues */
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
                if (detail[0]) { sappend_clip(snip, sizeof(snip), detail, 84); sappend(snip, sizeof(snip), "；"); }
                if (sug[0]) { sappend(snip, sizeof(snip), "建议 "); sappend_clip(snip, sizeof(snip), sug, 56); sappend(snip, sizeof(snip), "；"); }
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

    /* 5) memory_conflicts */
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

    /* 6) documents */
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
                if (content[0]) { sappend(snip, sizeof(snip), "内容 "); sappend_clip(snip, sizeof(snip), content, 80); }
                if (title[0]) snprintf(tbuf, sizeof(tbuf), "%s", title);
                else if (type[0]) snprintf(tbuf, sizeof(tbuf), "%s", type);
                else snprintf(tbuf, sizeof(tbuf), "文书");
                ar = cand_add(cands, &n, &used, max, budget, ref, "document", tbuf, snip, 54, 132);
                if (ar < 0) break;
                if (ar == 1) added++;
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 7) case_events（最近 8 条时间线） */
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

    /* 8) interrogation_reports（询问/转写报告） */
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
                if (overview[0]) { sappend_clip(snip, sizeof(snip), overview, 76); sappend(snip, sizeof(snip), "；"); }
                if (contra[0]) { sappend(snip, sizeof(snip), "矛盾 "); sappend_clip(snip, sizeof(snip), contra, 44); sappend(snip, sizeof(snip), "；"); }
                if (gaps[0]) { sappend(snip, sizeof(snip), "缺口 "); sappend_clip(snip, sizeof(snip), gaps, 40); sappend(snip, sizeof(snip), "；"); }
                if (created[0]) { sappend(snip, sizeof(snip), "时间 "); sappend_clip(snip, sizeof(snip), created, 28); }
                snprintf(tbuf, sizeof(tbuf), "%s", focus[0] ? focus : "询问研判报告");
                ar = cand_add(cands, &n, &used, max, budget, ref, "report", tbuf, snip, 48, 130);
                if (ar < 0) break;
                if (ar == 1) added++;
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 9) inquiry_clues（列不固定，PRAGMA 自适应） */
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
                if (payload[0]) { sappend_clip(snip, sizeof(snip), payload, 70); sappend(snip, sizeof(snip), "；"); }
                if (ts[0]) { sappend(snip, sizeof(snip), "时间 "); sappend_clip(snip, sizeof(snip), ts, 26); }
                if (label[0]) snprintf(tbuf, sizeof(tbuf), "%s", label);
                else if (kind[0]) snprintf(tbuf, sizeof(tbuf), "%s", kind);
                else snprintf(tbuf, sizeof(tbuf), "询问线索");
                ar = cand_add(cands, &n, &used, max, budget, ref, "clue", tbuf, snip, 46, 116);
                if (ar < 0) break;
                if (ar == 1) added++;
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 10) inquiry_sessions + inquiry_segments */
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
                if (detail[0]) { sappend_clip(snip, sizeof(snip), detail, 72); sappend(snip, sizeof(snip), "；"); }
                if (sug[0]) { sappend(snip, sizeof(snip), "建议 "); sappend_clip(snip, sizeof(snip), sug, 44); sappend(snip, sizeof(snip), "；"); }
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

    /* 13) case_persons + persons（不读证件号） */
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

    /* 14) properties */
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

    /* 15) scene_worlds */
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

    /* 16) case_memory */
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
                if (content[0]) sappend_clip(snip, sizeof(snip), content, 84);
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
                int before = (int)S.column_int(st, 1);
                int after = (int)S.column_int(st, 2);
                const char* findings = txt_col(st, 3);
                const char* status = txt_col(st, 4);
                const char* created = txt_col(st, 5);
                char ref[192], snip[400], tbuf[120], nb[96];
                int ar;
                if (!id[0]) continue;
                snprintf(ref, sizeof(ref), "review:%s", id);
                snip[0] = 0;
                if (before >= 0 || after >= 0) {
                    snprintf(nb, sizeof(nb), "评分 %d→%d；", before, after);
                    sappend(snip, sizeof(snip), nb);
                }
                if (findings[0]) { sappend(snip, sizeof(snip), "发现 "); sappend_clip(snip, sizeof(snip), findings, 84); sappend(snip, sizeof(snip), "；"); }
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
static const char* const SYS_ROLES =
    "你是「犀照」专案组多角色协同研判助手（仅作办案辅助，须人工复核）。\n"
    "你会收到 question（本次争议主题，可为空）、roles（需要扮演的角色名列表）以及从真实案件数据库只读汇总的 candidates"
    "（每条含 ref_id、type、title、snippet）。\n"
    "请严格按照 roles 中列出的每个角色，各自独立给出专业研判，且只依据 candidates 中的真实数据。\n"
    "\n"
    "输出要求（必须严格遵守）：\n"
    "- 只输出一个严格 JSON 对象，紧凑单行，不要 Markdown 代码块，不要任何分析/思考/英文解释，必须直接以 { 开头；总输出控制在 5000 字符以内。\n"
    "- schema：{\"roles\":[{\"role\":\"角色名（与 roles 列表逐字一致）\",\"stance\":\"总体立场（80字内）\","
    "\"points\":[{\"text\":\"观点（60字内）\",\"refs\":[\"候选ref_id\"]}],\"concerns\":[\"质疑或风险（50字内）\"],"
    "\"confidence\":\"high|medium|low\"}]}\n"
    "- roles 中每个角色都必须输出一条；每个角色 points 最多 4 条、concerns 最多 4 条。\n"
    "- points 的 refs 只能逐字复制 candidates 中出现的 ref_id，严禁编造或改写 ref_id；没有依据就不要给 refs。\n"
    "\n"
    "护栏（违反即无效）：\n"
    "- 不得编造证据、日期、案号、法条或候选数据中不存在的事实；无依据处写“待核实”。\n"
    "- 不得作定罪、量刑、情绪测谎等结论；仅基于候选数据作专业研判。\n"
    "- 不同角色立场应有区分度，不得所有角色输出完全相同的文字。\n"
    "- 除 ref_id 与 JSON 字段名外全部用中文。\n";

static const char* const SYS_ROLES_COMPACT =
    "你是「犀照」专案组多角色研判助手（办案辅助，须人工复核）。输入：question、roles、candidates(ref_id/type/title/snippet)。\n"
    "只输出一个严格 JSON 对象，紧凑单行，不要代码块，直接以 { 开头，总长<=3500字符：\n"
    "{\"roles\":[{\"role\":\"角色名\",\"stance\":\"立场40字内\",\"points\":[{\"text\":\"观点40字内\",\"refs\":[\"ref_id\"]}],"
    "\"concerns\":[\"质疑30字内\"],\"confidence\":\"high|medium|low\"}]}\n"
    "每个角色必须输出；每角色 points<=3、concerns<=2；refs 必须逐字来自 candidates，不得编造；"
    "只依据 candidates，无依据写“待核实”；不得定性定罪；除 ref_id/字段名外用中文。\n";

static const char* const SYS_ADJ =
    "你是「犀照」专案组主持人（裁决层，仅作办案辅助，须人工复核）。\n"
    "你会收到 question（争议主题）、真实候选数据 candidates（ref_id/type/title/snippet）以及各角色独立研判 roles（JSON）。\n"
    "请汇总各方立场，识别争议点，提炼共识、待核实事项与下一步建议。\n"
    "\n"
    "输出要求（必须严格遵守）：\n"
    "- 只输出一个严格 JSON 对象，紧凑单行，不要 Markdown 代码块，不要任何分析/思考/英文解释，必须直接以 { 开头；总输出控制在 3000 字符以内。\n"
    "- schema：{\"disputes\":[{\"topic\":\"争议点（40字内）\",\"positions\":[{\"role\":\"角色名\",\"view\":\"该角色立场（60字内）\"}],"
    "\"refs\":[\"候选ref_id\"]}],\"consensus\":[\"共识（60字内）\"],\"to_verify\":[\"待核实（60字内）\"],"
    "\"next_steps\":[\"下一步建议（50字内）\"],\"summary\":\"一句话裁决综述（100字内）\"}\n"
    "- disputes 最多 4 条（每条 positions 最多 4 条）、consensus 最多 5 条、to_verify 最多 5 条、next_steps 最多 5 条。\n"
    "- disputes 的 refs 只能逐字复制 candidates 中出现的 ref_id；没有依据就留空数组。\n"
    "\n"
    "护栏（违反即无效）：\n"
    "- 不得编造候选数据中不存在的事实；无法判断或不能裁决处写“待核实”或“存疑”。\n"
    "- 不得作定罪、量刑、情绪测谎等结论。\n"
    "- positions 中的 role 必须来自输入 roles 的角色名。\n"
    "- 除 ref_id 与 JSON 字段名外全部用中文。\n";

static const char* const SYS_ADJ_COMPACT =
    "你是「犀照」专案组主持人（裁决层，办案辅助，须人工复核）。输入：question、candidates、roles。\n"
    "只输出一个严格 JSON 对象，紧凑单行，不要代码块，直接以 { 开头，总长<=2500字符：\n"
    "{\"disputes\":[{\"topic\":\"争议点30字内\",\"positions\":[{\"role\":\"角色名\",\"view\":\"立场40字内\"}],\"refs\":[\"ref_id\"]}],"
    "\"consensus\":[\"共识40字内\"],\"to_verify\":[\"待核实40字内\"],\"next_steps\":[\"下一步40字内\"],\"summary\":\"综述60字内\"}\n"
    "disputes<=3（positions<=3）、consensus<=3、to_verify<=3、next_steps<=3；refs 必须逐字来自 candidates，无依据留空数组；"
    "不得编造事实、不得定性定罪；除 ref_id/字段名外用中文。\n";

static char* build_roles_user(const char* question, char role_buf[][80], int role_n,
                              const SwpCand* cands, int cand_n, int compact) {
    cJSON* u = cJSON_CreateObject();
    cJSON* arr;
    char* s;
    int i, lim;
    if (!u) return NULL;
    lim = compact ? 48 : cand_n;
    cJSON_AddStringToObject(u, "question", (question && question[0]) ? question : "");
    arr = cJSON_CreateArray();
    if (arr) {
        for (i = 0; i < role_n; i++) {
            cJSON* rs = cJSON_CreateString(role_buf[i]);
            if (rs) cJSON_AddItemToArray(arr, rs);
        }
        cJSON_AddItemToObject(u, "roles", arr);
    }
    arr = cJSON_CreateArray();
    if (arr) {
        for (i = 0; i < cand_n && i < lim; i++) {
            cJSON* o = cJSON_CreateObject();
            char tbuf[120], sbuf[240];
            if (!o) continue;
            clip_utf8(tbuf, sizeof(tbuf), cands[i].title, compact ? 50 : 80);
            clip_utf8(sbuf, sizeof(sbuf), cands[i].snippet, compact ? 70 : 160);
            cJSON_AddStringToObject(o, "ref_id", cands[i].ref_id);
            cJSON_AddStringToObject(o, "type", cands[i].type);
            cJSON_AddStringToObject(o, "title", tbuf);
            cJSON_AddStringToObject(o, "snippet", sbuf);
            cJSON_AddItemToArray(arr, o);
        }
        cJSON_AddItemToObject(u, "candidates", arr);
    }
    s = cJSON_PrintUnformatted(u);
    cJSON_Delete(u);
    return s;
}

/* 裁决层使用的精简角色 JSON（压缩提示重试时使用） */
static cJSON* lite_roles(cJSON* roles) {
    cJSON* out = cJSON_CreateArray();
    int cnt = jarr_size(roles), i;
    if (!out) return NULL;
    for (i = 0; i < cnt; i++) {
        cJSON* r = cJSON_GetArrayItem(roles, i);
        cJSON* o, *pts, *cons;
        char buf[480];
        if (!r) continue;
        o = cJSON_CreateObject();
        if (!o) continue;
        cJSON_AddStringToObject(o, "role", jstr(r, "role"));
        clip_utf8(buf, sizeof(buf), jstr(r, "stance"), 160);
        cJSON_AddStringToObject(o, "stance", buf);
        pts = cJSON_CreateArray();
        {
            cJSON* jp = obj_get(r, "points");
            int pc = jarr_size(jp), k;
            for (k = 0; k < pc && k < 3; k++) {
                cJSON* it = cJSON_GetArrayItem(jp, k);
                cJSON* po;
                cJSON* jr;
                if (!it) continue;
                po = cJSON_CreateObject();
                if (!po) continue;
                clip_utf8(buf, sizeof(buf), jstr(it, "text"), 130);
                cJSON_AddStringToObject(po, "text", buf);
                jr = cJSON_CreateArray();
                {
                    cJSON* refs = obj_get(it, "refs");
                    int rc = jarr_size(refs), m;
                    for (m = 0; m < rc && m < 3 && jr; m++) {
                        cJSON* rv = cJSON_GetArrayItem(refs, m);
                        if (rv && cJSON_IsString(rv) && rv->valuestring) {
                            cJSON* cs = cJSON_CreateString(rv->valuestring);
                            if (cs) cJSON_AddItemToArray(jr, cs);
                        }
                    }
                }
                if (jr) cJSON_AddItemToObject(po, "refs", jr);
                cJSON_AddItemToArray(pts, po);
            }
        }
        cJSON_AddItemToObject(o, "points", pts);
        cons = cJSON_CreateArray();
        {
            cJSON* jc = obj_get(r, "concerns");
            int cc = jarr_size(jc), k;
            for (k = 0; k < cc && k < 3; k++) {
                cJSON* it = cJSON_GetArrayItem(jc, k);
                cJSON* cs;
                if (!it || !cJSON_IsString(it) || !it->valuestring) continue;
                clip_utf8(buf, sizeof(buf), it->valuestring, 110);
                cs = cJSON_CreateString(buf);
                if (cs) cJSON_AddItemToArray(cons, cs);
            }
        }
        cJSON_AddItemToObject(o, "concerns", cons);
        cJSON_AddStringToObject(o, "confidence", jstr(r, "confidence"));
        cJSON_AddItemToArray(out, o);
    }
    return out;
}

static char* build_adj_user(const char* question, cJSON* roles_norm,
                            const SwpCand* cands, int cand_n, int compact) {
    cJSON* u = cJSON_CreateObject();
    cJSON* arr;
    cJSON* rl;
    char* s;
    int i, lim;
    if (!u) return NULL;
    lim = compact ? 40 : cand_n;
    cJSON_AddStringToObject(u, "question", (question && question[0]) ? question : "");
    rl = compact ? lite_roles(roles_norm) : cJSON_Duplicate(roles_norm, 1);
    if (rl) cJSON_AddItemToObject(u, "roles", rl);
    arr = cJSON_CreateArray();
    if (arr) {
        for (i = 0; i < cand_n && i < lim; i++) {
            cJSON* o = cJSON_CreateObject();
            char tbuf[120], sbuf[200];
            if (!o) continue;
            clip_utf8(tbuf, sizeof(tbuf), cands[i].title, compact ? 45 : 70);
            clip_utf8(sbuf, sizeof(sbuf), cands[i].snippet, compact ? 60 : 120);
            cJSON_AddStringToObject(o, "ref_id", cands[i].ref_id);
            cJSON_AddStringToObject(o, "type", cands[i].type);
            cJSON_AddStringToObject(o, "title", tbuf);
            cJSON_AddStringToObject(o, "snippet", sbuf);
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
static int find_cand(const SwpCand* cands, int n, const char* ref) {
    int i;
    if (!ref || !ref[0]) return -1;
    for (i = 0; i < n; i++) {
        if (strcmp(cands[i].ref_id, ref) == 0) return i;
    }
    return -1;
}

static void cite_note(int idx, const SwpCand* cands, int n, SwpCites* cs) {
    (void)cands;
    if (!cs || idx < 0 || idx >= n) return;
    if (cs->used[idx]) return;
    cs->used[idx] = 1;
    if (cs->n < SWP_MAX_CAND) cs->order[cs->n++] = idx;
}

/* 过滤 refs：只保留候选池逐字命中的 ref_id，去重，最多 max_refs；写入 dst（字符串数组） */
static int norm_refs(cJSON* jrefs, const SwpCand* cands, int n, cJSON* dst, int max_refs, SwpCites* cs) {
    int rc, k, added = 0;
    int idxs[SWP_MAX_REFS_PER_ITEM];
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
        if (idx < 0) continue;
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

static const char* norm_confidence(const char* raw) {
    char low[64];
    size_t i;
    if (!raw || !raw[0]) return "low";
    for (i = 0; i < sizeof(low) - 1 && raw[i]; i++) low[i] = (char)tolower((unsigned char)raw[i]);
    low[i] = '\0';
    if (strstr(low, "high") || strstr(raw, "高")) return "high";
    if (strstr(low, "low") || strstr(raw, "低")) return "low";
    if (strstr(low, "medium") || strstr(low, "mid") || strstr(raw, "中")) return "medium";
    return "low";
}

/* 单个角色对象规范化 */
static cJSON* build_role_object(cJSON* jr, const char* fallback_role,
                                const SwpCand* cands, int n, SwpCites* cs) {
    char role[96], stance[480];
    cJSON* ro, *pts, *cons;
    if (!trim_copy(role, sizeof(role), jstr(jr, "role"), 60)) {
        if (!trim_copy(role, sizeof(role), jstr(jr, "name"), 60)) {
            if (fallback_role && fallback_role[0]) trim_copy(role, sizeof(role), fallback_role, 60);
        }
    }
    if (!role[0]) return NULL;
    if (!trim_copy(stance, sizeof(stance), jstr(jr, "stance"), 400)) {
        if (!trim_copy(stance, sizeof(stance), jstr(jr, "position"), 400)) stance[0] = '\0';
    }
    ro = cJSON_CreateObject();
    if (!ro) return NULL;
    cJSON_AddStringToObject(ro, "role", role);
    cJSON_AddStringToObject(ro, "stance", stance);

    pts = cJSON_CreateArray();
    if (pts) {
        cJSON* jp = obj_get(jr, "points");
        int cnt, i;
        if (!jp) jp = obj_get(jr, "opinions");
        cnt = jarr_size(jp);
        for (i = 0; i < cnt && jarr_size(pts) < SWP_MAX_POINTS; i++) {
            cJSON* it = cJSON_GetArrayItem(jp, i);
            const char* raw = NULL;
            char text[640];
            cJSON* jrefs = NULL;
            cJSON* po, *ra;
            if (cJSON_IsObject(it)) {
                raw = jstr(it, "text");
                if (!raw[0]) raw = jstr(it, "content");
                if (!raw[0]) raw = jstr(it, "point");
                jrefs = obj_get(it, "refs");
                if (!jrefs) jrefs = obj_get(it, "ref_ids");
            } else if (cJSON_IsString(it) && it->valuestring) {
                raw = it->valuestring;
            }
            if (!raw || !raw[0]) continue;
            if (!trim_copy(text, sizeof(text), raw, 300)) continue;
            po = cJSON_CreateObject();
            if (!po) continue;
            cJSON_AddStringToObject(po, "text", text);
            ra = cJSON_CreateArray();
            if (ra) {
                norm_refs(jrefs, cands, n, ra, SWP_MAX_REFS_PER_ITEM, cs);
                cJSON_AddItemToObject(po, "refs", ra);
            }
            cJSON_AddItemToArray(pts, po);
        }
        cJSON_AddItemToObject(ro, "points", pts);
    } else {
        cJSON_AddItemToObject(ro, "points", cJSON_CreateArray());
    }

    cons = cJSON_CreateArray();
    if (cons) {
        if (norm_str_array(obj_get(jr, "concerns"), cons, SWP_MAX_CONCERNS, 240) == 0)
            norm_str_array(obj_get(jr, "risks"), cons, SWP_MAX_CONCERNS, 240);
        cJSON_AddItemToObject(ro, "concerns", cons);
    } else {
        cJSON_AddItemToObject(ro, "concerns", cJSON_CreateArray());
    }
    cJSON_AddStringToObject(ro, "confidence", norm_confidence(jstr(jr, "confidence")));
    return ro;
}

/* 规范化 roles 数组：支持 roles:[{...}] 或 roles:{角色名:{...}} */
static cJSON* norm_roles(cJSON* model, const char* const* expected, int exp_n,
                         const SwpCand* cands, int n, SwpCites* cs) {
    cJSON* jroles = obj_get(model, "roles");
    cJSON* out = cJSON_CreateArray();
    int added = 0;
    if (!out) return NULL;
    if (jroles && cJSON_IsArray(jroles)) {
        int cnt = cJSON_GetArraySize(jroles), i;
        for (i = 0; i < cnt && added < SWP_MAX_ROLES; i++) {
            cJSON* jr = cJSON_GetArrayItem(jroles, i);
            cJSON* ro;
            if (!jr || !cJSON_IsObject(jr)) continue;
            ro = build_role_object(jr, (i < exp_n) ? expected[i] : "", cands, n, cs);
            if (!ro) continue;
            cJSON_AddItemToArray(out, ro);
            added++;
        }
    } else if (jroles && cJSON_IsObject(jroles)) {
        cJSON* child;
        for (child = jroles->child; child && added < SWP_MAX_ROLES; child = child->next) {
            cJSON* ro;
            if (!child->string || !cJSON_IsObject(child)) continue;
            ro = build_role_object(child, child->string, cands, n, cs);
            if (!ro) continue;
            cJSON_AddItemToArray(out, ro);
            added++;
        }
    }
    return out;
}

static int roles_have_content(cJSON* roles) {
    int cnt = jarr_size(roles), i;
    for (i = 0; i < cnt; i++) {
        cJSON* r = cJSON_GetArrayItem(roles, i);
        if (!r) continue;
        if (jstr(r, "stance")[0]) return 1;
        if (jarr_size(obj_get(r, "points")) > 0) return 1;
        if (jarr_size(obj_get(r, "concerns")) > 0) return 1;
    }
    return 0;
}

/* 规范化裁决层结果；返回有效内容条数（0 表示不可用） */
static int build_adjudication(cJSON* model, const SwpCand* cands, int n, SwpCites* cs,
                              cJSON* disputes, cJSON* consensus, cJSON* to_verify, cJSON* next_steps,
                              char* summary, int summary_cap) {
    int total = 0, i, cnt;
    cJSON* jd = obj_get(model, "disputes");
    if (!jd) jd = obj_get(model, "controversies");
    cnt = jarr_size(jd);
    for (i = 0; i < cnt && jarr_size(disputes) < SWP_MAX_DISPUTES; i++) {
        cJSON* it = cJSON_GetArrayItem(jd, i);
        char topic[320];
        cJSON* jrefs, *doo, *poss, *ra;
        if (!it || !cJSON_IsObject(it)) continue;
        if (!trim_copy(topic, sizeof(topic), jstr(it, "topic"), 200)) {
            if (!trim_copy(topic, sizeof(topic), jstr(it, "title"), 200)) {
                if (!trim_copy(topic, sizeof(topic), jstr(it, "name"), 200)) continue;
            }
        }
        doo = cJSON_CreateObject();
        if (!doo) continue;
        cJSON_AddStringToObject(doo, "topic", topic);
        poss = cJSON_CreateArray();
        if (poss) {
            cJSON* jp = obj_get(it, "positions");
            int pc, k;
            if (!jp) jp = obj_get(it, "views");
            if (!jp) jp = obj_get(it, "sides");
            pc = jarr_size(jp);
            for (k = 0; k < pc && jarr_size(poss) < SWP_MAX_POSITIONS; k++) {
                cJSON* pj = cJSON_GetArrayItem(jp, k);
                char prole[96], pview[420];
                cJSON* po;
                prole[0] = '\0';
                pview[0] = '\0';
                if (cJSON_IsObject(pj)) {
                    if (!trim_copy(prole, sizeof(prole), jstr(pj, "role"), 60))
                        trim_copy(prole, sizeof(prole), jstr(pj, "name"), 60);
                    if (!trim_copy(pview, sizeof(pview), jstr(pj, "view"), 300)) {
                        if (!trim_copy(pview, sizeof(pview), jstr(pj, "position"), 300)) {
                            if (!trim_copy(pview, sizeof(pview), jstr(pj, "text"), 300)) continue;
                        }
                    }
                } else if (cJSON_IsString(pj) && pj->valuestring) {
                    if (!trim_copy(pview, sizeof(pview), pj->valuestring, 300)) continue;
                } else continue;
                po = cJSON_CreateObject();
                if (!po) continue;
                cJSON_AddStringToObject(po, "role", prole);
                cJSON_AddStringToObject(po, "view", pview);
                cJSON_AddItemToArray(poss, po);
            }
            cJSON_AddItemToObject(doo, "positions", poss);
        } else {
            cJSON_AddItemToObject(doo, "positions", cJSON_CreateArray());
        }
        jrefs = obj_get(it, "refs");
        if (!jrefs) jrefs = obj_get(it, "ref_ids");
        ra = cJSON_CreateArray();
        if (ra) {
            norm_refs(jrefs, cands, n, ra, SWP_MAX_REFS_PER_ITEM, cs);
            cJSON_AddItemToObject(doo, "refs", ra);
        } else {
            cJSON_AddItemToObject(doo, "refs", cJSON_CreateArray());
        }
        cJSON_AddItemToArray(disputes, doo);
        total++;
    }
    total += norm_str_array(obj_get(model, "consensus"), consensus, SWP_MAX_CONSENSUS, 300);
    total += norm_str_array(obj_get(model, "to_verify"), to_verify, SWP_MAX_VERIFY, 300);
    total += norm_str_array(obj_get(model, "next_steps"), next_steps, SWP_MAX_NEXT, 300);
    if (summary && summary_cap > 0) {
        summary[0] = '\0';
        if (trim_copy(summary, (size_t)summary_cap, jstr(model, "summary"), 560)) total++;
    }
    return total;
}

/* ================= 两阶段大模型调用 ================= */
/* 角色层：返回 1 成功 / -1 LLM_UNAVAILABLE / -2 LLM_ERROR / -3 LLM_INVALID_JSON */
static int run_roles_layer(const char* case_id, const char* question,
                           char role_buf[][80], int role_n,
                           const SwpCand* cands, int cand_n, int max_tokens_opt,
                           cJSON** out_roles, SwpCites* cs,
                           char* merr, int merr_cap) {
    char* model_out = NULL;
    char bad_snip[240];
    int tier, ret = -3;
    const char* exp[SWP_MAX_ROLES];
    int i;
    for (i = 0; i < role_n && i < SWP_MAX_ROLES; i++) exp[i] = role_buf[i];
    bad_snip[0] = '\0';
    if (merr && merr_cap > 0) merr[0] = '\0';
    model_out = (char*)malloc(SWP_MODEL_OUT_CAP);
    if (!model_out) {
        set_err(merr, merr_cap, "内存不足");
        return -2;
    }
    for (tier = 0; tier < 2; tier++) {
        char* user = build_roles_user(question, role_buf, role_n, cands, cand_n, tier);
        int max_tok = (tier == 0) ? (max_tokens_opt > 0 ? max_tokens_opt : 8192) : 8192;
        char lerr[512];
        int rc;
        if (!user) { set_err(merr, merr_cap, "构造大模型请求失败（内存不足）"); free(model_out); return -2; }
        model_out[0] = '\0';
        lerr[0] = '\0';
        rc = AiJsonSimpleRoleMax("chat", case_id, tier ? SYS_ROLES_COMPACT : SYS_ROLES, user,
                                 max_tok, model_out, SWP_MODEL_OUT_CAP, lerr, (int)sizeof(lerr));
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
                SwpCites trial = *cs;
                cJSON* roles = norm_roles(parsed, exp, role_n, cands, cand_n, &trial);
                cJSON_Delete(parsed);
                if (roles && roles_have_content(roles)) {
                    *cs = trial;
                    *out_roles = roles;
                    free(model_out);
                    return 1;
                }
                if (roles) cJSON_Delete(roles);
            }
            clip_utf8(bad_snip, sizeof(bad_snip), cleaned[0] ? cleaned : "（空）", 180);
        }
    }
    if (merr && merr_cap > 0)
        snprintf(merr, (size_t)merr_cap,
                 "大模型返回内容不是有效角色研判 JSON 对象（可能被截断或格式不符，已用压缩提示重试）；返回摘要：%s",
                 bad_snip[0] ? bad_snip : "（空）");
    free(model_out);
    return ret;
}

/* 裁决层：返回 1 成功 / 0 失败（原因写入 ai_err）。
 * 输出数组由本函数创建；失败时输出指针保持 NULL。 */
static int run_adj_layer(const char* case_id, const char* question, cJSON* roles_norm,
                         const SwpCand* cands, int cand_n, int max_tokens_opt,
                         SwpCites* cs,
                         cJSON** out_disputes, cJSON** out_consensus, cJSON** out_verify,
                         cJSON** out_next, char* summary, int summary_cap,
                         char* ai_err, int ai_err_cap) {
    char* model_out = NULL;
    char bad_snip[240];
    int tier;
    bad_snip[0] = '\0';
    if (ai_err && ai_err_cap > 0) ai_err[0] = '\0';
    if (summary && summary_cap > 0) summary[0] = '\0';
    model_out = (char*)malloc(SWP_MODEL_OUT_CAP);
    if (!model_out) {
        set_err(ai_err, ai_err_cap, "内存不足，无法调用裁决层大模型");
        return 0;
    }
    for (tier = 0; tier < 2; tier++) {
        char* user = build_adj_user(question, roles_norm, cands, cand_n, tier);
        int max_tok = (tier == 0) ? (max_tokens_opt > 0 ? max_tokens_opt : 4096) : 8192;
        char lerr[512];
        int rc;
        if (!user) { set_err(ai_err, ai_err_cap, "构造裁决层大模型请求失败（内存不足）"); free(model_out); return 0; }
        model_out[0] = '\0';
        lerr[0] = '\0';
        rc = AiJsonSimpleRoleMax("chat", case_id, tier ? SYS_ADJ_COMPACT : SYS_ADJ, user,
                                 max_tok, model_out, SWP_MODEL_OUT_CAP, lerr, (int)sizeof(lerr));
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
                SwpCites trial = *cs;
                cJSON* disputes = cJSON_CreateArray();
                cJSON* consensus = cJSON_CreateArray();
                cJSON* to_verify = cJSON_CreateArray();
                cJSON* next_steps = cJSON_CreateArray();
                char tmp_summary[640];
                int total;
                tmp_summary[0] = '\0';
                total = build_adjudication(parsed, cands, cand_n, &trial,
                                           disputes, consensus, to_verify, next_steps,
                                           tmp_summary, (int)sizeof(tmp_summary));
                cJSON_Delete(parsed);
                if (total > 0 && disputes && consensus && to_verify && next_steps) {
                    *cs = trial;
                    *out_disputes = disputes;
                    *out_consensus = consensus;
                    *out_verify = to_verify;
                    *out_next = next_steps;
                    if (summary && summary_cap > 0) snprintf(summary, (size_t)summary_cap, "%s", tmp_summary);
                    free(model_out);
                    return 1;
                }
                if (disputes) cJSON_Delete(disputes);
                if (consensus) cJSON_Delete(consensus);
                if (to_verify) cJSON_Delete(to_verify);
                if (next_steps) cJSON_Delete(next_steps);
            }
            clip_utf8(bad_snip, sizeof(bad_snip), cleaned[0] ? cleaned : "（空）", 180);
        }
    }
    {
        char msg[520];
        snprintf(msg, sizeof(msg),
                 "裁决层大模型返回内容不是有效 JSON（已用压缩提示重试）；返回摘要：%s",
                 bad_snip[0] ? bad_snip : "（空）");
        set_err(ai_err, ai_err_cap, msg);
    }
    free(model_out);
    return 0;
}

/* ================= 入口 ================= */
char* XzSwarmDebate(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* jcase = NULL;
    cJSON* jq = NULL;
    cJSON* jopts = NULL;
    char case_in[136] = "";
    char question[420] = "";
    char actual_case[136] = "";
    char role_buf[SWP_MAX_ROLES][80];
    int role_n = 0;
    int max_tokens_opt = 0;
    SwpCand* cands = NULL;
    int cand_n = 0;
    int db_err = 0;
    SwpCites cites;
    cJSON* roles_norm = NULL;
    cJSON* disputes = NULL;
    cJSON* consensus = NULL;
    cJSON* to_verify = NULL;
    cJSON* next_steps = NULL;
    char adj_summary[640] = "";
    char ai_err[600] = "";
    char merr[700] = "";
    char msg[SWP_MSG_CAP];
    int adj_ok = 0;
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
    jq = obj_get(root, "question");
    if (jq && cJSON_IsString(jq) && jq->valuestring) {
        trim_copy(question, sizeof(question), jq->valuestring, 360);
    }
    if (!question[0]) snprintf(question, sizeof(question), "%s", SWP_DEFAULT_Q);

    /* roles 解析：缺省用默认 6 角色；显式提供时有效唯一角色须 2~6（>6 截断） */
    {
        cJSON* jr = obj_get(root, "roles");
        if (jr) {
            int n = 0;
            if (!cJSON_IsArray(jr)) {
                cJSON_Delete(root);
                return err_json("BAD_REQUEST", "roles 必须是字符串数组", err, err_cap);
            }
            {
                int cnt = cJSON_GetArraySize(jr), k;
                for (k = 0; k < cnt && n < SWP_MAX_ROLES; k++) {
                    cJSON* it = cJSON_GetArrayItem(jr, k);
                    char tmp[80];
                    int d, dup = 0;
                    if (!cJSON_IsString(it) || !it->valuestring) continue;
                    if (!trim_copy(tmp, sizeof(tmp), it->valuestring, 60)) continue;
                    for (d = 0; d < n; d++) if (strcmp(role_buf[d], tmp) == 0) { dup = 1; break; }
                    if (dup) continue;
                    snprintf(role_buf[n], sizeof(role_buf[n]), "%s", tmp);
                    n++;
                }
            }
            if (n < SWP_MIN_ROLES) {
                cJSON_Delete(root);
                return err_json("BAD_REQUEST", "roles 至少需要 2 个有效且不重复的角色名（最多 6 个）", err, err_cap);
            }
            role_n = n;
        } else {
            role_n = SWP_MAX_ROLES;
            for (i = 0; i < SWP_MAX_ROLES; i++)
                snprintf(role_buf[i], sizeof(role_buf[i]), "%s", SWP_DEFAULT_ROLES[i]);
        }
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

    /* 1) 只读构建候选池 */
    cands = (SwpCand*)calloc((size_t)SWP_MAX_CAND, sizeof(SwpCand));
    if (!cands) {
        cJSON_Delete(root);
        return err_json("DB_UNAVAILABLE", "内存不足，无法构建案件候选池", err, err_cap);
    }
    cand_n = build_candidates(case_in, cands, SWP_MAX_CAND, SWP_CAND_BYTE_BUDGET,
                              actual_case, (int)sizeof(actual_case), &db_err);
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
    if (cand_n == -4 || (cand_n == 0 && db_err)) {
        free(cands); cJSON_Delete(root);
        return err_json("DB_ERROR", "数据库查询失败：无法读取案件主数据", err, err_cap);
    }
    if (cand_n <= 0) {
        free(cands); cJSON_Delete(root);
        return err_json("NO_INPUT", "该案件暂无可汇总的候选数据，无法进行专案组研判", err, err_cap);
    }
    if (cand_n > SWP_MAX_CAND) cand_n = SWP_MAX_CAND;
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

    /* 3) 第一阶段：角色独立研判 */
    {
        int rc = run_roles_layer(actual_case, question, role_buf, role_n, cands, cand_n,
                                 max_tokens_opt, &roles_norm, &cites, merr, (int)sizeof(merr));
        if (rc != 1) {
            free(cands); cJSON_Delete(root);
            if (roles_norm) { cJSON_Delete(roles_norm); roles_norm = NULL; }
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
                            merr[0] ? merr : "大模型返回内容不是合法 JSON，无法解析为角色研判结果",
                            err, err_cap);
        }
    }

    /* 4) 第二阶段：主持裁决层（失败时保留真实角色输出，不编造裁决） */
    {
        int arc = run_adj_layer(actual_case, question, roles_norm, cands, cand_n, max_tokens_opt,
                                &cites, &disputes, &consensus, &to_verify, &next_steps,
                                adj_summary, (int)sizeof(adj_summary),
                                ai_err, (int)sizeof(ai_err));
        adj_ok = (arc == 1) ? 1 : 0;
        if (!adj_ok) {
            if (disputes) { cJSON_Delete(disputes); disputes = NULL; }
            if (consensus) { cJSON_Delete(consensus); consensus = NULL; }
            if (to_verify) { cJSON_Delete(to_verify); to_verify = NULL; }
            if (next_steps) { cJSON_Delete(next_steps); next_steps = NULL; }
            adj_summary[0] = '\0';
            if (!ai_err[0]) snprintf(ai_err, sizeof(ai_err), "裁决层未返回有效结果");
        }
    }

    /* 5) 组装响应 */
    {
        cJSON* out = cJSON_CreateObject();
        cJSON* cits = cJSON_CreateArray();
        if (!out || !cits) {
            if (out) cJSON_Delete(out);
            if (cits) cJSON_Delete(cits);
            if (roles_norm) cJSON_Delete(roles_norm);
            if (disputes) cJSON_Delete(disputes);
            if (consensus) cJSON_Delete(consensus);
            if (to_verify) cJSON_Delete(to_verify);
            if (next_steps) cJSON_Delete(next_steps);
            free(cands); cJSON_Delete(root);
            return err_json("LLM_ERROR", "专案组研判结果序列化失败（内存不足）", err, err_cap);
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
        cJSON_AddStringToObject(out, "tool", "swarm_debate");
        cJSON_AddStringToObject(out, "case_id", actual_case);
        cJSON_AddStringToObject(out, "question", question);
        cJSON_AddItemToObject(out, "roles", roles_norm); roles_norm = NULL;
        cJSON_AddItemToObject(out, "disputes", disputes ? disputes : cJSON_CreateArray()); disputes = NULL;
        cJSON_AddItemToObject(out, "consensus", consensus ? consensus : cJSON_CreateArray()); consensus = NULL;
        cJSON_AddItemToObject(out, "to_verify", to_verify ? to_verify : cJSON_CreateArray()); to_verify = NULL;
        cJSON_AddItemToObject(out, "next_steps", next_steps ? next_steps : cJSON_CreateArray()); next_steps = NULL;
        cJSON_AddItemToObject(out, "citations", cits);
        cJSON_AddNumberToObject(out, "candidate_count", cand_n);
        cJSON_AddStringToObject(out, "summary", adj_ok ? adj_summary : "");
        cJSON_AddBoolToObject(out, "ai_enhanced", adj_ok);
        cJSON_AddBoolToObject(out, "adjudication_ok", adj_ok);
        cJSON_AddStringToObject(out, "ai_error", adj_ok ? "" : ai_err);
        cJSON_AddBoolToObject(out, "requires_human_review", 1);
        result = cJSON_PrintUnformatted(out);
        cJSON_Delete(out);
    }

    if (roles_norm) cJSON_Delete(roles_norm);
    if (disputes) cJSON_Delete(disputes);
    if (consensus) cJSON_Delete(consensus);
    if (to_verify) cJSON_Delete(to_verify);
    if (next_steps) cJSON_Delete(next_steps);
    free(cands);
    cJSON_Delete(root);
    if (!result)
        return err_json("LLM_ERROR", "专案组研判结果序列化失败（内存不足）", err, err_cap);
    return result;
}
