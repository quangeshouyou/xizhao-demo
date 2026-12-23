/* xz_syncconflict.c - 犀照「跨端同步冲突中心」（真实同步表冲突检测 + 人工解决 + 审计落链）
 *
 * 入口：char* XzSyncConflicts(const char* req_json, char* err, int err_cap);  （只读）
 *       char* XzSyncResolve  (const char* req_json, char* err, int err_cap);  （写操作，落审计）
 * 详细契约、检测规则、错误码与限制见 xz_syncconflict.h。
 *
 * 约束：C99 / OHOS clang 兼容（无多字节字符常量；中文均为 UTF-8 字符串字面量；
 *       不使用 Windows-only API；除两个入口外全部辅助函数 static）。
 */
#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "db.h"
#include "cJSON.h"
#include "xz_syncconflict.h"

#define SC_MAX            500
#define SC_MAX_WARN       24
#define SC_WARN_CAP       200
#define SC_SQL_CAP        2048
#define SC_TOOL_CONFLICTS "sync_conflicts"
#define SC_TOOL_RESOLVE   "sync_resolve"

#define SC_RES_TABLE_SQL \
    "CREATE TABLE IF NOT EXISTS sync_conflict_resolutions(" \
    "conflict_id TEXT PRIMARY KEY, source TEXT DEFAULT '', table_name TEXT DEFAULT '', " \
    "record_ref TEXT DEFAULT '', case_id TEXT DEFAULT '', kind TEXT DEFAULT '', " \
    "title TEXT DEFAULT '', summary TEXT DEFAULT '', local_value TEXT DEFAULT '', " \
    "remote_value TEXT DEFAULT '', severity TEXT DEFAULT '', resolution TEXT DEFAULT '', " \
    "merged_value TEXT DEFAULT '', actor TEXT DEFAULT '', note TEXT DEFAULT '', " \
    "resolved_at TEXT DEFAULT '', created_at TEXT DEFAULT '', updated_at TEXT DEFAULT '')"

/* 单条冲突（字段均在写入时按 UTF-8 边界截断） */
typedef struct {
    char id[64];
    char source[24];
    char table[32];
    char record_ref[160];
    char case_id[96];
    char kind[32];
    char title[200];
    char summary[420];
    char local[320];
    char remote[320];
    char fields[96];       /* 逗号分隔的差异字段名 */
    char severity[12];
    char status[12];
    char created_at[32];
    int  evidence_count;
    char resolution[32];
    char merged_value[300];
    char resolved_by[72];
    char resolved_at[32];
    char note[320];
} ScConflict;

/* ================= 基础工具 ================= */

static void ScSetErr(char* err, int err_cap, const char* msg) {
    if (err && err_cap > 0) snprintf(err, (size_t)err_cap, "%s", msg ? msg : "");
}

/* 失败契约 JSON；同时写 err */
static char* ScFail(const char* tool, const char* code, const char* msg, char* err, int err_cap) {
    cJSON* o;
    char* out;
    const char* c = (code && code[0]) ? code : "DB_ERROR";
    const char* m = (msg && msg[0]) ? msg : "操作失败";
    ScSetErr(err, err_cap, m);
    o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddBoolToObject(o, "ok", 0);
    cJSON_AddStringToObject(o, "tool", tool ? tool : SC_TOOL_CONFLICTS);
    cJSON_AddStringToObject(o, "code", c);
    cJSON_AddStringToObject(o, "message", m);
    cJSON_AddStringToObject(o, "error", m);
    out = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return out;
}

static cJSON* ScObjGet(cJSON* o, const char* k) {
    return (o && cJSON_IsObject(o)) ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
}

/* 读取字符串字段并做去空白 + UTF-8 截断；缺省/非字符串输出空串 */
static void ScJStr(cJSON* o, const char* k, char* out, int cap, int maxBytes) {
    cJSON* v;
    if (out && cap > 0) out[0] = 0;
    if (!out || cap <= 0) return;
    v = ScObjGet(o, k);
    if (v && cJSON_IsString(v) && v->valuestring) {
        /* 借用 ScClip 的去控制字符 + UTF-8 安全截断 */
        size_t i = 0, j = 0, slen, maxb, n;
        const char* src = v->valuestring;
        slen = strlen(src);
        while (i < slen && (src[i] == ' ' || src[i] == '\t' || src[i] == '\r' || src[i] == '\n')) i++;
        j = slen;
        while (j > i && (src[j - 1] == ' ' || src[j - 1] == '\t' || src[j - 1] == '\r' || src[j - 1] == '\n')) j--;
        maxb = (size_t)(maxBytes > 0 ? maxBytes : 0);
        n = j - i;
        if (n > maxb) n = maxb;
        if (n >= (size_t)cap) n = (size_t)cap - 1;
        if (n < j - i) {
            while (n > 0 && ((unsigned char)src[i + n] & 0xC0) == 0x80) n--;
        }
        if (n > 0) memcpy(out, src + i, n);
        out[n] = 0;
    }
}

/* 读取数值字段（数字或数值字符串），成功返回 1 */
static int ScJNum(cJSON* o, const char* k, double* out) {
    cJSON* v = ScObjGet(o, k);
    if (!v || cJSON_IsNull(v)) return 0;
    if (cJSON_IsNumber(v)) { *out = v->valuedouble; return 1; }
    if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) {
        char* endp = NULL;
        double d = strtod(v->valuestring, &endp);
        if (endp && endp != v->valuestring) {
            while (*endp == ' ' || *endp == '\t' || *endp == '\r' || *endp == '\n') endp++;
            if (!*endp) { *out = d; return 1; }
        }
    }
    return 0;
}

/* UTF-8 安全截断 + 控制字符清洗：最多写 max_bytes 字节，绝不切坏多字节汉字 */
static void ScClip(char* dst, size_t cap, const char* src, size_t max_bytes) {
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

/* 追加字符串（带长度保护） */
static void ScAppend(char* buf, size_t cap, const char* s) {
    size_t n;
    if (!buf || cap == 0 || !s || !s[0]) return;
    n = strlen(buf);
    if (n + 1 >= cap) return;
    snprintf(buf + n, cap - n, "%s", s);
}

/* ASCII 大小写不敏感整串比较 */
static int ScIeq(const char* a, const char* b) {
    if (!a) a = "";
    if (!b) b = "";
    while (*a && *b) {
        int ca = (unsigned char)*a, cb = (unsigned char)*b;
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) return 0;
        a++; b++;
    }
    return *a == 0 && *b == 0;
}

/* 转小写拷贝 */
static void ScLowerCopy(char* dst, size_t cap, const char* src) {
    size_t i = 0;
    if (!dst || cap == 0) return;
    dst[0] = 0;
    if (!src) return;
    for (; src[i] && i + 1 < cap; i++) {
        char c = src[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        dst[i] = c;
    }
    dst[i] = 0;
}

static const char* ScTxt(sqlite3_stmt* st, int idx) {
    const unsigned char* v = S.column_text(st, idx);
    return v ? (const char*)v : "";
}

static int ScTableExistsLocked(const char* name) {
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

static void ScWarn(char warns[][SC_WARN_CAP], int* nw, int wmax, const char* msg) {
    if (!warns || !nw || *nw >= wmax) return;
    ScClip(warns[*nw], SC_WARN_CAP, msg, SC_WARN_CAP - 1);
    (*nw)++;
}

static int ScIsOpenStatus(const char* st) {
    char low[32];
    ScLowerCopy(low, sizeof(low), st);
    return low[0] == 0 || strcmp(low, "open") == 0 || strcmp(low, "pending") == 0;
}

/* 解决方式词表：local|remote|merged|ignore；返回规范化后的词或空串 */
static int ScNormResolution(const char* in, char* out, size_t cap) {
    char low[32];
    if (out && cap > 0) out[0] = 0;
    if (!in) return 0;
    ScLowerCopy(low, sizeof(low), in);
    if (strcmp(low, "local") == 0 || strcmp(low, "remote") == 0 ||
        strcmp(low, "merged") == 0 || strcmp(low, "ignore") == 0) {
        if (out && cap > 0) snprintf(out, cap, "%s", low);
        return 1;
    }
    return 0;
}

/* 将业务表里的解决标记映射为统一词表（未知值原样返回） */
static void ScMapStoredResolution(const char* raw, char* out, size_t cap) {
    char low[32];
    if (out && cap > 0) out[0] = 0;
    if (!raw || !raw[0]) return;
    ScLowerCopy(low, sizeof(low), raw);
    if (strcmp(low, "keep_a") == 0 || strcmp(low, "local") == 0 || strcmp(low, "a") == 0 || strcmp(low, "old") == 0)
        snprintf(out, cap, "local");
    else if (strcmp(low, "keep_b") == 0 || strcmp(low, "remote") == 0 || strcmp(low, "b") == 0 || strcmp(low, "new") == 0)
        snprintf(out, cap, "remote");
    else if (strcmp(low, "keep_both") == 0 || strcmp(low, "keep_merged") == 0 || strcmp(low, "merged") == 0)
        snprintf(out, cap, "merged");
    else if (strcmp(low, "ignored") == 0 || strcmp(low, "ignore") == 0)
        snprintf(out, cap, "ignore");
    else
        snprintf(out, cap, "%.*s", (int)(cap > 1 ? cap - 1 : 0), raw);
}

/* 冲突 id：sc_ + sha256("source|table|业务键") 前 20 hex，跨次调用稳定 */
static void ScMakeId(const char* source, const char* table, const char* key, char* out, size_t cap) {
    char canon[640];
    char h[65];
    snprintf(canon, sizeof(canon), "%s|%s|%s", source ? source : "", table ? table : "", key ? key : "");
    h[0] = 0;
    Sha256Hex(canon, h);
    snprintf(out, cap, "sc_%.20s", h);
}

/* 申请一个空槽位；满了返回 NULL */
static ScConflict* ScNew(ScConflict* arr, int* n, int max) {
    ScConflict* c;
    if (!arr || !n || *n >= max) return NULL;
    c = &arr[*n];
    memset(c, 0, sizeof(*c));
    (*n)++;
    return c;
}

/* ================= 冲突检测（调用方已持 DbLock 且 g_db 非空） ================= */

/* 1) memory_conflicts */
static void ScDetectMemoryLocked(ScConflict* arr, int* n, int max) {
    sqlite3_stmt* st = NULL;
    if (S.prepare_v2(g_db,
        "SELECT COALESCE(id,''),COALESCE(case_id,''),COALESCE(key,''),COALESCE(field,''),"
        "COALESCE(value_a,''),COALESCE(value_b,''),COALESCE(item_a,''),COALESCE(item_b,''),"
        "COALESCE(status,''),COALESCE(resolution,''),COALESCE(resolved_by,''),"
        "COALESCE(created_at,''),COALESCE(resolved_at,'') "
        "FROM memory_conflicts ORDER BY COALESCE(created_at,'') DESC, id LIMIT 300", -1, &st, NULL) != SQLITE_OK)
        return;
    while (S.step(st) == SQLITE_ROW) {
        ScConflict* c = ScNew(arr, n, max);
        const char* id = ScTxt(st, 0);
        const char* cid = ScTxt(st, 1);
        const char* key = ScTxt(st, 2);
        const char* field = ScTxt(st, 3);
        const char* va = ScTxt(st, 4);
        const char* vb = ScTxt(st, 5);
        const char* ia = ScTxt(st, 6);
        const char* ib = ScTxt(st, 7);
        const char* status = ScTxt(st, 8);
        const char* res = ScTxt(st, 9);
        const char* rby = ScTxt(st, 10);
        const char* cat = ScTxt(st, 11);
        const char* rat = ScTxt(st, 12);
        char tmp[512];
        if (!c) { S.finalize(st); return; }
        ScMakeId("memory_conflict", "memory_conflicts", id, c->id, sizeof(c->id));
        snprintf(c->source, sizeof(c->source), "%s", "memory_conflict");
        snprintf(c->table, sizeof(c->table), "%s", "memory_conflicts");
        ScClip(c->record_ref, sizeof(c->record_ref), id, 120);
        ScClip(c->case_id, sizeof(c->case_id), cid, 90);
        snprintf(c->kind, sizeof(c->kind), "%s", "unresolved_conflict");
        snprintf(c->severity, sizeof(c->severity), "%s", "high");
        snprintf(c->status, sizeof(c->status), "%s", ScIsOpenStatus(status) ? "open" : "resolved");
        snprintf(tmp, sizeof(tmp), "记忆冲突 · %s", key[0] ? key : (field[0] ? field : "未命名字段"));
        ScClip(c->title, sizeof(c->title), tmp, 180);
        ScClip(c->local, sizeof(c->local), va, 240);
        ScClip(c->remote, sizeof(c->remote), vb, 240);
        snprintf(c->fields, sizeof(c->fields), "%s", "value_a,value_b");
        ScClip(c->created_at, sizeof(c->created_at), cat, 30);
        c->evidence_count = 2;
        snprintf(tmp, sizeof(tmp),
                 "跨端记忆对「%s」给出不一致取值：A=%s（%s），B=%s（%s）；当前状态 %s，须人工裁定保留/合并并落审计。",
                 key[0] ? key : (field[0] ? field : "未命名字段"), va[0] ? va : "(空)", ia[0] ? ia : "-",
                 vb[0] ? vb : "(空)", ib[0] ? ib : "-", status[0] ? status : "open");
        ScClip(c->summary, sizeof(c->summary), tmp, 400);
        if (!ScIsOpenStatus(status)) {
            ScMapStoredResolution(res, c->resolution, sizeof(c->resolution));
            ScClip(c->resolved_by, sizeof(c->resolved_by), rby, 64);
            ScClip(c->resolved_at, sizeof(c->resolved_at), rat, 30);
        }
    }
    S.finalize(st);
}

/* 2) kg_conflicts */
static void ScDetectKgLocked(ScConflict* arr, int* n, int max) {
    sqlite3_stmt* st = NULL;
    if (S.prepare_v2(g_db,
        "SELECT COALESCE(id,''),COALESCE(case_id,''),COALESCE(subject,''),COALESCE(predicate,''),"
        "COALESCE(old_object,''),COALESCE(new_object,''),COALESCE(old_fact_id,''),COALESCE(new_fact_id,''),"
        "COALESCE(status,''),COALESCE(created_at,''),COALESCE(resolved_at,'') "
        "FROM kg_conflicts ORDER BY COALESCE(created_at,'') DESC, id LIMIT 300", -1, &st, NULL) != SQLITE_OK)
        return;
    while (S.step(st) == SQLITE_ROW) {
        ScConflict* c = ScNew(arr, n, max);
        const char* id = ScTxt(st, 0);
        const char* cid = ScTxt(st, 1);
        const char* subject = ScTxt(st, 2);
        const char* pred = ScTxt(st, 3);
        const char* oldv = ScTxt(st, 4);
        const char* newv = ScTxt(st, 5);
        const char* oldf = ScTxt(st, 6);
        const char* newf = ScTxt(st, 7);
        const char* status = ScTxt(st, 8);
        const char* cat = ScTxt(st, 9);
        const char* rat = ScTxt(st, 10);
        char tmp[512];
        if (!c) { S.finalize(st); return; }
        ScMakeId("kg_conflict", "kg_conflicts", id, c->id, sizeof(c->id));
        snprintf(c->source, sizeof(c->source), "%s", "kg_conflict");
        snprintf(c->table, sizeof(c->table), "%s", "kg_conflicts");
        ScClip(c->record_ref, sizeof(c->record_ref), id, 120);
        ScClip(c->case_id, sizeof(c->case_id), cid, 90);
        snprintf(c->kind, sizeof(c->kind), "%s", "unresolved_conflict");
        snprintf(c->severity, sizeof(c->severity), "%s", "high");
        snprintf(c->status, sizeof(c->status), "%s", ScIsOpenStatus(status) ? "open" : "resolved");
        snprintf(tmp, sizeof(tmp), "图谱冲突 · %s / %s", subject[0] ? subject : "(空)", pred[0] ? pred : "(空)");
        ScClip(c->title, sizeof(c->title), tmp, 180);
        ScClip(c->local, sizeof(c->local), oldv, 240);
        ScClip(c->remote, sizeof(c->remote), newv, 240);
        snprintf(c->fields, sizeof(c->fields), "%s", "old_object,new_object");
        ScClip(c->created_at, sizeof(c->created_at), cat, 30);
        c->evidence_count = 2;
        snprintf(tmp, sizeof(tmp),
                 "知识图谱三元组（%s, %s）存在冲突：旧值 %s（事实 %s）与新值 %s（事实 %s）不一致，状态 %s。",
                 subject[0] ? subject : "(空)", pred[0] ? pred : "(空)", oldv[0] ? oldv : "(空)",
                 oldf[0] ? oldf : "-", newv[0] ? newv : "(空)", newf[0] ? newf : "-",
                 status[0] ? status : "pending");
        ScClip(c->summary, sizeof(c->summary), tmp, 400);
        if (!ScIsOpenStatus(status)) ScClip(c->resolved_at, sizeof(c->resolved_at), rat, 30);
    }
    S.finalize(st);
}

/* 3) mobile_captures：同案件同名采集项多次上传且 sha256 不一致 */
static void ScDetectMobileLocked(ScConflict* arr, int* n, int max) {
    sqlite3_stmt* gst = NULL;
    if (S.prepare_v2(g_db,
        "SELECT COALESCE(case_id,'') AS cid, "
        "COALESCE(NULLIF(title,''),NULLIF(evidence_code,''),'(untitled)') AS k, "
        "COUNT(*) AS n, COUNT(DISTINCT COALESCE(sha256,'')) AS h, COALESCE(MAX(created_at),'') AS mx "
        "FROM mobile_captures "
        "GROUP BY COALESCE(case_id,''), COALESCE(NULLIF(title,''),NULLIF(evidence_code,''),'(untitled)') "
        "HAVING COUNT(*) > 1 AND COUNT(DISTINCT COALESCE(sha256,'')) > 1 "
        "ORDER BY mx DESC LIMIT 100", -1, &gst, NULL) != SQLITE_OK)
        return;
    while (S.step(gst) == SQLITE_ROW) {
        const char* cid = ScTxt(gst, 0);
        const char* key = ScTxt(gst, 1);
        int gcount = S.column_int(gst, 2);
        int ghash = S.column_int(gst, 3);
        const char* gmax = ScTxt(gst, 4);
        sqlite3_stmt* mst = NULL;
        char id1[96] = "", sha1[96] = "", src1[48] = "", by1[48] = "", at1[40] = "";
        char id2[96] = "", sha2[96] = "", src2[48] = "", by2[48] = "", at2[40] = "";
        long long sz1 = 0, sz2 = 0;
        int have1 = 0, have2 = 0, seen = 0;
        char refs[150] = "";
        if (*n >= max) break;
        if (S.prepare_v2(g_db,
            "SELECT COALESCE(id,''),COALESCE(sha256,''),COALESCE(size,0),COALESCE(source,''),"
            "COALESCE(created_by,''),COALESCE(created_at,'') FROM mobile_captures "
            "WHERE COALESCE(case_id,'')=? AND "
            "COALESCE(NULLIF(title,''),NULLIF(evidence_code,''),'(untitled)')=? "
            "ORDER BY COALESCE(created_at,'') DESC, id DESC LIMIT 12", -1, &mst, NULL) == SQLITE_OK) {
            S.bind_text(mst, 1, cid, -1, SQLITE_TRANSIENT);
            S.bind_text(mst, 2, key, -1, SQLITE_TRANSIENT);
            while (S.step(mst) == SQLITE_ROW) {
                const char* mid = ScTxt(mst, 0);
                const char* msha = ScTxt(mst, 1);
                long long msz = S.column_int64(mst, 2);
                const char* msrc = ScTxt(mst, 3);
                const char* mby = ScTxt(mst, 4);
                const char* mat = ScTxt(mst, 5);
                if (seen < 4) {
                    if (refs[0]) ScAppend(refs, sizeof(refs), ",");
                    ScAppend(refs, sizeof(refs), mid);
                }
                seen++;
                if (!have1) {
                    snprintf(id1, sizeof(id1), "%s", mid);
                    snprintf(sha1, sizeof(sha1), "%s", msha);
                    snprintf(src1, sizeof(src1), "%s", msrc);
                    snprintf(by1, sizeof(by1), "%s", mby);
                    snprintf(at1, sizeof(at1), "%s", mat);
                    sz1 = msz;
                    have1 = 1;
                } else if (!have2 && strcmp(msha, sha1) != 0) {
                    snprintf(id2, sizeof(id2), "%s", mid);
                    snprintf(sha2, sizeof(sha2), "%s", msha);
                    snprintf(src2, sizeof(src2), "%s", msrc);
                    snprintf(by2, sizeof(by2), "%s", mby);
                    snprintf(at2, sizeof(at2), "%s", mat);
                    sz2 = msz;
                    have2 = 1;
                }
            }
            S.finalize(mst);
        }
        if (!have1 || !have2) continue;
        {
            ScConflict* c = ScNew(arr, n, max);
            char keybuf[320];
            char tmp[600];
            if (!c) break;
            snprintf(keybuf, sizeof(keybuf), "%s|%s", cid, key);
            ScMakeId("mobile_capture", "mobile_captures", keybuf, c->id, sizeof(c->id));
            snprintf(c->source, sizeof(c->source), "%s", "mobile_capture");
            snprintf(c->table, sizeof(c->table), "%s", "mobile_captures");
            ScClip(c->record_ref, sizeof(c->record_ref), refs[0] ? refs : id1, 150);
            ScClip(c->case_id, sizeof(c->case_id), cid, 90);
            snprintf(c->kind, sizeof(c->kind), "%s", "duplicate_diff");
            snprintf(c->severity, sizeof(c->severity), "%s", "medium");
            snprintf(c->status, sizeof(c->status), "%s", "open");
            snprintf(tmp, sizeof(tmp), "移动采集重复上传 · %s", key);
            ScClip(c->title, sizeof(c->title), tmp, 180);
            snprintf(tmp, sizeof(tmp), "最新 %s · sha256 %.16s · %lldB · 来源 %s · %s",
                     id1, sha1, sz1, src1[0] ? src1 : "-", at1[0] ? at1 : "-");
            ScClip(c->local, sizeof(c->local), tmp, 280);
            snprintf(tmp, sizeof(tmp), "另一版本 %s · sha256 %.16s · %lldB · 来源 %s · %s",
                     id2, sha2, sz2, src2[0] ? src2 : "-", at2[0] ? at2 : "-");
            ScClip(c->remote, sizeof(c->remote), tmp, 280);
            snprintf(c->fields, sizeof(c->fields), "%s", "sha256,size,evidence_code");
            ScClip(c->created_at, sizeof(c->created_at), gmax, 30);
            c->evidence_count = gcount;
            snprintf(tmp, sizeof(tmp),
                     "案件 %s 下同一采集项「%s」共上传 %d 次，存在 %d 个不同 sha256（内容哈希不一致），疑似多端重复或冲突上传，请核对保留版本。",
                     cid[0] ? cid : "(未指定)", key, gcount, ghash);
            ScClip(c->summary, sizeof(c->summary), tmp, 400);
            (void)by1; (void)by2;
        }
    }
    S.finalize(gst);
}

/* 4a) wenjian_steps：步骤引用本地不存在的案件 */
static void ScDetectWenjianOrphanLocked(ScConflict* arr, int* n, int max) {
    sqlite3_stmt* st = NULL;
    if (!ScTableExistsLocked("cases")) return;
    if (S.prepare_v2(g_db,
        "SELECT COALESCE(NULLIF(case_id,''), linked_case_id) AS cid, COUNT(*) AS n, "
        "COALESCE(MAX(created_at),'') AS mx, COALESCE(MIN(created_at),'') AS mn "
        "FROM wenjian_steps w WHERE "
        "(COALESCE(case_id,'')<>'' AND NOT EXISTS (SELECT 1 FROM cases c WHERE c.id=w.case_id)) OR "
        "(COALESCE(linked_case_id,'')<>'' AND NOT EXISTS (SELECT 1 FROM cases c WHERE c.id=w.linked_case_id)) "
        "GROUP BY COALESCE(NULLIF(case_id,''), linked_case_id) ORDER BY mx DESC LIMIT 100", -1, &st, NULL) != SQLITE_OK)
        return;
    while (S.step(st) == SQLITE_ROW) {
        ScConflict* c = ScNew(arr, n, max);
        const char* cid = ScTxt(st, 0);
        int cnt = S.column_int(st, 1);
        const char* mx = ScTxt(st, 2);
        const char* mn = ScTxt(st, 3);
        char tmp[512];
        if (!c) { S.finalize(st); return; }
        ScMakeId("wenjian_step", "wenjian_steps", cid, c->id, sizeof(c->id));
        snprintf(c->source, sizeof(c->source), "%s", "wenjian_step");
        snprintf(c->table, sizeof(c->table), "%s", "wenjian_steps");
        ScClip(c->record_ref, sizeof(c->record_ref), cid, 120);
        ScClip(c->case_id, sizeof(c->case_id), cid, 90);
        snprintf(c->kind, sizeof(c->kind), "%s", "orphan_case_ref");
        snprintf(c->severity, sizeof(c->severity), "%s", "medium");
        snprintf(c->status, sizeof(c->status), "%s", "open");
        snprintf(tmp, sizeof(tmp), "闻简步骤引用不存在的案件 · %s", cid);
        ScClip(c->title, sizeof(c->title), tmp, 180);
        snprintf(c->local, sizeof(c->local), "本地 cases 表无案件 %s", cid);
        snprintf(tmp, sizeof(tmp), "闻简上报 %d 条步骤引用该案件（%s ~ %s）", cnt, mn[0] ? mn : "-", mx[0] ? mx : "-");
        ScClip(c->remote, sizeof(c->remote), tmp, 280);
        snprintf(c->fields, sizeof(c->fields), "%s", "case_id,linked_case_id");
        ScClip(c->created_at, sizeof(c->created_at), mx, 30);
        c->evidence_count = cnt;
        snprintf(tmp, sizeof(tmp),
                 "闻简设备上报 %d 条步骤引用案件 %s，但本地 cases 表无此案件（可能跨端案件尚未同步或已被删除），需人工核对案件归属。",
                 cnt, cid);
        ScClip(c->summary, sizeof(c->summary), tmp, 400);
    }
    S.finalize(st);
}

/* 4b) wenjian_steps：同 session+feature+step 同时存在 failed 与 ok */
static void ScDetectWenjianStatusLocked(ScConflict* arr, int* n, int max) {
    sqlite3_stmt* st = NULL;
    if (S.prepare_v2(g_db,
        "SELECT COALESCE(session_id,'') AS sid, COALESCE(feature,'') AS feat, COALESCE(step,'') AS stp, "
        "COALESCE(case_id,'') AS cid, COUNT(*) AS n, "
        "SUM(CASE WHEN COALESCE(status,'')='failed' THEN 1 ELSE 0 END) AS nf, "
        "SUM(CASE WHEN COALESCE(status,'')='ok' THEN 1 ELSE 0 END) AS nok, "
        "COALESCE(MAX(created_at),'') AS mx FROM wenjian_steps "
        "WHERE COALESCE(session_id,'')<>'' AND COALESCE(feature,'')<>'' AND COALESCE(step,'')<>'' "
        "GROUP BY sid, feat, stp, cid HAVING nf>0 AND nok>0 ORDER BY mx DESC LIMIT 100", -1, &st, NULL) != SQLITE_OK)
        return;
    while (S.step(st) == SQLITE_ROW) {
        ScConflict* c = ScNew(arr, n, max);
        const char* sid = ScTxt(st, 0);
        const char* feat = ScTxt(st, 1);
        const char* stp = ScTxt(st, 2);
        const char* cid = ScTxt(st, 3);
        int cnt = S.column_int(st, 4);
        int nf = S.column_int(st, 5);
        int nok = S.column_int(st, 6);
        const char* mx = ScTxt(st, 7);
        char key[360];
        char ref[160];
        char tmp[512];
        if (!c) { S.finalize(st); return; }
        snprintf(key, sizeof(key), "%s|%s|%s", sid, feat, stp);
        ScMakeId("wenjian_step", "wenjian_steps", key, c->id, sizeof(c->id));
        snprintf(c->source, sizeof(c->source), "%s", "wenjian_step");
        snprintf(c->table, sizeof(c->table), "%s", "wenjian_steps");
        snprintf(ref, sizeof(ref), "%s:%s:%s", sid, feat, stp);
        ScClip(c->record_ref, sizeof(c->record_ref), ref, 150);
        ScClip(c->case_id, sizeof(c->case_id), cid, 90);
        snprintf(c->kind, sizeof(c->kind), "%s", "status_conflict");
        snprintf(c->severity, sizeof(c->severity), "%s", "medium");
        snprintf(c->status, sizeof(c->status), "%s", "open");
        snprintf(tmp, sizeof(tmp), "闻简步骤状态冲突 · %s/%s", feat, stp);
        ScClip(c->title, sizeof(c->title), tmp, 180);
        snprintf(c->local, sizeof(c->local), "失败记录 %d 条（status=failed）", nf);
        snprintf(c->remote, sizeof(c->remote), "成功记录 %d 条（status=ok）", nok);
        snprintf(c->fields, sizeof(c->fields), "%s", "status,detail_json");
        ScClip(c->created_at, sizeof(c->created_at), mx, 30);
        c->evidence_count = cnt;
        snprintf(tmp, sizeof(tmp),
                 "同一会话同一功能同一步骤（session=%s feature=%s step=%s）既有失败又有成功记录（共 %d 条），需确认是否重试成功或以哪次为准。",
                 sid, feat, stp, cnt);
        ScClip(c->summary, sizeof(c->summary), tmp, 400);
    }
    S.finalize(st);
}

/* 4c) wenjian_steps：meeting/voice/scan3d 已 started 但无终态记录 */
static void ScDetectWenjianUnclosedLocked(ScConflict* arr, int* n, int max) {
    sqlite3_stmt* st = NULL;
    if (S.prepare_v2(g_db,
        "SELECT COALESCE(w.session_id,'') AS sid, COALESCE(w.feature,'') AS feat, "
        "COALESCE(w.case_id,'') AS cid, COUNT(*) AS n, COALESCE(MAX(w.created_at),'') AS mx "
        "FROM wenjian_steps w WHERE w.step='started' AND w.feature IN ('meeting','voice','scan3d') "
        "AND COALESCE(w.session_id,'')<>'' AND NOT EXISTS ("
        "SELECT 1 FROM wenjian_steps t WHERE t.session_id=w.session_id AND t.feature=w.feature "
        "AND t.step IN ('stopped','finished','scan_stopped') AND COALESCE(t.status,'')='ok') "
        "GROUP BY sid, feat, cid ORDER BY mx DESC LIMIT 100", -1, &st, NULL) != SQLITE_OK)
        return;
    while (S.step(st) == SQLITE_ROW) {
        ScConflict* c = ScNew(arr, n, max);
        const char* sid = ScTxt(st, 0);
        const char* feat = ScTxt(st, 1);
        const char* cid = ScTxt(st, 2);
        int cnt = S.column_int(st, 3);
        const char* mx = ScTxt(st, 4);
        char key[360];
        char ref[160];
        char tmp[512];
        if (!c) { S.finalize(st); return; }
        snprintf(key, sizeof(key), "%s|%s", sid, feat);
        ScMakeId("wenjian_step", "wenjian_steps", key, c->id, sizeof(c->id));
        snprintf(c->source, sizeof(c->source), "%s", "wenjian_step");
        snprintf(c->table, sizeof(c->table), "%s", "wenjian_steps");
        snprintf(ref, sizeof(ref), "%s:%s", sid, feat);
        ScClip(c->record_ref, sizeof(c->record_ref), ref, 150);
        ScClip(c->case_id, sizeof(c->case_id), cid, 90);
        snprintf(c->kind, sizeof(c->kind), "%s", "status_conflict");
        snprintf(c->severity, sizeof(c->severity), "%s", "low");
        snprintf(c->status, sizeof(c->status), "%s", "open");
        snprintf(tmp, sizeof(tmp), "闻简会话未闭合 · %s", feat);
        ScClip(c->title, sizeof(c->title), tmp, 180);
        snprintf(c->local, sizeof(c->local), "started 记录 %d 条（最近 %s）", cnt, mx[0] ? mx : "-");
        snprintf(c->remote, sizeof(c->remote), "%s", "无终态记录（stopped/finished/scan_stopped, status=ok）");
        snprintf(c->fields, sizeof(c->fields), "%s", "step,status");
        ScClip(c->created_at, sizeof(c->created_at), mx, 30);
        c->evidence_count = cnt;
        snprintf(tmp, sizeof(tmp),
                 "会话 %s 的 %s 功能已上报 started（%d 条），但未收到 stopped/finished/scan_stopped 终态记录，可能跨端同步丢失或会话异常中断。",
                 sid, feat, cnt);
        ScClip(c->summary, sizeof(c->summary), tmp, 400);
    }
    S.finalize(st);
}

/* 5) case_wenjian_digest_state 游标/计数一致性 */
static void ScDetectDigestLocked(ScConflict* arr, int* n, int max, char warns[][SC_WARN_CAP], int* nw, int wmax) {
    sqlite3_stmt* st = NULL;
    int has_es = ScTableExistsLocked("event_stream");
    int warned_es = 0;
    if (S.prepare_v2(g_db,
        "SELECT COALESCE(case_id,''),COALESCE(last_rowid,0),COALESCE(last_at,0),"
        "COALESCE(digest_count,0),COALESCE(updated_at,'') FROM case_wenjian_digest_state "
        "ORDER BY case_id LIMIT 500", -1, &st, NULL) != SQLITE_OK)
        return;
    while (S.step(st) == SQLITE_ROW) {
        const char* cid = ScTxt(st, 0);
        long long last_rowid = S.column_int64(st, 1);
        long long digest_count = S.column_int64(st, 3);
        const char* upd = ScTxt(st, 4);
        /* 5a) 游标指向不存在/其他案件的 wenjian_steps 行 */
        if (last_rowid > 0) {
            sqlite3_stmt* pst = NULL;
            int found = 0;
            if (S.prepare_v2(g_db,
                "SELECT 1 FROM wenjian_steps WHERE rowid=? AND COALESCE(linked_case_id,'')=? LIMIT 1",
                -1, &pst, NULL) == SQLITE_OK) {
                S.bind_int64(pst, 1, last_rowid);
                S.bind_text(pst, 2, cid, -1, SQLITE_TRANSIENT);
                if (S.step(pst) == SQLITE_ROW) found = 1;
                S.finalize(pst);
            }
            if (!found) {
                ScConflict* c = ScNew(arr, n, max);
                long long mx = 0, cnt = 0;
                sqlite3_stmt* qst = NULL;
                if (!c) { S.finalize(st); return; }
                if (S.prepare_v2(g_db, "SELECT COALESCE(MAX(rowid),0),COUNT(*) FROM wenjian_steps WHERE linked=1 AND linked_case_id=?",
                                 -1, &qst, NULL) == SQLITE_OK) {
                    S.bind_text(qst, 1, cid, -1, SQLITE_TRANSIENT);
                    if (S.step(qst) == SQLITE_ROW) {
                        mx = S.column_int64(qst, 0);
                        cnt = S.column_int64(qst, 1);
                    }
                    S.finalize(qst);
                }
                ScMakeId("digest", "case_wenjian_digest_state", cid, c->id, sizeof(c->id));
                snprintf(c->source, sizeof(c->source), "%s", "digest");
                snprintf(c->table, sizeof(c->table), "%s", "case_wenjian_digest_state");
                ScClip(c->record_ref, sizeof(c->record_ref), cid, 120);
                ScClip(c->case_id, sizeof(c->case_id), cid, 90);
                snprintf(c->kind, sizeof(c->kind), "%s", "digest_mismatch");
                snprintf(c->severity, sizeof(c->severity), "%s", "medium");
                snprintf(c->status, sizeof(c->status), "%s", "open");
                {
                    char tmp[512];
                    snprintf(tmp, sizeof(tmp), "闻简摘要游标不一致 · %s", cid);
                    ScClip(c->title, sizeof(c->title), tmp, 180);
                    snprintf(tmp, sizeof(tmp), "case_wenjian_digest_state.last_rowid=%lld", last_rowid);
                    ScClip(c->local, sizeof(c->local), tmp, 280);
                    snprintf(tmp, sizeof(tmp),
                             "wenjian_steps 中无 rowid=%lld 且 linked_case_id=%s 的行（该案最大 rowid=%lld，linked 步数=%lld）",
                             last_rowid, cid, mx, cnt);
                    ScClip(c->remote, sizeof(c->remote), tmp, 280);
                    snprintf(tmp, sizeof(tmp),
                             "案件 %s 的摘要游标 last_rowid=%lld 指向的步骤行不存在或属于其他案件（digest_count=%lld），摘要聚合可能重复/漏计。",
                             cid, last_rowid, digest_count);
                    ScClip(c->summary, sizeof(c->summary), tmp, 400);
                }
                snprintf(c->fields, sizeof(c->fields), "%s", "last_rowid");
                ScClip(c->created_at, sizeof(c->created_at), upd, 30);
                c->evidence_count = 1;
            }
        }
        /* 5b) digest_count 与 event_stream 中 wenjian.digest 事件数不一致 */
        if (digest_count > 0 && has_es) {
            sqlite3_stmt* est = NULL;
            long long evcnt = 0;
            char needle[256];
            snprintf(needle, sizeof(needle), "\"case_id\":\"%s\"", cid);
            if (S.prepare_v2(g_db,
                "SELECT COUNT(*) FROM event_stream WHERE type='wenjian.digest' AND instr(payload, ?) > 0",
                -1, &est, NULL) == SQLITE_OK) {
                S.bind_text(est, 1, needle, -1, SQLITE_TRANSIENT);
                if (S.step(est) == SQLITE_ROW) evcnt = S.column_int64(est, 0);
                S.finalize(est);
            }
            if (evcnt != digest_count) {
                ScConflict* c = ScNew(arr, n, max);
                char key[200];
                char tmp[512];
                if (!c) { S.finalize(st); return; }
                snprintf(key, sizeof(key), "count|%s", cid);
                ScMakeId("digest", "case_wenjian_digest_state", key, c->id, sizeof(c->id));
                snprintf(c->source, sizeof(c->source), "%s", "digest");
                snprintf(c->table, sizeof(c->table), "%s", "case_wenjian_digest_state");
                ScClip(c->record_ref, sizeof(c->record_ref), cid, 120);
                ScClip(c->case_id, sizeof(c->case_id), cid, 90);
                snprintf(c->kind, sizeof(c->kind), "%s", "digest_mismatch");
                snprintf(c->severity, sizeof(c->severity), "%s", "low");
                snprintf(c->status, sizeof(c->status), "%s", "open");
                snprintf(tmp, sizeof(tmp), "闻简摘要计数不一致 · %s", cid);
                ScClip(c->title, sizeof(c->title), tmp, 180);
                snprintf(tmp, sizeof(tmp), "digest_count=%lld（last_rowid=%lld，updated_at=%s）",
                         digest_count, last_rowid, upd[0] ? upd : "-");
                ScClip(c->local, sizeof(c->local), tmp, 280);
                snprintf(tmp, sizeof(tmp), "event_stream 中该案 wenjian.digest 事件 %lld 条", evcnt);
                ScClip(c->remote, sizeof(c->remote), tmp, 280);
                snprintf(tmp, sizeof(tmp),
                         "案件 %s 的 case_wenjian_digest_state.digest_count=%lld，但 event_stream 中该案 wenjian.digest 事件仅 %lld 条，摘要计数与事件流不一致。",
                         cid, digest_count, evcnt);
                ScClip(c->summary, sizeof(c->summary), tmp, 400);
                snprintf(c->fields, sizeof(c->fields), "%s", "digest_count");
                ScClip(c->created_at, sizeof(c->created_at), upd, 30);
                c->evidence_count = 1;
            }
        } else if (digest_count > 0 && !has_es && !warned_es) {
            warned_es = 1;
            ScWarn(warns, nw, wmax, "缺少表 event_stream，已跳过闻简摘要计数一致性检测");
        }
    }
    S.finalize(st);
}

/* 叠加自建解决记录表：命中检测结果的做 resolved 标注；未命中的保留为历史已解决条目 */
static void ScJoinResolutionsLocked(ScConflict* arr, int* n, int max) {
    sqlite3_stmt* st = NULL;
    if (!ScTableExistsLocked("sync_conflict_resolutions")) return;
    if (S.prepare_v2(g_db,
        "SELECT COALESCE(conflict_id,''),COALESCE(source,''),COALESCE(table_name,''),COALESCE(record_ref,''),"
        "COALESCE(case_id,''),COALESCE(kind,''),COALESCE(title,''),COALESCE(summary,''),"
        "COALESCE(local_value,''),COALESCE(remote_value,''),COALESCE(severity,''),COALESCE(resolution,''),"
        "COALESCE(merged_value,''),COALESCE(actor,''),COALESCE(note,''),COALESCE(resolved_at,''),COALESCE(created_at,'') "
        "FROM sync_conflict_resolutions ORDER BY COALESCE(resolved_at,'') DESC, conflict_id LIMIT 1000",
        -1, &st, NULL) != SQLITE_OK)
        return;
    while (S.step(st) == SQLITE_ROW) {
        const char* cid = ScTxt(st, 0);
        int i, found = -1;
        for (i = 0; i < *n; i++) {
            if (strcmp(arr[i].id, cid) == 0) { found = i; break; }
        }
        if (found >= 0) {
            ScConflict* c = &arr[found];
            snprintf(c->status, sizeof(c->status), "%s", "resolved");
            ScClip(c->resolution, sizeof(c->resolution), ScTxt(st, 11), 30);
            ScClip(c->merged_value, sizeof(c->merged_value), ScTxt(st, 12), 280);
            ScClip(c->resolved_by, sizeof(c->resolved_by), ScTxt(st, 13), 64);
            ScClip(c->note, sizeof(c->note), ScTxt(st, 14), 300);
            ScClip(c->resolved_at, sizeof(c->resolved_at), ScTxt(st, 15), 30);
        } else if (*n < max && cid[0]) {
            ScConflict* c = &arr[*n];
            memset(c, 0, sizeof(*c));
            (*n)++;
            ScClip(c->id, sizeof(c->id), cid, 60);
            ScClip(c->source, sizeof(c->source), ScTxt(st, 1)[0] ? ScTxt(st, 1) : "unknown", 20);
            ScClip(c->table, sizeof(c->table), ScTxt(st, 2), 30);
            ScClip(c->record_ref, sizeof(c->record_ref), ScTxt(st, 3), 150);
            ScClip(c->case_id, sizeof(c->case_id), ScTxt(st, 4), 90);
            ScClip(c->kind, sizeof(c->kind), ScTxt(st, 5)[0] ? ScTxt(st, 5) : "resolved_record", 30);
            {
                char tmp[220];
                snprintf(tmp, sizeof(tmp), "%s", ScTxt(st, 6)[0] ? ScTxt(st, 6) : "已解决冲突（历史解决记录）");
                ScClip(c->title, sizeof(c->title), tmp, 180);
            }
            ScClip(c->summary, sizeof(c->summary), ScTxt(st, 7), 400);
            ScClip(c->local, sizeof(c->local), ScTxt(st, 8), 280);
            ScClip(c->remote, sizeof(c->remote), ScTxt(st, 9), 280);
            snprintf(c->fields, sizeof(c->fields), "%s", "");
            ScClip(c->severity, sizeof(c->severity), ScTxt(st, 10)[0] ? ScTxt(st, 10) : "low", 10);
            snprintf(c->status, sizeof(c->status), "%s", "resolved");
            ScClip(c->created_at, sizeof(c->created_at), ScTxt(st, 16)[0] ? ScTxt(st, 16) : ScTxt(st, 15), 30);
            c->evidence_count = 1;
            ScClip(c->resolution, sizeof(c->resolution), ScTxt(st, 11), 30);
            ScClip(c->merged_value, sizeof(c->merged_value), ScTxt(st, 12), 280);
            ScClip(c->resolved_by, sizeof(c->resolved_by), ScTxt(st, 13), 64);
            ScClip(c->note, sizeof(c->note), ScTxt(st, 14), 300);
            ScClip(c->resolved_at, sizeof(c->resolved_at), ScTxt(st, 15), 30);
        }
    }
    S.finalize(st);
}

/* 全量真实检测。调用方已持 DbLock 且 g_db 非空。返回条数写入 *n。 */
static void ScDetectLocked(ScConflict* arr, int* n, int max, char warns[][SC_WARN_CAP], int* nw, int wmax) {
    *n = 0;
    if (!g_db) return;
    if (ScTableExistsLocked("memory_conflicts")) ScDetectMemoryLocked(arr, n, max);
    else ScWarn(warns, nw, wmax, "缺少表 memory_conflicts，已跳过该来源");
    if (ScTableExistsLocked("kg_conflicts")) ScDetectKgLocked(arr, n, max);
    else ScWarn(warns, nw, wmax, "缺少表 kg_conflicts，已跳过该来源");
    if (ScTableExistsLocked("mobile_captures")) ScDetectMobileLocked(arr, n, max);
    else ScWarn(warns, nw, wmax, "缺少表 mobile_captures，已跳过该来源");
    if (ScTableExistsLocked("wenjian_steps")) {
        if (!ScTableExistsLocked("cases"))
            ScWarn(warns, nw, wmax, "缺少表 cases，已跳过闻简孤儿案件引用检测");
        ScDetectWenjianOrphanLocked(arr, n, max);
        ScDetectWenjianStatusLocked(arr, n, max);
        ScDetectWenjianUnclosedLocked(arr, n, max);
    } else {
        ScWarn(warns, nw, wmax, "缺少表 wenjian_steps，已跳过该来源");
    }
    if (ScTableExistsLocked("case_wenjian_digest_state"))
        ScDetectDigestLocked(arr, n, max, warns, nw, wmax);
    else
        ScWarn(warns, nw, wmax, "缺少表 case_wenjian_digest_state，已跳过该来源");
    ScJoinResolutionsLocked(arr, n, max);
    if (*n >= max)
        ScWarn(warns, nw, wmax, "冲突数量达到上限 500，部分结果可能被截断");
}

/* ================= 请求解析/筛选 ================= */

/* 将请求 source 值规范化为内部来源名；成功返回 1（空串表示 all），未知返回 0 */
static int ScNormSource(const char* in, char* out, size_t cap) {
    char low[48];
    if (out && cap > 0) out[0] = 0;
    if (!in || !in[0]) return 1;
    ScLowerCopy(low, sizeof(low), in);
    if (strcmp(low, "all") == 0) return 1;
    if (strcmp(low, "mobile_captures") == 0 || strcmp(low, "mobile_capture") == 0) { snprintf(out, cap, "mobile_capture"); return 1; }
    if (strcmp(low, "wenjian_steps") == 0 || strcmp(low, "wenjian_step") == 0) { snprintf(out, cap, "wenjian_step"); return 1; }
    if (strcmp(low, "kg_conflicts") == 0 || strcmp(low, "kg_conflict") == 0) { snprintf(out, cap, "kg_conflict"); return 1; }
    if (strcmp(low, "memory_conflicts") == 0 || strcmp(low, "memory_conflict") == 0) { snprintf(out, cap, "memory_conflict"); return 1; }
    if (strcmp(low, "digest") == 0) { snprintf(out, cap, "digest"); return 1; }
    return 0;
}

static int ScSeverityRank(const char* s) {
    if (s && strcmp(s, "high") == 0) return 0;
    if (s && strcmp(s, "medium") == 0) return 1;
    return 2;
}

/* 排序：open 在前 -> severity(high>medium>low) -> created_at 倒序 -> id 升序 */
static int ScCmpConflict(const void* a, const void* b) {
    const ScConflict* x = *(const ScConflict* const*)a;
    const ScConflict* y = *(const ScConflict* const*)b;
    int ox = strcmp(x->status, "open") == 0 ? 0 : 1;
    int oy = strcmp(y->status, "open") == 0 ? 0 : 1;
    int sx, sy, cr;
    if (ox != oy) return ox - oy;
    sx = ScSeverityRank(x->severity);
    sy = ScSeverityRank(y->severity);
    if (sx != sy) return sx - sy;
    cr = strcmp(y->created_at, x->created_at);
    if (cr != 0) return cr;
    return strcmp(x->id, y->id);
}

static cJSON* ScFieldsArray(const char* csv) {
    cJSON* arr = cJSON_CreateArray();
    char tmp[96];
    char* p;
    if (!arr) return NULL;
    snprintf(tmp, sizeof(tmp), "%s", csv ? csv : "");
    p = tmp;
    while (*p) {
        char* comma = strchr(p, ',');
        char* end;
        if (comma) *comma = 0;
        while (*p == ' ') p++;
        end = p + strlen(p);
        while (end > p && (end[-1] == ' ' || end[-1] == '\t')) *--end = 0;
        if (*p) cJSON_AddItemToArray(arr, cJSON_CreateString(p));
        if (!comma) break;
        p = comma + 1;
    }
    return arr;
}

static cJSON* ScConflictToJson(const ScConflict* c) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddStringToObject(o, "id", c->id);
    cJSON_AddStringToObject(o, "source", c->source);
    cJSON_AddStringToObject(o, "table", c->table);
    cJSON_AddStringToObject(o, "record_ref", c->record_ref);
    cJSON_AddStringToObject(o, "case_id", c->case_id);
    cJSON_AddStringToObject(o, "kind", c->kind);
    cJSON_AddStringToObject(o, "title", c->title);
    cJSON_AddStringToObject(o, "summary", c->summary);
    cJSON_AddStringToObject(o, "local", c->local);
    cJSON_AddStringToObject(o, "remote", c->remote);
    cJSON_AddItemToObject(o, "fields", ScFieldsArray(c->fields));
    cJSON_AddStringToObject(o, "severity", c->severity);
    cJSON_AddStringToObject(o, "status", c->status);
    cJSON_AddStringToObject(o, "created_at", c->created_at);
    cJSON_AddNumberToObject(o, "evidence_count", c->evidence_count);
    cJSON_AddStringToObject(o, "resolution", c->resolution);
    cJSON_AddStringToObject(o, "merged_value", c->merged_value);
    cJSON_AddStringToObject(o, "resolved_by", c->resolved_by);
    cJSON_AddStringToObject(o, "resolved_at", c->resolved_at);
    cJSON_AddStringToObject(o, "note", c->note);
    return o;
}

static void ScCountInc(cJSON* obj, const char* key) {
    cJSON* it;
    if (!obj || !key || !key[0]) return;
    it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (it && cJSON_IsNumber(it)) {
        it->valuedouble += 1;
        it->valueint = (int)it->valuedouble;
    } else {
        cJSON_AddNumberToObject(obj, key, 1);
    }
}

/* ================= 入口 1：XzSyncConflicts（只读） ================= */

char* XzSyncConflicts(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    char case_id[96] = "";
    char source_req[48] = "";
    char source_internal[24] = "";
    char status_req[24] = "";
    char status_filter[16] = "";
    char summary[600];
    double lim_num = 50;
    int limit = 50;
    ScConflict* arr = NULL;
    ScConflict** sel = NULL;
    char warns[SC_MAX_WARN][SC_WARN_CAP];
    int nw = 0, nall = 0;
    int i, total = 0, returned = 0;
    int cnt_open = 0, cnt_resolved = 0, sev_high = 0, sev_medium = 0, sev_low = 0;
    cJSON* out = NULL;
    cJSON* conflicts_arr = NULL;
    cJSON* by_source = NULL;
    cJSON* by_sev = NULL;
    cJSON* counts = NULL;
    cJSON* warn_arr = NULL;
    cJSON* filters = NULL;
    char now[32];

    if (err && err_cap > 0) err[0] = 0;

    if (!req_json || !req_json[0]) {
        root = cJSON_CreateObject();
    } else {
        root = cJSON_Parse(req_json);
        if (!root) return ScFail(SC_TOOL_CONFLICTS, "BAD_REQUEST", "请求 JSON 解析失败", err, err_cap);
    }
    if (!root) return ScFail(SC_TOOL_CONFLICTS, "DB_ERROR", "内存不足", err, err_cap);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return ScFail(SC_TOOL_CONFLICTS, "BAD_REQUEST", "请求 JSON 不是对象", err, err_cap);
    }
    ScJStr(root, "case_id", case_id, (int)sizeof(case_id), 90);
    ScJStr(root, "source", source_req, (int)sizeof(source_req), 40);
    ScJStr(root, "status", status_req, (int)sizeof(status_req), 20);
    if (ScJNum(root, "limit", &lim_num)) {
        limit = (int)lim_num;
        if (limit < 1) limit = 1;
        if (limit > 200) limit = 200;
    }
    if (!ScNormSource(source_req, source_internal, sizeof(source_internal))) {
        cJSON_Delete(root);
        return ScFail(SC_TOOL_CONFLICTS, "BAD_REQUEST",
                      "source 仅支持 all|mobile_captures|wenjian_steps|kg_conflicts|memory_conflicts|digest", err, err_cap);
    }
    {
        char low[24];
        ScLowerCopy(low, sizeof(low), status_req);
        if (low[0] == 0 || strcmp(low, "all") == 0) status_filter[0] = 0;
        else if (strcmp(low, "open") == 0 || strcmp(low, "resolved") == 0) snprintf(status_filter, sizeof(status_filter), "%s", low);
        else {
            cJSON_Delete(root);
            return ScFail(SC_TOOL_CONFLICTS, "BAD_REQUEST", "status 仅支持 all|open|resolved", err, err_cap);
        }
    }
    cJSON_Delete(root);

    arr = (ScConflict*)calloc(SC_MAX, sizeof(ScConflict));
    if (!arr) return ScFail(SC_TOOL_CONFLICTS, "DB_ERROR", "内存不足", err, err_cap);
    sel = (ScConflict**)calloc(SC_MAX, sizeof(ScConflict*));
    if (!sel) { free(arr); return ScFail(SC_TOOL_CONFLICTS, "DB_ERROR", "内存不足", err, err_cap); }

    DbLock();
    if (!g_db) {
        DbUnlock();
        free(arr); free(sel);
        return ScFail(SC_TOOL_CONFLICTS, "DB_UNAVAILABLE", "数据库未就绪", err, err_cap);
    }
    ScDetectLocked(arr, &nall, SC_MAX, warns, &nw, SC_MAX_WARN);
    if (case_id[0] && ScTableExistsLocked("cases")) {
        sqlite3_stmt* cst = NULL;
        int exists = 0;
        if (S.prepare_v2(g_db, "SELECT 1 FROM cases WHERE id=? LIMIT 1", -1, &cst, NULL) == SQLITE_OK) {
            S.bind_text(cst, 1, case_id, -1, SQLITE_TRANSIENT);
            if (S.step(cst) == SQLITE_ROW) exists = 1;
            S.finalize(cst);
        }
        if (!exists) {
            char w[220];
            snprintf(w, sizeof(w), "案件 %s 未在 cases 表找到，仅按冲突表原始 case_id 过滤", case_id);
            ScWarn(warns, &nw, SC_MAX_WARN, w);
        }
    }
    DbUnlock();

    /* 筛选 */
    for (i = 0; i < nall; i++) {
        if (source_internal[0] && strcmp(arr[i].source, source_internal) != 0) continue;
        if (case_id[0] && strcmp(arr[i].case_id, case_id) != 0) continue;
        if (status_filter[0] && strcmp(arr[i].status, status_filter) != 0) continue;
        sel[total++] = &arr[i];
    }
    for (i = 0; i < total; i++) {
        const ScConflict* c = sel[i];
        if (strcmp(c->status, "open") == 0) cnt_open++; else cnt_resolved++;
        if (strcmp(c->severity, "high") == 0) sev_high++;
        else if (strcmp(c->severity, "medium") == 0) sev_medium++;
        else sev_low++;
    }
    if (total > 1) qsort(sel, (size_t)total, sizeof(ScConflict*), ScCmpConflict);
    returned = total < limit ? total : limit;

    /* 输出 JSON */
    out = cJSON_CreateObject();
    conflicts_arr = cJSON_CreateArray();
    by_source = cJSON_CreateObject();
    by_sev = cJSON_CreateObject();
    counts = cJSON_CreateObject();
    warn_arr = cJSON_CreateArray();
    filters = cJSON_CreateObject();
    if (!out || !conflicts_arr || !by_source || !by_sev || !counts || !warn_arr || !filters) {
        if (out) cJSON_Delete(out);
        if (conflicts_arr) cJSON_Delete(conflicts_arr);
        if (by_source) cJSON_Delete(by_source);
        if (by_sev) cJSON_Delete(by_sev);
        if (counts) cJSON_Delete(counts);
        if (warn_arr) cJSON_Delete(warn_arr);
        if (filters) cJSON_Delete(filters);
        free(arr); free(sel);
        return ScFail(SC_TOOL_CONFLICTS, "DB_ERROR", "内存不足", err, err_cap);
    }

    cJSON_AddNumberToObject(by_source, "memory_conflict", 0);
    cJSON_AddNumberToObject(by_source, "kg_conflict", 0);
    cJSON_AddNumberToObject(by_source, "mobile_capture", 0);
    cJSON_AddNumberToObject(by_source, "wenjian_step", 0);
    cJSON_AddNumberToObject(by_source, "digest", 0);
    for (i = 0; i < total; i++) ScCountInc(by_source, sel[i]->source);
    cJSON_AddNumberToObject(by_sev, "high", sev_high);
    cJSON_AddNumberToObject(by_sev, "medium", sev_medium);
    cJSON_AddNumberToObject(by_sev, "low", sev_low);
    cJSON_AddNumberToObject(counts, "open", cnt_open);
    cJSON_AddNumberToObject(counts, "resolved", cnt_resolved);
    cJSON_AddItemToObject(counts, "by_source", by_source);
    cJSON_AddItemToObject(counts, "by_severity", by_sev);

    for (i = 0; i < returned; i++) {
        cJSON* item = ScConflictToJson(sel[i]);
        if (item) cJSON_AddItemToArray(conflicts_arr, item);
    }
    for (i = 0; i < nw; i++) cJSON_AddItemToArray(warn_arr, cJSON_CreateString(warns[i]));

    NowStr(now, (int)sizeof(now));
    if (total > 0) {
        snprintf(summary, sizeof(summary),
                 "共检出 %d 条跨端同步冲突（未解决 %d 条，已解决 %d 条；高 %d / 中 %d / 低 %d）。来源均为真实同步相关表，须人工复核后逐条解决并写入审计。",
                 total, cnt_open, cnt_resolved, sev_high, sev_medium, sev_low);
    } else {
        snprintf(summary, sizeof(summary),
                 "当前筛选范围内未检出跨端同步冲突（未解决 0 条，已解决 0 条）；真实同步表中无待处理冲突。");
    }

    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "tool", SC_TOOL_CONFLICTS);
    cJSON_AddStringToObject(out, "summary", summary);
    cJSON_AddItemToObject(out, "conflicts", conflicts_arr);
    cJSON_AddItemToObject(out, "counts", counts);
    cJSON_AddNumberToObject(out, "total", total);
    cJSON_AddNumberToObject(out, "returned", returned);
    cJSON_AddBoolToObject(out, "truncated", total > returned);
    cJSON_AddItemToObject(out, "warnings", warn_arr);
    cJSON_AddStringToObject(filters, "case_id", case_id);
    cJSON_AddStringToObject(filters, "source", source_req[0] ? source_req : "all");
    cJSON_AddStringToObject(filters, "status", status_filter[0] ? status_filter : "all");
    cJSON_AddNumberToObject(filters, "limit", limit);
    cJSON_AddItemToObject(out, "filters", filters);
    cJSON_AddStringToObject(out, "generated_at", now);
    cJSON_AddBoolToObject(out, "requires_human_review", 1);

    free(arr);
    free(sel);
    {
        char* s = cJSON_PrintUnformatted(out);
        cJSON_Delete(out);
        return s ? s : ScFail(SC_TOOL_CONFLICTS, "DB_ERROR", "结果序列化失败", err, err_cap);
    }
}

/* ================= 入口 2 辅助：执行 UPDATE/INSERT 并读取 changes ================= */

static int ScExecChangesLocked(const char* sql, const char* params[], int nparams, int* changes_out) {
    sqlite3_stmt* st = NULL;
    int rc;
    if (changes_out) *changes_out = 0;
    if (!g_db || !sql) return 0;
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) return 0;
    {
        int i;
        for (i = 0; i < nparams; i++) S.bind_text(st, i + 1, params[i] ? params[i] : "", -1, SQLITE_TRANSIENT);
    }
    rc = S.step(st);
    if (changes_out && S.changes) *changes_out = S.changes(g_db);
    S.finalize(st);
    return (rc == SQLITE_DONE || rc == SQLITE_ROW) ? 1 : 0;
}

static int ScQueryIntLocked(const char* sql, const char* p1, long long* out, int* has_row) {
    sqlite3_stmt* st = NULL;
    int ok = 0;
    if (has_row) *has_row = 0;
    if (!g_db) return 0;
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) return 0;
    if (p1) S.bind_text(st, 1, p1, -1, SQLITE_TRANSIENT);
    if (S.step(st) == SQLITE_ROW) {
        if (out) *out = S.column_int64(st, 0);
        if (has_row) *has_row = 1;
        ok = 1;
    }
    S.finalize(st);
    return ok;
}

static int ScQueryTextLocked(const char* sql, const char* p1, char* out, int cap, int* has_row) {
    sqlite3_stmt* st = NULL;
    int ok = 0;
    if (out && cap > 0) out[0] = 0;
    if (has_row) *has_row = 0;
    if (!g_db) return 0;
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) return 0;
    if (p1) S.bind_text(st, 1, p1, -1, SQLITE_TRANSIENT);
    if (S.step(st) == SQLITE_ROW) {
        if (out && cap > 0) ScClip(out, (size_t)cap, ScTxt(st, 0), (size_t)cap - 1);
        if (has_row) *has_row = 1;
        ok = 1;
    }
    S.finalize(st);
    return ok;
}

/* ================= 入口 2：XzSyncResolve（写操作） ================= */

char* XzSyncResolve(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    char id[64] = "";
    char res_raw[32] = "";
    char res_norm[16] = "";
    char merged_value[300] = "";
    char actor[72] = "";
    char note[320] = "";
    ScConflict* arr = NULL;
    ScConflict cf;
    char warns[8][SC_WARN_CAP];
    int nw = 0, nall = 0, i, fi = -1;
    char now[40] = "";
    int audit_ok = 0, had_prev = 0, table_changed = 0, changes = 0;
    int strategy_update = 0;
    char prev_res[64] = "";
    char business_res[320] = "";
    const char* business_table = "";
    long long rid = 0;
    int has_row = 0;
    int rc;
    char detail[700];
    char msg[500];
    cJSON* out = NULL;

    if (err && err_cap > 0) err[0] = 0;
    if (!req_json || !req_json[0])
        return ScFail(SC_TOOL_RESOLVE, "BAD_REQUEST", "请求为空", err, err_cap);
    root = cJSON_Parse(req_json);
    if (!root)
        return ScFail(SC_TOOL_RESOLVE, "BAD_REQUEST", "请求 JSON 解析失败", err, err_cap);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return ScFail(SC_TOOL_RESOLVE, "BAD_REQUEST", "请求 JSON 不是对象", err, err_cap);
    }
    ScJStr(root, "id", id, (int)sizeof(id), 60);
    ScJStr(root, "resolution", res_raw, (int)sizeof(res_raw), 28);
    ScJStr(root, "merged_value", merged_value, (int)sizeof(merged_value), 280);
    ScJStr(root, "actor", actor, (int)sizeof(actor), 64);
    ScJStr(root, "note", note, (int)sizeof(note), 300);
    cJSON_Delete(root);
    root = NULL;

    if (!id[0])
        return ScFail(SC_TOOL_RESOLVE, "BAD_REQUEST", "id 不能为空", err, err_cap);
    if (!res_raw[0])
        return ScFail(SC_TOOL_RESOLVE, "BAD_REQUEST", "resolution 不能为空（仅支持 local|remote|merged|ignore）", err, err_cap);
    if (!ScNormResolution(res_raw, res_norm, sizeof(res_norm)))
        return ScFail(SC_TOOL_RESOLVE, "UNSUPPORTED", "不支持的 resolution（仅支持 local|remote|merged|ignore）", err, err_cap);
    if (!actor[0]) snprintf(actor, sizeof(actor), "%s", "system");

    arr = (ScConflict*)calloc(SC_MAX, sizeof(ScConflict));
    if (!arr) return ScFail(SC_TOOL_RESOLVE, "DB_ERROR", "内存不足", err, err_cap);

    DbLock();
    if (!g_db) {
        DbUnlock();
        free(arr);
        return ScFail(SC_TOOL_RESOLVE, "DB_UNAVAILABLE", "数据库未就绪", err, err_cap);
    }
    ScDetectLocked(arr, &nall, SC_MAX, warns, &nw, 8);
    for (i = 0; i < nall; i++) {
        if (strcmp(arr[i].id, id) == 0) { fi = i; break; }
    }
    if (fi < 0) {
        DbUnlock();
        free(arr);
        return ScFail(SC_TOOL_RESOLVE, "NOT_FOUND",
                      "未找到该冲突 id（可能未检出或真实数据已变化），请重新调用 /sync/conflicts 检测后再解决",
                      err, err_cap);
    }
    cf = arr[fi];
    free(arr);
    arr = NULL;

    /* 确保解决记录表存在 */
    if (S.exec(g_db, SC_RES_TABLE_SQL, NULL, NULL, NULL) != SQLITE_OK) {
        DbUnlock();
        return ScFail(SC_TOOL_RESOLVE, "DB_ERROR", "创建 sync_conflict_resolutions 表失败（数据库可能只读）", err, err_cap);
    }
    if (S.exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
        DbUnlock();
        return ScFail(SC_TOOL_RESOLVE, "DB_ERROR", "开启事务失败（数据库忙或不可写）", err, err_cap);
    }

    NowStr(now, (int)sizeof(now));

    /* 1) 按来源更新真实业务表（仅可安全改写状态的来源） */
    if (strcmp(cf.source, "memory_conflict") == 0) {
        const char* p[4];
        if (strcmp(res_norm, "local") == 0) snprintf(business_res, sizeof(business_res), "%s", "keep_a");
        else if (strcmp(res_norm, "remote") == 0) snprintf(business_res, sizeof(business_res), "%s", "keep_b");
        else if (strcmp(res_norm, "merged") == 0) snprintf(business_res, sizeof(business_res), "%s", merged_value[0] ? merged_value : "keep_merged");
        else snprintf(business_res, sizeof(business_res), "%s", "ignored");
        p[0] = business_res; p[1] = actor; p[2] = now; p[3] = cf.record_ref;
        if (!ScExecChangesLocked("UPDATE memory_conflicts SET status='resolved', resolution=?, resolved_by=?, resolved_at=? WHERE id=?",
                                 p, 4, &changes)) {
            S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
            DbUnlock();
            return ScFail(SC_TOOL_RESOLVE, "DB_ERROR", "更新 memory_conflicts 失败，已回滚", err, err_cap);
        }
        business_table = "memory_conflicts";
        strategy_update = 1;
        if (changes > 0) table_changed = 1;
    } else if (strcmp(cf.source, "kg_conflict") == 0) {
        const char* p[2];
        p[0] = now; p[1] = cf.record_ref;
        if (!ScExecChangesLocked("UPDATE kg_conflicts SET status='resolved', resolved_at=? WHERE id=?",
                                 p, 2, &changes)) {
            S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
            DbUnlock();
            return ScFail(SC_TOOL_RESOLVE, "DB_ERROR", "更新 kg_conflicts 失败，已回滚", err, err_cap);
        }
        business_table = "kg_conflicts";
        strategy_update = 1;
        if (changes > 0) table_changed = 1;
    }

    /* 2) 读取旧解决记录（重复解决场景） */
    {
        char old[64];
        int row = 0;
        if (ScQueryTextLocked("SELECT COALESCE(resolution,'') FROM sync_conflict_resolutions WHERE conflict_id=? LIMIT 1",
                              cf.id, old, (int)sizeof(old), &row) && row) {
            had_prev = 1;
            snprintf(prev_res, sizeof(prev_res), "%s", old);
        }
    }

    /* 3) UPSERT 解决记录 */
    {
        const char* p[18];
        p[0] = cf.id; p[1] = cf.source; p[2] = cf.table; p[3] = cf.record_ref; p[4] = cf.case_id;
        p[5] = cf.kind; p[6] = cf.title; p[7] = cf.summary; p[8] = cf.local; p[9] = cf.remote;
        p[10] = cf.severity; p[11] = res_norm; p[12] = merged_value; p[13] = actor; p[14] = note;
        p[15] = now; p[16] = now; p[17] = now;
        if (!ScExecChangesLocked(
                "INSERT INTO sync_conflict_resolutions(conflict_id,source,table_name,record_ref,case_id,kind,"
                "title,summary,local_value,remote_value,severity,resolution,merged_value,actor,note,"
                "resolved_at,created_at,updated_at) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?) "
                "ON CONFLICT(conflict_id) DO UPDATE SET source=excluded.source, table_name=excluded.table_name, "
                "record_ref=excluded.record_ref, case_id=excluded.case_id, kind=excluded.kind, title=excluded.title, "
                "summary=excluded.summary, local_value=excluded.local_value, remote_value=excluded.remote_value, "
                "severity=excluded.severity, resolution=excluded.resolution, merged_value=excluded.merged_value, "
                "actor=excluded.actor, note=excluded.note, resolved_at=excluded.resolved_at, updated_at=excluded.updated_at",
                p, 18, &changes)) {
            S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
            DbUnlock();
            return ScFail(SC_TOOL_RESOLVE, "DB_ERROR", "写入 sync_conflict_resolutions 失败，已回滚", err, err_cap);
        }
    }
    /* 4) 取 rowid 供审计定位 */
    if (!ScQueryIntLocked("SELECT rowid FROM sync_conflict_resolutions WHERE conflict_id=? LIMIT 1",
                          cf.id, &rid, &has_row) || !has_row) {
        S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
        DbUnlock();
        return ScFail(SC_TOOL_RESOLVE, "DB_ERROR", "读取解决记录 rowid 失败，已回滚", err, err_cap);
    }
    /* 5) 审计（当前事务内加入，由本事务统一提交/回滚） */
    {
        char ids[32];
        snprintf(ids, sizeof(ids), "%lld", rid);
        snprintf(detail, sizeof(detail),
                 "conflict=%s source=%s table=%s ref=%s resolution=%s business_changed=%d merged_len=%d note=%s",
                 cf.id, cf.source, cf.table, cf.record_ref, res_norm, table_changed,
                 (int)strlen(merged_value), note);
        detail[sizeof(detail) - 1] = 0;
        audit_ok = Audit(actor, "SYNC_CONFLICT_RESOLVE", "sync_conflict_resolutions", ids, detail);
        if (!audit_ok) {
            S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
            DbUnlock();
            return ScFail(SC_TOOL_RESOLVE, "DB_ERROR", "写审计（audit_events）失败，已回滚", err, err_cap);
        }
    }
    rc = S.exec(g_db, "COMMIT", NULL, NULL, NULL);
    if (rc != SQLITE_OK) {
        S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
        DbUnlock();
        return ScFail(SC_TOOL_RESOLVE, "DB_ERROR", "提交事务失败，已回滚", err, err_cap);
    }
    DbUnlock();

    /* 6) 响应 */
    out = cJSON_CreateObject();
    if (!out) return ScFail(SC_TOOL_RESOLVE, "DB_ERROR", "内存不足", err, err_cap);
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "tool", SC_TOOL_RESOLVE);
    cJSON_AddStringToObject(out, "id", cf.id);
    cJSON_AddStringToObject(out, "resolution", res_norm);
    cJSON_AddBoolToObject(out, "resolved", 1);
    cJSON_AddStringToObject(out, "source", cf.source);
    cJSON_AddStringToObject(out, "table", cf.table);
    cJSON_AddStringToObject(out, "record_ref", cf.record_ref);
    cJSON_AddStringToObject(out, "case_id", cf.case_id);
    cJSON_AddStringToObject(out, "actor", actor);
    cJSON_AddStringToObject(out, "resolved_at", now);
    cJSON_AddStringToObject(out, "merged_value", merged_value);
    cJSON_AddStringToObject(out, "note", note);
    cJSON_AddStringToObject(out, "previous_resolution", had_prev ? prev_res : "");
    {
        cJSON* applied = cJSON_CreateObject();
        if (applied) {
            cJSON_AddBoolToObject(applied, "table_changed", table_changed ? 1 : 0);
            cJSON_AddStringToObject(applied, "strategy", strategy_update ? "update_business_status" : "record_only");
            cJSON_AddStringToObject(applied, "business_table", business_table);
            cJSON_AddStringToObject(applied, "business_row", cf.record_ref);
            cJSON_AddStringToObject(applied, "business_resolution", table_changed ? business_res : "");
            cJSON_AddNumberToObject(applied, "resolution_row", (double)rid);
            cJSON_AddStringToObject(applied, "merged_value", merged_value);
            cJSON_AddItemToObject(out, "applied", applied);
        }
    }
    cJSON_AddBoolToObject(out, "audit", 1);
    if (table_changed) {
        snprintf(msg, sizeof(msg),
                 "已解决冲突 %s：更新 %s 状态为 resolved（resolution=%s），写入解决记录并写入审计（audit_events）。",
                 cf.id, business_table, res_norm);
    } else if (strategy_update) {
        snprintf(msg, sizeof(msg),
                 "已解决冲突 %s：写入解决记录并写入审计（业务表未发生行变更，resolution=%s）。",
                 cf.id, res_norm);
    } else {
        snprintf(msg, sizeof(msg),
                 "已解决冲突 %s：该来源（%s）没有可安全改写的业务状态列，未改动业务表；已写入解决记录并写入审计（resolution=%s）。",
                 cf.id, cf.source, res_norm);
    }
    cJSON_AddStringToObject(out, "message", msg);
    {
        char* s = cJSON_PrintUnformatted(out);
        cJSON_Delete(out);
        return s ? s : ScFail(SC_TOOL_RESOLVE, "DB_ERROR", "结果序列化失败", err, err_cap);
    }
}
