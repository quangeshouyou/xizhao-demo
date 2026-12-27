/* capture_platform.c - 桌面端采集平台后端能力（真实实现）
 *
 * 模块：
 *   1. 时间同步 /time
 *   2. 采集会话 capture_sessions / capture_session_events + 时间线
 *   3. 检查表模板 capture_checklists + 模板化 checklist
 *   4. OCR 人工复核队列（更新 meta_json + 审计 CAPTURE_REVIEW + kg 事实）
 *   5. 封签/扣押条码核对 seal_checks + agent_suggestions(seal_mismatch)
 *   6. 照片卷宗 PDF/OFD 导出（compliance.h）与证据链导出包 zip + 校验
 *
 * 锁约定：仅在短临界区持有 DbLock 读写 SQLite；PDF/OFD 导出、文件读写、
 * zip 打包与哈希计算均在释放 DbLock 后执行。
 */
#define _CRT_SECURE_NO_WARNINGS
#include "db.h"
#include "capture_platform.h"
#include "captures.h"
#include "compliance.h"
#include "path_guard.h"
#include "kg.h"
#include "cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <wchar.h>
#include <time.h>
#include <stdint.h>

/* ==================================================================== */
/* 基础工具                                                             */
/* ==================================================================== */

static void CpCopy(char* d, int cap, const char* s) {
    if (!d || cap <= 0) return;
    _snprintf(d, (size_t)cap, "%s", s ? s : "");
    d[cap - 1] = 0;
}

static void CpClipUtf8(const char* src, char* dst, int cap) {
    int n;
    if (!dst || cap <= 0) return;
    if (!src) { dst[0] = 0; return; }
    n = (int)strlen(src);
    if (n > cap - 1) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    memcpy(dst, src, (size_t)n);
    dst[n] = 0;
}

static void CpCleanText(const char* in, char* out, int cap) {
    int j = 0;
    if (!out || cap <= 0) return;
    if (!in) { out[0] = 0; return; }
    while (*in == ' ' || *in == '\t' || *in == '\r' || *in == '\n') in++;
    for (int i = 0; in[i] && j < cap - 1; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c < 0x20 || c == 0x7f) {
            if ((c == '\n' || c == '\r' || c == '\t') && j > 0 && out[j - 1] != ' ')
                out[j++] = ' ';
            continue;
        }
        out[j++] = (char)c;
    }
    while (j > 0 && out[j - 1] == ' ') j--;
    out[j] = 0;
}

static void CpSafeAscii(const char* in, char* out, int cap, int maxLen) {
    int j = 0;
    if (!out || cap <= 0) return;
    if (maxLen > cap - 1) maxLen = cap - 1;
    for (int i = 0; in && in[i] && j < maxLen; i++) {
        unsigned char c = (unsigned char)in[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-') out[j++] = (char)c;
        else out[j++] = '_';
    }
    if (j == 0) out[j++] = '_';
    out[j] = 0;
}

static char* CpErr(const char* code, const char* msg) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return _strdup("{\"ok\":false,\"code\":\"E_INTERNAL\",\"message\":\"内存不足\"}");
    cJSON_AddBoolToObject(o, "ok", 0);
    if (code && code[0]) cJSON_AddStringToObject(o, "code", code);
    cJSON_AddStringToObject(o, "message", msg ? msg : "请求失败");
    {
        char* s = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
        return s ? s : _strdup("{\"ok\":false,\"code\":\"E_INTERNAL\",\"message\":\"内存不足\"}");
    }
}

static const char* CpTxt(sqlite3_stmt* st, int i) {
    const unsigned char* t = S.column_text(st, i);
    return t ? (const char*)t : "";
}

static const char* CpJStr(cJSON* o, const char* k) {
    cJSON* it = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    return (it && cJSON_IsString(it) && it->valuestring) ? it->valuestring : "";
}

static int CpJNum(cJSON* o, const char* k, double* out) {
    cJSON* it = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (!it) return 0;
    if (cJSON_IsNumber(it)) { if (out) *out = cJSON_GetNumberValue(it); return 1; }
    if (cJSON_IsString(it) && it->valuestring && it->valuestring[0]) {
        if (out) *out = atof(it->valuestring);
        return 1;
    }
    return 0;
}

static char* CpResolveCaseLocked(const char* case_in) {
    char* id;
    if (!case_in || !case_in[0]) return NULL;
    id = DbScalar("SELECT id FROM cases WHERE id=? LIMIT 1", (const char*[]){ case_in }, 1);
    if (id && id[0]) return id;
    free(id);
    id = DbScalar("SELECT id FROM cases WHERE case_no=? ORDER BY created_at DESC LIMIT 1",
                  (const char*[]){ case_in }, 1);
    if (id && id[0]) return id;
    free(id);
    return NULL;
}

/* ---- 动态文本缓冲 ---------------------------------------------------- */

typedef struct { char* p; int len; int cap; int oom; } CpBuf;

static void CpBufInit(CpBuf* b) { b->p = NULL; b->len = 0; b->cap = 0; b->oom = 0; }
static void CpBufFree(CpBuf* b) { free(b->p); b->p = NULL; b->len = 0; b->cap = 0; }

static void CpBufReserve(CpBuf* b, int extra) {
    int need, nc;
    char* np;
    if (b->oom) return;
    need = b->len + extra + 1;
    if (need <= b->cap && b->p) return;
    nc = b->cap ? b->cap * 2 : 512;
    while (nc < need) nc *= 2;
    np = (char*)realloc(b->p, (size_t)nc);
    if (!np) { b->oom = 1; return; }
    b->p = np;
    b->cap = nc;
}

static void CpBufAppendN(CpBuf* b, const char* s, int n) {
    if (!s || n <= 0) return;
    CpBufReserve(b, n);
    if (b->oom) return;
    memcpy(b->p + b->len, s, (size_t)n);
    b->len += n;
    b->p[b->len] = 0;
}

static void CpBufAppend(CpBuf* b, const char* s) {
    if (!s) return;
    CpBufAppendN(b, s, (int)strlen(s));
}

static void CpBufPrintf(CpBuf* b, const char* fmt, ...) {
    char tmp[4096];
    int n;
    va_list ap;
    va_start(ap, fmt);
    n = _vsnprintf(tmp, sizeof(tmp) - 1, fmt, ap);
    va_end(ap);
    if (n < 0) n = (int)sizeof(tmp) - 1;
    tmp[sizeof(tmp) - 1] = 0;
    CpBufAppend(b, tmp);
}

/* ---- UTF-8 / 宽字符 / 路径 ------------------------------------------- */

static int CpU8ToW(const char* s, wchar_t* out, int cap) {
    int n;
    if (!out || cap <= 0) return 0;
    out[0] = 0;
    if (!s) return 0;
    n = MultiByteToWideChar(CP_UTF8, 0, s, -1, out, cap);
    if (n <= 0) { out[0] = 0; return 0; }
    out[cap - 1] = 0;
    return 1;
}

static void CpEnsureDirTreeW(const wchar_t* path) {
    wchar_t tmp[4096];
    if (!path) return;
    wcsncpy(tmp, path, 4095);
    tmp[4095] = 0;
    for (wchar_t* p = tmp + 1; *p; p++) {
        if (*p == L'\\' || *p == L'/') {
            wchar_t c = *p;
            *p = 0;
            CreateDirectoryW(tmp, NULL);
            *p = c;
        }
    }
    CreateDirectoryW(tmp, NULL);
}

static int CpFileExistsW(const wchar_t* path) {
    DWORD a = GetFileAttributesW(path);
    return (a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY)) ? 1 : 0;
}

static unsigned char* CpReadFileAllW(const wchar_t* path, int* outLen) {
    FILE* fp;
    long sz;
    size_t rd;
    unsigned char* buf;
    *outLen = 0;
    fp = _wfopen(path, L"rb");
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return NULL; }
    sz = ftell(fp);
    if (sz < 0) { fclose(fp); return NULL; }
    rewind(fp);
    buf = (unsigned char*)malloc((size_t)sz + 1);
    if (!buf) { fclose(fp); return NULL; }
    rd = (sz > 0) ? fread(buf, 1, (size_t)sz, fp) : 0;
    fclose(fp);
    if ((long)rd != sz) { free(buf); return NULL; }
    buf[sz] = 0;
    *outLen = (int)sz;
    return buf;
}

static int CpWriteFileAtomicW(const wchar_t* fullW, const unsigned char* data, int len) {
    wchar_t tmpW[4096];
    FILE* fp;
    size_t wr;
    char rnd[16];
    RandomHex(4, rnd, sizeof(rnd));
    _snwprintf(tmpW, 4096, L"%s.tmp_%hs", fullW, rnd);
    tmpW[4095] = 0;
    fp = _wfopen(tmpW, L"wb");
    if (!fp) return 0;
    wr = (len > 0) ? fwrite(data, 1, (size_t)len, fp) : 0;
    fflush(fp);
    fclose(fp);
    if ((int)wr != len) { DeleteFileW(tmpW); return 0; }
    if (!MoveFileExW(tmpW, fullW, MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmpW);
        return 0;
    }
    return 1;
}

static int CpEnsureDataSubdirW(wchar_t* baseW, int cap, const wchar_t* sub) {
    if (!g_dataDir[0]) return 0;
    _snwprintf(baseW, (size_t)cap, L"%s\\%s", g_dataDir, sub);
    baseW[cap - 1] = 0;
    CpEnsureDirTreeW(baseW);
    if (PgPathHasReparseW(baseW)) return 0;
    return 1;
}

/* ==================================================================== */
/* 表结构                                                               */
/* ==================================================================== */

void CapturePlatformEnsureTables(void) {
    if (!g_db) return;
    DbRun("CREATE TABLE IF NOT EXISTS mobile_captures("
          "id TEXT PRIMARY KEY, case_id TEXT, kind TEXT, capture_type TEXT, title TEXT, "
          "mime TEXT, size INTEGER, sha256 TEXT, file_path TEXT, evidence_id TEXT, "
          "evidence_code TEXT, meta_json TEXT, source TEXT, created_by TEXT, created_at TEXT)", NULL, 0);
    DbRun("ALTER TABLE mobile_captures ADD COLUMN client_id TEXT", NULL, 0);
    DbRun("ALTER TABLE mobile_captures ADD COLUMN manifest_hash TEXT", NULL, 0);
    DbRun("ALTER TABLE mobile_captures ADD COLUMN session_id TEXT", NULL, 0);
    DbRun("CREATE UNIQUE INDEX IF NOT EXISTS ux_mobile_captures_case_client "
          "ON mobile_captures(case_id, client_id) WHERE client_id IS NOT NULL AND client_id<>''", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS capture_sessions("
          "id TEXT PRIMARY KEY, case_id TEXT, title TEXT, status TEXT, "
          "created_by TEXT, created_at TEXT, closed_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_capture_sessions_case ON capture_sessions(case_id)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS capture_session_events("
          "id TEXT PRIMARY KEY, session_id TEXT, case_id TEXT, kind TEXT, ref_id TEXT, "
          "title TEXT, detail_json TEXT, created_by TEXT, created_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_capture_session_events_sid ON capture_session_events(session_id)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_capture_session_events_case ON capture_session_events(case_id)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS capture_checklists("
          "id TEXT PRIMARY KEY, case_id TEXT, name TEXT, items_json TEXT, "
          "version INTEGER DEFAULT 1, created_by TEXT, created_at TEXT, updated_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_capture_checklists_case ON capture_checklists(case_id)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS seal_checks("
          "id TEXT PRIMARY KEY, case_id TEXT, scanned_json TEXT, expected_json TEXT, "
          "matched_json TEXT, missing_json TEXT, unexpected_json TEXT, note TEXT, "
          "created_by TEXT, created_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_seal_checks_case ON seal_checks(case_id)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS capture_tasks("
          "id TEXT PRIMARY KEY, task_id TEXT, case_id TEXT, title TEXT, description TEXT, "
          "priority TEXT, status TEXT, capture_type TEXT, due_at INTEGER DEFAULT 0, "
          "source TEXT, created_by TEXT, created_at INTEGER DEFAULT 0, updated_at INTEGER DEFAULT 0)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_capture_tasks_case ON capture_tasks(case_id)", NULL, 0);
    DbRun("ALTER TABLE agent_suggestions ADD COLUMN case_id TEXT", NULL, 0);
    DbRun("ALTER TABLE agent_suggestions ADD COLUMN created_at TEXT", NULL, 0);
}

/* ==================================================================== */
/* 时间同步                                                             */
/* ==================================================================== */

char* CaptureTimeJson(void) {
    FILETIME ft;
    ULARGE_INTEGER ui;
    unsigned long long ms;
    time_t secs;
    struct tm tmv;
    char bj[32];
    char* out;
    cJSON* o;

    GetSystemTimeAsFileTime(&ft);
    ui.LowPart = ft.dwLowDateTime;
    ui.HighPart = ft.dwHighDateTime;
    ms = (unsigned long long)((ui.QuadPart - 116444736000000000ULL) / 10000ULL);
    secs = (time_t)(ms / 1000ULL) + (time_t)(8 * 3600);
    memset(&tmv, 0, sizeof(tmv));
    gmtime_s(&tmv, &secs);
    strftime(bj, sizeof(bj), "%Y-%m-%d %H:%M:%S", &tmv);

    o = cJSON_CreateObject();
    if (!o) return CpErr("E_INTERNAL", "内存不足");
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddNumberToObject(o, "server_time_ms", (double)ms);
    cJSON_AddStringToObject(o, "beijing_time", bj);
    cJSON_AddNumberToObject(o, "timezone_offset_minutes", 480);
    out = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return out ? out : CpErr("E_INTERNAL", "序列化失败");
}

/* ==================================================================== */
/* 采集会话与时间线                                                     */
/* ==================================================================== */

int CaptureSessionEventInsert(const char* session_id, const char* case_id, const char* kind,
                              const char* ref_id, const char* title, const char* detail_json,
                              const char* actor, const char* at) {
    char id[96];
    char now[32];
    if (!session_id || !session_id[0]) return 0;
    NewId("cse", id, sizeof(id));
    if (!at || !at[0]) { NowStr(now, sizeof(now)); at = now; }
    return DbRun("INSERT INTO capture_session_events("
                 "id,session_id,case_id,kind,ref_id,title,detail_json,created_by,created_at) "
                 "VALUES(?,?,?,?,?,?,?,?,?)",
                 (const char*[]){ id, session_id, case_id ? case_id : "", kind ? kind : "",
                                  ref_id ? ref_id : "", title ? title : "",
                                  (detail_json && detail_json[0]) ? detail_json : "{}",
                                  actor ? actor : "桌面", at }, 9);
}

char* CaptureSessionCreateJson(cJSON* args, int* http_status) {
    const char* cin;
    const char* tin;
    char title[260];
    char cidbuf[256];
    char sid[96];
    char now[32];
    char actor[] = "桌面";
    char* cid = NULL;
    cJSON* ev = NULL;
    char* evjs = NULL;
    cJSON* resp = NULL;
    char* out = NULL;

    if (http_status) *http_status = 500;
    if (!args || !cJSON_IsObject(args)) {
        if (http_status) *http_status = 400;
        return CpErr("E_INVALID_JSON", "请求体不是有效 JSON 对象");
    }
    cin = CpJStr(args, "case_id");
    if (!cin[0]) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "缺少 case_id");
    }
    if (strlen(cin) > 200) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "case_id 过长");
    }
    tin = CpJStr(args, "title");
    if (strlen(tin) > 200) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "title 过长");
    }
    CpClipUtf8(tin, title, sizeof(title));
    CpCleanText(title, title, sizeof(title));
    if (!title[0]) {
        time_t t = time(NULL);
        struct tm tmv;
        char d[24];
        localtime_s(&tmv, &t);
        strftime(d, sizeof(d), "%Y-%m-%d", &tmv);
        _snprintf(title, sizeof(title), "现场采集-%s", d);
        title[sizeof(title) - 1] = 0;
    }

    DbLock();
    if (!g_db) { DbUnlock(); return CpErr("E_ERROR", "数据库未就绪"); }
    CapturePlatformEnsureTables();
    cid = CpResolveCaseLocked(cin);
    if (!cid || !cid[0]) {
        DbUnlock();
        free(cid);
        if (http_status) *http_status = 404;
        return CpErr("E_CASE_NOT_FOUND", "案件不存在");
    }
    CpCopy(cidbuf, sizeof(cidbuf), cid);
    NewId("cs", sid, sizeof(sid));
    NowStr(now, sizeof(now));
    if (!DbRun("INSERT INTO capture_sessions(id,case_id,title,status,created_by,created_at,closed_at) "
               "VALUES(?,?,?,?,?,?,?)",
               (const char*[]){ sid, cidbuf, title, "open", actor, now, "" }, 7)) {
        DbUnlock();
        free(cid);
        if (http_status) *http_status = 500;
        return CpErr("E_ERROR", "创建采集会话失败");
    }
    ev = cJSON_CreateObject();
    if (ev) {
        cJSON_AddStringToObject(ev, "session_id", sid);
        cJSON_AddStringToObject(ev, "title", title);
        cJSON_AddStringToObject(ev, "case_id", cidbuf);
        evjs = cJSON_PrintUnformatted(ev);
        cJSON_Delete(ev);
    }
    CaptureSessionEventInsert(sid, cidbuf, "session_created", sid, title,
                              evjs ? evjs : "{}", actor, now);
    free(evjs);
    DbUnlock();
    free(cid);

    Audit(actor, "CAPTURE_SESSION_CREATED", "capture_session", sid, title);

    resp = cJSON_CreateObject();
    if (!resp) { if (http_status) *http_status = 500; return CpErr("E_INTERNAL", "内存不足"); }
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "session_id", sid);
    cJSON_AddStringToObject(resp, "case_id", cidbuf);
    cJSON_AddStringToObject(resp, "title", title);
    cJSON_AddStringToObject(resp, "status", "open");
    cJSON_AddStringToObject(resp, "created_by", actor);
    cJSON_AddStringToObject(resp, "created_at", now);
    out = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    if (http_status) *http_status = 200;
    return out ? out : CpErr("E_INTERNAL", "序列化失败");
}

char* CaptureSessionsListJson(const char* case_id, int* http_status) {
    char* cid = NULL;
    char* out = NULL;
    cJSON* resp = NULL;
    cJSON* arr = NULL;
    int count = 0;

    if (http_status) *http_status = 500;
    DbLock();
    if (!g_db) { DbUnlock(); return CpErr("E_ERROR", "数据库未就绪"); }
    CapturePlatformEnsureTables();
    if (case_id && case_id[0]) {
        cid = CpResolveCaseLocked(case_id);
        if (!cid || !cid[0]) {
            DbUnlock();
            free(cid);
            if (http_status) *http_status = 404;
            return CpErr("E_CASE_NOT_FOUND", "案件不存在");
        }
    }
    arr = cJSON_CreateArray();
    if (!arr) { DbUnlock(); free(cid); return CpErr("E_INTERNAL", "内存不足"); }
    {
        sqlite3_stmt* st = NULL;
        const char* sql = (cid && cid[0])
            ? "SELECT id,COALESCE(case_id,''),COALESCE(title,''),COALESCE(status,''),"
              "COALESCE(created_by,''),COALESCE(created_at,''),COALESCE(closed_at,''),"
              "(SELECT COUNT(*) FROM mobile_captures mc WHERE mc.session_id=s.id) "
              "FROM capture_sessions s WHERE case_id=? ORDER BY created_at DESC, rowid DESC LIMIT 200"
            : "SELECT id,COALESCE(case_id,''),COALESCE(title,''),COALESCE(status,''),"
              "COALESCE(created_by,''),COALESCE(created_at,''),COALESCE(closed_at,''),"
              "(SELECT COUNT(*) FROM mobile_captures mc WHERE mc.session_id=s.id) "
              "FROM capture_sessions s ORDER BY created_at DESC, rowid DESC LIMIT 200";
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            if (cid && cid[0]) S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                if (!o) continue;
                cJSON_AddStringToObject(o, "id", CpTxt(st, 0));
                cJSON_AddStringToObject(o, "session_id", CpTxt(st, 0));
                cJSON_AddStringToObject(o, "case_id", CpTxt(st, 1));
                cJSON_AddStringToObject(o, "title", CpTxt(st, 2));
                cJSON_AddStringToObject(o, "status", CpTxt(st, 3));
                cJSON_AddStringToObject(o, "created_by", CpTxt(st, 4));
                cJSON_AddStringToObject(o, "created_at", CpTxt(st, 5));
                cJSON_AddStringToObject(o, "closed_at", CpTxt(st, 6));
                cJSON_AddNumberToObject(o, "capture_count", (double)S.column_int(st, 7));
                cJSON_AddItemToArray(arr, o);
                count++;
            }
            S.finalize(st);
        }
    }
    DbUnlock();

    resp = cJSON_CreateObject();
    if (!resp) { cJSON_Delete(arr); free(cid); return CpErr("E_INTERNAL", "内存不足"); }
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "case_id", cid ? cid : "");
    cJSON_AddNumberToObject(resp, "count", count);
    cJSON_AddItemToObject(resp, "sessions", arr);
    out = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    free(cid);
    if (http_status) *http_status = 200;
    return out ? out : CpErr("E_INTERNAL", "序列化失败");
}

static cJSON* CpCaptureRowJson(sqlite3_stmt* st) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddStringToObject(o, "id", CpTxt(st, 0));
    cJSON_AddStringToObject(o, "case_id", CpTxt(st, 1));
    cJSON_AddStringToObject(o, "kind", CpTxt(st, 2));
    cJSON_AddStringToObject(o, "capture_type", CpTxt(st, 3));
    cJSON_AddStringToObject(o, "title", CpTxt(st, 4));
    cJSON_AddStringToObject(o, "mime", CpTxt(st, 5));
    cJSON_AddNumberToObject(o, "size", (double)S.column_int64(st, 6));
    cJSON_AddStringToObject(o, "sha256", CpTxt(st, 7));
    cJSON_AddStringToObject(o, "evidence_id", CpTxt(st, 8));
    cJSON_AddStringToObject(o, "evidence_code", CpTxt(st, 9));
    {
        const char* mj = CpTxt(st, 10);
        cJSON* mo = (mj && mj[0]) ? cJSON_Parse(mj) : NULL;
        if (mo) cJSON_AddItemToObject(o, "meta", mo);
        else cJSON_AddItemToObject(o, "meta", cJSON_CreateObject());
    }
    cJSON_AddStringToObject(o, "source", CpTxt(st, 11));
    cJSON_AddStringToObject(o, "created_at", CpTxt(st, 12));
    cJSON_AddStringToObject(o, "client_id", CpTxt(st, 13));
    cJSON_AddStringToObject(o, "session_id", CpTxt(st, 14));
    cJSON_AddStringToObject(o, "manifest_hash", CpTxt(st, 15));
    return o;
}

#define CP_CAP_COLS "id,COALESCE(case_id,''),COALESCE(kind,''),COALESCE(capture_type,'')," \
    "COALESCE(title,''),COALESCE(mime,''),COALESCE(size,0),COALESCE(sha256,'')," \
    "COALESCE(evidence_id,''),COALESCE(evidence_code,''),COALESCE(meta_json,'{}')," \
    "COALESCE(source,''),COALESCE(created_at,''),COALESCE(client_id,'')," \
    "COALESCE(session_id,''),COALESCE(manifest_hash,'')"

char* CaptureSessionGetJson(const char* id, int* http_status) {
    char* out = NULL;
    cJSON* resp = NULL;
    cJSON* caps = NULL;
    cJSON* evs = NULL;
    char sid[128] = {0};
    char cidbuf[256] = {0};
    char title[260] = {0};
    char status[32] = {0};
    char created_by[128] = {0};
    char created_at[32] = {0};
    char closed_at[32] = {0};
    int found = 0;

    if (http_status) *http_status = 500;
    if (!id || !id[0]) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "缺少 id");
    }
    if (strlen(id) > 120) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "id 过长");
    }
    DbLock();
    if (!g_db) { DbUnlock(); return CpErr("E_ERROR", "数据库未就绪"); }
    CapturePlatformEnsureTables();
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(case_id,''),COALESCE(title,''),COALESCE(status,''),"
                "COALESCE(created_by,''),COALESCE(created_at,''),COALESCE(closed_at,'') "
                "FROM capture_sessions WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                found = 1;
                CpCopy(sid, sizeof(sid), CpTxt(st, 0));
                CpCopy(cidbuf, sizeof(cidbuf), CpTxt(st, 1));
                CpClipUtf8(CpTxt(st, 2), title, sizeof(title));
                CpCopy(status, sizeof(status), CpTxt(st, 3));
                CpClipUtf8(CpTxt(st, 4), created_by, sizeof(created_by));
                CpCopy(created_at, sizeof(created_at), CpTxt(st, 5));
                CpCopy(closed_at, sizeof(closed_at), CpTxt(st, 6));
            }
            S.finalize(st);
        }
    }
    if (!found) {
        DbUnlock();
        if (http_status) *http_status = 404;
        return CpErr("E_SESSION_NOT_FOUND", "采集会话不存在");
    }
    caps = cJSON_CreateArray();
    evs = cJSON_CreateArray();
    if (!caps || !evs) {
        if (caps) cJSON_Delete(caps);
        if (evs) cJSON_Delete(evs);
        DbUnlock();
        return CpErr("E_INTERNAL", "内存不足");
    }
    {
        char sql[1024];
        sqlite3_stmt* st = NULL;
        _snprintf(sql, sizeof(sql),
                  "SELECT " CP_CAP_COLS " FROM mobile_captures WHERE case_id=? AND "
                  "(session_id=? OR COALESCE(session_id,'')='') ORDER BY created_at DESC, rowid DESC LIMIT 200");
        sql[sizeof(sql) - 1] = 0;
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cidbuf, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, sid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = CpCaptureRowJson(st);
                if (o) cJSON_AddItemToArray(caps, o);
            }
            S.finalize(st);
        }
    }
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(session_id,''),COALESCE(case_id,''),COALESCE(kind,''),"
                "COALESCE(ref_id,''),COALESCE(title,''),COALESCE(detail_json,'{}'),"
                "COALESCE(created_by,''),COALESCE(created_at,'') "
                "FROM capture_session_events WHERE session_id=? ORDER BY created_at ASC, rowid ASC LIMIT 500",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, sid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                if (!o) continue;
                cJSON_AddStringToObject(o, "id", CpTxt(st, 0));
                cJSON_AddStringToObject(o, "session_id", CpTxt(st, 1));
                cJSON_AddStringToObject(o, "case_id", CpTxt(st, 2));
                cJSON_AddStringToObject(o, "kind", CpTxt(st, 3));
                cJSON_AddStringToObject(o, "ref_id", CpTxt(st, 4));
                cJSON_AddStringToObject(o, "title", CpTxt(st, 5));
                {
                    const char* dj = CpTxt(st, 6);
                    cJSON* p = (dj && dj[0]) ? cJSON_Parse(dj) : NULL;
                    if (p) cJSON_AddItemToObject(o, "detail", p);
                    else cJSON_AddStringToObject(o, "detail", dj ? dj : "");
                }
                cJSON_AddStringToObject(o, "created_by", CpTxt(st, 7));
                cJSON_AddStringToObject(o, "created_at", CpTxt(st, 8));
                cJSON_AddItemToArray(evs, o);
            }
            S.finalize(st);
        }
    }
    DbUnlock();

    resp = cJSON_CreateObject();
    if (!resp) { cJSON_Delete(caps); cJSON_Delete(evs); return CpErr("E_INTERNAL", "内存不足"); }
    cJSON_AddBoolToObject(resp, "ok", 1);
    {
        cJSON* so = cJSON_CreateObject();
        cJSON_AddStringToObject(so, "id", sid);
        cJSON_AddStringToObject(so, "session_id", sid);
        cJSON_AddStringToObject(so, "case_id", cidbuf);
        cJSON_AddStringToObject(so, "title", title);
        cJSON_AddStringToObject(so, "status", status);
        cJSON_AddStringToObject(so, "created_by", created_by);
        cJSON_AddStringToObject(so, "created_at", created_at);
        cJSON_AddStringToObject(so, "closed_at", closed_at);
        cJSON_AddItemToObject(resp, "session", so);
    }
    cJSON_AddStringToObject(resp, "session_id", sid);
    cJSON_AddStringToObject(resp, "case_id", cidbuf);
    cJSON_AddNumberToObject(resp, "capture_count", cJSON_GetArraySize(caps));
    cJSON_AddItemToObject(resp, "captures", caps);
    cJSON_AddNumberToObject(resp, "event_count", cJSON_GetArraySize(evs));
    cJSON_AddItemToObject(resp, "events", evs);
    out = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    if (http_status) *http_status = 200;
    return out ? out : CpErr("E_INTERNAL", "序列化失败");
}

char* CaptureSessionCloseJson(const char* id, int* http_status) {
    char sid[128];
    char cidbuf[256] = {0};
    char st[32] = {0};
    char now[32];
    char actor[] = "桌面";
    char* out = NULL;
    cJSON* resp = NULL;

    if (http_status) *http_status = 500;
    if (!id || !id[0]) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "缺少 id");
    }
    if (strlen(id) > 120) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "id 过长");
    }
    CpCopy(sid, sizeof(sid), id);
    DbLock();
    if (!g_db) { DbUnlock(); return CpErr("E_ERROR", "数据库未就绪"); }
    CapturePlatformEnsureTables();
    {
        sqlite3_stmt* pst = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(case_id,''),COALESCE(status,'') FROM capture_sessions WHERE id=? LIMIT 1",
                         -1, &pst, NULL) == SQLITE_OK) {
            S.bind_text(pst, 1, sid, -1, SQLITE_TRANSIENT);
            if (S.step(pst) == SQLITE_ROW) {
                CpCopy(cidbuf, sizeof(cidbuf), CpTxt(pst, 0));
                CpCopy(st, sizeof(st), CpTxt(pst, 1));
            }
            S.finalize(pst);
        }
    }
    if (!cidbuf[0] && !st[0]) {
        DbUnlock();
        if (http_status) *http_status = 404;
        return CpErr("E_SESSION_NOT_FOUND", "采集会话不存在");
    }
    if (strcmp(st, "closed") == 0) {
        DbUnlock();
        resp = cJSON_CreateObject();
        if (!resp) return CpErr("E_INTERNAL", "内存不足");
        cJSON_AddBoolToObject(resp, "ok", 1);
        cJSON_AddStringToObject(resp, "session_id", sid);
        cJSON_AddStringToObject(resp, "status", "closed");
        cJSON_AddStringToObject(resp, "message", "会话已关闭");
        out = cJSON_PrintUnformatted(resp);
        cJSON_Delete(resp);
        if (http_status) *http_status = 200;
        return out ? out : CpErr("E_INTERNAL", "序列化失败");
    }
    NowStr(now, sizeof(now));
    DbRun("UPDATE capture_sessions SET status='closed', closed_at=? WHERE id=?",
          (const char*[]){ now, sid }, 2);
    CaptureSessionEventInsert(sid, cidbuf, "session_closed", sid, "会话关闭",
                              "{\"status\":\"closed\"}", actor, now);
    DbUnlock();

    Audit(actor, "CAPTURE_SESSION_CLOSED", "capture_session", sid, cidbuf);

    resp = cJSON_CreateObject();
    if (!resp) { if (http_status) *http_status = 500; return CpErr("E_INTERNAL", "内存不足"); }
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "session_id", sid);
    cJSON_AddStringToObject(resp, "case_id", cidbuf);
    cJSON_AddStringToObject(resp, "status", "closed");
    cJSON_AddStringToObject(resp, "closed_at", now);
    cJSON_AddStringToObject(resp, "message", "会话已关闭");
    out = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    if (http_status) *http_status = 200;
    return out ? out : CpErr("E_INTERNAL", "序列化失败");
}

/* ---- 时间线 ---------------------------------------------------------- */

typedef struct {
    char id[64];
    char kind[16];
    char title[280];
    char ref_id[80];
    char time[32];
    char detail[800];
} CpTlItem;

static int CpTlCmpDesc(const void* a, const void* b) {
    const CpTlItem* x = (const CpTlItem*)a;
    const CpTlItem* y = (const CpTlItem*)b;
    int c = strcmp(y->time, x->time);
    if (c != 0) return c;
    return strcmp(x->id, y->id);
}

char* CaptureTimelineJson(const char* case_id, int limit, int* http_status) {
    char* cid = NULL;
    CpTlItem* items = NULL;
    int n = 0, cap = 0;
    char* out = NULL;
    cJSON* resp = NULL;
    cJSON* arr = NULL;

    if (http_status) *http_status = 500;
    if (!case_id || !case_id[0]) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "缺少 case_id");
    }
    if (limit <= 0) limit = 100;
    if (limit > 500) limit = 500;

    DbLock();
    if (!g_db) { DbUnlock(); return CpErr("E_ERROR", "数据库未就绪"); }
    CapturePlatformEnsureTables();
    cid = CpResolveCaseLocked(case_id);
    if (!cid || !cid[0]) {
        DbUnlock();
        free(cid);
        if (http_status) *http_status = 404;
        return CpErr("E_CASE_NOT_FOUND", "案件不存在");
    }
    /* 1) captures */
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(title,''),COALESCE(capture_type,''),COALESCE(kind,''),"
                "COALESCE(evidence_code,''),COALESCE(created_at,'') "
                "FROM mobile_captures WHERE case_id=? ORDER BY created_at DESC, rowid DESC LIMIT 500",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                if (n >= cap) {
                    int nc = cap ? cap * 2 : 64;
                    CpTlItem* ni = (CpTlItem*)realloc(items, (size_t)nc * sizeof(CpTlItem));
                    if (!ni) break;
                    items = ni; cap = nc;
                }
                memset(&items[n], 0, sizeof(CpTlItem));
                CpCopy(items[n].id, sizeof(items[n].id), CpTxt(st, 0));
                CpCopy(items[n].kind, sizeof(items[n].kind), "capture");
                CpClipUtf8(CpTxt(st, 1), items[n].title, sizeof(items[n].title));
                CpCopy(items[n].ref_id, sizeof(items[n].ref_id), CpTxt(st, 0));
                CpCopy(items[n].time, sizeof(items[n].time), CpTxt(st, 5));
                _snprintf(items[n].detail, sizeof(items[n].detail), "capture_type=%s kind=%s code=%s",
                          CpTxt(st, 2), CpTxt(st, 3), CpTxt(st, 4));
                items[n].detail[sizeof(items[n].detail) - 1] = 0;
                n++;
            }
            S.finalize(st);
        }
    }
    /* 2) session events */
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(session_id,''),COALESCE(kind,''),COALESCE(title,''),"
                "COALESCE(detail_json,'{}'),COALESCE(created_at,'') "
                "FROM capture_session_events WHERE case_id=? ORDER BY created_at DESC, rowid DESC LIMIT 500",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                if (n >= cap) {
                    int nc = cap ? cap * 2 : 64;
                    CpTlItem* ni = (CpTlItem*)realloc(items, (size_t)nc * sizeof(CpTlItem));
                    if (!ni) break;
                    items = ni; cap = nc;
                }
                memset(&items[n], 0, sizeof(CpTlItem));
                CpCopy(items[n].id, sizeof(items[n].id), CpTxt(st, 0));
                CpCopy(items[n].kind, sizeof(items[n].kind), "event");
                CpClipUtf8(CpTxt(st, 3), items[n].title, sizeof(items[n].title));
                if (!items[n].title[0]) CpCopy(items[n].title, sizeof(items[n].title), CpTxt(st, 2));
                CpCopy(items[n].ref_id, sizeof(items[n].ref_id), CpTxt(st, 1));
                CpCopy(items[n].time, sizeof(items[n].time), CpTxt(st, 5));
                _snprintf(items[n].detail, sizeof(items[n].detail), "%s %s", CpTxt(st, 2), CpTxt(st, 4));
                items[n].detail[sizeof(items[n].detail) - 1] = 0;
                n++;
            }
            S.finalize(st);
        }
    }
    /* 3) case_events（移动采集相关） */
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT seq,COALESCE(kind,''),COALESCE(detail,''),COALESCE(at,'') "
                "FROM case_events WHERE case_id=? AND (kind='移动采集' OR kind LIKE '%采集%' "
                "OR detail LIKE '%移动采集%' OR detail LIKE '%现场采集%') "
                "ORDER BY seq DESC LIMIT 500", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                if (n >= cap) {
                    int nc = cap ? cap * 2 : 64;
                    CpTlItem* ni = (CpTlItem*)realloc(items, (size_t)nc * sizeof(CpTlItem));
                    if (!ni) break;
                    items = ni; cap = nc;
                }
                memset(&items[n], 0, sizeof(CpTlItem));
                _snprintf(items[n].id, sizeof(items[n].id), "ce_%lld", (long long)S.column_int64(st, 0));
                CpCopy(items[n].kind, sizeof(items[n].kind), "case_event");
                CpClipUtf8(CpTxt(st, 1), items[n].title, sizeof(items[n].title));
                _snprintf(items[n].ref_id, sizeof(items[n].ref_id), "%lld", (long long)S.column_int64(st, 0));
                CpCopy(items[n].time, sizeof(items[n].time), CpTxt(st, 3));
                CpClipUtf8(CpTxt(st, 2), items[n].detail, sizeof(items[n].detail));
                n++;
            }
            S.finalize(st);
        }
    }
    DbUnlock();

    if (n > 1) qsort(items, (size_t)n, sizeof(CpTlItem), CpTlCmpDesc);

    resp = cJSON_CreateObject();
    arr = cJSON_CreateArray();
    if (!resp || !arr) {
        if (resp) cJSON_Delete(resp);
        if (arr) cJSON_Delete(arr);
        free(items); free(cid);
        return CpErr("E_INTERNAL", "内存不足");
    }
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "case_id", cid);
    {
        int shown = 0;
        for (int i = 0; i < n && shown < limit; i++) {
            cJSON* o = cJSON_CreateObject();
            if (!o) continue;
            cJSON_AddStringToObject(o, "id", items[i].id);
            cJSON_AddStringToObject(o, "kind", items[i].kind);
            cJSON_AddStringToObject(o, "title", items[i].title);
            cJSON_AddStringToObject(o, "ref_id", items[i].ref_id);
            cJSON_AddStringToObject(o, "time", items[i].time);
            cJSON_AddStringToObject(o, "detail", items[i].detail);
            cJSON_AddItemToArray(arr, o);
            shown++;
        }
        cJSON_AddNumberToObject(resp, "count", shown);
    }
    cJSON_AddItemToObject(resp, "timeline", arr);
    free(items);
    free(cid);
    out = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    if (http_status) *http_status = 200;
    return out ? out : CpErr("E_INTERNAL", "序列化失败");
}

/* ==================================================================== */
/* 检查表模板                                                           */
/* ==================================================================== */

static const char* CP_DEFAULT_ITEMS_JSON =
    "["
    "{\"key\":\"方位照\",\"name\":\"方位照\",\"target\":2,\"hint\":\"建议补充方位照，记录现场方位与周边环境（至少2张）\"},"
    "{\"key\":\"概貌照\",\"name\":\"概貌照\",\"target\":1,\"hint\":\"建议补充概貌照，反映现场整体布局与陈设\"},"
    "{\"key\":\"中心照\",\"name\":\"中心照\",\"target\":1,\"hint\":\"建议补充中心照，聚焦核心勘验对象\"},"
    "{\"key\":\"细目照\",\"name\":\"细目照\",\"target\":1,\"hint\":\"建议补充细目照，记录痕迹物证细部特征\"},"
    "{\"key\":\"编号照\",\"name\":\"物证编号照\",\"target\":1,\"hint\":\"建议拍摄物证编号照，清晰记录物证编号\"},"
    "{\"key\":\"比例尺照\",\"name\":\"物证比例尺照\",\"target\":1,\"hint\":\"建议拍摄物证比例尺照，放置比例尺并保持清晰\"},"
    "{\"key\":\"多角度\",\"name\":\"物证多角度照\",\"target\":2,\"hint\":\"建议补充物证多角度照片（至少2张）\"},"
    "{\"key\":\"页码完整\",\"name\":\"文档页码完整\",\"target\":1,\"hint\":\"建议补充文档页码完整照片\"},"
    "{\"key\":\"清晰无遮挡\",\"name\":\"文档清晰无遮挡\",\"target\":1,\"hint\":\"建议补充清晰无遮挡的文档照片\"}"
    "]";

static const char* CP_DEFAULT_NAME = "现场采集默认检查表";

static cJSON* CpDefaultTemplateJson(void) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddStringToObject(o, "id", "default");
    cJSON_AddStringToObject(o, "case_id", "");
    cJSON_AddStringToObject(o, "name", CP_DEFAULT_NAME);
    cJSON_AddNumberToObject(o, "version", 1);
    {
        cJSON* items = cJSON_Parse(CP_DEFAULT_ITEMS_JSON);
        cJSON_AddItemToObject(o, "items", items ? items : cJSON_CreateArray());
    }
    return o;
}

static cJSON* CpTemplateRowToJson(sqlite3_stmt* st) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddStringToObject(o, "id", CpTxt(st, 0));
    cJSON_AddStringToObject(o, "case_id", CpTxt(st, 1));
    cJSON_AddStringToObject(o, "name", CpTxt(st, 2));
    {
        const char* ij = CpTxt(st, 3);
        cJSON* items = (ij && ij[0]) ? cJSON_Parse(ij) : NULL;
        if (items && !cJSON_IsArray(items)) { cJSON_Delete(items); items = NULL; }
        cJSON_AddItemToObject(o, "items", items ? items : cJSON_CreateArray());
    }
    cJSON_AddNumberToObject(o, "version", (double)S.column_int(st, 4));
    cJSON_AddStringToObject(o, "created_by", CpTxt(st, 5));
    cJSON_AddStringToObject(o, "created_at", CpTxt(st, 6));
    cJSON_AddStringToObject(o, "updated_at", CpTxt(st, 7));
    return o;
}

#define CP_TPL_COLS "id,COALESCE(case_id,''),COALESCE(name,''),COALESCE(items_json,'[]')," \
    "COALESCE(version,1),COALESCE(created_by,''),COALESCE(created_at,''),COALESCE(updated_at,'')"

/* 读取案件生效模板（case 专属 > 全局 > 默认）。返回 items cJSON 数组（调用方 Delete）。 */
static cJSON* CpLoadEffectiveTemplateLocked(const char* cid, char* tid, int tidCap,
                                            char* tname, int tnameCap, int* tver, int* isDefault) {
    char* items_json = NULL;
    cJSON* items = NULL;
    if (tid && tidCap > 0) tid[0] = 0;
    if (tname && tnameCap > 0) tname[0] = 0;
    if (tver) *tver = 1;
    if (isDefault) *isDefault = 1;
    if (g_db) {
        sqlite3_stmt* st = NULL;
        if (cid && cid[0] &&
            S.prepare_v2(g_db, "SELECT id,COALESCE(name,''),COALESCE(items_json,'[]'),COALESCE(version,1) "
                               "FROM capture_checklists WHERE case_id=? ORDER BY updated_at DESC, rowid DESC LIMIT 1",
                         -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                items_json = _strdup(CpTxt(st, 2));
                if (tid) CpCopy(tid, tidCap, CpTxt(st, 0));
                if (tname) CpCopy(tname, tnameCap, CpTxt(st, 1));
                if (tver) *tver = S.column_int(st, 3);
                if (isDefault) *isDefault = 0;
            }
            S.finalize(st);
        }
        if (!items_json) {
            st = NULL;
            if (S.prepare_v2(g_db, "SELECT id,COALESCE(name,''),COALESCE(items_json,'[]'),COALESCE(version,1) "
                                   "FROM capture_checklists WHERE COALESCE(case_id,'')='' "
                                   "ORDER BY updated_at DESC, rowid DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                if (S.step(st) == SQLITE_ROW) {
                    items_json = _strdup(CpTxt(st, 2));
                    if (tid) CpCopy(tid, tidCap, CpTxt(st, 0));
                    if (tname) CpCopy(tname, tnameCap, CpTxt(st, 1));
                    if (tver) *tver = S.column_int(st, 3);
                    if (isDefault) *isDefault = 0;
                }
                S.finalize(st);
            }
        }
    }
    if (items_json) {
        items = cJSON_Parse(items_json);
        free(items_json);
        if (!items || !cJSON_IsArray(items)) {
            if (items) cJSON_Delete(items);
            items = NULL;
        }
    }
    if (!items) {
        items = cJSON_Parse(CP_DEFAULT_ITEMS_JSON);
        if (tid) CpCopy(tid, tidCap, "default");
        if (tname) CpCopy(tname, tnameCap, CP_DEFAULT_NAME);
        if (tver) *tver = 1;
        if (isDefault) *isDefault = 1;
    }
    return items ? items : cJSON_CreateArray();
}

static int CpCountCaptureType(const char* cid, const char* key) {
    char* s;
    int cnt = 0;
    if (!cid || !key || !key[0]) return 0;
    DbLock();
    if (g_db) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT COUNT(*) FROM mobile_captures WHERE case_id=? AND INSTR(COALESCE(capture_type,''), ?) > 0",
                         -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, key, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) cnt = S.column_int(st, 0);
            S.finalize(st);
        }
    }
    DbUnlock();
    (void)s;
    return cnt;
}

void CaptureTemplateChecklistBuild(const char* cid, cJSON* checklist, cJSON* suggestions,
                                   int* complete_out, char* tpl_id, int tpl_id_cap,
                                   char* tpl_name, int tpl_name_cap, int* tpl_ver) {
    char tid[80] = "default";
    char tname[200];
    int tver = 1, isDefault = 1;
    cJSON* items;
    int complete = 1;
    int legacyCounts[4] = {0, 0, 0, 0};
    static const char* legacyKeyword[4] = { "方位照", "概貌照", "中心照", "细目照" };

    CpCopy(tname, sizeof(tname), CP_DEFAULT_NAME);
    DbLock();
    if (g_db) CapturePlatformEnsureTables();
    items = CpLoadEffectiveTemplateLocked(cid, tid, sizeof(tid), tname, sizeof(tname), &tver, &isDefault);
    DbUnlock();

    if (checklist && cJSON_IsArray(items)) {
        int n = cJSON_GetArraySize(items);
        for (int i = 0; i < n; i++) {
            cJSON* it = cJSON_GetArrayItem(items, i);
            const char* key;
            const char* name;
            const char* hint;
            int target = 1, count = 0, done;
            char hintBuf[600];
            cJSON* o;
            if (!it || !cJSON_IsObject(it)) continue;
            key = CpJStr(it, "key");
            name = CpJStr(it, "name");
            hint = CpJStr(it, "hint");
            {
                double tv = 1;
                if (CpJNum(it, "target", &tv)) {
                    target = (int)tv;
                    if (target < 1) target = 1;
                    if (target > 99) target = 99;
                }
            }
            if (!name[0]) name = key;
            if (!key[0]) continue;
            count = CpCountCaptureType(cid, key);
            for (int j = 0; j < 4; j++) {
                if (strstr(key, legacyKeyword[j])) legacyCounts[j] = count;
            }
            done = (count >= target);
            if (!done) complete = 0;
            o = cJSON_CreateObject();
            if (!o) continue;
            cJSON_AddStringToObject(o, "key", key);
            cJSON_AddStringToObject(o, "name", name);
            cJSON_AddNumberToObject(o, "target", target);
            cJSON_AddNumberToObject(o, "count", count);
            cJSON_AddBoolToObject(o, "done", done ? 1 : 0);
            cJSON_AddStringToObject(o, "hint", hint);
            cJSON_AddItemToArray(checklist, o);
            if (!done && suggestions) {
                if (hint[0]) CpClipUtf8(hint, hintBuf, sizeof(hintBuf));
                else _snprintf(hintBuf, sizeof(hintBuf), "建议补充%s（目标 %d 张，当前 %d 张）", name, target, count);
                hintBuf[sizeof(hintBuf) - 1] = 0;
                cJSON_AddItemToArray(suggestions, cJSON_CreateString(hintBuf));
            }
        }
    }
    /* 旧四照兼容别名（仅默认模板时附加，不影响 complete 判定） */
    if (isDefault && checklist && cJSON_IsArray(checklist)) {
        static const char* lk[4] = { "position", "overview", "center", "detail" };
        static const char* ln[4] = { "方位照", "概貌照", "中心照", "细目照" };
        static const char* lh[4] = {
            "建议补充方位照，记录现场方位与周边环境",
            "建议补充概貌照，反映现场整体布局与陈设",
            "建议补充中心照，聚焦核心勘验对象",
            "建议补充细目照，记录痕迹物证细部特征"
        };
        for (int j = 0; j < 4; j++) {
            cJSON* o = cJSON_CreateObject();
            if (!o) continue;
            cJSON_AddStringToObject(o, "key", lk[j]);
            cJSON_AddStringToObject(o, "name", ln[j]);
            cJSON_AddNumberToObject(o, "target", 1);
            cJSON_AddNumberToObject(o, "count", legacyCounts[j]);
            cJSON_AddBoolToObject(o, "done", legacyCounts[j] > 0 ? 1 : 0);
            cJSON_AddStringToObject(o, "hint", lh[j]);
            cJSON_AddBoolToObject(o, "legacy_alias", 1);
            cJSON_AddStringToObject(o, "alias_of", legacyKeyword[j]);
            cJSON_AddItemToArray(checklist, o);
        }
    }
    if (items) cJSON_Delete(items);
    if (complete_out) *complete_out = complete;
    if (tpl_id && tpl_id_cap > 0) CpCopy(tpl_id, tpl_id_cap, tid);
    if (tpl_name && tpl_name_cap > 0) CpCopy(tpl_name, tpl_name_cap, tname);
    if (tpl_ver) *tpl_ver = tver;
}

char* CaptureTemplatesJson(const char* case_id, int* http_status) {
    char* cid = NULL;
    cJSON* resp = NULL;
    cJSON* combined = NULL;
    cJSON* effective = NULL;
    cJSON* def = NULL;
    char* out = NULL;
    int count = 0;

    if (http_status) *http_status = 500;
    DbLock();
    if (!g_db) { DbUnlock(); return CpErr("E_ERROR", "数据库未就绪"); }
    CapturePlatformEnsureTables();
    if (case_id && case_id[0]) {
        cid = CpResolveCaseLocked(case_id);
        if (!cid || !cid[0]) {
            DbUnlock();
            free(cid);
            if (http_status) *http_status = 404;
            return CpErr("E_CASE_NOT_FOUND", "案件不存在");
        }
    }
    combined = cJSON_CreateArray();
    def = CpDefaultTemplateJson();
    if (!combined || !def) {
        if (combined) cJSON_Delete(combined);
        if (def) cJSON_Delete(def);
        DbUnlock();
        free(cid);
        return CpErr("E_INTERNAL", "内存不足");
    }
    if (cid && cid[0]) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT " CP_TPL_COLS " FROM capture_checklists WHERE case_id=? "
                               "ORDER BY updated_at DESC, rowid DESC LIMIT 200", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = CpTemplateRowToJson(st);
                if (!o) continue;
                cJSON_AddBoolToObject(o, "case_specific", 1);
                if (!effective) effective = cJSON_Duplicate(o, 1);
                cJSON_AddItemToArray(combined, o);
                count++;
            }
            S.finalize(st);
        }
    }
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT " CP_TPL_COLS " FROM capture_checklists WHERE COALESCE(case_id,'')='' "
                               "ORDER BY updated_at DESC, rowid DESC LIMIT 200", -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = CpTemplateRowToJson(st);
                if (!o) continue;
                cJSON_AddBoolToObject(o, "case_specific", 0);
                if (!effective) effective = cJSON_Duplicate(o, 1);
                cJSON_AddItemToArray(combined, o);
                count++;
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    if (!effective) effective = cJSON_Duplicate(def, 1);

    resp = cJSON_CreateObject();
    if (!resp) {
        cJSON_Delete(combined); cJSON_Delete(def); if (effective) cJSON_Delete(effective);
        free(cid);
        return CpErr("E_INTERNAL", "内存不足");
    }
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "case_id", cid ? cid : "");
    cJSON_AddNumberToObject(resp, "count", count);
    cJSON_AddItemToObject(resp, "templates", combined);
    cJSON_AddItemToObject(resp, "default", def);
    cJSON_AddItemToObject(resp, "template", effective);
    free(cid);
    out = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    if (http_status) *http_status = 200;
    return out ? out : CpErr("E_INTERNAL", "序列化失败");
}

char* CaptureTemplateSaveJson(cJSON* args, int* http_status) {
    const char* id_in;
    const char* case_in;
    const char* name_in;
    cJSON* items_in;
    cJSON* outItems = NULL;
    char id[128] = {0};
    char name[300] = {0};
    char newName[300] = {0};
    char cidbuf[256] = {0};
    char existingCase[256] = {0};
    char existingName[300] = {0};
    char existingCreatedBy[128] = {0};
    char existingCreatedAt[32] = {0};
    int existingVer = 0;
    int found = 0;
    int caseKeyPresent = 0;
    char* resolved = NULL;
    char* itemsJson = NULL;
    char now[32];
    char actor[] = "桌面";
    char* out = NULL;
    cJSON* resp = NULL;

    if (http_status) *http_status = 500;
    if (!args || !cJSON_IsObject(args)) {
        if (http_status) *http_status = 400;
        return CpErr("E_INVALID_JSON", "请求体不是有效 JSON 对象");
    }
    id_in = CpJStr(args, "id");
    case_in = CpJStr(args, "case_id");
    name_in = CpJStr(args, "name");
    items_in = cJSON_GetObjectItemCaseSensitive(args, "items");
    caseKeyPresent = (cJSON_GetObjectItemCaseSensitive(args, "case_id") != NULL);

    if (strlen(id_in) > 120) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "id 过长");
    }
    if (strlen(name_in) > 200) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "name 过长");
    }
    CpCopy(id, sizeof(id), id_in);
    CpClipUtf8(name_in, name, sizeof(name));
    CpCleanText(name, name, sizeof(name));

    if (!items_in || !cJSON_IsArray(items_in)) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_ITEMS", "items 必须为非空数组");
    }
    {
        int n = cJSON_GetArraySize(items_in);
        if (n <= 0 || n > 100) {
            if (http_status) *http_status = 400;
            return CpErr("E_BAD_ITEMS", "items 数量必须为 1-100");
        }
        outItems = cJSON_CreateArray();
        if (!outItems) { if (http_status) *http_status = 500; return CpErr("E_INTERNAL", "内存不足"); }
        for (int i = 0; i < n; i++) {
            cJSON* it = cJSON_GetArrayItem(items_in, i);
            const char* key;
            const char* iname;
            const char* hint;
            double tgt = 0;
            int target;
            char kbuf[80], nbuf[160], hbuf[520];
            cJSON* o;
            if (!it || !cJSON_IsObject(it)) {
                cJSON_Delete(outItems);
                if (http_status) *http_status = 400;
                return CpErr("E_BAD_ITEMS", "items 元素必须为对象");
            }
            key = CpJStr(it, "key");
            iname = CpJStr(it, "name");
            hint = CpJStr(it, "hint");
            if (!key[0] || strlen(key) > 64) {
                cJSON_Delete(outItems);
                if (http_status) *http_status = 400;
                return CpErr("E_BAD_ITEMS", "模板项 key 不能为空且不超过64字节");
            }
            CpClipUtf8(key, kbuf, sizeof(kbuf));
            CpCleanText(kbuf, kbuf, sizeof(kbuf));
            if (!kbuf[0]) {
                cJSON_Delete(outItems);
                if (http_status) *http_status = 400;
                return CpErr("E_BAD_ITEMS", "模板项 key 无效");
            }
            if (!iname[0] || strlen(iname) > 120) {
                cJSON_Delete(outItems);
                if (http_status) *http_status = 400;
                return CpErr("E_BAD_ITEMS", "模板项 name 不能为空且不超过120字节");
            }
            CpClipUtf8(iname, nbuf, sizeof(nbuf));
            CpCleanText(nbuf, nbuf, sizeof(nbuf));
            if (!CpJNum(it, "target", &tgt)) {
                cJSON_Delete(outItems);
                if (http_status) *http_status = 400;
                return CpErr("E_BAD_ITEMS", "模板项 target 必须为数字");
            }
            if (tgt != (double)(int)tgt) {
                cJSON_Delete(outItems);
                if (http_status) *http_status = 400;
                return CpErr("E_BAD_ITEMS", "模板项 target 必须为整数");
            }
            target = (int)tgt;
            if (target < 1 || target > 99) {
                cJSON_Delete(outItems);
                if (http_status) *http_status = 400;
                return CpErr("E_BAD_ITEMS", "模板项 target 必须为 1-99");
            }
            CpClipUtf8(hint, hbuf, sizeof(hbuf));
            CpCleanText(hbuf, hbuf, sizeof(hbuf));
            /* 重复 key 检查 */
            for (int j = 0; j < cJSON_GetArraySize(outItems); j++) {
                cJSON* pj = cJSON_GetArrayItem(outItems, j);
                if (pj && strcmp(CpJStr(pj, "key"), kbuf) == 0) {
                    cJSON_Delete(outItems);
                    if (http_status) *http_status = 400;
                    return CpErr("E_BAD_ITEMS", "模板项 key 重复");
                }
            }
            o = cJSON_CreateObject();
            if (!o) continue;
            cJSON_AddStringToObject(o, "key", kbuf);
            cJSON_AddStringToObject(o, "name", nbuf);
            cJSON_AddNumberToObject(o, "target", target);
            cJSON_AddStringToObject(o, "hint", hbuf);
            cJSON_AddItemToArray(outItems, o);
        }
    }
    itemsJson = cJSON_PrintUnformatted(outItems);
    if (!itemsJson) {
        cJSON_Delete(outItems);
        if (http_status) *http_status = 500;
        return CpErr("E_INTERNAL", "序列化失败");
    }

    DbLock();
    if (!g_db) {
        DbUnlock();
        cJSON_Delete(outItems);
        free(itemsJson);
        return CpErr("E_ERROR", "数据库未就绪");
    }
    CapturePlatformEnsureTables();
    if (case_in[0]) {
        resolved = CpResolveCaseLocked(case_in);
        if (!resolved || !resolved[0]) {
            DbUnlock();
            free(resolved);
            cJSON_Delete(outItems);
            free(itemsJson);
            if (http_status) *http_status = 404;
            return CpErr("E_CASE_NOT_FOUND", "案件不存在");
        }
        CpCopy(cidbuf, sizeof(cidbuf), resolved);
        free(resolved);
        resolved = NULL;
    }
    if (id[0]) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(case_id,''),COALESCE(name,''),COALESCE(version,1),"
                               "COALESCE(created_by,''),COALESCE(created_at,'') "
                               "FROM capture_checklists WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                found = 1;
                CpCopy(existingCase, sizeof(existingCase), CpTxt(st, 0));
                CpCopy(existingName, sizeof(existingName), CpTxt(st, 1));
                existingVer = S.column_int(st, 2);
                CpCopy(existingCreatedBy, sizeof(existingCreatedBy), CpTxt(st, 3));
                CpCopy(existingCreatedAt, sizeof(existingCreatedAt), CpTxt(st, 4));
            }
            S.finalize(st);
        }
        if (!found) {
            DbUnlock();
            cJSON_Delete(outItems);
            free(itemsJson);
            if (http_status) *http_status = 404;
            return CpErr("E_TEMPLATE_NOT_FOUND", "模板不存在");
        }
        if (!caseKeyPresent) CpCopy(cidbuf, sizeof(cidbuf), existingCase);
        CpCopy(newName, sizeof(newName), name[0] ? name : existingName);
        existingVer = existingVer + 1;
        NowStr(now, sizeof(now));
        {
            char vbuf[16];
            _snprintf(vbuf, sizeof(vbuf), "%d", existingVer);
            vbuf[sizeof(vbuf) - 1] = 0;
            if (!DbRun("UPDATE capture_checklists SET case_id=?, name=?, items_json=?, version=?, updated_at=? WHERE id=?",
                  (const char*[]){ cidbuf, newName, itemsJson, vbuf, now, id }, 6)) {
                DbUnlock();
                cJSON_Delete(outItems);
                free(itemsJson);
                if (http_status) *http_status = 500;
                return CpErr("E_ERROR", "保存模板失败");
            }
        }
    } else {
        if (!name[0]) {
            DbUnlock();
            cJSON_Delete(outItems);
            free(itemsJson);
            if (http_status) *http_status = 400;
            return CpErr("E_BAD_REQUEST", "缺少 name");
        }
        NewId("chk", id, sizeof(id));
        NowStr(now, sizeof(now));
        CpCopy(newName, sizeof(newName), name);
        existingVer = 1;
        CpCopy(existingCreatedBy, sizeof(existingCreatedBy), actor);
        CpCopy(existingCreatedAt, sizeof(existingCreatedAt), now);
        if (!DbRun("INSERT INTO capture_checklists(id,case_id,name,items_json,version,created_by,created_at,updated_at) "
                   "VALUES(?,?,?,?,?,?,?,?)",
                   (const char*[]){ id, cidbuf, newName, itemsJson, "1", actor, now, now }, 8)) {
            DbUnlock();
            cJSON_Delete(outItems);
            free(itemsJson);
            if (http_status) *http_status = 500;
            return CpErr("E_ERROR", "保存模板失败");
        }
    }
    DbUnlock();
    free(itemsJson);

    Audit(actor, "CAPTURE_TEMPLATE_SAVED", "capture_template", id, newName);

    resp = cJSON_CreateObject();
    if (!resp) { cJSON_Delete(outItems); if (http_status) *http_status = 500; return CpErr("E_INTERNAL", "内存不足"); }
    cJSON_AddBoolToObject(resp, "ok", 1);
    {
        cJSON* tpl = cJSON_CreateObject();
        cJSON_AddStringToObject(tpl, "id", id);
        cJSON_AddStringToObject(tpl, "case_id", cidbuf);
        cJSON_AddStringToObject(tpl, "name", newName);
        cJSON_AddItemToObject(tpl, "items", outItems);
        outItems = NULL;
        cJSON_AddNumberToObject(tpl, "version", existingVer);
        cJSON_AddStringToObject(tpl, "created_by", existingCreatedBy);
        cJSON_AddStringToObject(tpl, "created_at", existingCreatedAt);
        cJSON_AddStringToObject(tpl, "updated_at", now);
        cJSON_AddItemToObject(resp, "template", tpl);
        cJSON_AddStringToObject(resp, "id", id);
        cJSON_AddNumberToObject(resp, "version", existingVer);
    }
    if (outItems) cJSON_Delete(outItems);
    out = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    if (http_status) *http_status = 200;
    return out ? out : CpErr("E_INTERNAL", "序列化失败");
}

/* ==================================================================== */
/* 现场任务卡 capture_tasks（与鸿蒙 TaskCardStore GET /capture/tasks 对齐） */
/* ==================================================================== */

#define CP_TASK_COLS "COALESCE(id,''),COALESCE(task_id,''),COALESCE(case_id,''),COALESCE(title,'')," \
                     "COALESCE(description,''),COALESCE(priority,'medium'),COALESCE(status,'pending')," \
                     "COALESCE(capture_type,''),COALESCE(due_at,0),COALESCE(source,'desktop')," \
                     "COALESCE(created_by,''),COALESCE(created_at,0),COALESCE(updated_at,0)"

static long long CpNowMs(void) {
    FILETIME ft;
    ULARGE_INTEGER ui;
    GetSystemTimeAsFileTime(&ft);
    ui.LowPart = ft.dwLowDateTime;
    ui.HighPart = ft.dwHighDateTime;
    return (long long)((ui.QuadPart - 116444736000000000ULL) / 10000ULL);
}

static int CpU8CharCount(const char* s) {
    int n = 0;
    if (!s) return 0;
    for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
        if ((*p & 0xC0) != 0x80) n++;
    }
    return n;
}

static int CpTaskPriorityOk(const char* p) {
    return p && (_stricmp(p, "high") == 0 || _stricmp(p, "medium") == 0 || _stricmp(p, "low") == 0);
}

static int CpTaskStatusOk(const char* s) {
    return s && (_stricmp(s, "pending") == 0 || _stricmp(s, "doing") == 0 || _stricmp(s, "done") == 0);
}

static int CpTaskCaptureTypeOk(const char* t) {
    if (!t || !t[0]) return 1;
    return _stricmp(t, "photo") == 0 || _stricmp(t, "portrait") == 0 ||
           _stricmp(t, "evidence") == 0 || _stricmp(t, "document") == 0 ||
           _stricmp(t, "other") == 0;
}

static int CpTaskTransitionOk(const char* from, const char* to) {
    if (!CpTaskStatusOk(from) || !CpTaskStatusOk(to)) return 0;
    if (_stricmp(from, to) == 0) return 0;
    if (_stricmp(from, "pending") == 0)
        return _stricmp(to, "doing") == 0 || _stricmp(to, "done") == 0;
    if (_stricmp(from, "doing") == 0)
        return _stricmp(to, "done") == 0 || _stricmp(to, "pending") == 0;
    if (_stricmp(from, "done") == 0)
        return _stricmp(to, "pending") == 0;
    return 0;
}

static int CpTaskIdSafe(const char* id) {
    size_t n;
    if (!id || !id[0]) return 0;
    n = strlen(id);
    if (n > 120) return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)id[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')) return 0;
    }
    return 1;
}

/* 截止时间：接受毫秒数字、YYYY-MM-DD、YYYY-MM-DD HH:MM[:SS]、ISO8601（无时区按北京时间） */
static long long CpTaskParseDue(cJSON* v, int* bad) {
    *bad = 0;
    if (!v || cJSON_IsNull(v)) return 0;
    if (cJSON_IsNumber(v)) {
        double d = cJSON_GetNumberValue(v);
        if (!(d >= 0) || d > 4102444800000.0) { *bad = 1; return 0; }
        return (long long)d;
    }
    if (cJSON_IsString(v) && v->valuestring) {
        const char* s = v->valuestring;
        int y = 0, mo = 0, d = 0, H = 0, Mi = 0, Sec = 0;
        int n;
        while (*s == ' ' || *s == '\t') s++;
        if (!*s) return 0;
        n = sscanf(s, "%d-%d-%d%*1c%d:%d:%d", &y, &mo, &d, &H, &Mi, &Sec);
        if (n < 3 || y < 1970 || y > 2100 || mo < 1 || mo > 12 || d < 1 || d > 31 ||
            H < 0 || H > 23 || Mi < 0 || Mi > 59 || Sec < 0 || Sec > 59) {
            *bad = 1;
            return 0;
        }
        {
            struct tm tmv;
            time_t t;
            size_t len = strlen(s);
            int isUtc;
            memset(&tmv, 0, sizeof(tmv));
            tmv.tm_year = y - 1900;
            tmv.tm_mon = mo - 1;
            tmv.tm_mday = d;
            tmv.tm_hour = H;
            tmv.tm_min = Mi;
            tmv.tm_sec = Sec;
            t = _mkgmtime(&tmv);
            if (t == (time_t)-1) { *bad = 1; return 0; }
            isUtc = (len > 0 && (s[len - 1] == 'Z' || s[len - 1] == 'z'));
            if (!isUtc) t -= 8 * 3600;
            if (t < 0) return 0;
            return (long long)t * 1000LL;
        }
    }
    *bad = 1;
    return 0;
}

static cJSON* CpTaskRowBase(sqlite3_stmt* st) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddStringToObject(o, "id", CpTxt(st, 0));
    cJSON_AddStringToObject(o, "task_id", CpTxt(st, 1));
    cJSON_AddStringToObject(o, "case_id", CpTxt(st, 2));
    cJSON_AddStringToObject(o, "title", CpTxt(st, 3));
    cJSON_AddStringToObject(o, "description", CpTxt(st, 4));
    cJSON_AddStringToObject(o, "priority", CpTxt(st, 5));
    cJSON_AddStringToObject(o, "status", CpTxt(st, 6));
    cJSON_AddStringToObject(o, "capture_type", CpTxt(st, 7));
    cJSON_AddNumberToObject(o, "due_at", (double)S.column_int64(st, 8));
    cJSON_AddStringToObject(o, "source", CpTxt(st, 9));
    cJSON_AddStringToObject(o, "created_by", CpTxt(st, 10));
    cJSON_AddNumberToObject(o, "created_at", (double)S.column_int64(st, 11));
    cJSON_AddNumberToObject(o, "updated_at", (double)S.column_int64(st, 12));
    cJSON_AddItemToObject(o, "linked_capture_ids", cJSON_CreateArray());
    return o;
}

typedef struct { char id[160]; char task_id[160]; } CpCapLink;

/* 推导 linked_capture_ids：mobile_captures.meta_json.task_id 命中任务 id 或 task_id
 * （调用方持有 DbLock；captures 为可选预加载数组避免重复查询） */
static void CpTaskFillLinked(cJSON* task, const char* case_id, CpCapLink* caps, int ncap) {
    cJSON* arr;
    const char* tid1 = CpJStr(task, "id");
    const char* tid2 = CpJStr(task, "task_id");
    if (!task || !case_id || !case_id[0]) return;
    arr = cJSON_GetObjectItemCaseSensitive(task, "linked_capture_ids");
    if (!arr || !cJSON_IsArray(arr)) return;
    if (!caps) return;
    for (int i = 0; i < ncap; i++) {
        if (!caps[i].task_id[0]) continue;
        if ((tid1[0] && strcmp(caps[i].task_id, tid1) == 0) ||
            (tid2[0] && strcmp(caps[i].task_id, tid2) == 0)) {
            int dup = 0;
            cJSON* it;
            cJSON_ArrayForEach(it, arr) {
                if (cJSON_IsString(it) && it->valuestring && strcmp(it->valuestring, caps[i].id) == 0) {
                    dup = 1;
                    break;
                }
            }
            if (!dup)
                cJSON_AddItemToArray(arr, cJSON_CreateString(caps[i].id));
        }
    }
}

static CpCapLink* CpTaskLoadCaseCapsLocked(const char* cid, int* out_n) {
    CpCapLink* links = NULL;
    int n = 0, cap = 0;
    sqlite3_stmt* st = NULL;
    *out_n = 0;
    if (!g_db || !cid || !cid[0]) return NULL;
    if (S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(meta_json,'{}') FROM mobile_captures "
                           "WHERE case_id=? ORDER BY created_at DESC, rowid DESC LIMIT 1000",
                     -1, &st, NULL) != SQLITE_OK) return NULL;
    S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
    while (S.step(st) == SQLITE_ROW) {
        const char* id = CpTxt(st, 0);
        const char* mj = CpTxt(st, 1);
        cJSON* mo = (mj && mj[0]) ? cJSON_Parse(mj) : NULL;
        const char* mtid = (mo && cJSON_IsObject(mo)) ? CpJStr(mo, "task_id") : "";
        if (id && id[0] && mtid && mtid[0]) {
            if (n >= cap) {
                int nc = cap ? cap * 2 : 64;
                CpCapLink* nl = (CpCapLink*)realloc(links, (size_t)nc * sizeof(CpCapLink));
                if (!nl) { if (mo) cJSON_Delete(mo); break; }
                links = nl;
                cap = nc;
            }
            CpCopy(links[n].id, (int)sizeof(links[n].id), id);
            CpCopy(links[n].task_id, (int)sizeof(links[n].task_id), mtid);
            n++;
        }
        if (mo) cJSON_Delete(mo);
    }
    S.finalize(st);
    *out_n = n;
    return links;
}

char* CaptureTasksListJson(const char* case_id, const char* status, int limit, int* http_status) {
    char* cid = NULL;
    cJSON* resp = NULL;
    cJSON* arr = NULL;
    char* out = NULL;
    int count = 0;
    CpCapLink* links = NULL;
    int nlinks = 0;
    char stnorm[16] = {0};

    if (http_status) *http_status = 500;
    if (!case_id || !case_id[0]) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "缺少 case_id");
    }
    if (strlen(case_id) > 200) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "case_id 过长");
    }
    if (status && status[0] && _stricmp(status, "all") != 0 && !CpTaskStatusOk(status)) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_STATUS", "status 必须为 pending/doing/done");
    }
    if (status && status[0] && _stricmp(status, "all") != 0) {
        CpCopy(stnorm, (int)sizeof(stnorm), status);
        for (char* p = stnorm; *p; p++) if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
    }
    if (limit <= 0) limit = 200;
    if (limit > 500) limit = 500;

    DbLock();
    if (!g_db) { DbUnlock(); return CpErr("E_ERROR", "数据库未就绪"); }
    CapturePlatformEnsureTables();
    cid = CpResolveCaseLocked(case_id);
    if (!cid || !cid[0]) {
        DbUnlock();
        free(cid);
        if (http_status) *http_status = 404;
        return CpErr("E_CASE_NOT_FOUND", "案件不存在");
    }
    links = CpTaskLoadCaseCapsLocked(cid, &nlinks);
    arr = cJSON_CreateArray();
    if (!arr) {
        DbUnlock();
        free(links);
        free(cid);
        return CpErr("E_INTERNAL", "内存不足");
    }
    {
        sqlite3_stmt* st = NULL;
        char sql[512];
        int useStatus = (stnorm[0] != 0);
        _snprintf(sql, sizeof(sql),
                  "SELECT " CP_TASK_COLS " FROM capture_tasks WHERE case_id=?%s "
                  "ORDER BY CASE status WHEN 'doing' THEN 0 WHEN 'pending' THEN 1 ELSE 2 END, "
                  "updated_at DESC, rowid DESC LIMIT %d",
                  useStatus ? " AND status=?" : "", limit);
        sql[sizeof(sql) - 1] = 0;
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            if (useStatus) S.bind_text(st, 2, stnorm, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = CpTaskRowBase(st);
                if (!o) continue;
                CpTaskFillLinked(o, cid, links, nlinks);
                cJSON_AddItemToArray(arr, o);
                count++;
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    free(links);

    resp = cJSON_CreateObject();
    if (!resp) {
        cJSON_Delete(arr);
        free(cid);
        return CpErr("E_INTERNAL", "内存不足");
    }
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "case_id", cid);
    cJSON_AddNumberToObject(resp, "count", count);
    cJSON_AddItemToObject(resp, "tasks", arr);
    free(cid);
    out = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    if (http_status) *http_status = 200;
    return out ? out : CpErr("E_INTERNAL", "序列化失败");
}

char* CaptureTaskSaveJson(cJSON* args, int* http_status) {
    const char* id_in;
    const char* tid_in;
    const char* case_in;
    cJSON* jtitle;
    cJSON* jdesc;
    cJSON* jprio;
    cJSON* jstat;
    cJSON* jctype;
    cJSON* jdue;
    char id[128] = {0};
    char task_id[160] = {0};
    char cidbuf[256] = {0};
    char title[640] = {0};
    char desc[4096] = {0};
    char prio[16] = "medium";
    char stat[16] = "pending";
    char ctype[80] = {0};
    long long due = 0;
    long long created_at = 0;
    long long now_ms;
    char source[32] = "desktop";
    char created_by[128] = {0};
    int found = 0;
    char actor[] = "桌面";
    char now_s[32];
    char duebuf[32], crbuf[32], upbuf[32];
    char* out = NULL;
    cJSON* resp = NULL;
    cJSON* taskObj = NULL;

    if (http_status) *http_status = 500;
    if (!args || !cJSON_IsObject(args)) {
        if (http_status) *http_status = 400;
        return CpErr("E_INVALID_JSON", "请求体不是有效 JSON 对象");
    }
    id_in = CpJStr(args, "id");
    tid_in = CpJStr(args, "task_id");
    case_in = CpJStr(args, "case_id");
    jtitle = cJSON_GetObjectItemCaseSensitive(args, "title");
    jdesc = cJSON_GetObjectItemCaseSensitive(args, "description");
    jprio = cJSON_GetObjectItemCaseSensitive(args, "priority");
    jstat = cJSON_GetObjectItemCaseSensitive(args, "status");
    jctype = cJSON_GetObjectItemCaseSensitive(args, "capture_type");
    jdue = cJSON_GetObjectItemCaseSensitive(args, "due_at");
    if (!jdue) jdue = cJSON_GetObjectItemCaseSensitive(args, "dueAt");

    if (id_in[0] && !CpTaskIdSafe(id_in)) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_ID", "id 仅允许字母/数字/_- 且不超过120字节");
    }
    if (tid_in[0] && strlen(tid_in) > 128) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_TASK_ID", "task_id 过长（最多128字节）");
    }
    if (strlen(case_in) > 200) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "case_id 过长");
    }
    CpCopy(id, sizeof(id), id_in);

    DbLock();
    if (!g_db) { DbUnlock(); return CpErr("E_ERROR", "数据库未就绪"); }
    CapturePlatformEnsureTables();

    /* 查找已有任务（id 优先，其次 task_id） */
    {
        sqlite3_stmt* st = NULL;
        if (id[0] &&
            S.prepare_v2(g_db, "SELECT " CP_TASK_COLS " FROM capture_tasks WHERE id=? LIMIT 1",
                         -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                found = 1;
                CpCopy(task_id, sizeof(task_id), CpTxt(st, 1));
                CpCopy(cidbuf, sizeof(cidbuf), CpTxt(st, 2));
                CpClipUtf8(CpTxt(st, 3), title, sizeof(title));
                CpClipUtf8(CpTxt(st, 4), desc, sizeof(desc));
                CpCopy(prio, sizeof(prio), CpTxt(st, 5));
                CpCopy(stat, sizeof(stat), CpTxt(st, 6));
                CpCopy(ctype, sizeof(ctype), CpTxt(st, 7));
                due = S.column_int64(st, 8);
                CpCopy(source, sizeof(source), CpTxt(st, 9));
                CpCopy(created_by, sizeof(created_by), CpTxt(st, 10));
                created_at = S.column_int64(st, 11);
            }
            S.finalize(st);
        }
        if (!found && tid_in[0]) {
            st = NULL;
            if (S.prepare_v2(g_db, "SELECT " CP_TASK_COLS " FROM capture_tasks WHERE task_id=? LIMIT 1",
                             -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, tid_in, -1, SQLITE_TRANSIENT);
                if (S.step(st) == SQLITE_ROW) {
                    found = 1;
                    CpCopy(id, sizeof(id), CpTxt(st, 0));
                    CpCopy(task_id, sizeof(task_id), CpTxt(st, 1));
                    CpCopy(cidbuf, sizeof(cidbuf), CpTxt(st, 2));
                    CpClipUtf8(CpTxt(st, 3), title, sizeof(title));
                    CpClipUtf8(CpTxt(st, 4), desc, sizeof(desc));
                    CpCopy(prio, sizeof(prio), CpTxt(st, 5));
                    CpCopy(stat, sizeof(stat), CpTxt(st, 6));
                    CpCopy(ctype, sizeof(ctype), CpTxt(st, 7));
                    due = S.column_int64(st, 8);
                    CpCopy(source, sizeof(source), CpTxt(st, 9));
                    CpCopy(created_by, sizeof(created_by), CpTxt(st, 10));
                    created_at = S.column_int64(st, 11);
                }
                S.finalize(st);
            }
        }
    }
    if (!id[0]) NewId("tk", id, (int)sizeof(id));
    if (tid_in[0]) {
        CpClipUtf8(tid_in, task_id, sizeof(task_id));
        CpCleanText(task_id, task_id, sizeof(task_id));
    }
    if (!task_id[0]) CpCopy(task_id, sizeof(task_id), id);

    /* case_id：显式传入则解析；未传时沿用已有 */
    if (case_in[0]) {
        char* rc = CpResolveCaseLocked(case_in);
        if (!rc || !rc[0]) {
            DbUnlock();
            free(rc);
            if (http_status) *http_status = 404;
            return CpErr("E_CASE_NOT_FOUND", "案件不存在");
        }
        CpCopy(cidbuf, sizeof(cidbuf), rc);
        free(rc);
    } else if (!found || !cidbuf[0]) {
        DbUnlock();
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "缺少 case_id");
    }

    /* title：新建必填；更新未传则保留 */
    if (jtitle) {
        const char* ts = cJSON_IsString(jtitle) ? jtitle->valuestring : "";
        char tmp[640];
        CpClipUtf8(ts ? ts : "", tmp, sizeof(tmp));
        CpCleanText(tmp, title, sizeof(title));
        if (!title[0] || CpU8CharCount(title) > 200 || strlen(title) > 600) {
            DbUnlock();
            if (http_status) *http_status = 400;
            return CpErr("E_BAD_TITLE", "标题不能为空且不超过200字");
        }
    } else if (!found || !title[0]) {
        DbUnlock();
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_TITLE", "缺少标题");
    }

    if (jdesc) {
        const char* ds = cJSON_IsString(jdesc) ? jdesc->valuestring : "";
        char tmp[4096];
        if (strlen(ds ? ds : "") > 4000) {
            DbUnlock();
            if (http_status) *http_status = 400;
            return CpErr("E_BAD_DESCRIPTION", "description 过长（最多4000字节）");
        }
        CpClipUtf8(ds ? ds : "", tmp, sizeof(tmp));
        CpCleanText(tmp, desc, sizeof(desc));
    }
    if (jprio) {
        const char* ps = cJSON_IsString(jprio) ? jprio->valuestring : "";
        if (!CpTaskPriorityOk(ps)) {
            DbUnlock();
            if (http_status) *http_status = 400;
            return CpErr("E_BAD_PRIORITY", "priority 必须为 high/medium/low");
        }
        CpCopy(prio, sizeof(prio), ps);
        for (char* p = prio; *p; p++) if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
    }
    if (jstat) {
        const char* ss = cJSON_IsString(jstat) ? jstat->valuestring : "";
        if (!CpTaskStatusOk(ss)) {
            DbUnlock();
            if (http_status) *http_status = 400;
            return CpErr("E_BAD_STATUS", "status 必须为 pending/doing/done");
        }
        CpCopy(stat, sizeof(stat), ss);
        for (char* p = stat; *p; p++) if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
    }
    if (jctype) {
        const char* cs = cJSON_IsString(jctype) ? jctype->valuestring : "";
        if (!CpTaskCaptureTypeOk(cs)) {
            DbUnlock();
            if (http_status) *http_status = 400;
            return CpErr("E_BAD_CAPTURE_TYPE", "capture_type 必须为 photo/portrait/evidence/document/other");
        }
        CpCopy(ctype, sizeof(ctype), cs);
    }
    if (jdue) {
        int bad = 0;
        long long d = CpTaskParseDue(jdue, &bad);
        if (bad) {
            DbUnlock();
            if (http_status) *http_status = 400;
            return CpErr("E_BAD_DUE_AT", "due_at 必须为毫秒时间戳或 YYYY-MM-DD 日期");
        }
        due = d;
    }

    now_ms = CpNowMs();
    if (!found) {
        created_at = now_ms;
        CpCopy(source, sizeof(source), "desktop");
        if (!created_by[0]) CpCopy(created_by, sizeof(created_by), actor);
    }
    _snprintf(duebuf, sizeof(duebuf), "%lld", due);
    _snprintf(crbuf, sizeof(crbuf), "%lld", created_at);
    _snprintf(upbuf, sizeof(upbuf), "%lld", now_ms);
    NowStr(now_s, (int)sizeof(now_s));

    if (found) {
        if (!DbRun("UPDATE capture_tasks SET task_id=?,case_id=?,title=?,description=?,priority=?,"
                   "status=?,capture_type=?,due_at=?,source=?,created_by=?,updated_at=? WHERE id=?",
                   (const char*[]){ task_id, cidbuf, title, desc, prio, stat, ctype, duebuf,
                                    source, created_by, upbuf, id }, 12)) {
            DbUnlock();
            if (http_status) *http_status = 500;
            return CpErr("E_ERROR", "保存任务卡失败");
        }
    } else {
        if (!DbRun("INSERT INTO capture_tasks(id,task_id,case_id,title,description,priority,status,"
                   "capture_type,due_at,source,created_by,created_at,updated_at) "
                   "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)",
                   (const char*[]){ id, task_id, cidbuf, title, desc, prio, stat, ctype, duebuf,
                                    source, created_by, crbuf, upbuf }, 13)) {
            DbUnlock();
            if (http_status) *http_status = 500;
            return CpErr("E_ERROR", "保存任务卡失败");
        }
    }
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT " CP_TASK_COLS " FROM capture_tasks WHERE id=? LIMIT 1",
                         -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) taskObj = CpTaskRowBase(st);
            S.finalize(st);
        }
        if (taskObj) {
            CpCapLink* links = NULL;
            int nlinks = 0;
            links = CpTaskLoadCaseCapsLocked(cidbuf, &nlinks);
            CpTaskFillLinked(taskObj, cidbuf, links, nlinks);
            free(links);
        }
    }
    DbUnlock();

    Audit(actor, found ? "CAPTURE_TASK_UPDATED" : "CAPTURE_TASK_CREATED",
          "capture_task", id, title);

    resp = cJSON_CreateObject();
    if (!resp) { if (taskObj) cJSON_Delete(taskObj); if (http_status) *http_status = 500; return CpErr("E_INTERNAL", "内存不足"); }
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddBoolToObject(resp, "created", found ? 0 : 1);
    cJSON_AddStringToObject(resp, "id", id);
    cJSON_AddStringToObject(resp, "task_id", task_id);
    cJSON_AddStringToObject(resp, "case_id", cidbuf);
    if (taskObj) cJSON_AddItemToObject(resp, "task", taskObj);
    else cJSON_AddItemToObject(resp, "task", cJSON_CreateObject());
    out = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    if (http_status) *http_status = 200;
    return out ? out : CpErr("E_INTERNAL", "序列化失败");
}

/* 按 id 或 task_id 定位任务：返回 1 找到并输出内部 id 与 status */
static int CpTaskFindLocked(const char* id_in, const char* tid_in, char* found_id, int id_cap,
                            char* found_status, int st_cap) {
    sqlite3_stmt* st = NULL;
    int ok = 0;
    if (!g_db) return 0;
    if (S.prepare_v2(g_db, "SELECT id,status FROM capture_tasks WHERE id=? OR (task_id<>'' AND task_id=?) LIMIT 1",
                     -1, &st, NULL) != SQLITE_OK) return 0;
    S.bind_text(st, 1, id_in ? id_in : "", -1, SQLITE_TRANSIENT);
    S.bind_text(st, 2, tid_in && tid_in[0] ? tid_in : (id_in ? id_in : ""), -1, SQLITE_TRANSIENT);
    if (S.step(st) == SQLITE_ROW) {
        CpCopy(found_id, id_cap, CpTxt(st, 0));
        CpCopy(found_status, st_cap, CpTxt(st, 1));
        ok = 1;
    }
    S.finalize(st);
    return ok;
}

char* CaptureTaskStatusJson(cJSON* args, int* http_status) {
    const char* id_in;
    const char* tid_in;
    const char* to;
    char found_id[128] = {0};
    char before[16] = {0};
    char tonorm[16] = {0};
    char nowbuf[32];
    char actor[] = "桌面";
    char detail[160];
    char* out = NULL;
    cJSON* resp = NULL;
    cJSON* taskObj = NULL;
    long long now_ms;

    if (http_status) *http_status = 500;
    if (!args || !cJSON_IsObject(args)) {
        if (http_status) *http_status = 400;
        return CpErr("E_INVALID_JSON", "请求体不是有效 JSON 对象");
    }
    id_in = CpJStr(args, "id");
    tid_in = CpJStr(args, "task_id");
    to = CpJStr(args, "status");
    if ((!id_in[0] && !tid_in[0]) || !to[0]) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "缺少 id/task_id 或 status");
    }
    if (!CpTaskStatusOk(to)) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_STATUS", "status 必须为 pending/doing/done");
    }
    {
        CpCopy(tonorm, (int)sizeof(tonorm), to);
        for (char* p = tonorm; *p; p++) if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
        to = tonorm;
    }
    DbLock();
    if (!g_db) { DbUnlock(); return CpErr("E_ERROR", "数据库未就绪"); }
    CapturePlatformEnsureTables();
    if (!CpTaskFindLocked(id_in, tid_in, found_id, (int)sizeof(found_id), before, (int)sizeof(before))) {
        DbUnlock();
        if (http_status) *http_status = 404;
        return CpErr("E_TASK_NOT_FOUND", "任务卡不存在");
    }
    if (!CpTaskTransitionOk(before, to)) {
        DbUnlock();
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_TRANSITION", "非法状态流转");
    }
    now_ms = CpNowMs();
    _snprintf(nowbuf, sizeof(nowbuf), "%lld", now_ms);
    if (!DbRun("UPDATE capture_tasks SET status=?,updated_at=? WHERE id=?",
               (const char*[]){ to, nowbuf, found_id }, 3)) {
        DbUnlock();
        if (http_status) *http_status = 500;
        return CpErr("E_ERROR", "更新任务卡状态失败");
    }
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT " CP_TASK_COLS " FROM capture_tasks WHERE id=? LIMIT 1",
                         -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, found_id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) taskObj = CpTaskRowBase(st);
            S.finalize(st);
        }
    }
    DbUnlock();
    _snprintf(detail, sizeof(detail), "%s -> %s", before, to);
    detail[sizeof(detail) - 1] = 0;
    Audit(actor, "CAPTURE_TASK_STATUS", "capture_task", found_id, detail);

    resp = cJSON_CreateObject();
    if (!resp) { if (taskObj) cJSON_Delete(taskObj); if (http_status) *http_status = 500; return CpErr("E_INTERNAL", "内存不足"); }
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "id", found_id);
    cJSON_AddItemToObject(resp, "task", taskObj ? taskObj : cJSON_CreateObject());
    out = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    if (http_status) *http_status = 200;
    return out ? out : CpErr("E_INTERNAL", "序列化失败");
}

char* CaptureTaskDeleteJson(cJSON* args, int* http_status) {
    const char* id_in;
    const char* tid_in;
    char found_id[128] = {0};
    char dummy[16] = {0};
    char actor[] = "桌面";
    char* out = NULL;
    cJSON* resp = NULL;
    int ch = 0;

    if (http_status) *http_status = 500;
    if (!args || !cJSON_IsObject(args)) {
        if (http_status) *http_status = 400;
        return CpErr("E_INVALID_JSON", "请求体不是有效 JSON 对象");
    }
    id_in = CpJStr(args, "id");
    tid_in = CpJStr(args, "task_id");
    if (!id_in[0] && !tid_in[0]) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "缺少 id 或 task_id");
    }
    DbLock();
    if (!g_db) { DbUnlock(); return CpErr("E_ERROR", "数据库未就绪"); }
    CapturePlatformEnsureTables();
    if (!CpTaskFindLocked(id_in, tid_in, found_id, (int)sizeof(found_id), dummy, (int)sizeof(dummy))) {
        DbUnlock();
        if (http_status) *http_status = 404;
        return CpErr("E_TASK_NOT_FOUND", "任务卡不存在");
    }
    if (!DbRunEx("DELETE FROM capture_tasks WHERE id=?", (const char*[]){ found_id }, 1, &ch)) {
        DbUnlock();
        if (http_status) *http_status = 500;
        return CpErr("E_ERROR", "删除任务卡失败");
    }
    DbUnlock();
    Audit(actor, "CAPTURE_TASK_DELETED", "capture_task", found_id, "");

    resp = cJSON_CreateObject();
    if (!resp) { if (http_status) *http_status = 500; return CpErr("E_INTERNAL", "内存不足"); }
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "id", found_id);
    cJSON_AddBoolToObject(resp, "deleted", 1);
    out = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    if (http_status) *http_status = 200;
    return out ? out : CpErr("E_INTERNAL", "序列化失败");
}

/* ==================================================================== */
/* OCR 人工复核队列                                                     */
/* ==================================================================== */

static const char* CpMetaReviewStatus(cJSON* meta) {
    if (!meta || !cJSON_IsObject(meta)) return "pending";
    {
        cJSON* rv = cJSON_GetObjectItemCaseSensitive(meta, "review");
        if (rv && cJSON_IsObject(rv)) {
            const char* s = CpJStr(rv, "status");
            if (_stricmp(s, "confirmed") == 0 || _stricmp(s, "rejected") == 0 ||
                _stricmp(s, "pending") == 0) return s;
        }
    }
    {
        cJSON* fc = cJSON_GetObjectItemCaseSensitive(meta, "fields_confirmed");
        if (fc && cJSON_IsTrue(fc)) return "confirmed";
    }
    return "pending";
}

char* CaptureReviewListJson(const char* case_id, const char* status, int* http_status) {
    char* cid = NULL;
    cJSON* resp = NULL;
    cJSON* arr = NULL;
    char* out = NULL;
    int count = 0;
    const char* sfilter = (status && status[0]) ? status : "pending";

    if (http_status) *http_status = 500;
    if (strcmp(sfilter, "pending") != 0 && strcmp(sfilter, "confirmed") != 0 &&
        strcmp(sfilter, "rejected") != 0 && strcmp(sfilter, "all") != 0) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_STATUS", "status 必须为 pending/confirmed/rejected/all");
    }
    DbLock();
    if (!g_db) { DbUnlock(); return CpErr("E_ERROR", "数据库未就绪"); }
    CapturePlatformEnsureTables();
    if (case_id && case_id[0]) {
        cid = CpResolveCaseLocked(case_id);
        if (!cid || !cid[0]) {
            DbUnlock();
            free(cid);
            if (http_status) *http_status = 404;
            return CpErr("E_CASE_NOT_FOUND", "案件不存在");
        }
    }
    arr = cJSON_CreateArray();
    if (!arr) { DbUnlock(); free(cid); return CpErr("E_INTERNAL", "内存不足"); }
    {
        sqlite3_stmt* st = NULL;
        const char* sql = (cid && cid[0])
            ? "SELECT id,COALESCE(case_id,''),COALESCE(kind,''),COALESCE(capture_type,''),"
              "COALESCE(title,''),COALESCE(meta_json,'{}'),COALESCE(created_at,'') "
              "FROM mobile_captures WHERE (kind IN ('document','vehicle','portrait') OR meta_json LIKE '%ocr_fields%') "
              "AND case_id=? ORDER BY created_at DESC, rowid DESC LIMIT 500"
            : "SELECT id,COALESCE(case_id,''),COALESCE(kind,''),COALESCE(capture_type,''),"
              "COALESCE(title,''),COALESCE(meta_json,'{}'),COALESCE(created_at,'') "
              "FROM mobile_captures WHERE (kind IN ('document','vehicle','portrait') OR meta_json LIKE '%ocr_fields%') "
              "ORDER BY created_at DESC, rowid DESC LIMIT 500";
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            if (cid && cid[0]) S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                const char* mj = CpTxt(st, 5);
                cJSON* meta = (mj && mj[0]) ? cJSON_Parse(mj) : NULL;
                const char* mstatus;
                if (!meta || !cJSON_IsObject(meta)) {
                    if (meta) cJSON_Delete(meta);
                    meta = cJSON_CreateObject();
                }
                mstatus = CpMetaReviewStatus(meta);
                if (strcmp(sfilter, "all") != 0 && strcmp(mstatus, sfilter) != 0) {
                    cJSON_Delete(meta);
                    continue;
                }
                {
                    cJSON* o = cJSON_CreateObject();
                    if (!o) { cJSON_Delete(meta); continue; }
                    cJSON_AddStringToObject(o, "capture_id", CpTxt(st, 0));
                    cJSON_AddStringToObject(o, "id", CpTxt(st, 0));
                    cJSON_AddStringToObject(o, "case_id", CpTxt(st, 1));
                    cJSON_AddStringToObject(o, "kind", CpTxt(st, 2));
                    cJSON_AddStringToObject(o, "capture_type", CpTxt(st, 3));
                    cJSON_AddStringToObject(o, "title", CpTxt(st, 4));
                    cJSON_AddItemToObject(o, "meta", meta);
                    cJSON_AddStringToObject(o, "status", mstatus);
                    cJSON_AddStringToObject(o, "created_at", CpTxt(st, 6));
                    cJSON_AddItemToArray(arr, o);
                    count++;
                }
            }
            S.finalize(st);
        }
    }
    DbUnlock();

    resp = cJSON_CreateObject();
    if (!resp) { cJSON_Delete(arr); free(cid); return CpErr("E_INTERNAL", "内存不足"); }
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "case_id", cid ? cid : "");
    cJSON_AddStringToObject(resp, "status", sfilter);
    cJSON_AddNumberToObject(resp, "count", count);
    cJSON_AddItemToObject(resp, "items", arr);
    free(cid);
    out = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    if (http_status) *http_status = 200;
    return out ? out : CpErr("E_INTERNAL", "序列化失败");
}

char* CaptureReviewConfirmJson(cJSON* args, int* http_status) {
    const char* capid_in;
    const char* action;
    const char* note_in;
    cJSON* fields_in;
    char capid[128];
    char caseId[256] = {0};
    char title[320] = {0};
    char* metaStr = NULL;
    cJSON* meta = NULL;
    cJSON* ocr = NULL;
    cJSON* review = NULL;
    cJSON* kgArr = NULL;
    char* metaOut = NULL;
    char now[32];
    char actor[32] = "桌面";
    char reviewStatus[32];
    int isConfirm;
    char* out = NULL;
    cJSON* resp = NULL;

    if (http_status) *http_status = 500;
    if (!args || !cJSON_IsObject(args)) {
        if (http_status) *http_status = 400;
        return CpErr("E_INVALID_JSON", "请求体不是有效 JSON 对象");
    }
    capid_in = CpJStr(args, "capture_id");
    if (!capid_in[0]) capid_in = CpJStr(args, "id");
    action = CpJStr(args, "action");
    note_in = CpJStr(args, "note");
    fields_in = cJSON_GetObjectItemCaseSensitive(args, "fields");
    if (!capid_in[0]) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "缺少 capture_id");
    }
    if (strlen(capid_in) > 120) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "capture_id 过长");
    }
    if (_stricmp(action, "confirm") == 0) isConfirm = 1;
    else if (_stricmp(action, "reject") == 0) isConfirm = 0;
    else {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_ACTION", "action 必须为 confirm 或 reject");
    }
    if (fields_in && !cJSON_IsObject(fields_in) && !cJSON_IsNull(fields_in)) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_FIELDS", "fields 必须为对象");
    }
    if (fields_in && cJSON_IsNull(fields_in)) fields_in = NULL;
    CpCopy(capid, sizeof(capid), capid_in);
    CpCopy(reviewStatus, sizeof(reviewStatus), isConfirm ? "confirmed" : "rejected");
    if (strlen(note_in) > 500) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "note 过长");
    }

    DbLock();
    if (!g_db) { DbUnlock(); return CpErr("E_ERROR", "数据库未就绪"); }
    CapturePlatformEnsureTables();
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(case_id,''),COALESCE(title,''),COALESCE(meta_json,'{}') "
                               "FROM mobile_captures WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, capid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                CpCopy(caseId, sizeof(caseId), CpTxt(st, 0));
                CpClipUtf8(CpTxt(st, 1), title, sizeof(title));
                metaStr = _strdup(CpTxt(st, 2));
            }
            S.finalize(st);
        }
    }
    if (!metaStr) {
        DbUnlock();
        if (http_status) *http_status = 404;
        return CpErr("E_CAPTURE_NOT_FOUND", "采集记录不存在");
    }
    meta = cJSON_Parse(metaStr);
    free(metaStr);
    if (!meta || !cJSON_IsObject(meta)) {
        if (meta) cJSON_Delete(meta);
        meta = cJSON_CreateObject();
    }
    if (!meta) {
        DbUnlock();
        if (http_status) *http_status = 500;
        return CpErr("E_INTERNAL", "内存不足");
    }
    {
        const char* src = CpJStr(meta, "source");
        if (src[0] && _stricmp(src, "harmony") == 0) CpCopy(actor, sizeof(actor), "闻简");
    }
    ocr = cJSON_GetObjectItemCaseSensitive(meta, "ocr_fields");
    if (!ocr || !cJSON_IsObject(ocr)) {
        ocr = cJSON_CreateObject();
        cJSON_DeleteItemFromObjectCaseSensitive(meta, "ocr_fields");
        cJSON_AddItemToObject(meta, "ocr_fields", ocr);
    }
    if (fields_in && cJSON_IsObject(fields_in)) {
        for (cJSON* it = fields_in->child; it; it = it->next) {
            if (!it->string) continue;
            if (strlen(it->string) > 100) continue;
            cJSON_DeleteItemFromObjectCaseSensitive(ocr, it->string);
            cJSON_AddItemToObject(ocr, it->string, cJSON_Duplicate(it, 1));
        }
    }
    NowStr(now, sizeof(now));
    cJSON_DeleteItemFromObjectCaseSensitive(meta, "review");
    review = cJSON_CreateObject();
    if (review) {
        cJSON_AddStringToObject(review, "status", reviewStatus);
        cJSON_AddStringToObject(review, "confirmed_by", actor);
        cJSON_AddStringToObject(review, "confirmed_at", now);
        cJSON_AddStringToObject(review, "note", note_in);
        cJSON_AddItemToObject(meta, "review", review);
    }
    cJSON_DeleteItemFromObjectCaseSensitive(meta, "fields_confirmed");
    cJSON_AddBoolToObject(meta, "fields_confirmed", isConfirm ? 1 : 0);
    metaOut = cJSON_PrintUnformatted(meta);
    if (!metaOut) {
        cJSON_Delete(meta);
        DbUnlock();
        if (http_status) *http_status = 500;
        return CpErr("E_INTERNAL", "序列化失败");
    }
    DbRun("UPDATE mobile_captures SET meta_json=? WHERE id=?", (const char*[]){ metaOut, capid }, 2);
    DbUnlock();

    {
        char detail[640];
        _snprintf(detail, sizeof(detail), "%s|%s|%s", reviewStatus, note_in, title);
        detail[sizeof(detail) - 1] = 0;
        Audit(actor, "CAPTURE_REVIEW", "capture", capid, detail);
    }

    kgArr = cJSON_CreateArray();
    if (kgArr) {
        static const char* kgKeys[4] = { "id_no", "plate", "vin", "name" };
        if (isConfirm && ocr && cJSON_IsObject(ocr)) {
            char subject[160];
            _snprintf(subject, sizeof(subject), "capture:%s", capid);
            subject[sizeof(subject) - 1] = 0;
            for (int i = 0; i < 4; i++) {
                cJSON* v = cJSON_GetObjectItemCaseSensitive(ocr, kgKeys[i]);
                char val[512] = {0};
                if (!v) continue;
                if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) {
                    CpClipUtf8(v->valuestring, val, sizeof(val));
                } else if (cJSON_IsNumber(v)) {
                    _snprintf(val, sizeof(val), "%.10g", cJSON_GetNumberValue(v));
                } else continue;
                if (!val[0]) continue;
                {
                    char* js = NULL;
                    KgFactUpsert(caseId, subject, kgKeys[i], val, 0.9, "capture_review", 0, &js);
                    if (js) {
                        cJSON* p = cJSON_Parse(js);
                        if (p) cJSON_AddItemToArray(kgArr, p);
                        free(js);
                    }
                }
            }
        }
    }
    if (meta) cJSON_Delete(meta);
    free(metaOut);

    resp = cJSON_CreateObject();
    if (!resp) { if (kgArr) cJSON_Delete(kgArr); if (http_status) *http_status = 500; return CpErr("E_INTERNAL", "内存不足"); }
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "capture_id", capid);
    cJSON_AddStringToObject(resp, "case_id", caseId);
    cJSON_AddStringToObject(resp, "status", reviewStatus);
    {
        cJSON* rv = cJSON_CreateObject();
        cJSON_AddStringToObject(rv, "status", reviewStatus);
        cJSON_AddStringToObject(rv, "confirmed_by", actor);
        cJSON_AddStringToObject(rv, "confirmed_at", now);
        cJSON_AddStringToObject(rv, "note", note_in);
        cJSON_AddItemToObject(resp, "review", rv);
    }
    cJSON_AddItemToObject(resp, "kg_facts", kgArr ? kgArr : cJSON_CreateArray());
    cJSON_AddStringToObject(resp, "message", isConfirm ? "复核已确认" : "复核已驳回");
    out = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    if (http_status) *http_status = 200;
    return out ? out : CpErr("E_INTERNAL", "序列化失败");
}

/* ==================================================================== */
/* 封签/扣押条码核对                                                    */
/* ==================================================================== */

static void CpNormCode(const char* in, char* out, int cap) {
    int j = 0;
    if (!out || cap <= 0) return;
    if (!in) { out[0] = 0; return; }
    for (; *in && j < cap - 1; in++) {
        unsigned char c = (unsigned char)*in;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == 0x0b || c == 0x0c) continue;
        if (c >= 'a' && c <= 'z') c = (unsigned char)(c - 32);
        out[j++] = (char)c;
    }
    out[j] = 0;
}

static void CpTrimStr(const char* in, char* out, int cap) {
    int n;
    if (!out || cap <= 0) return;
    if (!in) { out[0] = 0; return; }
    while (*in == ' ' || *in == '\t' || *in == '\r' || *in == '\n') in++;
    CpClipUtf8(in, out, cap);
    n = (int)strlen(out);
    while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == '\t' || out[n - 1] == '\r' || out[n - 1] == '\n')) out[--n] = 0;
}

static int CpArrContainsStr(cJSON* arr, const char* s) {
    int n = arr ? cJSON_GetArraySize(arr) : 0;
    for (int i = 0; i < n; i++) {
        cJSON* it = cJSON_GetArrayItem(arr, i);
        if (it && cJSON_IsString(it) && it->valuestring && strcmp(it->valuestring, s) == 0) return 1;
    }
    return 0;
}

char* CaptureSealVerifyJson(cJSON* args, int* http_status) {
    const char* cin;
    const char* note_in;
    cJSON* scanned_in;
    cJSON* scannedOrig = NULL;
    cJSON* scannedNorm = NULL;
    cJSON* expectedRaw = NULL;
    cJSON* expectedNorm = NULL;
    cJSON* matched = NULL;
    cJSON* missing = NULL;
    cJSON* unexpected = NULL;
    char cidbuf[256] = {0};
    char* cid = NULL;
    char checkId[96];
    char now[32];
    char actor[] = "桌面";
    char* scannedJs = NULL;
    char* expectedJs = NULL;
    char* matchedJs = NULL;
    char* missingJs = NULL;
    char* unexpectedJs = NULL;
    char* suggestionId = NULL;
    int conclusionMatch = 0;
    int expectedCount = 0, scannedCount = 0;
    char* out = NULL;
    cJSON* resp = NULL;

    if (http_status) *http_status = 500;
    if (!args || !cJSON_IsObject(args)) {
        if (http_status) *http_status = 400;
        return CpErr("E_INVALID_JSON", "请求体不是有效 JSON 对象");
    }
    cin = CpJStr(args, "case_id");
    if (!cin[0]) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "缺少 case_id");
    }
    if (strlen(cin) > 200) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "case_id 过长");
    }
    note_in = CpJStr(args, "note");
    if (strlen(note_in) > 500) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "note 过长");
    }
    scanned_in = cJSON_GetObjectItemCaseSensitive(args, "scanned_codes");
    if (!scanned_in || !cJSON_IsArray(scanned_in)) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_SCANNED", "scanned_codes 必须为数组");
    }
    if (cJSON_GetArraySize(scanned_in) > 500) {
        if (http_status) *http_status = 400;
        return CpErr("E_TOO_MANY", "scanned_codes 过多（最多500）");
    }
    scannedOrig = cJSON_CreateArray();
    scannedNorm = cJSON_CreateArray();
    matched = cJSON_CreateArray();
    missing = cJSON_CreateArray();
    unexpected = cJSON_CreateArray();
    if (!scannedOrig || !scannedNorm || !matched || !missing || !unexpected) {
        if (scannedOrig) cJSON_Delete(scannedOrig);
        if (scannedNorm) cJSON_Delete(scannedNorm);
        if (matched) cJSON_Delete(matched);
        if (missing) cJSON_Delete(missing);
        if (unexpected) cJSON_Delete(unexpected);
        if (http_status) *http_status = 500;
        return CpErr("E_INTERNAL", "内存不足");
    }
    {
        int n = cJSON_GetArraySize(scanned_in);
        for (int i = 0; i < n; i++) {
            cJSON* it = cJSON_GetArrayItem(scanned_in, i);
            char raw[300], norm[300];
            if (!it || !cJSON_IsString(it) || !it->valuestring) {
                cJSON_Delete(scannedOrig); cJSON_Delete(scannedNorm);
                cJSON_Delete(matched); cJSON_Delete(missing); cJSON_Delete(unexpected);
                if (http_status) *http_status = 400;
                return CpErr("E_BAD_SCANNED", "scanned_codes 元素必须为字符串");
            }
            if (strlen(it->valuestring) > 256) {
                cJSON_Delete(scannedOrig); cJSON_Delete(scannedNorm);
                cJSON_Delete(matched); cJSON_Delete(missing); cJSON_Delete(unexpected);
                if (http_status) *http_status = 400;
                return CpErr("E_BAD_SCANNED", "scanned_codes 元素过长");
            }
            CpTrimStr(it->valuestring, raw, sizeof(raw));
            CpNormCode(raw, norm, sizeof(norm));
            if (!norm[0]) continue;
            if (CpArrContainsStr(scannedNorm, norm)) continue;
            cJSON_AddItemToArray(scannedOrig, cJSON_CreateString(raw));
            cJSON_AddItemToArray(scannedNorm, cJSON_CreateString(norm));
        }
    }
    scannedCount = cJSON_GetArraySize(scannedNorm);

    DbLock();
    if (!g_db) {
        DbUnlock();
        cJSON_Delete(scannedOrig); cJSON_Delete(scannedNorm);
        cJSON_Delete(matched); cJSON_Delete(missing); cJSON_Delete(unexpected);
        return CpErr("E_ERROR", "数据库未就绪");
    }
    CapturePlatformEnsureTables();
    cid = CpResolveCaseLocked(cin);
    if (!cid || !cid[0]) {
        DbUnlock();
        free(cid);
        cJSON_Delete(scannedOrig); cJSON_Delete(scannedNorm);
        cJSON_Delete(matched); cJSON_Delete(missing); cJSON_Delete(unexpected);
        if (http_status) *http_status = 404;
        return CpErr("E_CASE_NOT_FOUND", "案件不存在");
    }
    CpCopy(cidbuf, sizeof(cidbuf), cid);
    free(cid);
    expectedRaw = cJSON_CreateArray();
    expectedNorm = cJSON_CreateArray();
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT DISTINCT COALESCE(code,'') FROM evidence WHERE case_id=? "
                               "AND COALESCE(code,'')<>'' ORDER BY code LIMIT 2000", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cidbuf, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char raw[300], norm[300];
                CpTrimStr(CpTxt(st, 0), raw, sizeof(raw));
                CpNormCode(raw, norm, sizeof(norm));
                if (!raw[0] || !norm[0]) continue;
                if (CpArrContainsStr(expectedNorm, norm)) continue;
                cJSON_AddItemToArray(expectedRaw, cJSON_CreateString(raw));
                cJSON_AddItemToArray(expectedNorm, cJSON_CreateString(norm));
            }
            S.finalize(st);
        }
    }
    DbUnlock();

    if (!expectedRaw || !expectedNorm) {
        if (expectedRaw) cJSON_Delete(expectedRaw);
        if (expectedNorm) cJSON_Delete(expectedNorm);
        expectedRaw = cJSON_CreateArray();
        expectedNorm = cJSON_CreateArray();
    }
    expectedCount = cJSON_GetArraySize(expectedNorm);

    for (int i = 0; i < expectedCount; i++) {
        cJSON* raw = cJSON_GetArrayItem(expectedRaw, i);
        cJSON* norm = cJSON_GetArrayItem(expectedNorm, i);
        const char* rs = (raw && cJSON_IsString(raw) && raw->valuestring) ? raw->valuestring : "";
        const char* ns = (norm && cJSON_IsString(norm) && norm->valuestring) ? norm->valuestring : "";
        if (CpArrContainsStr(scannedNorm, ns)) cJSON_AddItemToArray(matched, cJSON_CreateString(rs));
        else cJSON_AddItemToArray(missing, cJSON_CreateString(rs));
    }
    {
        int sn = cJSON_GetArraySize(scannedOrig);
        for (int i = 0; i < sn; i++) {
            cJSON* raw = cJSON_GetArrayItem(scannedOrig, i);
            cJSON* norm = cJSON_GetArrayItem(scannedNorm, i);
            const char* rs = (raw && cJSON_IsString(raw) && raw->valuestring) ? raw->valuestring : "";
            const char* ns = (norm && cJSON_IsString(norm) && norm->valuestring) ? norm->valuestring : "";
            if (!CpArrContainsStr(expectedNorm, ns)) cJSON_AddItemToArray(unexpected, cJSON_CreateString(rs));
        }
    }
    conclusionMatch = (cJSON_GetArraySize(missing) == 0 && cJSON_GetArraySize(unexpected) == 0);

    scannedJs = cJSON_PrintUnformatted(scannedOrig);
    expectedJs = cJSON_PrintUnformatted(expectedRaw);
    matchedJs = cJSON_PrintUnformatted(matched);
    missingJs = cJSON_PrintUnformatted(missing);
    unexpectedJs = cJSON_PrintUnformatted(unexpected);
    NewId("seal", checkId, sizeof(checkId));
    NowStr(now, sizeof(now));

    DbLock();
    {
        int own = (sqlite3_get_autocommit(g_db) != 0);
        int committed = 1;
        if (own) committed = (S.exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) == SQLITE_OK);
        if (committed) {
            committed = DbRun("INSERT INTO seal_checks(id,case_id,scanned_json,expected_json,matched_json,"
                              "missing_json,unexpected_json,note,created_by,created_at) "
                              "VALUES(?,?,?,?,?,?,?,?,?,?)",
                              (const char*[]){ checkId, cidbuf, scannedJs ? scannedJs : "[]",
                                               expectedJs ? expectedJs : "[]", matchedJs ? matchedJs : "[]",
                                               missingJs ? missingJs : "[]", unexpectedJs ? unexpectedJs : "[]",
                                               note_in, actor, now }, 10);
        }
        if (committed && !conclusionMatch) {
            cJSON* content = cJSON_CreateObject();
            if (content) {
                cJSON_AddStringToObject(content, "check_id", checkId);
                cJSON_AddStringToObject(content, "case_id", cidbuf);
                cJSON_AddStringToObject(content, "type", "seal_mismatch");
                cJSON_AddItemToObject(content, "missing", cJSON_Duplicate(missing, 1));
                cJSON_AddItemToObject(content, "unexpected", cJSON_Duplicate(unexpected, 1));
                cJSON_AddStringToObject(content, "conclusion", "mismatch");
                cJSON_AddStringToObject(content, "message", "封签/扣押条码核对不一致");
                {
                    char* cj = cJSON_PrintUnformatted(content);
                    char sid[96];
                    cJSON_Delete(content);
                    NewId("sug", sid, sizeof(sid));
                    if (cj && DbRun("INSERT INTO agent_suggestions(id,task_id,type,content,confidence,case_id,created_at) "
                                    "VALUES(?,?,?,?,?,?,?)",
                                    (const char*[]){ sid, "", "seal_mismatch", cj, "high", cidbuf, now }, 7)) {
                        suggestionId = _strdup(sid);
                    }
                    free(cj);
                }
            }
        }
        if (own) {
            if (committed) S.exec(g_db, "COMMIT", NULL, NULL, NULL);
            else S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
        }
    }
    DbUnlock();

    {
        char detail[700];
        _snprintf(detail, sizeof(detail), "%s|%s|expected=%d|matched=%d|missing=%d|unexpected=%d|%s",
                  cidbuf, conclusionMatch ? "match" : "mismatch", expectedCount,
                  cJSON_GetArraySize(matched), cJSON_GetArraySize(missing),
                  cJSON_GetArraySize(unexpected), note_in);
        detail[sizeof(detail) - 1] = 0;
        Audit(actor, "SEAL_VERIFIED", "seal_check", checkId, detail);
    }

    resp = cJSON_CreateObject();
    if (!resp) {
        cJSON_Delete(scannedOrig); cJSON_Delete(scannedNorm);
        cJSON_Delete(expectedRaw); cJSON_Delete(expectedNorm);
        cJSON_Delete(matched); cJSON_Delete(missing); cJSON_Delete(unexpected);
        free(scannedJs); free(expectedJs); free(matchedJs); free(missingJs); free(unexpectedJs);
        free(suggestionId);
        if (http_status) *http_status = 500;
        return CpErr("E_INTERNAL", "内存不足");
    }
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "check_id", checkId);
    cJSON_AddStringToObject(resp, "case_id", cidbuf);
    cJSON_AddNumberToObject(resp, "expected_count", expectedCount);
    cJSON_AddNumberToObject(resp, "scanned_count", scannedCount);
    cJSON_AddItemToObject(resp, "matched", cJSON_Duplicate(matched, 1));
    cJSON_AddItemToObject(resp, "missing", cJSON_Duplicate(missing, 1));
    cJSON_AddItemToObject(resp, "unexpected", cJSON_Duplicate(unexpected, 1));
    cJSON_AddStringToObject(resp, "conclusion", conclusionMatch ? "match" : "mismatch");
    cJSON_AddStringToObject(resp, "created_at", now);
    if (suggestionId) cJSON_AddStringToObject(resp, "suggestion_id", suggestionId);
    cJSON_AddStringToObject(resp, "message", conclusionMatch ? "封签核对一致" : "封签核对存在差异");
    out = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    cJSON_Delete(scannedOrig); cJSON_Delete(scannedNorm);
    cJSON_Delete(expectedRaw); cJSON_Delete(expectedNorm);
    cJSON_Delete(matched); cJSON_Delete(missing); cJSON_Delete(unexpected);
    free(scannedJs); free(expectedJs); free(matchedJs); free(missingJs); free(unexpectedJs);
    free(suggestionId);
    if (http_status) *http_status = 200;
    return out ? out : CpErr("E_INTERNAL", "序列化失败");
}

char* CaptureSealChecksJson(const char* case_id, int* http_status) {
    char* cid = NULL;
    cJSON* resp = NULL;
    cJSON* arr = NULL;
    char* out = NULL;
    int count = 0;

    if (http_status) *http_status = 500;
    DbLock();
    if (!g_db) { DbUnlock(); return CpErr("E_ERROR", "数据库未就绪"); }
    CapturePlatformEnsureTables();
    if (case_id && case_id[0]) {
        cid = CpResolveCaseLocked(case_id);
        if (!cid || !cid[0]) {
            DbUnlock();
            free(cid);
            if (http_status) *http_status = 404;
            return CpErr("E_CASE_NOT_FOUND", "案件不存在");
        }
    }
    arr = cJSON_CreateArray();
    if (!arr) { DbUnlock(); free(cid); return CpErr("E_INTERNAL", "内存不足"); }
    {
        sqlite3_stmt* st = NULL;
        const char* sql = (cid && cid[0])
            ? "SELECT id,COALESCE(case_id,''),COALESCE(scanned_json,'[]'),COALESCE(expected_json,'[]'),"
              "COALESCE(matched_json,'[]'),COALESCE(missing_json,'[]'),COALESCE(unexpected_json,'[]'),"
              "COALESCE(note,''),COALESCE(created_by,''),COALESCE(created_at,'') "
              "FROM seal_checks WHERE case_id=? ORDER BY created_at DESC, rowid DESC LIMIT 100"
            : "SELECT id,COALESCE(case_id,''),COALESCE(scanned_json,'[]'),COALESCE(expected_json,'[]'),"
              "COALESCE(matched_json,'[]'),COALESCE(missing_json,'[]'),COALESCE(unexpected_json,'[]'),"
              "COALESCE(note,''),COALESCE(created_by,''),COALESCE(created_at,'') "
              "FROM seal_checks ORDER BY created_at DESC, rowid DESC LIMIT 100";
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            if (cid && cid[0]) S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                cJSON* missArr;
                if (!o) continue;
                cJSON_AddStringToObject(o, "id", CpTxt(st, 0));
                cJSON_AddStringToObject(o, "check_id", CpTxt(st, 0));
                cJSON_AddStringToObject(o, "case_id", CpTxt(st, 1));
                {
                    static const char* cols[5] = { "scanned", "expected", "matched", "missing", "unexpected" };
                    for (int i = 0; i < 5; i++) {
                        cJSON* p = cJSON_Parse(CpTxt(st, 2 + i));
                        if (!p) p = cJSON_CreateArray();
                        cJSON_AddItemToObject(o, cols[i], p);
                    }
                }
                cJSON_AddStringToObject(o, "note", CpTxt(st, 7));
                cJSON_AddStringToObject(o, "created_by", CpTxt(st, 8));
                cJSON_AddStringToObject(o, "created_at", CpTxt(st, 9));
                missArr = cJSON_GetObjectItemCaseSensitive(o, "missing");
                {
                    cJSON* un = cJSON_GetObjectItemCaseSensitive(o, "unexpected");
                    int okmatch = (cJSON_GetArraySize(missArr) == 0 && cJSON_GetArraySize(un) == 0);
                    cJSON_AddStringToObject(o, "conclusion", okmatch ? "match" : "mismatch");
                }
                cJSON_AddItemToArray(arr, o);
                count++;
            }
            S.finalize(st);
        }
    }
    DbUnlock();

    resp = cJSON_CreateObject();
    if (!resp) { cJSON_Delete(arr); free(cid); return CpErr("E_INTERNAL", "内存不足"); }
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "case_id", cid ? cid : "");
    cJSON_AddNumberToObject(resp, "count", count);
    cJSON_AddItemToObject(resp, "checks", arr);
    free(cid);
    out = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    if (http_status) *http_status = 200;
    return out ? out : CpErr("E_INTERNAL", "序列化失败");
}

/* ==================================================================== */
/* 照片卷宗 / 证据链导出包                                              */
/* ==================================================================== */

typedef struct {
    char id[96];
    char title[320];
    char kind[32];
    char ctype[160];
    char mime[64];
    char sha[65];
    char evcode[64];
    char evid[96];
    char file[1024];
    char created[32];
    long long size;
    char* meta;
} CpCapRow;

static void CpFreeCapRows(CpCapRow* rows, int n) {
    if (!rows) return;
    for (int i = 0; i < n; i++) free(rows[i].meta);
    free(rows);
}

static CpCapRow* CpLoadCaptures(const char* cid, int limit, int* outN) {
    CpCapRow* rows = NULL;
    int n = 0, cap = 0;
    if (outN) *outN = 0;
    if (!cid || !cid[0] || limit <= 0) return NULL;
    DbLock();
    if (g_db) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(title,''),COALESCE(kind,''),COALESCE(capture_type,''),"
                "COALESCE(mime,''),COALESCE(size,0),COALESCE(sha256,''),COALESCE(evidence_code,''),"
                "COALESCE(file_path,''),COALESCE(created_at,''),COALESCE(meta_json,'{}'),"
                "COALESCE(evidence_id,'') FROM mobile_captures WHERE case_id=? "
                "ORDER BY created_at ASC, rowid ASC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            S.bind_int64(st, 2, (long long)limit);
            while (S.step(st) == SQLITE_ROW) {
                if (n >= cap) {
                    int nc = cap ? cap * 2 : 32;
                    CpCapRow* nr = (CpCapRow*)realloc(rows, (size_t)nc * sizeof(CpCapRow));
                    if (!nr) break;
                    rows = nr;
                    cap = nc;
                }
                memset(&rows[n], 0, sizeof(CpCapRow));
                CpCopy(rows[n].id, sizeof(rows[n].id), CpTxt(st, 0));
                CpClipUtf8(CpTxt(st, 1), rows[n].title, sizeof(rows[n].title));
                CpCopy(rows[n].kind, sizeof(rows[n].kind), CpTxt(st, 2));
                CpClipUtf8(CpTxt(st, 3), rows[n].ctype, sizeof(rows[n].ctype));
                CpCopy(rows[n].mime, sizeof(rows[n].mime), CpTxt(st, 4));
                rows[n].size = S.column_int64(st, 5);
                CpCopy(rows[n].sha, sizeof(rows[n].sha), CpTxt(st, 6));
                CpCopy(rows[n].evcode, sizeof(rows[n].evcode), CpTxt(st, 7));
                CpCopy(rows[n].file, sizeof(rows[n].file), CpTxt(st, 8));
                CpCopy(rows[n].created, sizeof(rows[n].created), CpTxt(st, 9));
                rows[n].meta = _strdup(CpTxt(st, 10));
                CpCopy(rows[n].evid, sizeof(rows[n].evid), CpTxt(st, 11));
                n++;
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    if (outN) *outN = n;
    return rows;
}

static void CpMetaDossierInfo(const char* metaJson, char* meas, int measCap, char* wm, int wmCap,
                              char* status, int statusCap, char* ocr, int ocrCap) {
    cJSON* meta;
    if (meas && measCap > 0) meas[0] = 0;
    if (wm && wmCap > 0) wm[0] = 0;
    if (status && statusCap > 0) status[0] = 0;
    if (ocr && ocrCap > 0) ocr[0] = 0;
    meta = (metaJson && metaJson[0]) ? cJSON_Parse(metaJson) : NULL;
    if (!meta || !cJSON_IsObject(meta)) {
        if (meta) cJSON_Delete(meta);
        if (status && statusCap > 0) CpCopy(status, statusCap, "pending");
        return;
    }
    if (wm && wmCap > 0) {
        const char* w = CpJStr(meta, "watermark_text");
        if (w[0]) {
            CpClipUtf8(w, wm, wmCap);
            CpCleanText(wm, wm, wmCap);
        }
    }
    if (meas && measCap > 0) {
        cJSON* arr = cJSON_GetObjectItemCaseSensitive(meta, "measured");
        if (arr && cJSON_IsArray(arr)) {
            int n = cJSON_GetArraySize(arr);
            for (int i = 0; i < n; i++) {
                cJSON* it = cJSON_GetArrayItem(arr, i);
                const char* label;
                double len_cm = 0;
                char part[200];
                if (!it || !cJSON_IsObject(it)) continue;
                label = CpJStr(it, "label");
                if (!CpJNum(it, "length_cm", &len_cm)) continue;
                _snprintf(part, sizeof(part), "%s%s=%.6gcm", meas[0] ? "; " : "", label[0] ? label : "长度", len_cm);
                part[sizeof(part) - 1] = 0;
                if ((int)strlen(meas) + (int)strlen(part) < measCap - 1) strcat(meas, part);
            }
        }
    }
    if (status && statusCap > 0) CpCopy(status, statusCap, CpMetaReviewStatus(meta));
    if (ocr && ocrCap > 0) {
        cJSON* of = cJSON_GetObjectItemCaseSensitive(meta, "ocr_fields");
        if (of && cJSON_IsObject(of)) {
            for (cJSON* it = of->child; it; it = it->next) {
                char part[300];
                if (!it->string) continue;
                if (cJSON_IsString(it) && it->valuestring) {
                    _snprintf(part, sizeof(part), "%s%s=%s", ocr[0] ? "; " : "", it->string, it->valuestring);
                } else if (cJSON_IsNumber(it)) {
                    _snprintf(part, sizeof(part), "%s%s=%.10g", ocr[0] ? "; " : "", it->string, cJSON_GetNumberValue(it));
                } else continue;
                part[sizeof(part) - 1] = 0;
                if ((int)strlen(ocr) + (int)strlen(part) < ocrCap - 1) strcat(ocr, part);
            }
        }
    }
    cJSON_Delete(meta);
}

char* CaptureDossierJson(cJSON* args, int* http_status) {
    const char* cin;
    const char* title_in;
    char cid[256] = {0};
    char caseNo[200] = {0};
    char caseTitle[240] = {0};
    char docTitle[200] = {0};
    char titleKey[200] = {0};
    char* resolved = NULL;
    CpCapRow* rows = NULL;
    int n = 0;
    cJSON* checklist = NULL;
    cJSON* suggestions = NULL;
    cJSON* byType = NULL;
    char tplId[80] = {0}, tplName[200] = {0};
    int tplVer = 1, complete = 1;
    CpBuf body;
    char now[32];
    char label[160] = {0};
    char ts[40] = {0};
    char fnamePdf[300], fnameOfd[300];
    wchar_t baseW[4096], fw1[512], candW[4096], fullPdfW[4096], fullOfdW[4096];
    char* pdfU8 = NULL;
    char* ofdU8 = NULL;
    char* err = NULL;
    cJSON* manifestObj = NULL;
    char* out = NULL;
    cJSON* resp = NULL;
    int http = 500;
    char actor[] = "桌面";

    if (http_status) *http_status = 500;
    CpBufInit(&body);
    if (!args || !cJSON_IsObject(args)) {
        if (http_status) *http_status = 400;
        return CpErr("E_INVALID_JSON", "请求体不是有效 JSON 对象");
    }
    cin = CpJStr(args, "case_id");
    if (!cin[0]) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "缺少 case_id");
    }
    if (strlen(cin) > 200) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "case_id 过长");
    }
    title_in = CpJStr(args, "title");
    if (strlen(title_in) > 200) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "title 过长");
    }
    CpClipUtf8(title_in, titleKey, sizeof(titleKey));
    CpCleanText(titleKey, titleKey, sizeof(titleKey));

    DbLock();
    if (!g_db) { DbUnlock(); return CpErr("E_ERROR", "数据库未就绪"); }
    CapturePlatformEnsureTables();
    resolved = CpResolveCaseLocked(cin);
    if (!resolved || !resolved[0]) {
        DbUnlock();
        free(resolved);
        if (http_status) *http_status = 404;
        return CpErr("E_CASE_NOT_FOUND", "案件不存在");
    }
    CpCopy(cid, sizeof(cid), resolved);
    free(resolved);
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(case_no,''),COALESCE(title,'') FROM cases WHERE id=? LIMIT 1",
                         -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                CpClipUtf8(CpTxt(st, 0), caseNo, sizeof(caseNo));
                CpClipUtf8(CpTxt(st, 1), caseTitle, sizeof(caseTitle));
            }
            S.finalize(st);
        }
    }
    DbUnlock();

    rows = CpLoadCaptures(cid, 2000, &n);
    if (!rows) n = 0;
    checklist = cJSON_CreateArray();
    suggestions = cJSON_CreateArray();
    byType = cJSON_CreateObject();
    if (!checklist || !suggestions || !byType) {
        if (checklist) cJSON_Delete(checklist);
        if (suggestions) cJSON_Delete(suggestions);
        if (byType) cJSON_Delete(byType);
        CpFreeCapRows(rows, n);
        if (http_status) *http_status = 500;
        return CpErr("E_INTERNAL", "内存不足");
    }
    CaptureTemplateChecklistBuild(cid, checklist, suggestions, &complete, tplId, sizeof(tplId), tplName, sizeof(tplName), &tplVer);

    CpCopy(docTitle, sizeof(docTitle), titleKey[0] ? titleKey : "照片卷宗");
    NowStr(now, sizeof(now));
    {
        time_t t = time(NULL);
        struct tm tmv;
        localtime_s(&tmv, &t);
        strftime(ts, sizeof(ts), "%Y%m%d_%H%M%S", &tmv);
    }
    CpSafeAscii(caseNo[0] ? caseNo : cid, label, sizeof(label), 64);

    /* 正文文本 */
    CpBufPrintf(&body, "%s\n", docTitle);
    CpBufPrintf(&body, "案件编号：%s\n", caseNo);
    CpBufPrintf(&body, "案件名称：%s\n", caseTitle);
    CpBufPrintf(&body, "案件ID：%s\n", cid);
    CpBufPrintf(&body, "生成时间：%s\n", now);
    CpBufPrintf(&body, "采集总数：%d\n", n);
    CpBufPrintf(&body, "检查表：%s（%s v%d）\n", complete ? "已完整" : "未完整", tplId, tplVer);
    CpBufAppend(&body, "检查表条目：\n");
    {
        int cn = cJSON_GetArraySize(checklist);
        for (int i = 0; i < cn; i++) {
            cJSON* it = cJSON_GetArrayItem(checklist, i);
            cJSON* la;
            const char* key;
            const char* name;
            cJSON* donej;
            cJSON* countj;
            cJSON* targetj;
            if (!it || !cJSON_IsObject(it)) continue;
            la = cJSON_GetObjectItemCaseSensitive(it, "legacy_alias");
            if (la && cJSON_IsTrue(la)) continue;
            key = CpJStr(it, "key");
            name = CpJStr(it, "name");
            donej = cJSON_GetObjectItemCaseSensitive(it, "done");
            countj = cJSON_GetObjectItemCaseSensitive(it, "count");
            targetj = cJSON_GetObjectItemCaseSensitive(it, "target");
            CpBufPrintf(&body, "  [%s] %s（%s） %d/%d\n",
                        (donej && cJSON_IsTrue(donej)) ? "x" : " ",
                        name[0] ? name : key, key,
                        (countj && cJSON_IsNumber(countj)) ? countj->valueint : 0,
                        (targetj && cJSON_IsNumber(targetj)) ? targetj->valueint : 1);
        }
    }
    CpBufAppend(&body, "按采集类型分组：\n");
    for (int i = 0; i < n; i++) {
        const char* ct = rows[i].ctype[0] ? rows[i].ctype : "未分类";
        cJSON* cur = cJSON_GetObjectItemCaseSensitive(byType, ct);
        if (cur && cJSON_IsNumber(cur)) {
            /* cJSON 打印优先使用 valuedouble，必须同步递增，否则计数始终显示 1 */
            cur->valuedouble += 1;
            cur->valueint = (int)cur->valuedouble;
        } else cJSON_AddNumberToObject(byType, ct, 1);
    }
    for (cJSON* it = byType->child; it; it = it->next) {
        if (it->string) CpBufPrintf(&body, "  %s：%d\n", it->string, it->valueint);
    }
    CpBufAppend(&body, "证据清单：\n");
    for (int i = 0; i < n; i++) {
        char meas[800] = {0}, wm[300] = {0}, st[32] = {0}, ocr[600] = {0};
        CpMetaDossierInfo(rows[i].meta, meas, sizeof(meas), wm, sizeof(wm), st, sizeof(st), ocr, sizeof(ocr));
        CpBufPrintf(&body, "%d. 编号：%s\n", i + 1, rows[i].id);
        CpBufPrintf(&body, "   证据编号：%s\n", rows[i].evcode);
        CpBufPrintf(&body, "   采集时间：%s\n", rows[i].created);
        CpBufPrintf(&body, "   类型：%s / %s\n", rows[i].kind, rows[i].ctype);
        CpBufPrintf(&body, "   标题：%s\n", rows[i].title);
        CpBufPrintf(&body, "   SHA-256：%s\n", rows[i].sha);
        CpBufPrintf(&body, "   文件大小：%lld 字节\n", rows[i].size);
        if (meas[0]) CpBufPrintf(&body, "   测量值：%s\n", meas);
        CpBufPrintf(&body, "   OCR复核状态：%s\n", st[0] ? st : "pending");
        if (ocr[0]) CpBufPrintf(&body, "   OCR字段：%s\n", ocr);
        if (wm[0]) CpBufPrintf(&body, "   水印：%s\n", wm);
    }

    /* 证据文件哈希清单 */
    {
        char** paths = NULL;
        int pn = 0;
        char* mjs = NULL;
        wchar_t capsBase[4096];
        int capsOk = CpEnsureDataSubdirW(capsBase, 4096, L"captures");
        if (n > 0) paths = (char**)calloc((size_t)n, sizeof(char*));
        if (paths && capsOk) {
            for (int i = 0; i < n; i++) {
                wchar_t fw[4096], fullW[4096];
                if (!rows[i].file[0]) continue;
                if (!CpU8ToW(rows[i].file, fw, 4096)) continue;
                if (!CpFileExistsW(fw)) continue;
                if (!PgSafeWithinW(capsBase, fw, 1, fullW, 4096)) continue;
                paths[pn] = W2U8_Alloc(fullW);
                if (paths[pn]) pn++;
            }
        }
        if (paths && pn > 0 && HashManifestBuild((const char* const*)paths, pn, &mjs) == 0 && mjs) {
            manifestObj = cJSON_Parse(mjs);
        }
        free(mjs);
        if (paths) {
            for (int i = 0; i < pn; i++) free(paths[i]);
            free(paths);
        }
        if (!manifestObj) {
            manifestObj = cJSON_CreateObject();
            if (manifestObj) {
                cJSON_AddNumberToObject(manifestObj, "version", 1);
                cJSON_AddNumberToObject(manifestObj, "count", 0);
                cJSON_AddItemToObject(manifestObj, "files", cJSON_CreateArray());
                cJSON_AddStringToObject(manifestObj, "total_sha256", "");
                cJSON_AddStringToObject(manifestObj, "total_sm3", "");
            }
        }
    }

    /* 导出 PDF / OFD（不持 DB 锁） */
    if (!CpEnsureDataSubdirW(baseW, 4096, L"exports")) {
        http = 500; err = _strdup("导出目录不可用"); goto fail_msg;
    }
    _snprintf(fnamePdf, sizeof(fnamePdf), "照片卷宗_%s_%s.pdf", label, ts);
    _snprintf(fnameOfd, sizeof(fnameOfd), "照片卷宗_%s_%s.ofd", label, ts);
    fnamePdf[sizeof(fnamePdf) - 1] = 0;
    fnameOfd[sizeof(fnameOfd) - 1] = 0;
    if (!CpU8ToW(fnamePdf, fw1, 512)) { http = 500; err = _strdup("文件名无效"); goto fail_msg; }
    _snwprintf(candW, 4096, L"%s\\%s", baseW, fw1);
    candW[4095] = 0;
    if (!PgSafeWithinW(baseW, candW, 0, fullPdfW, 4096)) { http = 403; err = _strdup("导出路径不允许"); goto fail_msg; }
    if (!CpU8ToW(fnameOfd, fw1, 512)) { http = 500; err = _strdup("文件名无效"); goto fail_msg; }
    _snwprintf(candW, 4096, L"%s\\%s", baseW, fw1);
    candW[4095] = 0;
    if (!PgSafeWithinW(baseW, candW, 0, fullOfdW, 4096)) { http = 403; err = _strdup("导出路径不允许"); goto fail_msg; }
    pdfU8 = W2U8_Alloc(fullPdfW);
    ofdU8 = W2U8_Alloc(fullOfdW);
    if (!pdfU8 || !ofdU8) { http = 500; err = _strdup("内存不足"); goto fail_msg; }
    {
        int rc = PdfAExport(pdfU8, docTitle, body.p ? body.p : "", &err);
        if (rc != 0) {
            http = 500;
            if (!err) err = _strdup("PDF 导出失败");
            goto fail_msg;
        }
        free(err); err = NULL;
        rc = OfdExport(ofdU8, docTitle, body.p ? body.p : "", NULL, 0, &err);
        if (rc != 0) {
            http = 500;
            if (!err) err = _strdup("OFD 导出失败");
            DeleteFileW(fullPdfW);
            goto fail_msg;
        }
        free(err); err = NULL;
    }

    {
        char detail[600];
        _snprintf(detail, sizeof(detail), "%s|captures=%d|checklist_complete=%d|pdf=%s|ofd=%s",
                  cid, n, complete, fnamePdf, fnameOfd);
        detail[sizeof(detail) - 1] = 0;
        Audit(actor, "CAPTURE_DOSSIER", "capture_dossier", cid, detail);
    }

    resp = cJSON_CreateObject();
    if (!resp) { http = 500; err = _strdup("内存不足"); goto fail_msg; }
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "case_id", cid);
    cJSON_AddStringToObject(resp, "title", docTitle);
    cJSON_AddStringToObject(resp, "pdf_path", pdfU8);
    cJSON_AddStringToObject(resp, "ofd_path", ofdU8);
    cJSON_AddNumberToObject(resp, "captures", n);
    cJSON_AddNumberToObject(resp, "capture_count", n);
    cJSON_AddBoolToObject(resp, "complete", complete ? 1 : 0);
    cJSON_AddItemToObject(resp, "checklist", checklist);
    checklist = NULL;
    cJSON_AddItemToObject(resp, "suggestions", suggestions);
    suggestions = NULL;
    cJSON_AddItemToObject(resp, "by_type", byType);
    byType = NULL;
    cJSON_AddItemToObject(resp, "manifest", manifestObj ? manifestObj : cJSON_CreateObject());
    manifestObj = NULL;
    {
        cJSON* tpl = cJSON_CreateObject();
        cJSON_AddStringToObject(tpl, "id", tplId);
        cJSON_AddStringToObject(tpl, "name", tplName);
        cJSON_AddNumberToObject(tpl, "version", tplVer);
        cJSON_AddItemToObject(resp, "template", tpl);
    }
    cJSON_AddStringToObject(resp, "generated_at", now);
    cJSON_AddStringToObject(resp, "message", "照片卷宗已生成");
    out = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    resp = NULL;
    http = 200;
    if (!out) { http = 500; err = _strdup("序列化失败"); goto fail_msg; }
    if (http_status) *http_status = 200;
    goto done;

fail_msg:
    if (resp) { cJSON_Delete(resp); resp = NULL; }
    if (http_status) *http_status = http;
    out = CpErr(http == 404 ? "E_CASE_NOT_FOUND" : "E_ERROR", err ? err : "卷宗生成失败");
done:
    free(err);
    free(pdfU8);
    free(ofdU8);
    if (checklist) cJSON_Delete(checklist);
    if (suggestions) cJSON_Delete(suggestions);
    if (byType) cJSON_Delete(byType);
    if (manifestObj) cJSON_Delete(manifestObj);
    CpBufFree(&body);
    CpFreeCapRows(rows, n);
    return out ? out : CpErr("E_INTERNAL", "内存不足");
}

/* ---- 自实现 stored ZIP + CRC32 --------------------------------------- */

static unsigned int CpCrc32(const unsigned char* data, size_t len) {
    static unsigned int table[256];
    static int inited = 0;
    unsigned int crc = 0xFFFFFFFFu;
    if (!inited) {
        for (unsigned int n = 0; n < 256; n++) {
            unsigned int c = n;
            for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[n] = c;
        }
        inited = 1;
    }
    for (size_t i = 0; i < len; i++) crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

typedef struct { unsigned char* p; size_t len; size_t cap; int oom; } CpBBuf;

static void CpBBufInit(CpBBuf* b) { b->p = NULL; b->len = 0; b->cap = 0; b->oom = 0; }
static void CpBBufFree(CpBBuf* b) { free(b->p); b->p = NULL; b->len = 0; b->cap = 0; b->oom = 0; }

static void CpBBufAppend(CpBBuf* b, const void* d, size_t n) {
    size_t need, nc;
    unsigned char* np;
    if (b->oom || n == 0) return;
    need = b->len + n;
    if (need > b->cap) {
        nc = b->cap ? b->cap * 2 : 1024;
        while (nc < need) nc *= 2;
        np = (unsigned char*)realloc(b->p, nc);
        if (!np) { b->oom = 1; return; }
        b->p = np;
        b->cap = nc;
    }
    memcpy(b->p + b->len, d, n);
    b->len += n;
}

static void CpBBufU16(CpBBuf* b, unsigned v) {
    unsigned char t[2];
    t[0] = (unsigned char)(v & 0xFF);
    t[1] = (unsigned char)((v >> 8) & 0xFF);
    CpBBufAppend(b, t, 2);
}

static void CpBBufU32(CpBBuf* b, unsigned long v) {
    unsigned char t[4];
    t[0] = (unsigned char)(v & 0xFF);
    t[1] = (unsigned char)((v >> 8) & 0xFF);
    t[2] = (unsigned char)((v >> 16) & 0xFF);
    t[3] = (unsigned char)((v >> 24) & 0xFF);
    CpBBufAppend(b, t, 4);
}

typedef struct { const char* name; const unsigned char* data; size_t len; } CpZipItem;

static int CpZipBuildStored(const CpZipItem* items, int n, unsigned char** out, int* outLen) {
    CpBBuf b;
    size_t* offsets;
    size_t cdStart;
    unsigned short dosTime, dosDate;
    SYSTEMTIME st;
    if (out) *out = NULL;
    if (outLen) *outLen = 0;
    if (!out || !outLen || n < 0 || (n > 0 && !items)) return -1;
    CpBBufInit(&b);
    offsets = (size_t*)calloc((size_t)(n > 0 ? n : 1), sizeof(size_t));
    if (!offsets) return -1;
    GetLocalTime(&st);
    if (st.wYear < 1980) st.wYear = 1980;
    dosTime = (unsigned short)((st.wHour << 11) | (st.wMinute << 5) | (st.wSecond >> 1));
    dosDate = (unsigned short)(((st.wYear - 1980) << 9) | (st.wMonth << 5) | st.wDay);
    for (int i = 0; i < n; i++) {
        size_t nameLen = strlen(items[i].name);
        unsigned int crc;
        if (nameLen > 0xFFFF || items[i].len > 0xFFFFFFFEu) { free(offsets); CpBBufFree(&b); return -1; }
        crc = CpCrc32(items[i].data, items[i].len);
        offsets[i] = b.len;
        CpBBufU32(&b, 0x04034b50ul);
        CpBBufU16(&b, 20);
        CpBBufU16(&b, 0x0800);
        CpBBufU16(&b, 0);
        CpBBufU16(&b, dosTime);
        CpBBufU16(&b, dosDate);
        CpBBufU32(&b, crc);
        CpBBufU32(&b, (unsigned long)items[i].len);
        CpBBufU32(&b, (unsigned long)items[i].len);
        CpBBufU16(&b, (unsigned)nameLen);
        CpBBufU16(&b, 0);
        CpBBufAppend(&b, items[i].name, nameLen);
        CpBBufAppend(&b, items[i].data, items[i].len);
    }
    cdStart = b.len;
    for (int i = 0; i < n; i++) {
        size_t nameLen = strlen(items[i].name);
        unsigned int crc = CpCrc32(items[i].data, items[i].len);
        CpBBufU32(&b, 0x02014b50ul);
        CpBBufU16(&b, 20);
        CpBBufU16(&b, 20);
        CpBBufU16(&b, 0x0800);
        CpBBufU16(&b, 0);
        CpBBufU16(&b, dosTime);
        CpBBufU16(&b, dosDate);
        CpBBufU32(&b, crc);
        CpBBufU32(&b, (unsigned long)items[i].len);
        CpBBufU32(&b, (unsigned long)items[i].len);
        CpBBufU16(&b, (unsigned)nameLen);
        CpBBufU16(&b, 0);
        CpBBufU16(&b, 0);
        CpBBufU16(&b, 0);
        CpBBufU16(&b, 0);
        CpBBufU32(&b, 0);
        CpBBufU32(&b, (unsigned long)offsets[i]);
        CpBBufAppend(&b, items[i].name, nameLen);
    }
    {
        size_t cdSize = b.len - cdStart;
        CpBBufU32(&b, 0x06054b50ul);
        CpBBufU16(&b, 0);
        CpBBufU16(&b, 0);
        CpBBufU16(&b, (unsigned)n);
        CpBBufU16(&b, (unsigned)n);
        CpBBufU32(&b, (unsigned long)cdSize);
        CpBBufU32(&b, (unsigned long)cdStart);
        CpBBufU16(&b, 0);
    }
    free(offsets);
    if (b.oom) { CpBBufFree(&b); return -1; }
    *out = b.p;
    *outLen = (int)b.len;
    return 0;
}

/* ---- 证据链导出包 ---------------------------------------------------- */

typedef struct {
    char name[400];
    unsigned char* data;
    int len;
    char sha[65];
    char sm3[65];
} CpPkgEntry;

static void CpPkgFreeEntries(CpPkgEntry* e, int n) {
    if (!e) return;
    for (int i = 0; i < n; i++) free(e[i].data);
    free(e);
}

static int CpPkgAddEntry(CpPkgEntry** arr, int* n, int* cap, const char* name,
                         unsigned char* data, int len) {
    CpPkgEntry* ne;
    if (!arr || !n || !cap) return 0;
    if (*n >= *cap) {
        int nc = *cap ? *cap * 2 : 16;
        ne = (CpPkgEntry*)realloc(*arr, (size_t)nc * sizeof(CpPkgEntry));
        if (!ne) { free(data); return 0; }
        *arr = ne;
        *cap = nc;
    }
    memset(&(*arr)[*n], 0, sizeof(CpPkgEntry));
    CpClipUtf8(name, (*arr)[*n].name, sizeof((*arr)[*n].name));
    (*arr)[*n].data = data;
    (*arr)[*n].len = len;
    ComplianceSha256Buffer(data ? (const void*)data : (const void*)"", (size_t)(data ? len : 0), (*arr)[*n].sha);
    Sm3Hex(data ? data : (const unsigned char*)"", (size_t)(data ? len : 0), (*arr)[*n].sm3);
    (*n)++;
    return 1;
}

static void CpExtFromCapture(const char* file, const char* mime, char* out, int cap) {
    const char* dot = NULL;
    const char* p;
    if (file && file[0]) {
        const char* base = file;
        for (p = file; *p; p++) if (*p == '\\' || *p == '/') base = p + 1;
        dot = strrchr(base, '.');
        if (dot && dot[1]) {
            int j = 0;
            for (dot++; *dot && j < cap - 1 && j < 8; dot++) {
                char c = *dot;
                if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
                if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out[j++] = c;
                else break;
            }
            out[j] = 0;
            if (j > 0) return;
        }
    }
    if (mime && _stricmp(mime, "image/jpeg") == 0) CpCopy(out, cap, "jpg");
    else if (mime && _stricmp(mime, "image/png") == 0) CpCopy(out, cap, "png");
    else if (mime && _stricmp(mime, "image/webp") == 0) CpCopy(out, cap, "webp");
    else if (mime && _stricmp(mime, "video/mp4") == 0) CpCopy(out, cap, "mp4");
    else if (mime && _stricmp(mime, "application/pdf") == 0) CpCopy(out, cap, "pdf");
    else CpCopy(out, cap, "bin");
}

char* CapturePackageExportJson(cJSON* args, int* http_status) {
    const char* cin;
    const char* outpath_in;
    char cid[256] = {0};
    char caseNo[200] = {0};
    char* resolved = NULL;
    CpCapRow* rows = NULL;
    int rn = 0;
    CpPkgEntry* entries = NULL;
    int en = 0, ecap = 0;
    cJSON* capManifestArr = NULL;
    cJSON* missingIds = NULL;
    char* capManifestStr = NULL;
    char* checksumsStr = NULL;
    char* pkgManifestStr = NULL;
    cJSON* pkgManifestObj = NULL;
    unsigned char* zipBuf = NULL;
    int zipLen = 0;
    CpZipItem* zitems = NULL;
    char now[32];
    char ts[40];
    wchar_t baseW[4096], fullW[4096];
    char* outPathU8 = NULL;
    char packageSha[65] = {0};
    char actor[] = "桌面";
    char* out = NULL;
    cJSON* resp = NULL;
    int http = 500;
    int included = 0;
    const char* err = NULL;

    if (http_status) *http_status = 500;
    if (!args || !cJSON_IsObject(args)) {
        if (http_status) *http_status = 400;
        return CpErr("E_INVALID_JSON", "请求体不是有效 JSON 对象");
    }
    cin = CpJStr(args, "case_id");
    if (!cin[0]) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "缺少 case_id");
    }
    if (strlen(cin) > 200) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "case_id 过长");
    }
    outpath_in = CpJStr(args, "out_path");
    if (strlen(outpath_in) > 1000) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "out_path 过长");
    }

    DbLock();
    if (!g_db) { DbUnlock(); return CpErr("E_ERROR", "数据库未就绪"); }
    CapturePlatformEnsureTables();
    resolved = CpResolveCaseLocked(cin);
    if (!resolved || !resolved[0]) {
        DbUnlock();
        free(resolved);
        if (http_status) *http_status = 404;
        return CpErr("E_CASE_NOT_FOUND", "案件不存在");
    }
    CpCopy(cid, sizeof(cid), resolved);
    free(resolved);
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(case_no,'') FROM cases WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) CpClipUtf8(CpTxt(st, 0), caseNo, sizeof(caseNo));
            S.finalize(st);
        }
    }
    DbUnlock();

    rows = CpLoadCaptures(cid, 2000, &rn);
    if (!rows) rn = 0;
    capManifestArr = cJSON_CreateArray();
    missingIds = cJSON_CreateArray();
    if (!capManifestArr || !missingIds) {
        if (capManifestArr) cJSON_Delete(capManifestArr);
        if (missingIds) cJSON_Delete(missingIds);
        CpFreeCapRows(rows, rn);
        if (http_status) *http_status = 500;
        return CpErr("E_INTERNAL", "内存不足");
    }
    NowStr(now, sizeof(now));
    {
        time_t t = time(NULL);
        struct tm tmv;
        localtime_s(&tmv, &t);
        strftime(ts, sizeof(ts), "%Y%m%d_%H%M%S", &tmv);
    }
    {
        wchar_t capsBase[4096];
        int capsOk = CpEnsureDataSubdirW(capsBase, 4096, L"captures");
        for (int i = 0; i < rn; i++) {
            wchar_t fw[4096], fullWCap[4096];
            unsigned char* data = NULL;
            int dlen = 0;
            char safeTitle[64], ext[16], name[400], sha[65], sm3[65];
            int ok = 0;
            if (rows[i].file[0] && capsOk && CpU8ToW(rows[i].file, fw, 4096) &&
                PgSafeWithinW(capsBase, fw, 1, fullWCap, 4096)) {
                data = CpReadFileAllW(fullWCap, &dlen);
                if (data) ok = 1;
            }
            if (!ok) {
                cJSON_AddItemToArray(missingIds, cJSON_CreateString(rows[i].id));
                continue;
            }
            CpSafeAscii(rows[i].title, safeTitle, sizeof(safeTitle), 32);
            CpExtFromCapture(rows[i].file, rows[i].mime, ext, sizeof(ext));
            _snprintf(name, sizeof(name), "captures/%s_%s.%s", rows[i].id, safeTitle, ext);
            name[sizeof(name) - 1] = 0;
            ComplianceSha256Buffer(data, (size_t)dlen, sha);
            Sm3Hex(data, (size_t)dlen, sm3);
            if (!CpPkgAddEntry(&entries, &en, &ecap, name, data, dlen)) {
                err = "内存不足"; http = 500; goto fail;
            }
            {
                cJSON* mo = cJSON_CreateObject();
                const char* mj = rows[i].meta ? rows[i].meta : "{}";
                cJSON* meta = (mj[0]) ? cJSON_Parse(mj) : NULL;
                if (!mo) continue;
                cJSON_AddStringToObject(mo, "id", rows[i].id);
                cJSON_AddStringToObject(mo, "case_id", cid);
                cJSON_AddStringToObject(mo, "title", rows[i].title);
                cJSON_AddStringToObject(mo, "kind", rows[i].kind);
                cJSON_AddStringToObject(mo, "capture_type", rows[i].ctype);
                cJSON_AddStringToObject(mo, "mime", rows[i].mime);
                cJSON_AddNumberToObject(mo, "size", (double)dlen);
                cJSON_AddStringToObject(mo, "sha256", sha);
                cJSON_AddStringToObject(mo, "sm3", sm3);
                cJSON_AddStringToObject(mo, "evidence_id", rows[i].evid);
                cJSON_AddStringToObject(mo, "evidence_code", rows[i].evcode);
                cJSON_AddStringToObject(mo, "file", name);
                cJSON_AddItemToObject(mo, "meta", (meta && cJSON_IsObject(meta)) ? meta : cJSON_CreateObject());
                if (meta && !cJSON_IsObject(meta)) cJSON_Delete(meta);
                cJSON_AddStringToObject(mo, "created_at", rows[i].created);
                cJSON_AddItemToArray(capManifestArr, mo);
                included++;
            }
        }
    }
    /* capture_manifest.json */
    {
        cJSON* cm = cJSON_CreateObject();
        if (!cm) { err = "内存不足"; http = 500; goto fail; }
        cJSON_AddNumberToObject(cm, "version", 1);
        cJSON_AddStringToObject(cm, "case_id", cid);
        cJSON_AddStringToObject(cm, "generated_at", now);
        cJSON_AddNumberToObject(cm, "count", included);
        cJSON_AddItemToObject(cm, "captures", cJSON_Duplicate(capManifestArr, 1));
        cJSON_AddItemToObject(cm, "missing", cJSON_Duplicate(missingIds, 1));
        cJSON_AddStringToObject(cm, "canonical_rule", "sha256|sm3|size|path\\n");
        capManifestStr = cJSON_PrintUnformatted(cm);
        cJSON_Delete(cm);
        if (!capManifestStr) { err = "序列化失败"; http = 500; goto fail; }
        {
            unsigned char* d = (unsigned char*)malloc(strlen(capManifestStr) + 1);
            if (!d) { err = "内存不足"; http = 500; goto fail; }
            memcpy(d, capManifestStr, strlen(capManifestStr) + 1);
            if (!CpPkgAddEntry(&entries, &en, &ecap, "capture_manifest.json", d, (int)strlen(capManifestStr))) {
                err = "内存不足"; http = 500; goto fail;
            }
        }
    }
    /* checksums.txt */
    {
        CpBuf cb;
        CpBufInit(&cb);
        for (int i = 0; i < en; i++) {
            CpBufPrintf(&cb, "%s  %s\n", entries[i].sha, entries[i].name);
        }
        if (cb.oom || !cb.p) { CpBufFree(&cb); err = "内存不足"; http = 500; goto fail; }
        checksumsStr = _strdup(cb.p);
        if (!CpPkgAddEntry(&entries, &en, &ecap, "checksums.txt", (unsigned char*)cb.p, cb.len)) {
            CpBufFree(&cb);
            err = "内存不足"; http = 500; goto fail;
        }
        /* 所有权移交给 entries，不再释放 cb.p */
    }
    /* package_manifest.json（列出除自身外所有文件） */
    {
        cJSON* pm = cJSON_CreateObject();
        cJSON* files = cJSON_CreateArray();
        if (!pm || !files) { if (pm) cJSON_Delete(pm); if (files) cJSON_Delete(files); err = "内存不足"; http = 500; goto fail; }
        for (int i = 0; i < en; i++) {
            cJSON* f = cJSON_CreateObject();
            if (!f) continue;
            cJSON_AddStringToObject(f, "path", entries[i].name);
            cJSON_AddNumberToObject(f, "size", entries[i].len);
            cJSON_AddStringToObject(f, "sha256", entries[i].sha);
            cJSON_AddStringToObject(f, "sm3", entries[i].sm3);
            cJSON_AddItemToArray(files, f);
        }
        cJSON_AddNumberToObject(pm, "version", 1);
        cJSON_AddStringToObject(pm, "package", "capture_package");
        cJSON_AddStringToObject(pm, "case_id", cid);
        cJSON_AddStringToObject(pm, "generated_at", now);
        cJSON_AddNumberToObject(pm, "count", en);
        cJSON_AddItemToObject(pm, "files", files);
        pkgManifestStr = cJSON_PrintUnformatted(pm);
        pkgManifestObj = pm;
        if (!pkgManifestStr) { err = "序列化失败"; http = 500; goto fail; }
        {
            unsigned char* d = (unsigned char*)malloc(strlen(pkgManifestStr) + 1);
            if (!d) { err = "内存不足"; http = 500; goto fail; }
            memcpy(d, pkgManifestStr, strlen(pkgManifestStr) + 1);
            if (!CpPkgAddEntry(&entries, &en, &ecap, "package_manifest.json", d, (int)strlen(pkgManifestStr))) {
                err = "内存不足"; http = 500; goto fail;
            }
        }
    }
    /* 构建 zip */
    zitems = (CpZipItem*)calloc((size_t)(en > 0 ? en : 1), sizeof(CpZipItem));
    if (!zitems) { err = "内存不足"; http = 500; goto fail; }
    for (int i = 0; i < en; i++) {
        zitems[i].name = entries[i].name;
        zitems[i].data = entries[i].data;
        zitems[i].len = (size_t)entries[i].len;
    }
    if (CpZipBuildStored(zitems, en, &zipBuf, &zipLen) != 0 || !zipBuf) {
        err = "ZIP 打包失败"; http = 500; goto fail;
    }
    ComplianceSha256Buffer(zipBuf, (size_t)zipLen, packageSha);

    /* 输出路径 */
    if (!CpEnsureDataSubdirW(baseW, 4096, L"exports")) { err = "导出目录不可用"; http = 500; goto fail; }
    if (outpath_in[0]) {
        wchar_t uw[4096], candW[4096];
        size_t ul;
        if (!CpU8ToW(outpath_in, uw, 4096)) { http = 400; err = "out_path 无效"; goto fail; }
        PgSlashToBack(uw);
        if (!GetFullPathNameW(uw, 4096, candW, NULL)) { http = 400; err = "out_path 无效"; goto fail; }
        PgSlashToBack(candW);
        ul = wcslen(candW);
        if (ul < 4 || _wcsicmp(candW + ul - 4, L".zip") != 0) { http = 400; err = "out_path 必须为 .zip 文件"; goto fail; }
        if (!PgSafeWithinW(baseW, candW, 0, fullW, 4096)) { http = 403; err = "out_path 必须位于 data\\exports 下"; goto fail; }
    } else {
        char fname[300], label[160];
        wchar_t fww[512], candW[4096];
        CpSafeAscii(caseNo[0] ? caseNo : cid, label, sizeof(label), 64);
        _snprintf(fname, sizeof(fname), "capture_package_%s_%s.zip", label, ts);
        fname[sizeof(fname) - 1] = 0;
        if (!CpU8ToW(fname, fww, 512)) { err = "文件名无效"; http = 500; goto fail; }
        _snwprintf(candW, 4096, L"%s\\%s", baseW, fww);
        candW[4095] = 0;
        if (!PgSafeWithinW(baseW, candW, 0, fullW, 4096)) { http = 403; err = "导出路径不允许"; goto fail; }
    }
    if (!CpWriteFileAtomicW(fullW, zipBuf, zipLen)) { err = "ZIP 文件写入失败"; http = 500; goto fail; }
    outPathU8 = W2U8_Alloc(fullW);
    if (!outPathU8) { err = "内存不足"; http = 500; goto fail; }

    {
        char detail[800];
        _snprintf(detail, sizeof(detail), "%s|files=%d|captures=%d|missing=%d|sha256=%s",
                  cid, en, included, cJSON_GetArraySize(missingIds), packageSha);
        detail[sizeof(detail) - 1] = 0;
        Audit(actor, "CAPTURE_PACKAGE", "capture_package", cid, detail);
    }

    resp = cJSON_CreateObject();
    if (!resp) { err = "内存不足"; http = 500; goto fail; }
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "case_id", cid);
    cJSON_AddStringToObject(resp, "path", outPathU8);
    {
        cJSON* files = cJSON_CreateArray();
        for (int i = 0; i < en; i++) cJSON_AddItemToArray(files, cJSON_CreateString(entries[i].name));
        cJSON_AddItemToObject(resp, "files", files);
    }
    cJSON_AddNumberToObject(resp, "file_count", en);
    cJSON_AddNumberToObject(resp, "captures", included);
    cJSON_AddItemToObject(resp, "missing", cJSON_Duplicate(missingIds, 1));
    cJSON_AddStringToObject(resp, "package_sha256", packageSha);
    cJSON_AddItemToObject(resp, "manifest", pkgManifestObj ? cJSON_Duplicate(pkgManifestObj, 1) : cJSON_CreateObject());
    cJSON_AddStringToObject(resp, "generated_at", now);
    cJSON_AddStringToObject(resp, "message", "证据链导出包已生成");
    out = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    resp = NULL;
    if (!out) { err = "序列化失败"; http = 500; goto fail; }
    http = 200;
    if (http_status) *http_status = 200;
    goto done;

fail:
    if (resp) { cJSON_Delete(resp); resp = NULL; }
    if (http_status) *http_status = http;
    out = CpErr(http == 404 ? "E_CASE_NOT_FOUND" : (http == 403 ? "E_PATH_FORBIDDEN" : "E_ERROR"),
                err ? err : "导出包生成失败");
done:
    free(capManifestStr);
    free(checksumsStr);
    free(pkgManifestStr);
    if (pkgManifestObj) cJSON_Delete(pkgManifestObj);
    if (capManifestArr) cJSON_Delete(capManifestArr);
    if (missingIds) cJSON_Delete(missingIds);
    free(zipBuf);
    free(zitems);
    free(outPathU8);
    CpPkgFreeEntries(entries, en);
    CpFreeCapRows(rows, rn);
    return out ? out : CpErr("E_INTERNAL", "内存不足");
}

/* ---- 导出包校验 ------------------------------------------------------ */

typedef struct {
    char name[400];
    const unsigned char* data;
    unsigned int len;
    int dataOk;
} CpZipParsed;

static int CpZipRd16(const unsigned char* p, unsigned int* out) {
    *out = (unsigned int)p[0] | ((unsigned int)p[1] << 8);
    return 1;
}

static unsigned int CpZipRd32(const unsigned char* p) {
    return (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
           ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}

static CpZipParsed* CpZipFind(CpZipParsed* arr, int n, const char* name) {
    for (int i = 0; i < n; i++) {
        if (strcmp(arr[i].name, name) == 0) return &arr[i];
    }
    return NULL;
}

char* CapturePackageVerifyJson(cJSON* args, int* http_status) {
    const char* path_in;
    wchar_t baseW[4096], uw[4096], candW[4096], fullW[4096];
    char* pathU8 = NULL;
    unsigned char* zip = NULL;
    int zlen = 0;
    CpZipParsed* entries = NULL;
    int en = 0, ecap = 0;
    cJSON* errors = NULL;
    cJSON* resp = NULL;
    char* out = NULL;
    int valid = 0, checked = 0;
    int http = 500;
    int fatal = 0;

    if (http_status) *http_status = 500;
    if (!args || !cJSON_IsObject(args)) {
        if (http_status) *http_status = 400;
        return CpErr("E_INVALID_JSON", "请求体不是有效 JSON 对象");
    }
    path_in = CpJStr(args, "path");
    if (!path_in[0]) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "缺少 path");
    }
    if (strlen(path_in) > 1000) {
        if (http_status) *http_status = 400;
        return CpErr("E_BAD_REQUEST", "path 过长");
    }
    errors = cJSON_CreateArray();
    if (!errors) { if (http_status) *http_status = 500; return CpErr("E_INTERNAL", "内存不足"); }

    if (!g_dataDir[0]) { fatal = 1; http = 500; cJSON_AddItemToArray(errors, cJSON_CreateString("数据目录未初始化")); goto finish; }
    _snwprintf(baseW, 4096, L"%s\\exports", g_dataDir);
    baseW[4095] = 0;
    {
        DWORD ba = GetFileAttributesW(baseW);
        if (ba == INVALID_FILE_ATTRIBUTES || !(ba & FILE_ATTRIBUTE_DIRECTORY)) {
            fatal = 1; http = 404;
            cJSON_AddItemToArray(errors, cJSON_CreateString("导出目录不存在"));
            goto finish;
        }
    }
    if (PgPathHasReparseW(baseW)) {
        fatal = 1; http = 403;
        cJSON_AddItemToArray(errors, cJSON_CreateString("导出目录不安全"));
        goto finish;
    }
    if (!CpU8ToW(path_in, uw, 4096)) {
        fatal = 1; http = 400;
        cJSON_AddItemToArray(errors, cJSON_CreateString("path 无效"));
        goto finish;
    }
    PgSlashToBack(uw);
    if (!GetFullPathNameW(uw, 4096, candW, NULL)) {
        fatal = 1; http = 400;
        cJSON_AddItemToArray(errors, cJSON_CreateString("path 无效"));
        goto finish;
    }
    PgSlashToBack(candW);
    if (!PgSafeWithinW(baseW, candW, 1, fullW, 4096)) {
        fatal = 1; http = 403;
        cJSON_AddItemToArray(errors, cJSON_CreateString("路径必须为 data\\exports 下的本地导出包"));
        goto finish;
    }
    {
        size_t ul = wcslen(candW);
        if (ul < 4 || _wcsicmp(candW + ul - 4, L".zip") != 0) {
            fatal = 1; http = 400;
            cJSON_AddItemToArray(errors, cJSON_CreateString("仅支持校验导出 zip 包"));
            goto finish;
        }
    }
    pathU8 = W2U8_Alloc(fullW);
    if (!pathU8) { fatal = 1; http = 500; cJSON_AddItemToArray(errors, cJSON_CreateString("内存不足")); goto finish; }
    {
        HANDLE h = CreateFileW(fullW, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h == INVALID_HANDLE_VALUE) {
            fatal = 1; http = 404;
            cJSON_AddItemToArray(errors, cJSON_CreateString("导出包不存在"));
            goto finish;
        }
        {
            LARGE_INTEGER sz;
            if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > (512LL * 1024LL * 1024LL)) {
                CloseHandle(h);
                fatal = 1; http = 413;
                cJSON_AddItemToArray(errors, cJSON_CreateString("导出包大小无效或过大"));
                goto finish;
            }
            zip = (unsigned char*)malloc((size_t)sz.QuadPart + 1);
            if (!zip) { CloseHandle(h); fatal = 1; http = 500; cJSON_AddItemToArray(errors, cJSON_CreateString("内存不足")); goto finish; }
            {
                DWORD rd = 0;
                BOOL rok = ReadFile(h, zip, (DWORD)sz.QuadPart, &rd, NULL);
                CloseHandle(h);
                if (!rok || (long long)rd != sz.QuadPart) {
                    fatal = 1; http = 500;
                    cJSON_AddItemToArray(errors, cJSON_CreateString("读取导出包失败"));
                    goto finish;
                }
                zlen = (int)rd;
            }
        }
    }

    /* 解析 ZIP（stored） */
    {
        int eocd = -1;
        int lo = zlen - 22 - 65535;
        if (lo < 0) lo = 0;
        for (int i = zlen - 22; i >= lo; i--) {
            if (zip[i] == 0x50 && zip[i + 1] == 0x4b && zip[i + 2] == 0x05 && zip[i + 3] == 0x06) {
                eocd = i;
                break;
            }
        }
        if (eocd < 0) {
            cJSON_AddItemToArray(errors, cJSON_CreateString("bad_zip: 未找到 EOCD"));
            goto finish;
        }
        {
            unsigned int nent = 0, cdSize = 0, cdOff = 0;
            CpZipRd16(zip + eocd + 10, &nent);
            cdSize = CpZipRd32(zip + eocd + 12);
            cdOff = CpZipRd32(zip + eocd + 16);
            if (nent == 0xFFFFu || cdOff == 0xFFFFFFFFu || cdSize == 0xFFFFFFFFu) {
                cJSON_AddItemToArray(errors, cJSON_CreateString("bad_zip: 不支持 ZIP64"));
                goto finish;
            }
            if ((long long)cdOff + (long long)cdSize > (long long)zlen || nent > 5000) {
                cJSON_AddItemToArray(errors, cJSON_CreateString("bad_zip: 中央目录越界或条目过多"));
                goto finish;
            }
            {
                unsigned int off = cdOff;
                for (unsigned int i = 0; i < nent; i++) {
                    unsigned int method, crc, csize, usize, nlen, elen, clen, lho;
                    char nm[400];
                    int nameOk = 0;
                    if ((long long)off + 46 > (long long)zlen) {
                        cJSON_AddItemToArray(errors, cJSON_CreateString("bad_zip: 中央目录截断"));
                        fatal = 1;
                        break;
                    }
                    if (zip[off] != 0x50 || zip[off + 1] != 0x4b || zip[off + 2] != 0x01 || zip[off + 3] != 0x02) {
                        cJSON_AddItemToArray(errors, cJSON_CreateString("bad_zip: 中央目录签名错误"));
                        fatal = 1;
                        break;
                    }
                    method = (unsigned int)zip[off + 10] | ((unsigned int)zip[off + 11] << 8);
                    crc = CpZipRd32(zip + off + 16);
                    csize = CpZipRd32(zip + off + 20);
                    usize = CpZipRd32(zip + off + 24);
                    CpZipRd16(zip + off + 28, &nlen);
                    CpZipRd16(zip + off + 30, &elen);
                    CpZipRd16(zip + off + 32, &clen);
                    lho = CpZipRd32(zip + off + 42);
                    nm[0] = 0;
                    if ((long long)off + 46 + (long long)nlen <= (long long)zlen) {
                        int cp = (int)nlen;
                        if (cp > (int)sizeof(nm) - 1) cp = (int)sizeof(nm) - 1;
                        memcpy(nm, zip + off + 46, (size_t)cp);
                        nm[cp] = 0;
                        nameOk = 1;
                    }
                    off += 46 + nlen + elen + clen;
                    if (!nameOk) {
                        cJSON* m = cJSON_CreateString("bad_zip: 条目名越界");
                        cJSON_AddItemToArray(errors, m ? m : cJSON_CreateString("err"));
                        continue;
                    }
                    if (en >= ecap) {
                        int nc = ecap ? ecap * 2 : 16;
                        CpZipParsed* ne = (CpZipParsed*)realloc(entries, (size_t)nc * sizeof(CpZipParsed));
                        if (!ne) break;
                        entries = ne;
                        ecap = nc;
                    }
                    memset(&entries[en], 0, sizeof(CpZipParsed));
                    CpCopy(entries[en].name, sizeof(entries[en].name), nm);
                    if (CpZipFind(entries, en, entries[en].name)) {
                        char eb[460];
                        _snprintf(eb, sizeof(eb), "duplicate_entry: %s", entries[en].name);
                        eb[sizeof(eb) - 1] = 0;
                        cJSON_AddItemToArray(errors, cJSON_CreateString(eb));
                    }
                    if ((long long)lho + 30 > (long long)zlen ||
                        zip[lho] != 0x50 || zip[lho + 1] != 0x4b || zip[lho + 2] != 0x03 || zip[lho + 3] != 0x04) {
                        char eb[460];
                        _snprintf(eb, sizeof(eb), "bad_local_header: %s", entries[en].name);
                        eb[sizeof(eb) - 1] = 0;
                        cJSON_AddItemToArray(errors, cJSON_CreateString(eb));
                        en++;
                        continue;
                    }
                    {
                        unsigned int lnlen = (unsigned int)zip[lho + 26] | ((unsigned int)zip[lho + 27] << 8);
                        unsigned int lelen = (unsigned int)zip[lho + 28] | ((unsigned int)zip[lho + 29] << 8);
                        long long dstart = (long long)lho + 30 + (long long)lnlen + (long long)lelen;
                        if (dstart + (long long)csize > (long long)zlen) {
                            char eb[460];
                            _snprintf(eb, sizeof(eb), "truncated_data: %s", entries[en].name);
                            eb[sizeof(eb) - 1] = 0;
                            cJSON_AddItemToArray(errors, cJSON_CreateString(eb));
                            en++;
                            continue;
                        }
                        if (method != 0) {
                            char eb[460];
                            _snprintf(eb, sizeof(eb), "unsupported_compression: %s", entries[en].name);
                            eb[sizeof(eb) - 1] = 0;
                            cJSON_AddItemToArray(errors, cJSON_CreateString(eb));
                            en++;
                            continue;
                        }
                        entries[en].data = zip + dstart;
                        entries[en].len = csize;
                        entries[en].dataOk = 1;
                        if (csize != usize) {
                            char eb[460];
                            _snprintf(eb, sizeof(eb), "size_mismatch: %s", entries[en].name);
                            eb[sizeof(eb) - 1] = 0;
                            cJSON_AddItemToArray(errors, cJSON_CreateString(eb));
                            entries[en].dataOk = 0;
                        } else {
                            unsigned int got = CpCrc32(entries[en].data, (size_t)csize);
                            if (got != crc) {
                                char eb[460];
                                _snprintf(eb, sizeof(eb), "crc_mismatch: %s", entries[en].name);
                                eb[sizeof(eb) - 1] = 0;
                                cJSON_AddItemToArray(errors, cJSON_CreateString(eb));
                                entries[en].dataOk = 0;
                            }
                        }
                    }
                    en++;
                }
            }
        }
    }
    if (fatal) goto finish;

    /* 校验 package_manifest.json 中每个文件 sha256/sm3/size，以及是否存在多余文件 */
    {
        CpZipParsed* pm = CpZipFind(entries, en, "package_manifest.json");
        cJSON* pmj = NULL;
        cJSON* files = NULL;
        if (!pm || !pm->dataOk) {
            cJSON_AddItemToArray(errors, cJSON_CreateString("missing_manifest: package_manifest.json"));
            goto finish;
        }
        pmj = cJSON_ParseWithLength((const char*)pm->data, (size_t)pm->len);
        if (!pmj || !cJSON_IsObject(pmj)) {
            if (pmj) cJSON_Delete(pmj);
            cJSON_AddItemToArray(errors, cJSON_CreateString("invalid_manifest: package_manifest.json"));
            goto finish;
        }
        files = cJSON_GetObjectItemCaseSensitive(pmj, "files");
        if (!files || !cJSON_IsArray(files)) {
            cJSON_Delete(pmj);
            cJSON_AddItemToArray(errors, cJSON_CreateString("invalid_manifest: files 缺失"));
            goto finish;
        }
        {
            int fn = cJSON_GetArraySize(files);
            for (int i = 0; i < fn; i++) {
                cJSON* it = cJSON_GetArrayItem(files, i);
                const char* p = CpJStr(it, "path");
                const char* sha = CpJStr(it, "sha256");
                const char* sm3 = CpJStr(it, "sm3");
                double sz = -1;
                CpZipParsed* e;
                char eb[520];
                if (!p[0]) {
                    cJSON_AddItemToArray(errors, cJSON_CreateString("invalid_manifest: 缺少 path"));
                    continue;
                }
                e = CpZipFind(entries, en, p);
                if (!e) {
                    _snprintf(eb, sizeof(eb), "missing: %s", p);
                    eb[sizeof(eb) - 1] = 0;
                    cJSON_AddItemToArray(errors, cJSON_CreateString(eb));
                    continue;
                }
                if (!e->dataOk) {
                    /* 已在解析阶段记录 crc/结构错误 */
                    checked++;
                    continue;
                }
                CpJNum(it, "size", &sz);
                {
                    char gotSha[65], gotSm3[65];
                    ComplianceSha256Buffer(e->data, (size_t)e->len, gotSha);
                    Sm3Hex(e->data, (size_t)e->len, gotSm3);
                    if (sha[0] && _stricmp(sha, gotSha) != 0) {
                        _snprintf(eb, sizeof(eb), "sha256_mismatch: %s", p);
                        eb[sizeof(eb) - 1] = 0;
                        cJSON_AddItemToArray(errors, cJSON_CreateString(eb));
                    }
                    if (sm3[0] && _stricmp(sm3, gotSm3) != 0) {
                        _snprintf(eb, sizeof(eb), "sm3_mismatch: %s", p);
                        eb[sizeof(eb) - 1] = 0;
                        cJSON_AddItemToArray(errors, cJSON_CreateString(eb));
                    }
                    if (sz >= 0 && (double)e->len != sz) {
                        _snprintf(eb, sizeof(eb), "size_mismatch: %s", p);
                        eb[sizeof(eb) - 1] = 0;
                        cJSON_AddItemToArray(errors, cJSON_CreateString(eb));
                    }
                }
                checked++;
            }
        }
        /* 包内是否存在清单外的多余条目 */
        for (int i = 0; i < en; i++) {
            int listed = 0;
            if (strcmp(entries[i].name, "package_manifest.json") == 0) continue;
            for (int j = 0; j < cJSON_GetArraySize(files); j++) {
                cJSON* it = cJSON_GetArrayItem(files, j);
                if (strcmp(CpJStr(it, "path"), entries[i].name) == 0) { listed = 1; break; }
            }
            if (!listed) {
                char eb[460];
                _snprintf(eb, sizeof(eb), "unexpected_entry: %s", entries[i].name);
                eb[sizeof(eb) - 1] = 0;
                cJSON_AddItemToArray(errors, cJSON_CreateString(eb));
            }
        }
        valid = (cJSON_GetArraySize(errors) == 0 && checked > 0);
        cJSON_Delete(pmj);
    }

finish:
    if (fatal) valid = 0;
    if (!fatal) http = 200;
    resp = cJSON_CreateObject();
    if (!resp) {
        if (errors) cJSON_Delete(errors);
        free(zip); free(entries); free(pathU8);
        if (http_status) *http_status = 500;
        return CpErr("E_INTERNAL", "内存不足");
    }
    {
        int okFlag = (!fatal && valid) ? 1 : 0;
        cJSON_AddBoolToObject(resp, "ok", okFlag);
        cJSON_AddBoolToObject(resp, "valid", (valid && !fatal) ? 1 : 0);
        cJSON_AddNumberToObject(resp, "checked", checked);
        cJSON_AddItemToObject(resp, "errors", errors ? errors : cJSON_CreateArray());
        errors = NULL;
        if (pathU8) cJSON_AddStringToObject(resp, "path", pathU8);
        cJSON_AddNumberToObject(resp, "entries", en);
    }
    out = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    if (http_status) *http_status = http;
    if (errors) cJSON_Delete(errors);
    free(zip);
    free(entries);
    free(pathU8);
    return out ? out : CpErr("E_INTERNAL", "序列化失败");
}

