/* xz_memkg.c - 犀照「长期记忆 / 知识库沉淀」（真实 case_memory 写库 + 审计 + 只读检索）
 *
 * 入口：char* XzMemIngest(const char* req_json, char* err, int err_cap);  （写操作，落审计）
 *       char* XzMemSearch(const char* req_json, char* err, int err_cap);  （只读检索）
 * 详细契约、字段映射、去重规则、错误码与限制见 xz_memkg.h。
 *
 * 约束：C99 / OHOS clang 兼容（无多字节字符常量；中文均为 UTF-8 字符串字面量；
 *       不使用 Windows-only API 别名；除两个入口外全部辅助函数 static）。
 */
#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "db.h"
#include "cJSON.h"
#include "xz_memkg.h"

#define MK_TOOL_INGEST  "memory_ingest"
#define MK_TOOL_SEARCH  "memory_search"

#define MK_TITLE_MAX    240
#define MK_CONTENT_MAX  2000
#define MK_KIND_MAX     32
#define MK_SOURCE_MAX   64
#define MK_REF_MAX      160
#define MK_TAGS_MAX     240
#define MK_TAG_ITEM_MAX 40
#define MK_ACTOR_MAX    48
#define MK_NOTE_MAX     400
#define MK_ID_MAX       48
#define MK_CASE_MAX     128
#define MK_MAX_TOKENS   8
#define MK_TOKEN_MAX    100
#define MK_LIMIT_DEF    30
#define MK_LIMIT_MAX    200
#define MK_DETAIL_MAX   700
#define MK_WHERE_MAX    2048

/* 统一的行查询列（load 与 search 共用；m=case_memory, c=cases） */
#define MK_ROW_SELECT \
    "SELECT COALESCE(m.id,''),COALESCE(m.case_id,''),COALESCE(c.case_no,''),COALESCE(c.title,'')," \
    "COALESCE(m.kind,''),COALESCE(m.title,''),COALESCE(m.content,''),COALESCE(m.source,'')," \
    "COALESCE(m.ref_id,''),COALESCE(CAST(m.importance AS TEXT),'0.5'),COALESCE(m.tags,'')," \
    "COALESCE(m.created_at,''),COALESCE(m.updated_at,''),COALESCE(m.access_count,0),COALESCE(m.meta_json,'{}') " \
    "FROM case_memory m LEFT JOIN cases c ON c.id=m.case_id "

typedef struct MkRow {
    char id[64];
    char case_id[128];
    char case_no[64];
    char case_title[256];
    char kind[64];
    char title[512];
    char content[4096];
    char source[80];
    char ref_id[200];
    double importance;
    char tags[512];
    char created_at[40];
    char updated_at[40];
    long long access_count;
    char meta_json[2048];
} MkRow;

typedef struct MkReq {
    char action[16];
    char case_in[160];
    char id[80];
    char kind[64];
    int  has_kind;
    char title[600];
    int  has_title;
    int  title_trunc;
    char content[2400];
    int  has_content;
    int  content_trunc;
    char source[96];
    int  has_source;
    char ref_id[224];
    int  has_ref;
    char tags[512];
    int  has_tags;
    int  level;
    int  has_importance;
    int  imp_invalid;
    int  dedup;
    char actor[64];
    char note[512];
    int  has_note;
} MkReq;

/* ================= 基础工具 ================= */

static void MkSetErr(char* err, int err_cap, const char* msg) {
    if (err && err_cap > 0) snprintf(err, (size_t)err_cap, "%s", msg ? msg : "");
}

static char* MkPrint(cJSON* o) {
    char* s;
    if (!o) return NULL;
    s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s;
}

/* 失败契约 JSON；同时写 err */
static char* MkFail(const char* tool, const char* code, const char* msg, char* err, int err_cap) {
    cJSON* o;
    char* out;
    const char* c = (code && code[0]) ? code : "DB_ERROR";
    const char* m = (msg && msg[0]) ? msg : "操作失败";
    MkSetErr(err, err_cap, m);
    o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddBoolToObject(o, "ok", 0);
    cJSON_AddStringToObject(o, "tool", tool ? tool : MK_TOOL_INGEST);
    cJSON_AddStringToObject(o, "code", c);
    cJSON_AddStringToObject(o, "message", m);
    cJSON_AddStringToObject(o, "error", m);
    out = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return out;
}

static cJSON* MkObjGet(cJSON* o, const char* k) {
    return (o && cJSON_IsObject(o)) ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
}

static const char* MkJStr(cJSON* o, const char* k) {
    cJSON* v = MkObjGet(o, k);
    if (v && cJSON_IsString(v) && v->valuestring) return v->valuestring;
    return "";
}

/* 是否提供了该键且为文本/数字/布尔（用于区分“未提供”与“提供了空串”） */
static int MkJPresent(cJSON* o, const char* k) {
    cJSON* v = MkObjGet(o, k);
    if (!v || cJSON_IsNull(v)) return 0;
    return (cJSON_IsString(v) || cJSON_IsNumber(v) || cJSON_IsBool(v)) ? 1 : 0;
}

static int MkIsBlankByte(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c < 0x20 || c == 0x7f;
}

/* 归一化文本：去首尾空白/控制字符，连续空白折叠为单个空格，按 UTF-8 边界截断到 maxBytes；
 * truncated 可为 NULL（截断时置 1）。不切坏多字节汉字。 */
static void MkClipClean(char* dst, int cap, const char* src, int maxBytes, int* truncated) {
    size_t i = 0, j = 0, maxb;
    int cut = 0;
    if (truncated) *truncated = 0;
    if (!dst || cap <= 0) return;
    dst[0] = 0;
    if (!src) return;
    maxb = (size_t)(maxBytes > 0 ? maxBytes : 0);
    if (maxb > (size_t)cap - 1) maxb = (size_t)cap - 1;
    while (src[i] && MkIsBlankByte((unsigned char)src[i])) i++;
    while (src[i]) {
        unsigned char c = (unsigned char)src[i];
        if (MkIsBlankByte(c)) {
            if (j > 0 && dst[j - 1] != ' ') {
                if (j < maxb) dst[j++] = ' ';
                else { cut = 1; break; }
            }
            i++;
            continue;
        }
        if (c < 0x80) {
            if (j >= maxb) { cut = 1; break; }
            dst[j++] = (char)c;
            i++;
            continue;
        }
        {
            size_t need = 0, k;
            int valid = 1;
            if ((c & 0xE0) == 0xC0) need = 2;
            else if ((c & 0xF0) == 0xE0) need = 3;
            else if ((c & 0xF8) == 0xF0) need = 4;
            else { i++; continue; }
            for (k = 1; k < need; k++) {
                unsigned char cc = (unsigned char)src[i + k];
                if (cc == 0 || (cc & 0xC0) != 0x80) { valid = 0; break; }
            }
            if (!valid) { i++; continue; }
            if (j + need > maxb) { cut = 1; break; }
            memcpy(dst + j, src + i, need);
            j += need;
            i += need;
        }
    }
    while (j > 0 && dst[j - 1] == ' ') j--;
    dst[j] = 0;
    if (cut && truncated) {
        while (src[i] && MkIsBlankByte((unsigned char)src[i])) i++;
        if (src[i]) *truncated = 1;
    }
}

/* 从 DB 列安全复制：不折叠空白、不改变控制字符，超出 cap 按 UTF-8 边界截断 */
static void MkCopyPlain(char* dst, int cap, const char* src) {
    size_t j = 0;
    if (!dst || cap <= 0) return;
    dst[0] = 0;
    if (!src) return;
    while (src[j] && j < (size_t)cap - 1) { dst[j] = src[j]; j++; }
    if (src[j] && j > 0) {
        while (j > 0 && ((unsigned char)dst[j - 1] & 0xC0) == 0x80) j--;
    }
    dst[j] = 0;
}

static void MkCat(char* buf, int cap, const char* s) {
    size_t n;
    if (!buf || cap <= 0 || !s) return;
    n = strlen(buf);
    if (n + 1 >= (size_t)cap) return;
    snprintf(buf + n, (size_t)cap - n, "%s", s);
}

static int MkCaseEq(const char* a, const char* b) {
    if (!a) a = "";
    if (!b) b = "";
    while (*a && *b) {
        int ca = tolower((unsigned char)*a), cb = tolower((unsigned char)*b);
        if (ca != cb) return 0;
        a++; b++;
    }
    return tolower((unsigned char)*a) == tolower((unsigned char)*b);
}

static int MkJBool(cJSON* o, const char* k, int def) {
    cJSON* v = MkObjGet(o, k);
    if (!v || cJSON_IsNull(v)) return def;
    if (cJSON_IsBool(v)) return cJSON_IsTrue(v) ? 1 : 0;
    if (cJSON_IsNumber(v)) return v->valuedouble != 0 ? 1 : 0;
    if (cJSON_IsString(v) && v->valuestring) {
        if (MkCaseEq(v->valuestring, "true") || strcmp(v->valuestring, "1") == 0 ||
            MkCaseEq(v->valuestring, "yes") || MkCaseEq(v->valuestring, "on")) return 1;
        if (MkCaseEq(v->valuestring, "false") || strcmp(v->valuestring, "0") == 0 ||
            MkCaseEq(v->valuestring, "no") || MkCaseEq(v->valuestring, "off")) return 0;
    }
    return def;
}

/* 归一文本键：去首尾空白、空白折叠、ASCII 大小写折叠 */
static void MkNormText(const char* in, char* out, int cap) {
    size_t j = 0;
    int pend = 0, started = 0;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!in) return;
    for (; *in; in++) {
        unsigned char c = (unsigned char)*in;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (started) pend = 1;
            continue;
        }
        if (pend) {
            if (j + 1 < (size_t)cap) out[j++] = ' ';
            pend = 0;
        }
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c + 32);
        if (j + 1 < (size_t)cap) out[j++] = (char)c;
        started = 1;
    }
    out[j] = 0;
}

static int MkClampLevel(int lv) {
    if (lv < 1) return 1;
    if (lv > 5) return 5;
    return lv;
}

/* 真实列 importance(0..1 比例，或已是 1..5 标度) -> 1..5 级别 */
static int MkImpLevelFromRaw(double raw) {
    if (raw <= 0.0) return 1;
    if (raw <= 1.0) return MkClampLevel((int)(raw * 5.0 + 0.5));
    return MkClampLevel((int)(raw + 0.5));
}

static int MkLevelFromNum(double d) {
    if (!(d > 0.0)) return 1;
    if (d < 1.0) return MkClampLevel((int)(d * 5.0 + 0.5));
    return MkClampLevel((int)(d + 0.5));
}

/* 解析 importance 入参：1..5 数字/数字字符串 或 high|medium|low（兼容 高|中|低）；缺省返回 3 */
static int MkParseImportance(cJSON* root, int* has_out, int* invalid_out) {
    cJSON* v = MkObjGet(root, "importance");
    char buf[64];
    *has_out = 0;
    if (invalid_out) *invalid_out = 0;
    if (!v || cJSON_IsNull(v)) return 3;
    *has_out = 1;
    if (cJSON_IsNumber(v)) return MkLevelFromNum(v->valuedouble);
    if (!cJSON_IsString(v) || !v->valuestring) {
        if (invalid_out) *invalid_out = 1;
        return 3;
    }
    MkClipClean(buf, (int)sizeof(buf), v->valuestring, 60, NULL);
    if (!buf[0]) return 3;
    if (MkCaseEq(buf, "high") || MkCaseEq(buf, "veryhigh") || strcmp(buf, "高") == 0 || strcmp(buf, "很重要") == 0) return 5;
    if (MkCaseEq(buf, "medium") || MkCaseEq(buf, "mid") || MkCaseEq(buf, "normal") || strcmp(buf, "中") == 0) return 3;
    if (MkCaseEq(buf, "low") || MkCaseEq(buf, "verylow") || strcmp(buf, "低") == 0 || strcmp(buf, "很低") == 0) return 1;
    {
        char* endp = NULL;
        double d = strtod(buf, &endp);
        if (endp && endp != buf) {
            while (*endp == ' ') endp++;
            if (!*endp) return MkLevelFromNum(d);
        }
    }
    if (invalid_out) *invalid_out = 1;
    return 3;
}

static void MkTagPush(char* out, int cap, char seen[][48], int* nseen, const char* src, int srclen) {
    char tok[160];
    char clean[80];
    int k, dup = 0;
    size_t j, clen, need;
    if (srclen > 140) srclen = 140;
    if (srclen < 0) srclen = 0;
    memcpy(tok, src, (size_t)srclen);
    tok[srclen] = 0;
    MkClipClean(clean, (int)sizeof(clean), tok, MK_TAG_ITEM_MAX, NULL);
    if (!clean[0]) return;
    for (k = 0; k < *nseen; k++) {
        if (MkCaseEq(seen[k], clean)) { dup = 1; break; }
    }
    if (dup) return;
    if (*nseen < 32) snprintf(seen[(*nseen)++], 48, "%s", clean);
    j = strlen(out);
    clen = strlen(clean);
    need = clen + (j > 0 ? 1 : 0);
    if (j + need >= (size_t)cap) return;
    if (j > 0) out[j++] = ',';
    memcpy(out + j, clean, clen);
    out[j + clen] = 0;
}

/* tags 入参：字符串数组 或 逗号分隔字符串（兼容中文逗号），规范化为 "a,b" 文本 */
static void MkParseTags(cJSON* v, char* out, int cap) {
    char seen[32][48];
    int nseen = 0;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!v || cJSON_IsNull(v)) return;
    if (cJSON_IsArray(v)) {
        int n = cJSON_GetArraySize(v), i;
        for (i = 0; i < n && i < 64; i++) {
            cJSON* it = cJSON_GetArrayItem(v, i);
            char num[64];
            const char* s = NULL;
            if (cJSON_IsString(it) && it->valuestring) s = it->valuestring;
            else if (cJSON_IsNumber(it)) { snprintf(num, sizeof(num), "%.6g", it->valuedouble); s = num; }
            if (s) MkTagPush(out, cap, seen, &nseen, s, (int)strlen(s));
        }
        return;
    }
    if (cJSON_IsString(v) && v->valuestring) {
        const char* p = v->valuestring;
        const char* start = p;
        while (*p) {
            int sep = 0;
            if (*p == ',') sep = 1;
            else if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBC && (unsigned char)p[2] == 0x8C) sep = 3;
            if (sep) {
                MkTagPush(out, cap, seen, &nseen, start, (int)(p - start));
                p += sep;
                start = p;
            } else {
                p++;
            }
        }
        MkTagPush(out, cap, seen, &nseen, start, (int)(p - start));
    }
}

static int MkParseLimit(cJSON* root, int* invalid) {
    cJSON* v = MkObjGet(root, "limit");
    if (invalid) *invalid = 0;
    if (!v || cJSON_IsNull(v)) return MK_LIMIT_DEF;
    if (cJSON_IsNumber(v)) {
        double d = v->valuedouble;
        if (d < 1.0) return 1;
        if (d > (double)MK_LIMIT_MAX) return MK_LIMIT_MAX;
        return (int)d;
    }
    if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) {
        char* endp = NULL;
        long l = strtol(v->valuestring, &endp, 10);
        if (endp && endp != v->valuestring) {
            while (*endp == ' ') endp++;
            if (!*endp) {
                if (l < 1) return 1;
                if (l > MK_LIMIT_MAX) return MK_LIMIT_MAX;
                return (int)l;
            }
        }
    }
    if (invalid) *invalid = 1;
    return MK_LIMIT_DEF;
}

static const char* MkColText(sqlite3_stmt* st, int idx) {
    const unsigned char* v = S.column_text(st, idx);
    return v ? (const char*)v : "";
}

static void MkFillRow(sqlite3_stmt* st, MkRow* r) {
    memset(r, 0, sizeof(*r));
    MkCopyPlain(r->id, (int)sizeof(r->id), MkColText(st, 0));
    MkCopyPlain(r->case_id, (int)sizeof(r->case_id), MkColText(st, 1));
    MkCopyPlain(r->case_no, (int)sizeof(r->case_no), MkColText(st, 2));
    MkCopyPlain(r->case_title, (int)sizeof(r->case_title), MkColText(st, 3));
    MkCopyPlain(r->kind, (int)sizeof(r->kind), MkColText(st, 4));
    MkCopyPlain(r->title, (int)sizeof(r->title), MkColText(st, 5));
    MkCopyPlain(r->content, (int)sizeof(r->content), MkColText(st, 6));
    MkCopyPlain(r->source, (int)sizeof(r->source), MkColText(st, 7));
    MkCopyPlain(r->ref_id, (int)sizeof(r->ref_id), MkColText(st, 8));
    r->importance = atof(MkColText(st, 9));
    MkCopyPlain(r->tags, (int)sizeof(r->tags), MkColText(st, 10));
    MkCopyPlain(r->created_at, (int)sizeof(r->created_at), MkColText(st, 11));
    MkCopyPlain(r->updated_at, (int)sizeof(r->updated_at), MkColText(st, 12));
    r->access_count = S.column_int64(st, 13);
    MkCopyPlain(r->meta_json, (int)sizeof(r->meta_json), MkColText(st, 14));
}

static cJSON* MkRowJson(const MkRow* r) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddStringToObject(o, "id", r->id);
    cJSON_AddStringToObject(o, "case_id", r->case_id);
    cJSON_AddStringToObject(o, "case_no", r->case_no);
    cJSON_AddStringToObject(o, "case_title", r->case_title);
    cJSON_AddStringToObject(o, "kind", r->kind);
    cJSON_AddStringToObject(o, "title", r->title);
    cJSON_AddStringToObject(o, "content", r->content);
    cJSON_AddStringToObject(o, "source", r->source);
    cJSON_AddStringToObject(o, "ref_id", r->ref_id);
    cJSON_AddNumberToObject(o, "importance", r->importance);
    cJSON_AddNumberToObject(o, "importance_level", (double)MkImpLevelFromRaw(r->importance));
    cJSON_AddStringToObject(o, "tags", r->tags);
    cJSON_AddStringToObject(o, "created_at", r->created_at);
    cJSON_AddStringToObject(o, "updated_at", r->updated_at);
    cJSON_AddNumberToObject(o, "access_count", (double)r->access_count);
    return o;
}

static char* MkBuildMeta(const char* note, const char* origin) {
    cJSON* o = cJSON_CreateObject();
    char* s;
    if (!o) return NULL;
    cJSON_AddStringToObject(o, "module", "memkg");
    cJSON_AddStringToObject(o, "origin", (origin && origin[0]) ? origin : "memory_ingest");
    if (note && note[0]) cJSON_AddStringToObject(o, "note", note);
    s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s;
}

static int MkMetaMergeNote(const char* existing, const char* note, char* out, int cap) {
    cJSON* o = NULL;
    char* s;
    if (!out || cap <= 0) return 0;
    out[0] = 0;
    if (existing && existing[0]) o = cJSON_Parse(existing);
    if (!o || !cJSON_IsObject(o)) {
        if (o) cJSON_Delete(o);
        o = cJSON_CreateObject();
    }
    if (!o) return 0;
    cJSON_DeleteItemFromObjectCaseSensitive(o, "note");
    if (note && note[0]) cJSON_AddStringToObject(o, "note", note);
    s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (!s) return 0;
    MkCopyPlain(out, cap, s);
    free(s);
    return 1;
}

/* ================= DB 辅助（调用方已持 DbLock） ================= */

static int MkTableOkLocked(void) {
    sqlite3_stmt* st = NULL;
    if (!g_db) return 0;
    if (S.prepare_v2(g_db, "SELECT id,case_id,kind,title,content,source,ref_id,importance,tags,"
                           "created_at,updated_at,access_count,meta_json FROM case_memory LIMIT 0",
                     -1, &st, NULL) != SQLITE_OK) return 0;
    S.finalize(st);
    return 1;
}

static int MkIdExistsLocked(const char* id) {
    sqlite3_stmt* st = NULL;
    int found = 0;
    if (!g_db) return 1;
    if (S.prepare_v2(g_db, "SELECT 1 FROM case_memory WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) found = 1;
        S.finalize(st);
    }
    return found;
}

/* 解析案件（id 或案号）；找到返回 1 */
static int MkResolveCaseLocked(const char* in, char* id, int idcap, char* no, int nocap, char* title, int tcap) {
    sqlite3_stmt* st = NULL;
    int found = 0;
    if (id && idcap > 0) id[0] = 0;
    if (no && nocap > 0) no[0] = 0;
    if (title && tcap > 0) title[0] = 0;
    if (!g_db || !in || !in[0]) return 0;
    if (S.prepare_v2(g_db, "SELECT id, COALESCE(case_no,''), COALESCE(title,'') FROM cases "
                           "WHERE id=? OR case_no=? LIMIT 1", -1, &st, NULL) != SQLITE_OK) return 0;
    S.bind_text(st, 1, in, -1, SQLITE_TRANSIENT);
    S.bind_text(st, 2, in, -1, SQLITE_TRANSIENT);
    if (S.step(st) == SQLITE_ROW) {
        found = 1;
        MkCopyPlain(id, idcap, MkColText(st, 0));
        MkCopyPlain(no, nocap, MkColText(st, 1));
        MkCopyPlain(title, tcap, MkColText(st, 2));
    }
    S.finalize(st);
    return found;
}

static int MkLoadRowLocked(const char* id, MkRow* r) {
    sqlite3_stmt* st = NULL;
    int found = 0;
    if (!g_db || !id || !id[0]) return 0;
    if (S.prepare_v2(g_db, MK_ROW_SELECT "WHERE m.id=? LIMIT 1", -1, &st, NULL) != SQLITE_OK) return 0;
    S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
    if (S.step(st) == SQLITE_ROW) {
        MkFillRow(st, r);
        found = 1;
    }
    S.finalize(st);
    return found;
}

/* 同案件下 title+content 归一文本完全一致视为重复；命中时 out 为既有真实行 */
static int MkFindDupLocked(const char* case_id, const char* ntitle, const char* ncontent, MkRow* out) {
    sqlite3_stmt* st = NULL;
    int found = 0;
    char nt[4200], nc[4200];
    if (!g_db) return 0;
    if (S.prepare_v2(g_db, MK_ROW_SELECT "WHERE m.case_id=? ORDER BY m.created_at ASC, m.id ASC",
                     -1, &st, NULL) != SQLITE_OK) return 0;
    S.bind_text(st, 1, case_id, -1, SQLITE_TRANSIENT);
    while (S.step(st) == SQLITE_ROW) {
        MkRow tmp;
        MkFillRow(st, &tmp);
        MkNormText(tmp.title, nt, (int)sizeof(nt));
        MkNormText(tmp.content, nc, (int)sizeof(nc));
        if (strcmp(nt, ntitle) == 0 && strcmp(nc, ncontent) == 0) {
            if (out) *out = tmp;
            found = 1;
            break;
        }
    }
    S.finalize(st);
    return found;
}

static int MkExecChangesLocked(const char* sql, const char* const* p, int n, int* changes) {
    sqlite3_stmt* st = NULL;
    int i, rc;
    if (changes) *changes = 0;
    if (!g_db) return 0;
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) return 0;
    for (i = 0; i < n; i++) S.bind_text(st, i + 1, p[i] ? p[i] : "", -1, SQLITE_TRANSIENT);
    rc = S.step(st);
    if (rc == SQLITE_DONE) {
        if (changes) *changes = S.changes(g_db);
        S.finalize(st);
        return 1;
    }
    S.finalize(st);
    return 0;
}

static cJSON* MkMakeWarnings(const MkReq* rq) {
    cJSON* w = cJSON_CreateArray();
    char b[200];
    if (!w) return NULL;
    if (rq->title_trunc) {
        snprintf(b, sizeof(b), "title 超过 %d 字节上限，已按 UTF-8 边界截断保存", MK_TITLE_MAX);
        cJSON_AddItemToArray(w, cJSON_CreateString(b));
    }
    if (rq->content_trunc) {
        snprintf(b, sizeof(b), "content 超过 %d 字节上限，已按 UTF-8 边界截断保存", MK_CONTENT_MAX);
        cJSON_AddItemToArray(w, cJSON_CreateString(b));
    }
    if (rq->imp_invalid) {
        cJSON_AddItemToArray(w, cJSON_CreateString("importance 无法解析，已按默认级别 3（落库 0.60）处理"));
    }
    return w;
}

/* ================= 写：add ================= */

static char* MkDoAdd(MkReq* rq, char* err, int ecap) {
    char case_id[160], case_no[96], case_title[320];
    char ntitle[4200], ncontent[4200];
    char id[80];
    char impbuf[24];
    char meta[1600];
    char* meta_alloc = NULL;
    char now[40];
    char detail[MK_DETAIL_MAX];
    char msgbuf[512];
    char tshort[160];
    const char* p[12];
    const char* kind;
    const char* source;
    const char* actor;
    int i, changes = 0;
    MkRow row;
    cJSON* resp = NULL;
    cJSON* item = NULL;
    cJSON* warnings = NULL;

    kind = rq->kind[0] ? rq->kind : "经验";
    source = rq->source[0] ? rq->source : "人工";
    actor = rq->actor[0] ? rq->actor : "system";

    DbLock();
    if (!g_db) { DbUnlock(); return MkFail(MK_TOOL_INGEST, "DB_UNAVAILABLE", "数据库未就绪", err, ecap); }
    if (!MkTableOkLocked()) { DbUnlock(); return MkFail(MK_TOOL_INGEST, "DB_ERROR", "case_memory 表不可用或结构不符", err, ecap); }
    if (!MkResolveCaseLocked(rq->case_in, case_id, (int)sizeof(case_id), case_no, (int)sizeof(case_no), case_title, (int)sizeof(case_title))) {
        snprintf(msgbuf, sizeof(msgbuf), "案件不存在：未在 cases 表找到 id/案号 %s", rq->case_in);
        DbUnlock();
        return MkFail(MK_TOOL_INGEST, "CASE_NOT_FOUND", msgbuf, err, ecap);
    }

    /* 去重：同案件 title+content 归一文本相同 */
    if (rq->dedup) {
        MkNormText(rq->title, ntitle, (int)sizeof(ntitle));
        MkNormText(rq->content, ncontent, (int)sizeof(ncontent));
        if (MkFindDupLocked(case_id, ntitle, ncontent, &row)) {
            DbUnlock();
            resp = cJSON_CreateObject();
            if (!resp) return MkFail(MK_TOOL_INGEST, "DB_ERROR", "内存不足", err, ecap);
            cJSON_AddBoolToObject(resp, "ok", 1);
            cJSON_AddStringToObject(resp, "tool", MK_TOOL_INGEST);
            cJSON_AddStringToObject(resp, "action", "add");
            cJSON_AddStringToObject(resp, "id", row.id);
            cJSON_AddStringToObject(resp, "case_id", case_id);
            cJSON_AddStringToObject(resp, "case_no", case_no);
            cJSON_AddStringToObject(resp, "case_title", case_title);
            cJSON_AddBoolToObject(resp, "deduped", 1);
            item = MkRowJson(&row);
            if (item) cJSON_AddItemToObject(resp, "item", item);
            cJSON_AddBoolToObject(resp, "audit", 0);
            cJSON_AddStringToObject(resp, "audit_action", "");
            warnings = MkMakeWarnings(rq);
            cJSON_AddItemToObject(resp, "warnings", warnings ? warnings : cJSON_CreateArray());
            snprintf(msgbuf, sizeof(msgbuf),
                     "命中已存在记忆（同案件标题+内容归一相同）：未重复写入、未写审计，返回既有 id=%s", row.id);
            cJSON_AddStringToObject(resp, "message", msgbuf);
            return MkPrint(resp);
        }
    }

    /* 生成唯一 id（与既有 mem_ + 24 hex 同形态） */
    id[0] = 0;
    for (i = 0; i < 8; i++) {
        NewId("mem", id, (int)sizeof(id));
        if (!MkIdExistsLocked(id)) break;
        id[0] = 0;
    }
    if (!id[0]) {
        DbUnlock();
        return MkFail(MK_TOOL_INGEST, "DB_ERROR", "生成唯一记忆 ID 失败（多次冲突）", err, ecap);
    }

    NowStr(now, (int)sizeof(now));
    if (S.exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
        DbUnlock();
        return MkFail(MK_TOOL_INGEST, "DB_ERROR", "开启事务失败（数据库忙或只读）", err, ecap);
    }
    meta_alloc = MkBuildMeta(rq->has_note ? rq->note : "", "memory_ingest");
    snprintf(meta, sizeof(meta), "%s", meta_alloc ? meta_alloc : "{\"module\":\"memkg\"}");
    if (meta_alloc) { free(meta_alloc); meta_alloc = NULL; }
    snprintf(impbuf, sizeof(impbuf), "%.2f", (double)rq->level / 5.0);
    p[0] = id; p[1] = case_id; p[2] = kind; p[3] = rq->title; p[4] = rq->content;
    p[5] = source; p[6] = rq->ref_id; p[7] = impbuf; p[8] = rq->tags; p[9] = now; p[10] = now; p[11] = meta;
    if (!MkExecChangesLocked(
            "INSERT INTO case_memory(id,case_id,kind,title,content,source,ref_id,importance,tags,"
            "created_at,updated_at,access_count,meta_json) VALUES(?,?,?,?,?,?,?,?,?,?,?,0,?)",
            p, 12, &changes)) {
        S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
        DbUnlock();
        return MkFail(MK_TOOL_INGEST, "DB_ERROR", "写入 case_memory 失败（数据库错误或触发器拒绝），已回滚", err, ecap);
    }

    MkClipClean(tshort, (int)sizeof(tshort), rq->title, 90, NULL);
    snprintf(detail, sizeof(detail),
             "action=add case=%s id=%s kind=%s importance_level=%d importance=%s source=%s ref_id=%s tags=%s title=%s",
             case_id, id, kind, rq->level, impbuf, source, rq->ref_id, rq->tags, tshort);
    detail[sizeof(detail) - 1] = 0;
    if (!Audit(actor, "MEMORY_INGEST", "case_memory", id, detail)) {
        S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
        DbUnlock();
        return MkFail(MK_TOOL_INGEST, "DB_ERROR", "写审计（audit_events）失败，已回滚", err, ecap);
    }

    if (!MkLoadRowLocked(id, &row)) {
        S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
        DbUnlock();
        return MkFail(MK_TOOL_INGEST, "DB_ERROR", "写入后读取记忆行失败，已回滚", err, ecap);
    }
    if (S.exec(g_db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
        S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
        DbUnlock();
        return MkFail(MK_TOOL_INGEST, "DB_ERROR", "提交事务失败，已回滚", err, ecap);
    }
    DbUnlock();

    resp = cJSON_CreateObject();
    if (!resp) return MkFail(MK_TOOL_INGEST, "DB_ERROR", "内存不足", err, ecap);
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "tool", MK_TOOL_INGEST);
    cJSON_AddStringToObject(resp, "action", "add");
    cJSON_AddStringToObject(resp, "id", id);
    cJSON_AddStringToObject(resp, "case_id", case_id);
    cJSON_AddStringToObject(resp, "case_no", case_no);
    cJSON_AddStringToObject(resp, "case_title", case_title);
    cJSON_AddBoolToObject(resp, "deduped", 0);
    item = MkRowJson(&row);
    if (item) cJSON_AddItemToObject(resp, "item", item);
    cJSON_AddBoolToObject(resp, "audit", 1);
    cJSON_AddStringToObject(resp, "audit_action", "MEMORY_INGEST");
    warnings = MkMakeWarnings(rq);
    cJSON_AddItemToObject(resp, "warnings", warnings ? warnings : cJSON_CreateArray());
    snprintf(msgbuf, sizeof(msgbuf),
             "记忆已沉淀写入 case_memory：id=%s 案件=%s 类别=%s 重要性=%d/5（importance=%s）",
             id, case_id, kind, rq->level, impbuf);
    cJSON_AddStringToObject(resp, "message", msgbuf);
    return MkPrint(resp);
}

/* ================= 写：update ================= */

static char* MkDoUpdate(MkReq* rq, char* err, int ecap) {
    char case_id[160], case_no[96], case_title[320];
    int case_given = 0;
    char now[40];
    char impbuf[24];
    char notemeta[1600];
    char detail[MK_DETAIL_MAX];
    char msgbuf[512];
    char tshort[160];
    char sql[1024];
    const char* p[12];
    int np = 0, changes = 0;
    MkRow row;
    cJSON* resp = NULL;
    cJSON* item = NULL;
    cJSON* warnings = NULL;

    DbLock();
    if (!g_db) { DbUnlock(); return MkFail(MK_TOOL_INGEST, "DB_UNAVAILABLE", "数据库未就绪", err, ecap); }
    if (!MkTableOkLocked()) { DbUnlock(); return MkFail(MK_TOOL_INGEST, "DB_ERROR", "case_memory 表不可用或结构不符", err, ecap); }
    if (rq->case_in[0]) {
        if (!MkResolveCaseLocked(rq->case_in, case_id, (int)sizeof(case_id), case_no, (int)sizeof(case_no), case_title, (int)sizeof(case_title))) {
            snprintf(msgbuf, sizeof(msgbuf), "案件不存在：未在 cases 表找到 id/案号 %s", rq->case_in);
            DbUnlock();
            return MkFail(MK_TOOL_INGEST, "CASE_NOT_FOUND", msgbuf, err, ecap);
        }
        case_given = 1;
    }
    if (!MkLoadRowLocked(rq->id, &row)) {
        DbUnlock();
        return MkFail(MK_TOOL_INGEST, "NOT_FOUND", "未找到该记忆 id（case_memory 无此行）", err, ecap);
    }
    if (case_given && strcmp(row.case_id, case_id) != 0) {
        DbUnlock();
        return MkFail(MK_TOOL_INGEST, "NOT_FOUND", "该记忆 id 不属于指定案件（case_id 归属不符）", err, ecap);
    }

    snprintf(sql, sizeof(sql), "UPDATE case_memory SET ");
    if (rq->has_title) { MkCat(sql, (int)sizeof(sql), "title=?,"); p[np++] = rq->title; }
    if (rq->has_content) { MkCat(sql, (int)sizeof(sql), "content=?,"); p[np++] = rq->content; }
    if (rq->has_kind && rq->kind[0]) { MkCat(sql, (int)sizeof(sql), "kind=?,"); p[np++] = rq->kind; }
    if (rq->has_importance) {
        snprintf(impbuf, sizeof(impbuf), "%.2f", (double)rq->level / 5.0);
        MkCat(sql, (int)sizeof(sql), "importance=?,"); p[np++] = impbuf;
    }
    if (rq->has_tags) { MkCat(sql, (int)sizeof(sql), "tags=?,"); p[np++] = rq->tags; }
    if (rq->has_ref) { MkCat(sql, (int)sizeof(sql), "ref_id=?,"); p[np++] = rq->ref_id; }
    if (rq->has_source && rq->source[0]) { MkCat(sql, (int)sizeof(sql), "source=?,"); p[np++] = rq->source; }
    if (rq->has_note) {
        if (!MkMetaMergeNote(row.meta_json, rq->note, notemeta, (int)sizeof(notemeta))) {
            DbUnlock();
            return MkFail(MK_TOOL_INGEST, "DB_ERROR", "合并 meta_json 失败（内存不足）", err, ecap);
        }
        MkCat(sql, (int)sizeof(sql), "meta_json=?,"); p[np++] = notemeta;
    }
    if (np == 0) {
        DbUnlock();
        return MkFail(MK_TOOL_INGEST, "BAD_REQUEST", "未提供任何可更新字段（title/content/kind/importance/tags/ref_id/source/note）", err, ecap);
    }
    NowStr(now, (int)sizeof(now));
    MkCat(sql, (int)sizeof(sql), "updated_at=? WHERE id=?");
    p[np++] = now;
    p[np++] = rq->id;

    if (S.exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
        DbUnlock();
        return MkFail(MK_TOOL_INGEST, "DB_ERROR", "开启事务失败（数据库忙或只读）", err, ecap);
    }
    if (!MkExecChangesLocked(sql, p, np, &changes)) {
        S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
        DbUnlock();
        return MkFail(MK_TOOL_INGEST, "DB_ERROR", "更新 case_memory 失败（数据库错误或触发器拒绝），已回滚", err, ecap);
    }

    /* detail：列出本次更新的字段 */
    {
        char fields[200];
        fields[0] = 0;
        if (rq->has_title) MkCat(fields, (int)sizeof(fields), "title,");
        if (rq->has_content) MkCat(fields, (int)sizeof(fields), "content,");
        if (rq->has_kind && rq->kind[0]) MkCat(fields, (int)sizeof(fields), "kind,");
        if (rq->has_importance) MkCat(fields, (int)sizeof(fields), "importance,");
        if (rq->has_tags) MkCat(fields, (int)sizeof(fields), "tags,");
        if (rq->has_ref) MkCat(fields, (int)sizeof(fields), "ref_id,");
        if (rq->has_source && rq->source[0]) MkCat(fields, (int)sizeof(fields), "source,");
        if (rq->has_note) MkCat(fields, (int)sizeof(fields), "note,");
        {
            size_t fl = strlen(fields);
            if (fl > 0 && fields[fl - 1] == ',') fields[fl - 1] = 0;
        }
        MkClipClean(tshort, (int)sizeof(tshort), rq->has_title ? rq->title : row.title, 90, NULL);
        snprintf(detail, sizeof(detail),
                 "action=update case=%s id=%s fields=%s title=%s",
                 row.case_id, rq->id, fields, tshort);
        detail[sizeof(detail) - 1] = 0;
    }
    if (!Audit(rq->actor[0] ? rq->actor : "system", "MEMORY_UPDATE", "case_memory", rq->id, detail)) {
        S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
        DbUnlock();
        return MkFail(MK_TOOL_INGEST, "DB_ERROR", "写审计（audit_events）失败，已回滚", err, ecap);
    }
    if (!MkLoadRowLocked(rq->id, &row)) {
        S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
        DbUnlock();
        return MkFail(MK_TOOL_INGEST, "DB_ERROR", "更新后读取记忆行失败，已回滚", err, ecap);
    }
    if (S.exec(g_db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
        S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
        DbUnlock();
        return MkFail(MK_TOOL_INGEST, "DB_ERROR", "提交事务失败，已回滚", err, ecap);
    }
    DbUnlock();

    resp = cJSON_CreateObject();
    if (!resp) return MkFail(MK_TOOL_INGEST, "DB_ERROR", "内存不足", err, ecap);
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "tool", MK_TOOL_INGEST);
    cJSON_AddStringToObject(resp, "action", "update");
    cJSON_AddStringToObject(resp, "id", row.id);
    cJSON_AddStringToObject(resp, "case_id", row.case_id);
    cJSON_AddStringToObject(resp, "case_no", row.case_no);
    cJSON_AddStringToObject(resp, "case_title", row.case_title);
    item = MkRowJson(&row);
    if (item) cJSON_AddItemToObject(resp, "item", item);
    cJSON_AddBoolToObject(resp, "audit", 1);
    cJSON_AddStringToObject(resp, "audit_action", "MEMORY_UPDATE");
    warnings = MkMakeWarnings(rq);
    cJSON_AddItemToObject(resp, "warnings", warnings ? warnings : cJSON_CreateArray());
    snprintf(msgbuf, sizeof(msgbuf), "记忆已更新：id=%s 案件=%s updated_at=%s", row.id, row.case_id, row.updated_at);
    cJSON_AddStringToObject(resp, "message", msgbuf);
    return MkPrint(resp);
}

/* ================= 写：delete ================= */

static char* MkDoDelete(MkReq* rq, char* err, int ecap) {
    char case_id[160], case_no[96], case_title[320];
    int case_given = 0;
    char detail[MK_DETAIL_MAX];
    char msgbuf[512];
    char tshort[160];
    const char* p[1];
    int changes = 0;
    MkRow row;
    cJSON* resp = NULL;
    cJSON* item = NULL;
    cJSON* warnings = NULL;

    DbLock();
    if (!g_db) { DbUnlock(); return MkFail(MK_TOOL_INGEST, "DB_UNAVAILABLE", "数据库未就绪", err, ecap); }
    if (!MkTableOkLocked()) { DbUnlock(); return MkFail(MK_TOOL_INGEST, "DB_ERROR", "case_memory 表不可用或结构不符", err, ecap); }
    if (rq->case_in[0]) {
        if (!MkResolveCaseLocked(rq->case_in, case_id, (int)sizeof(case_id), case_no, (int)sizeof(case_no), case_title, (int)sizeof(case_title))) {
            snprintf(msgbuf, sizeof(msgbuf), "案件不存在：未在 cases 表找到 id/案号 %s", rq->case_in);
            DbUnlock();
            return MkFail(MK_TOOL_INGEST, "CASE_NOT_FOUND", msgbuf, err, ecap);
        }
        case_given = 1;
    }
    if (!MkLoadRowLocked(rq->id, &row)) {
        DbUnlock();
        return MkFail(MK_TOOL_INGEST, "NOT_FOUND", "未找到该记忆 id（case_memory 无此行）", err, ecap);
    }
    if (case_given && strcmp(row.case_id, case_id) != 0) {
        DbUnlock();
        return MkFail(MK_TOOL_INGEST, "NOT_FOUND", "该记忆 id 不属于指定案件（case_id 归属不符）", err, ecap);
    }

    if (S.exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
        DbUnlock();
        return MkFail(MK_TOOL_INGEST, "DB_ERROR", "开启事务失败（数据库忙或只读）", err, ecap);
    }
    p[0] = rq->id;
    if (!MkExecChangesLocked("DELETE FROM case_memory WHERE id=?", p, 1, &changes)) {
        S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
        DbUnlock();
        return MkFail(MK_TOOL_INGEST, "DB_ERROR", "删除 case_memory 行失败（数据库错误或触发器拒绝），已回滚", err, ecap);
    }
    if (changes < 1) {
        S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
        DbUnlock();
        return MkFail(MK_TOOL_INGEST, "NOT_FOUND", "删除时未找到该记忆（可能已被删除）", err, ecap);
    }
    MkClipClean(tshort, (int)sizeof(tshort), row.title, 90, NULL);
    snprintf(detail, sizeof(detail),
             "action=delete case=%s id=%s kind=%s source=%s title=%s",
             row.case_id, row.id, row.kind, row.source, tshort);
    detail[sizeof(detail) - 1] = 0;
    if (!Audit(rq->actor[0] ? rq->actor : "system", "MEMORY_DELETE", "case_memory", rq->id, detail)) {
        S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
        DbUnlock();
        return MkFail(MK_TOOL_INGEST, "DB_ERROR", "写审计（audit_events）失败，已回滚", err, ecap);
    }
    if (S.exec(g_db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
        S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
        DbUnlock();
        return MkFail(MK_TOOL_INGEST, "DB_ERROR", "提交事务失败，已回滚", err, ecap);
    }
    DbUnlock();

    resp = cJSON_CreateObject();
    if (!resp) return MkFail(MK_TOOL_INGEST, "DB_ERROR", "内存不足", err, ecap);
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "tool", MK_TOOL_INGEST);
    cJSON_AddStringToObject(resp, "action", "delete");
    cJSON_AddStringToObject(resp, "id", row.id);
    cJSON_AddStringToObject(resp, "case_id", row.case_id);
    cJSON_AddStringToObject(resp, "case_no", row.case_no);
    cJSON_AddStringToObject(resp, "case_title", row.case_title);
    item = MkRowJson(&row);
    if (item) cJSON_AddItemToObject(resp, "item", item);
    cJSON_AddBoolToObject(resp, "audit", 1);
    cJSON_AddStringToObject(resp, "audit_action", "MEMORY_DELETE");
    warnings = MkMakeWarnings(rq);
    cJSON_AddItemToObject(resp, "warnings", warnings ? warnings : cJSON_CreateArray());
    snprintf(msgbuf, sizeof(msgbuf), "记忆已真实删除（DELETE case_memory）：id=%s 案件=%s", row.id, row.case_id);
    cJSON_AddStringToObject(resp, "message", msgbuf);
    return MkPrint(resp);
}

/* ================= 入口 1：XzMemIngest ================= */

char* XzMemIngest(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* tv = NULL;
    MkReq rq;
    int action_ok = 0;

    if (err && err_cap > 0) err[0] = 0;
    memset(&rq, 0, sizeof(rq));
    rq.dedup = 1;
    rq.level = 3;

    if (!req_json || !req_json[0])
        return MkFail(MK_TOOL_INGEST, "BAD_REQUEST", "请求体为空：需要包含 action/case_id/title/content 的 JSON", err, err_cap);
    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return MkFail(MK_TOOL_INGEST, "BAD_REQUEST", "请求 JSON 解析失败或不是对象", err, err_cap);
    }

    /* action：默认 add */
    {
        cJSON* av = MkObjGet(root, "action");
        char a[24];
        a[0] = 0;
        if (av && cJSON_IsString(av) && av->valuestring) {
            MkClipClean(a, (int)sizeof(a), av->valuestring, 15, NULL);
            {
                char* p = a;
                for (; *p; p++) *p = (char)tolower((unsigned char)*p);
            }
        }
        if (!a[0]) snprintf(a, sizeof(a), "%s", "add");
        snprintf(rq.action, sizeof(rq.action), "%s", a);
        if (strcmp(a, "add") == 0 || strcmp(a, "update") == 0 || strcmp(a, "delete") == 0) action_ok = 1;
    }
    if (!action_ok) {
        cJSON_Delete(root);
        return MkFail(MK_TOOL_INGEST, "BAD_REQUEST", "action 非法：仅支持 add/update/delete（缺省 add）", err, err_cap);
    }

    MkClipClean(rq.case_in, (int)sizeof(rq.case_in), MkJStr(root, "case_id"), MK_CASE_MAX, NULL);
    MkClipClean(rq.id, (int)sizeof(rq.id), MkJStr(root, "id"), MK_ID_MAX, NULL);
    MkClipClean(rq.kind, (int)sizeof(rq.kind), MkJStr(root, "kind"), MK_KIND_MAX, NULL);
    rq.has_kind = rq.kind[0] ? 1 : 0;

    if (MkJPresent(root, "title")) {
        rq.has_title = 1;
        tv = MkObjGet(root, "title");
        {
            char tmp[600];
            const char* src = NULL;
            if (cJSON_IsString(tv) && tv->valuestring) src = tv->valuestring;
            else if (cJSON_IsNumber(tv)) { snprintf(tmp, sizeof(tmp), "%.6g", tv->valuedouble); src = tmp; }
            else if (cJSON_IsBool(tv)) src = cJSON_IsTrue(tv) ? "true" : "false";
            MkClipClean(rq.title, (int)sizeof(rq.title), src, MK_TITLE_MAX, &rq.title_trunc);
        }
    }
    if (MkJPresent(root, "content")) {
        rq.has_content = 1;
        tv = MkObjGet(root, "content");
        {
            char tmp[2400];
            const char* src = NULL;
            if (cJSON_IsString(tv) && tv->valuestring) src = tv->valuestring;
            else if (cJSON_IsNumber(tv)) { snprintf(tmp, sizeof(tmp), "%.6g", tv->valuedouble); src = tmp; }
            else if (cJSON_IsBool(tv)) src = cJSON_IsTrue(tv) ? "true" : "false";
            MkClipClean(rq.content, (int)sizeof(rq.content), src, MK_CONTENT_MAX, &rq.content_trunc);
        }
    }
    if (MkJPresent(root, "source")) {
        rq.has_source = 1;
        MkClipClean(rq.source, (int)sizeof(rq.source), MkJStr(root, "source"), MK_SOURCE_MAX, NULL);
    }
    if (MkJPresent(root, "ref_id")) {
        rq.has_ref = 1;
        MkClipClean(rq.ref_id, (int)sizeof(rq.ref_id), MkJStr(root, "ref_id"), MK_REF_MAX, NULL);
    }
    tv = MkObjGet(root, "tags");
    if (tv && (cJSON_IsArray(tv) || cJSON_IsString(tv))) {
        rq.has_tags = 1;
        MkParseTags(tv, rq.tags, (int)sizeof(rq.tags));
    }
    rq.level = MkParseImportance(root, &rq.has_importance, &rq.imp_invalid);
    rq.dedup = MkJBool(root, "dedup", 1);
    MkClipClean(rq.actor, (int)sizeof(rq.actor), MkJStr(root, "actor"), MK_ACTOR_MAX, NULL);
    if (!rq.actor[0]) snprintf(rq.actor, sizeof(rq.actor), "%s", "system");
    if (MkJPresent(root, "note")) {
        rq.has_note = 1;
        MkClipClean(rq.note, (int)sizeof(rq.note), MkJStr(root, "note"), MK_NOTE_MAX, NULL);
    }

    cJSON_Delete(root);
    root = NULL;

    /* 参数校验 */
    if (strcmp(rq.action, "add") == 0) {
        if (!rq.case_in[0])
            return MkFail(MK_TOOL_INGEST, "BAD_REQUEST", "add 操作缺少 case_id（案件 id 或案号）", err, err_cap);
        if (!rq.title[0])
            return MkFail(MK_TOOL_INGEST, "BAD_REQUEST", "add 操作缺少 title 或 title 为空", err, err_cap);
        if (!rq.content[0])
            return MkFail(MK_TOOL_INGEST, "BAD_REQUEST", "add 操作缺少 content 或 content 为空", err, err_cap);
        if (!g_db) return MkFail(MK_TOOL_INGEST, "DB_UNAVAILABLE", "数据库未就绪", err, err_cap);
        return MkDoAdd(&rq, err, err_cap);
    }
    if (strcmp(rq.action, "update") == 0) {
        if (!rq.id[0])
            return MkFail(MK_TOOL_INGEST, "BAD_REQUEST", "update 操作缺少 id（case_memory.id）", err, err_cap);
        if (rq.has_title && !rq.title[0])
            return MkFail(MK_TOOL_INGEST, "BAD_REQUEST", "update 提供的 title 为空", err, err_cap);
        if (rq.has_content && !rq.content[0])
            return MkFail(MK_TOOL_INGEST, "BAD_REQUEST", "update 提供的 content 为空", err, err_cap);
        if (!rq.has_title && !rq.has_content && !rq.has_kind && !rq.has_importance &&
            !rq.has_tags && !rq.has_ref && !(rq.has_source && rq.source[0]) && !rq.has_note)
            return MkFail(MK_TOOL_INGEST, "BAD_REQUEST",
                          "update 未提供任何可更新字段（title/content/kind/importance/tags/ref_id/source/note）", err, err_cap);
        if (!g_db) return MkFail(MK_TOOL_INGEST, "DB_UNAVAILABLE", "数据库未就绪", err, err_cap);
        return MkDoUpdate(&rq, err, err_cap);
    }
    /* delete */
    if (!rq.id[0])
        return MkFail(MK_TOOL_INGEST, "BAD_REQUEST", "delete 操作缺少 id（case_memory.id）", err, err_cap);
    if (!g_db) return MkFail(MK_TOOL_INGEST, "DB_UNAVAILABLE", "数据库未就绪", err, err_cap);
    return MkDoDelete(&rq, err, err_cap);
}

/* ================= 入口 2（只读）：XzMemSearch ================= */

/* LIKE 模式转义（% _ \）并加上两侧 % */
static void MkLikePattern(const char* tok, char* out, int cap) {
    size_t j = 0;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (j + 1 < (size_t)cap) out[j++] = '%';
    for (; tok && *tok && j + 3 < (size_t)cap; tok++) {
        unsigned char c = (unsigned char)*tok;
        if (c == '\\' || c == '%' || c == '_') out[j++] = '\\';
        out[j++] = (char)c;
    }
    if (j + 1 < (size_t)cap) out[j++] = '%';
    out[j] = 0;
}

char* XzMemSearch(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* warnings = NULL;
    cJSON* items = NULL;
    cJSON* resp = NULL;
    cJSON* limits = NULL;
    cJSON* filters = NULL;
    char q[512];
    char qshort[160];
    char case_in[160], case_id[160], case_no[96], case_title[320];
    char kind[64], source[96];
    char case_resolved = 0;
    char tokens[MK_MAX_TOKENS][128];
    char pats[MK_MAX_TOKENS][256];
    int ntok = 0, more_tokens = 0, limit = MK_LIMIT_DEF, limit_invalid = 0;
    char where[MK_WHERE_MAX];
    const char* binds[32];
    int nb = 0;
    char limbuf[16];
    long long total = 0;
    int count = 0, i;
    sqlite3_stmt* st = NULL;
    char summary[600];
    char cond[400];
    char msgbuf[256];

    if (err && err_cap > 0) err[0] = 0;
    q[0] = 0; case_in[0] = 0; case_id[0] = 0; case_no[0] = 0; case_title[0] = 0;
    kind[0] = 0; source[0] = 0;

    if (!req_json || !req_json[0]) {
        root = cJSON_CreateObject();
    } else {
        root = cJSON_Parse(req_json);
    }
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return MkFail(MK_TOOL_SEARCH, "BAD_REQUEST", "请求 JSON 解析失败或不是对象", err, err_cap);
    }

    MkClipClean(q, (int)sizeof(q), MkJStr(root, "q"), 400, NULL);
    MkClipClean(case_in, (int)sizeof(case_in), MkJStr(root, "case_id"), MK_CASE_MAX, NULL);
    MkClipClean(kind, (int)sizeof(kind), MkJStr(root, "kind"), 48, NULL);
    MkClipClean(source, (int)sizeof(source), MkJStr(root, "source"), 48, NULL);
    limit = MkParseLimit(root, &limit_invalid);
    cJSON_Delete(root);
    root = NULL;

    /* 关键词分词：空白分词，最多 8 个，每词上限 100 字节 */
    if (q[0]) {
        const char* p = q;
        while (*p) {
            char tok[256];
            size_t tl = 0;
            while (*p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
            if (!*p) break;
            while (*p && !(*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) {
                if (tl + 1 < sizeof(tok)) tok[tl++] = *p;
                p++;
            }
            tok[tl] = 0;
            if (!tok[0]) continue;
            if (ntok >= MK_MAX_TOKENS) { more_tokens = 1; break; }
            MkClipClean(tokens[ntok], (int)sizeof(tokens[ntok]), tok, MK_TOKEN_MAX, NULL);
            if (tokens[ntok][0]) ntok++;
        }
    }

    if (!g_db)
        return MkFail(MK_TOOL_SEARCH, "DB_UNAVAILABLE", "数据库未就绪", err, err_cap);

    DbLock();
    if (!MkTableOkLocked()) {
        DbUnlock();
        return MkFail(MK_TOOL_SEARCH, "DB_ERROR", "case_memory 表不可用或结构不符", err, err_cap);
    }

    /* 案件限定：解析为真实案件 id（找不到则按字面过滤） */
    if (case_in[0]) {
        if (MkResolveCaseLocked(case_in, case_id, (int)sizeof(case_id), case_no, (int)sizeof(case_no), case_title, (int)sizeof(case_title))) {
            case_resolved = 1;
        } else {
            snprintf(case_id, sizeof(case_id), "%s", case_in);
            case_resolved = 0;
        }
    }

    /* 组装 WHERE（全部参数化绑定） */
    snprintf(where, sizeof(where), " WHERE 1=1");
    if (case_id[0]) {
        MkCat(where, (int)sizeof(where), " AND m.case_id=?");
        binds[nb++] = case_id;
    }
    if (kind[0]) {
        MkCat(where, (int)sizeof(where), " AND COALESCE(m.kind,'')=?");
        binds[nb++] = kind;
    }
    if (source[0]) {
        MkCat(where, (int)sizeof(where), " AND COALESCE(m.source,'')=?");
        binds[nb++] = source;
    }
    for (i = 0; i < ntok; i++) {
        MkLikePattern(tokens[i], pats[i], (int)sizeof(pats[i]));
        MkCat(where, (int)sizeof(where),
              " AND (COALESCE(m.title,'') LIKE ? ESCAPE '\\'"
              " OR COALESCE(m.content,'') LIKE ? ESCAPE '\\'"
              " OR COALESCE(m.tags,'') LIKE ? ESCAPE '\\')");
        binds[nb++] = pats[i];
        binds[nb++] = pats[i];
        binds[nb++] = pats[i];
    }

    /* 总数 */
    {
        char csql[MK_WHERE_MAX + 80];
        snprintf(csql, sizeof(csql), "SELECT COUNT(*) FROM case_memory m%s", where);
        if (S.prepare_v2(g_db, csql, -1, &st, NULL) != SQLITE_OK) {
            DbUnlock();
            return MkFail(MK_TOOL_SEARCH, "DB_ERROR", "检索 case_memory 失败：COUNT 预编译失败", err, err_cap);
        }
        for (i = 0; i < nb; i++) S.bind_text(st, i + 1, binds[i] ? binds[i] : "", -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) total = S.column_int64(st, 0);
        S.finalize(st);
        st = NULL;
    }

    items = cJSON_CreateArray();
    if (!items) { DbUnlock(); return MkFail(MK_TOOL_SEARCH, "DB_ERROR", "内存不足", err, err_cap); }

    /* 明细（真实行） */
    {
        char sql[MK_WHERE_MAX + 1024];
        snprintf(sql, sizeof(sql),
                 MK_ROW_SELECT "%s ORDER BY COALESCE(NULLIF(m.updated_at,''), m.created_at, '') DESC, "
                 "COALESCE(m.importance,0) DESC, m.id ASC LIMIT ?", where);
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) {
            cJSON_Delete(items);
            DbUnlock();
            return MkFail(MK_TOOL_SEARCH, "DB_ERROR", "检索 case_memory 失败：SQL 预编译失败", err, err_cap);
        }
        for (i = 0; i < nb; i++) S.bind_text(st, i + 1, binds[i] ? binds[i] : "", -1, SQLITE_TRANSIENT);
        snprintf(limbuf, sizeof(limbuf), "%d", limit);
        S.bind_text(st, nb + 1, limbuf, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            MkRow row;
            cJSON* it;
            MkFillRow(st, &row);
            it = MkRowJson(&row);
            if (it) { cJSON_AddItemToArray(items, it); count++; }
        }
        S.finalize(st);
        st = NULL;
    }
    DbUnlock();

    /* summary */
    cond[0] = 0;
    if (case_id[0]) {
        if (case_resolved) snprintf(msgbuf, sizeof(msgbuf), "案件 %s%s%s", case_id, case_no[0] ? "/" : "", case_no);
        else snprintf(msgbuf, sizeof(msgbuf), "案件 %s（未在 cases 表解析到）", case_id);
        MkCat(cond, (int)sizeof(cond), msgbuf);
    }
    if (kind[0]) { snprintf(msgbuf, sizeof(msgbuf), "%skind=%s", cond[0] ? "，" : "", kind); MkCat(cond, (int)sizeof(cond), msgbuf); }
    if (source[0]) { snprintf(msgbuf, sizeof(msgbuf), "%ssource=%s", cond[0] ? "，" : "", source); MkCat(cond, (int)sizeof(cond), msgbuf); }
    if (q[0]) { snprintf(msgbuf, sizeof(msgbuf), "%sq=%s", cond[0] ? "，" : "", q); MkCat(cond, (int)sizeof(cond), msgbuf); }
    MkClipClean(qshort, (int)sizeof(qshort), q, 80, NULL);
    if (total <= 0) {
        snprintf(summary, sizeof(summary),
                 "未检索到匹配的案件记忆（%s）；已按参数化 LIKE 在 title/content/tags 子串匹配（多词 AND）如实返回空结果",
                 cond[0] ? cond : "无条件");
    } else if (ntok > 0) {
        snprintf(summary, sizeof(summary),
                 "关键词「%s」按 %d 个词 AND 在 title/content/tags 子串匹配，命中 %lld 条，返回 %d 条（%s）",
                 qshort[0] ? qshort : q, ntok, total, count, cond);
    } else {
        snprintf(summary, sizeof(summary),
                 "在 case_memory 中命中 %lld 条案件记忆，返回 %d 条（未限定关键词，按更新时间/重要性排序；%s）",
                 total, count, cond[0] ? cond : "全库");
    }

    warnings = cJSON_CreateArray();
    if (warnings) {
        if (more_tokens) {
            snprintf(msgbuf, sizeof(msgbuf), "关键词超过 %d 个，仅使用前 %d 个（多词按 AND）", MK_MAX_TOKENS, MK_MAX_TOKENS);
            cJSON_AddItemToArray(warnings, cJSON_CreateString(msgbuf));
        }
        if (limit_invalid) cJSON_AddItemToArray(warnings, cJSON_CreateString("limit 非数字，已按默认 30 处理"));
        if (case_in[0] && !case_resolved) cJSON_AddItemToArray(warnings, cJSON_CreateString("case_id 未在 cases 表解析到，已按字面值过滤"));
    }

    resp = cJSON_CreateObject();
    if (!resp) { cJSON_Delete(items); if (warnings) cJSON_Delete(warnings); return MkFail(MK_TOOL_SEARCH, "DB_ERROR", "内存不足", err, err_cap); }
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "tool", MK_TOOL_SEARCH);
    cJSON_AddStringToObject(resp, "q", q);
    filters = cJSON_CreateObject();
    if (filters) {
        cJSON_AddStringToObject(filters, "q", q);
        cJSON_AddStringToObject(filters, "case_id", case_in);
        cJSON_AddStringToObject(filters, "kind", kind);
        cJSON_AddStringToObject(filters, "source", source);
        cJSON_AddNumberToObject(filters, "limit", (double)limit);
        cJSON_AddItemToObject(resp, "filters", filters);
    }
    cJSON_AddStringToObject(resp, "case_id", case_id);
    cJSON_AddStringToObject(resp, "case_no", case_no);
    cJSON_AddStringToObject(resp, "case_title", case_title);
    cJSON_AddBoolToObject(resp, "case_resolved", case_resolved ? 1 : 0);
    cJSON_AddNumberToObject(resp, "count", (double)count);
    cJSON_AddNumberToObject(resp, "total", (double)total);
    cJSON_AddBoolToObject(resp, "truncated", total > (long long)count ? 1 : 0);
    cJSON_AddItemToObject(resp, "items", items);
    cJSON_AddStringToObject(resp, "summary", summary);
    limits = cJSON_CreateObject();
    if (limits) {
        cJSON_AddNumberToObject(limits, "limit", (double)limit);
        cJSON_AddNumberToObject(limits, "max_limit", (double)MK_LIMIT_MAX);
        cJSON_AddNumberToObject(limits, "total_matched", (double)total);
        cJSON_AddNumberToObject(limits, "returned", (double)count);
        cJSON_AddNumberToObject(limits, "q_tokens", (double)ntok);
        cJSON_AddStringToObject(limits, "match", "AND");
        {
            cJSON* f = cJSON_CreateArray();
            if (f) {
                cJSON_AddItemToArray(f, cJSON_CreateString("title"));
                cJSON_AddItemToArray(f, cJSON_CreateString("content"));
                cJSON_AddItemToArray(f, cJSON_CreateString("tags"));
                cJSON_AddItemToObject(limits, "fields", f);
            }
        }
        cJSON_AddBoolToObject(limits, "ai_used", 0);
        cJSON_AddStringToObject(limits, "note", "本模块检索为纯 SQL（参数化 LIKE 子串匹配），不调用大模型、不提供 AI 归并总结；不写库/不改 access_count");
        cJSON_AddItemToObject(resp, "limits", limits);
    }
    cJSON_AddBoolToObject(resp, "ai_used", 0);
    cJSON_AddStringToObject(resp, "ai_summary", "");
    cJSON_AddBoolToObject(resp, "ai_enhanced", 0);
    cJSON_AddItemToObject(resp, "warnings", warnings ? warnings : cJSON_CreateArray());
    cJSON_AddBoolToObject(resp, "requires_human_review", 0);
    return MkPrint(resp);
}
