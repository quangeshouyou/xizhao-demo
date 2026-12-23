/* xz_innov_util.h - 犀照自主侦查模块公共工具（仅头文件，内部 static）
 *
 * 被 xz_brain.c / xz_health.c / xz_linker.c / xz_sandbox.c 复用：
 * 字符串裁剪、JSON 输出清洗、安全取值、案件 ID 解析、app_settings 读写、
 * 通用查询转 JSON 数组、案件时间线哈希链追加、导出文件落盘（UTF-8）。
 * 双端（Windows 桌面 / 鸿蒙电脑）同源编译。
 */
#ifndef XIZHAO_INNOV_UTIL_H
#define XIZHAO_INNOV_UTIL_H

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h>
#include <math.h>
#include <stdarg.h>
#include "db.h"
#include "cJSON.h"
#include "proactive_brain.h"

/* ---------- 字符串工具 ---------- */
static void XuCopy(char* dst, size_t cap, const char* src) {
    if (!dst || cap == 0) return;
    if (!src) src = "";
    _snprintf(dst, cap, "%s", src);
    dst[cap - 1] = 0;
}

/* 按 UTF-8 字符边界截断，避免切坏多字节汉字 */
static void XuClipUtf8(char* dst, size_t cap, const char* src, size_t maxBytes) {
    size_t slen, n;
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = 0; return; }
    if (src == dst) {
        /* 原地截断：避免先清空源缓冲区导致内容丢失 */
        slen = strlen(dst);
        n = slen < maxBytes ? slen : maxBytes;
        if (n >= cap) n = cap - 1;
        if (n < slen) {
            while (n > 0 && ((unsigned char)dst[n] & 0xC0) == 0x80) n--;
        }
        dst[n] = 0;
        return;
    }
    dst[0] = 0;
    slen = strlen(src);
    n = slen < maxBytes ? slen : maxBytes;
    if (n >= cap) n = cap - 1;
    if (n < slen) {
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    if (n > 0) memcpy(dst, src, n);
    dst[n] = 0;
}

static int XuStrcmpI(const char* a, const char* b) {
    if (!a) a = "";
    if (!b) b = "";
    while (*a && *b) {
        int ca = tolower((unsigned char)*a), cb = tolower((unsigned char)*b);
        if (ca != cb) return ca - cb;
        a++; b++;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

/* 清洗非法 UTF-8 字节，保证输出 JSON 可被前端正常解析 */
static void XuUtf8Sanitize(char* s) {
    unsigned char* p = (unsigned char*)(s ? s : "");
    while (*p) {
        unsigned char c = *p;
        int len = 0;
        if (c < 0x80) { p++; continue; }
        else if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        else { *p = '?'; p++; continue; }
        {
            int ok = 1, i;
            for (i = 1; i < len; i++) {
                if ((p[i] & 0xC0) != 0x80) { ok = 0; break; }
            }
            if (!ok) { *p = '?'; p++; continue; }
            if (len == 3 && c == 0xE0 && p[1] < 0xA0) { *p = '?'; p++; continue; }
            if (len == 4 && c == 0xF0 && p[1] < 0x90) { *p = '?'; p++; continue; }
            p += len;
        }
    }
}

static char* XuPrint(cJSON* o) {
    char* s;
    if (!o) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (s) XuUtf8Sanitize(s);
    return s ? s : _strdup("{\"ok\":false,\"message\":\"结果序列化失败\"}");
}

static char* XuFail(const char* msg) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    cJSON_AddBoolToObject(o, "ok", 0);
    cJSON_AddStringToObject(o, "message", (msg && msg[0]) ? msg : "操作失败");
    return XuPrint(o);
}

static const char* XuJStr(cJSON* o, const char* k) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (v && cJSON_IsString(v) && v->valuestring) return v->valuestring;
    return "";
}

static int XuJInt(cJSON* o, const char* k, int def) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (!v) return def;
    if (cJSON_IsNumber(v)) return (int)v->valuedouble;
    if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) return atoi(v->valuestring);
    return def;
}

static int XuJBool(cJSON* o, const char* k, int def) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (!v) return def;
    if (cJSON_IsBool(v)) return cJSON_IsTrue(v) ? 1 : 0;
    if (cJSON_IsNumber(v)) return v->valuedouble != 0.0 ? 1 : 0;
    if (cJSON_IsString(v) && v->valuestring) {
        const char* s = v->valuestring;
        if (!XuStrcmpI(s, "true") || !strcmp(s, "1") || !XuStrcmpI(s, "yes") || !XuStrcmpI(s, "on")) return 1;
        if (!XuStrcmpI(s, "false") || !strcmp(s, "0") || !XuStrcmpI(s, "no") || !XuStrcmpI(s, "off")) return 0;
    }
    return def;
}

static double XuJNum(cJSON* o, const char* k, double def) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (!v) return def;
    if (cJSON_IsNumber(v)) return v->valuedouble;
    if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) return atof(v->valuestring);
    return def;
}

/* 读取对象字段（兼容字符串/数字/布尔）为文本 */
static void XuJText(cJSON* o, const char* k, char* out, int cap) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    out[0] = 0;
    if (!v) return;
    if (cJSON_IsString(v) && v->valuestring) XuCopy(out, (size_t)cap, v->valuestring);
    else if (cJSON_IsNumber(v)) _snprintf(out, (size_t)cap, "%.0f", v->valuedouble);
    else if (cJSON_IsBool(v)) XuCopy(out, (size_t)cap, cJSON_IsTrue(v) ? "1" : "0");
    out[cap - 1] = 0;
}

/* ---------- 数据库基础 ---------- */

static int XuHasTableLocked(const char* name) {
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

static char* XuScalarLocked(const char* sql, const char* p1) {
    char* out = NULL;
    sqlite3_stmt* st = NULL;
    if (!g_db || !sql) return _strdup("");
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        if (p1) S.bind_text(st, 1, p1, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            const unsigned char* v = S.column_text(st, 0);
            out = _strdup(v ? (const char*)v : "");
        }
        S.finalize(st);
    }
    return out ? out : _strdup("");
}

/* 通用查询：返回对象数组（每列按文本保存）。调用方需已持有 DbLock。最多 3 个绑定参数。 */
static cJSON* XuQLocked(const char* sql, const char* p1, const char* p2, const char* p3, int maxRows) {
    cJSON* arr = cJSON_CreateArray();
    sqlite3_stmt* st = NULL;
    if (!arr) return NULL;
    if (!g_db || !sql) return arr;
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) return arr;
    if (p1 != NULL) S.bind_text(st, 1, p1, -1, SQLITE_TRANSIENT);
    if (p2 != NULL) S.bind_text(st, 2, p2, -1, SQLITE_TRANSIENT);
    if (p3 != NULL) S.bind_text(st, 3, p3, -1, SQLITE_TRANSIENT);
    {
        int cnt = 0;
        while (S.step(st) == SQLITE_ROW && (maxRows <= 0 || cnt < maxRows)) {
            int nc = S.column_count(st), i;
            cJSON* o = cJSON_CreateObject();
            if (!o) continue;
            for (i = 0; i < nc; i++) {
                const char* cn = S.column_name(st, i);
                const unsigned char* v = S.column_text(st, i);
                cJSON_AddStringToObject(o, cn ? cn : "c", v ? (const char*)v : "");
            }
            cJSON_AddItemToArray(arr, o);
            cnt++;
        }
    }
    S.finalize(st);
    return arr;
}

static cJSON* XuQ(const char* sql, const char* p1, const char* p2, const char* p3, int maxRows) {
    cJSON* arr;
    DbLock();
    arr = XuQLocked(sql, p1, p2, p3, maxRows);
    DbUnlock();
    return arr ? arr : cJSON_CreateArray();
}

static cJSON* XuQ1(const char* sql, const char* p1, const char* p2, const char* p3) {
    cJSON* a = XuQ(sql, p1, p2, p3, 1);
    cJSON* o = NULL;
    if (a && cJSON_GetArraySize(a) > 0) o = cJSON_Duplicate(cJSON_GetArrayItem(a, 0), 1);
    if (a) cJSON_Delete(a);
    return o;
}

static char* XuQStr(const char* sql, const char* p1, const char* p2) {
    char* r;
    DbLock();
    r = XuScalarLocked(sql, p1);
    (void)p2;
    DbUnlock();
    return r ? r : _strdup("");
}

static char* XuSettingGetDup(const char* key, const char* def) {
    char* v;
    DbLock();
    v = XuScalarLocked("SELECT COALESCE(v,'') FROM app_settings WHERE k=?", key);
    DbUnlock();
    if (v && v[0]) return v;
    free(v);
    return _strdup(def ? def : "");
}

static void XuSettingSet(const char* key, const char* val) {
    const char* ps[2];
    ps[0] = key; ps[1] = val ? val : "";
    DbRun("INSERT INTO app_settings(k,v) VALUES(?,?) ON CONFLICT(k) DO UPDATE SET v=excluded.v", ps, 2);
}

/* 案件 ID/案号解析，返回 malloc；不存在返回 NULL */
static char* XuResolveCaseId(const char* in) {
    char* cid;
    if (!in || !in[0]) return NULL;
    {
        const char* ps[2] = { in, in };
        cid = DbScalar("SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", ps, 2);
    }
    if (cid && cid[0]) return cid;
    free(cid);
    return NULL;
}

/* 案件时间线（按案件哈希链，与 data_cmds.inc DCaseEvent 格式一致） */
static void XuCaseEvent(const char* case_id, const char* actor, const char* kind, const char* detail) {
    if (!case_id || !case_id[0]) return;
    {
        char at[32], canon[2048], h[65];
        char* prev;
        NowStr(at, sizeof(at));
        prev = DbScalar("SELECT hash FROM case_events WHERE case_id=? ORDER BY seq DESC LIMIT 1", (const char*[]){ case_id }, 1);
        if (!prev || !prev[0]) { free(prev); prev = _strdup("GENESIS"); }
        _snprintf(canon, sizeof(canon), "%s|%s|%s|%s|%s", prev, case_id, kind ? kind : "", detail ? detail : "", at);
        canon[sizeof(canon) - 1] = 0;
        Sha256Hex(canon, h);
        {
            const char* ps[7];
            ps[0] = case_id; ps[1] = (actor && actor[0]) ? actor : "admin";
            ps[2] = kind ? kind : ""; ps[3] = detail ? detail : ""; ps[4] = at; ps[5] = prev; ps[6] = h;
            DbRun("INSERT INTO case_events(case_id,actor,kind,detail,at,prev_hash,hash) VALUES(?,?,?,?,?,?,?)", ps, 7);
        }
        free(prev);
    }
}

/* 导出文件写入 dataDir/<subdir>/<filename>，返回绝对路径（UTF-8）与相对路径；成功返回 1 */
static int XuWriteExport(const char* subdir, const char* filename, const char* content,
                         char* outAbs, int absCap, char* outRel, int relCap) {
    wchar_t dirW[MAX_PATH * 2];
    wchar_t fileW[MAX_PATH * 2];
    wchar_t subW[128], fnW[256];
    FILE* f;
    size_t wr;
    if (outAbs && absCap > 0) outAbs[0] = 0;
    if (outRel && relCap > 0) outRel[0] = 0;
    if (!g_dataDir[0] || !subdir || !filename) return 0;
    {
        int i, n;
        /* 创建 dataDir/<subdir>（subdir 仅允许 ASCII 字母数字与下划线） */
        _snwprintf(dirW, MAX_PATH * 2, L"%s", g_dataDir);
        dirW[MAX_PATH * 2 - 1] = 0;
        MultiByteToWideChar(CP_UTF8, 0, subdir, -1, subW, 128);
        n = (int)wcslen(dirW);
        if (n < MAX_PATH * 2 - 2) { dirW[n++] = L'\\'; dirW[n] = 0; }
        wcsncat(dirW, subW, 120);
        CreateDirectoryW(dirW, NULL);
        MultiByteToWideChar(CP_UTF8, 0, filename, -1, fnW, 256);
        _snwprintf(fileW, MAX_PATH * 2, L"%s\\%s", dirW, fnW);
        fileW[MAX_PATH * 2 - 1] = 0;
        (void)i;
    }
    f = _wfopen(fileW, L"wb");
    if (!f) return 0;
    wr = (content && content[0]) ? fwrite(content, 1, strlen(content), f) : 0;
    fclose(f);
    if (content && content[0] && wr != strlen(content)) return 0;
    if (outAbs && absCap > 0) WideCharToMultiByte(CP_UTF8, 0, fileW, -1, outAbs, absCap, NULL, NULL);
    if (outRel && relCap > 0) _snprintf(outRel, (size_t)relCap, "data/%s/%s", subdir, filename);
    return 1;
}

/* 简易动态缓冲（Markdown 组装） */
typedef struct XuBuf { char* p; int len, cap; } XuBuf;
static void XuBufInit(XuBuf* b) { b->p = NULL; b->len = 0; b->cap = 0; }
static void XuBufFree(XuBuf* b) { if (b->p) free(b->p); b->p = NULL; b->len = b->cap = 0; }
static int XuBufReserve(XuBuf* b, int need) {
    int nc;
    char* np;
    if (need + 1 <= b->cap) return 1;
    nc = b->cap ? b->cap * 2 : 512;
    while (nc < need + 1) nc *= 2;
    np = (char*)realloc(b->p, (size_t)nc);
    if (!np) return 0;
    b->p = np; b->cap = nc;
    if (b->len == 0) b->p[0] = 0;
    return 1;
}
static void XuBufAdd(XuBuf* b, const char* s) {
    int n;
    if (!s) return;
    n = (int)strlen(s);
    if (n <= 0) return;
    if (!XuBufReserve(b, b->len + n)) return;
    memcpy(b->p + b->len, s, (size_t)n);
    b->len += n; b->p[b->len] = 0;
}
static void XuBufAddF(XuBuf* b, const char* fmt, ...) {
    char tmp[2048];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    tmp[sizeof(tmp) - 1] = 0;
    XuBufAdd(b, tmp);
}

#endif /* XIZHAO_INNOV_UTIL_H */
