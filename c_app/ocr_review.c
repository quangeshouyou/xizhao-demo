/* ocr_review.c - 卷宗批量解析/OCR + 六维审查任务流水线（页面级定位）
 *
 * 真实实现（同步 MVP）：
 *   1. 收集 cases 下 documents 与 ingested_files；
 *   2. documents.content 非空 -> 第 1 页；否则对 ingested_files 的本地 path 调用
 *      scripts/ocr_pages.py（CreateProcessW 调 python）逐页解析（默认 API-first 视觉 OCR，
 *      扫描页失败时保留 needs_ocr 并在 notes 输出原因，不调用离线引擎）；
 *      脚本缺失/失败回退 ingested_files.extracted_text 单页并在 notes 记录；
 *   3. 页面文本持久化到 case_review_pages；
 *   4. 以 pages + 带 [[p:N]] 标记的拼接 content 组装增强输入，调用 CaseReviewRun；
 *   5. finding 的 locations 由 case_review 页面定位给出；结果附加 job_id/pages 统计；
 *   6. 写审计 CASE_REVIEW_JOB。
 */
#define _CRT_SECURE_NO_WARNINGS
#include "ocr_review.h"
#include "case_review.h"
#include "cJSON.h"
#include "db.h"
#ifdef XIZHAO_OHOS
#include "xz_ocr.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <windows.h>

#define OJ_MAX_PAGES_PER_DOC 200
#define OJ_MAX_DOCS 200
#define OJ_MAX_OUT_BYTES (32u * 1024u * 1024u)
/* API-first 视觉 OCR 逐页串行（单页最长约 60s），放宽整篇脚本超时避免多扫描页被误杀 */
#define OJ_TIMEOUT_SEC 300

static char* OjDup(const char* s) {
    size_t n;
    char* p;
    if (!s) s = "";
    n = strlen(s);
    p = (char*)malloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

static void OjCopy(char* dst, size_t cap, const char* src) {
    if (!dst || cap == 0) return;
    if (!src) src = "";
    strncpy(dst, src, cap - 1);
    dst[cap - 1] = 0;
}

static int OjFileExistsW(const wchar_t* p) {
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static void OjQuoteArgW(const wchar_t* in, wchar_t* out, int cap) {
    int j = 0;
    j += _snwprintf(out + j, cap - j, L"\"");
    while (*in && j < cap - 4) {
        if (*in == L'"') j += _snwprintf(out + j, cap - j, L"\\\"");
        else out[j++] = *in;
        in++;
    }
    if (j < cap - 2) { out[j++] = L'"'; out[j] = 0; }
    else if (cap > 0) out[cap - 1] = 0;
}

static int OjFindPythonExe(wchar_t* out, int cap) {
    wchar_t exedir[MAX_PATH] = { 0 };
    wchar_t* sl;
    wchar_t cand[MAX_PATH + 64];
    GetModuleFileNameW(NULL, exedir, MAX_PATH);
    sl = wcsrchr(exedir, L'\\');
    if (sl) sl[1] = 0;
    _snwprintf(cand, MAX_PATH + 64, L"%spython\\python.exe", exedir);
    cand[MAX_PATH + 63] = 0;
    if (OjFileExistsW(cand)) {
        wcsncpy(out, cand, (size_t)cap - 1);
        out[cap - 1] = 0;
        return 1;
    }
    wcsncpy(out, L"python", (size_t)cap - 1);
    out[cap - 1] = 0;
    return 1;
}

static int OjFindScript(wchar_t* out, int cap) {
    wchar_t exedir[MAX_PATH] = { 0 };
    wchar_t* sl;
    wchar_t cand[MAX_PATH * 2];
    char env[1024];
    DWORD n;
    n = GetEnvironmentVariableA("OCR_PAGES_SCRIPT", env, sizeof(env));
    if (n > 0 && n < sizeof(env)) {
        char* w = U82W_Alloc(env);
        if (w) {
            wchar_t* ww = (wchar_t*)w;
            if (OjFileExistsW(ww)) {
                wcsncpy(out, ww, (size_t)cap - 1);
                out[cap - 1] = 0;
                free(w);
                return 1;
            }
            free(w);
        }
    }
    GetModuleFileNameW(NULL, exedir, MAX_PATH);
    sl = wcsrchr(exedir, L'\\');
    if (sl) sl[1] = 0;
    {
        const wchar_t* rels[] = {
            L"scripts\\ocr_pages.py",
            L"..\\scripts\\ocr_pages.py",
            L"..\\c_app\\scripts\\ocr_pages.py",
            L"ocr_pages.py"
        };
        int i;
        for (i = 0; i < 4; i++) {
            _snwprintf(cand, sizeof(cand) / sizeof(cand[0]), L"%s%s", exedir, rels[i]);
            cand[(sizeof(cand) / sizeof(cand[0])) - 1] = 0;
            if (OjFileExistsW(cand)) {
                wcsncpy(out, cand, (size_t)cap - 1);
                out[cap - 1] = 0;
                return 1;
            }
        }
    }
    {
        /* 开发/测试环境：当前工作目录下的 scripts\ocr_pages.py */
        wchar_t cwd[MAX_PATH] = { 0 };
        const wchar_t* crels[] = { L"scripts\\ocr_pages.py", L"ocr_pages.py" };
        int i;
        if (GetCurrentDirectoryW(MAX_PATH, cwd)) {
            for (i = 0; i < 2; i++) {
                _snwprintf(cand, sizeof(cand) / sizeof(cand[0]), L"%s\\%s", cwd, crels[i]);
                cand[(sizeof(cand) / sizeof(cand[0])) - 1] = 0;
                if (OjFileExistsW(cand)) {
                    wcsncpy(out, cand, (size_t)cap - 1);
                    out[cap - 1] = 0;
                    return 1;
                }
            }
        }
    }
    out[0] = 0;
    return 0;
}

static char* OjReadFileW(const wchar_t* path, size_t maxBytes, size_t* outn) {
    HANDLE f;
    LARGE_INTEGER sz;
    size_t n;
    char* buf;
    DWORD got = 0, total = 0;
    if (outn) *outn = 0;
    f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return NULL;
    if (!GetFileSizeEx(f, &sz) || sz.QuadPart < 0 || (unsigned long long)sz.QuadPart > maxBytes) {
        CloseHandle(f);
        return NULL;
    }
    n = (size_t)sz.QuadPart;
    buf = (char*)malloc(n + 1);
    if (!buf) { CloseHandle(f); return NULL; }
    while (total < n) {
        DWORD chunk = (DWORD)((n - total) > 65536 ? 65536 : (n - total));
        if (!ReadFile(f, buf + total, chunk, &got, NULL) || got == 0) break;
        total += got;
    }
    CloseHandle(f);
    buf[total] = 0;
    if (outn) *outn = total;
    return buf;
}

/* 调 python scripts/ocr_pages.py <path> <out>，返回解析后的 JSON（调用方 cJSON_Delete），失败 NULL */
static cJSON* OjRunPagesScript(const char* job_id, const char* file_path, char* err, size_t ecap) {
    wchar_t pyExe[MAX_PATH + 64];
    wchar_t script[MAX_PATH * 2];
    wchar_t* wpath = NULL;
    wchar_t qPy[MAX_PATH * 2 + 32], qScript[MAX_PATH * 4 + 16], qPath[MAX_PATH * 4 + 16], qOut[MAX_PATH * 2 + 32];
    wchar_t tmpDir[MAX_PATH + 8];
    wchar_t outW[MAX_PATH * 2 + 64];
    wchar_t cmd[MAX_PATH * 8 + 256];
    char outU8[MAX_PATH * 4] = "";
    char* outWideU8 = NULL;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    DWORD start, waitMs;
    int exited = 0;
    char* txt = NULL;
    size_t txtLen = 0;
    cJSON* parsed = NULL;
    err[0] = 0;

#ifdef XIZHAO_OHOS
    /* 鸿蒙端无 Python：直接调用原生 C 实现（等价 scripts/ocr_pages.py 默认 api 策略） */
    (void)job_id;
    {
        char* js = XzOcrPagesJson(file_path, NULL);
        if (!js) { OjCopy(err, ecap, "原生 OCR 解析失败"); return NULL; }
        parsed = cJSON_Parse(js);
        free(js);
        if (!parsed) { OjCopy(err, ecap, "ocr_pages 输出不是合法 JSON"); return NULL; }
        return parsed;
    }
#else
    if (!OjFindPythonExe(pyExe, MAX_PATH + 64)) { OjCopy(err, ecap, "未找到 python"); return NULL; }
    if (!OjFindScript(script, MAX_PATH * 2)) { OjCopy(err, ecap, "未找到 scripts/ocr_pages.py"); return NULL; }
    wpath = (wchar_t*)U82W_Alloc(file_path);
    if (!wpath) { OjCopy(err, ecap, "路径编码失败"); return NULL; }
    if (!OjFileExistsW(wpath)) {
        OjCopy(err, ecap, "本地文件不存在");
        free(wpath);
        return NULL;
    }
    if (!GetTempPathW(MAX_PATH, tmpDir)) wcscpy(tmpDir, L".\\");
    {
        wchar_t jidw[128];
        MultiByteToWideChar(CP_UTF8, 0, job_id ? job_id : "job", -1, jidw, 128);
        jidw[127] = 0;
        _snwprintf(outW, sizeof(outW) / sizeof(outW[0]), L"%sxizhao_ocr_%s.json", tmpDir, jidw);
        outW[(sizeof(outW) / sizeof(outW[0])) - 1] = 0;
    }
    DeleteFileW(outW);

    OjQuoteArgW(pyExe, qPy, (int)(sizeof(qPy) / sizeof(qPy[0])));
    OjQuoteArgW(script, qScript, (int)(sizeof(qScript) / sizeof(qScript[0])));
    OjQuoteArgW(wpath, qPath, (int)(sizeof(qPath) / sizeof(qPath[0])));
    OjQuoteArgW(outW, qOut, (int)(sizeof(qOut) / sizeof(qOut[0])));
    _snwprintf(cmd, sizeof(cmd) / sizeof(cmd[0]), L"%s %s %s --out %s", qPy, qScript, qPath, qOut);
    cmd[(sizeof(cmd) / sizeof(cmd[0])) - 1] = 0;

    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    memset(&pi, 0, sizeof(pi));
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        _snprintf(err, ecap, "无法启动 python（CreateProcessW 失败，错误码 %lu）", (unsigned long)GetLastError());
        free(wpath);
        return NULL;
    }
    free(wpath);
    start = GetTickCount();
    waitMs = (DWORD)OJ_TIMEOUT_SEC * 1000u;
    while (1) {
        DWORD wr = WaitForSingleObject(pi.hProcess, 50);
        if (wr == WAIT_OBJECT_0) { exited = 1; break; }
        if (GetTickCount() - start > waitMs) break;
    }
    if (!exited) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        DeleteFileW(outW);
        _snprintf(err, ecap, "ocr_pages.py 执行超时（%d 秒）", OJ_TIMEOUT_SEC);
        return NULL;
    }
    {
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        if (code != 0) {
            DeleteFileW(outW);
            _snprintf(err, ecap, "ocr_pages.py 退出码 %lu", (unsigned long)code);
            return NULL;
        }
    }
    txt = OjReadFileW(outW, OJ_MAX_OUT_BYTES, &txtLen);
    DeleteFileW(outW);
    if (!txt) {
        OjCopy(err, ecap, "读取 ocr_pages.py 输出失败");
        return NULL;
    }
    parsed = cJSON_Parse(txt);
    free(txt);
    if (!parsed) {
        OjCopy(err, ecap, "ocr_pages.py 输出不是合法 JSON");
        return NULL;
    }
    (void)outU8; (void)outWideU8;
    return parsed;
#endif
}

/* ---- 文档收集结构 --------------------------------------------------------- */

typedef struct {
    char* id;
    char* type;
    char* title;
    char* status;
    char* created_at;
    char* content;
    char* path;
    char* extracted;
    char* doc_ref;
    char* doc_name;
    int from_ingest;
    int file_used;
} OjDoc;

static void OjDocFree(OjDoc* d) {
    free(d->id); free(d->type); free(d->title); free(d->status); free(d->created_at);
    free(d->content); free(d->path); free(d->extracted); free(d->doc_ref); free(d->doc_name);
    memset(d, 0, sizeof(*d));
}

static void OjDocAdd(OjDoc** arr, int* n, int* cap, OjDoc* d) {
    if (*n >= *cap) {
        int nc = *cap ? *cap * 2 : 16;
        OjDoc* nb = (OjDoc*)realloc(*arr, (size_t)nc * sizeof(OjDoc));
        if (!nb) return;
        *arr = nb;
        *cap = nc;
    }
    (*arr)[(*n)++] = *d;
}

/* ---- 表结构 -------------------------------------------------------------- */

void OcrReviewEnsureTables(void) {
    if (!g_db) return;
    DbRun("CREATE TABLE IF NOT EXISTS case_review_jobs("
          "id TEXT PRIMARY KEY, case_id TEXT, status TEXT, stage TEXT, "
          "total_docs INTEGER DEFAULT 0, done_docs INTEGER DEFAULT 0, "
          "total_pages INTEGER DEFAULT 0, done_pages INTEGER DEFAULT 0, "
          "result_json TEXT, error TEXT, created_at TEXT, started_at TEXT, finished_at TEXT)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS case_review_pages("
          "job_id TEXT, doc_ref TEXT, doc_name TEXT, page_no INTEGER, text TEXT, "
          "method TEXT, conf REAL, created_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_cr_pages_job ON case_review_pages(job_id)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_cr_jobs_case ON case_review_jobs(case_id)", NULL, 0);
}

static char* OjFailJson(const char* job_id, const char* status, const char* error) {
    cJSON* o = cJSON_CreateObject();
    char* s;
    cJSON_AddBoolToObject(o, "ok", 0);
    if (job_id && job_id[0]) cJSON_AddStringToObject(o, "job_id", job_id);
    if (status && status[0]) {
        cJSON_AddStringToObject(o, "status", status);
        cJSON_AddStringToObject(o, "message", error ? error : "失败");
    }
    cJSON_AddStringToObject(o, "error", error ? error : "失败");
    s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s;
}

static void OjJobUpdate(const char* job_id, const char* status, const char* stage,
                        int total_docs, int done_docs, int total_pages, int done_pages,
                        const char* error, int set_finished) {
    char td[16], dd[16], tp[16], dp[16];
    char now[32];
    const char* ps[9];
    if (!job_id || !job_id[0]) return;
    _snprintf(td, sizeof(td), "%d", total_docs < 0 ? 0 : total_docs);
    _snprintf(dd, sizeof(dd), "%d", done_docs < 0 ? 0 : done_docs);
    _snprintf(tp, sizeof(tp), "%d", total_pages < 0 ? 0 : total_pages);
    _snprintf(dp, sizeof(dp), "%d", done_pages < 0 ? 0 : done_pages);
    NowStr(now, sizeof(now));
    if (set_finished) {
        ps[0] = status ? status : "";
        ps[1] = stage ? stage : "";
        ps[2] = td; ps[3] = dd; ps[4] = tp; ps[5] = dp;
        ps[6] = error ? error : "";
        ps[7] = now;
        ps[8] = job_id;
        DbRun("UPDATE case_review_jobs SET status=?,stage=?,total_docs=?,done_docs=?,total_pages=?,"
              "done_pages=?,error=?,finished_at=? WHERE id=?", ps, 9);
    } else {
        ps[0] = status ? status : "";
        ps[1] = stage ? stage : "";
        ps[2] = td; ps[3] = dd; ps[4] = tp; ps[5] = dp;
        ps[6] = job_id;
        DbRun("UPDATE case_review_jobs SET status=?,stage=?,total_docs=?,done_docs=?,total_pages=?,"
              "done_pages=? WHERE id=?", ps, 7);
    }
}

/* 从数据库收集审查输入基础字段（case/evidences/deadlines/measures/persons/meetings/utterances） */
static cJSON* OjGatherBase(const char* cid) {
    cJSON* root = cJSON_CreateObject();
    sqlite3_stmt* st = NULL;
    if (!root) return NULL;
    DbLock();
    {
        cJSON* cobj = cJSON_CreateObject();
        if (S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(case_no,''),COALESCE(type,''),COALESCE(title,''),"
                               "COALESCE(status,''),COALESCE(summary,''),COALESCE(occurred_at,''),COALESCE(owner,'') "
                               "FROM cases WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                const char* ks[8] = { "id","case_no","type","title","status","summary","occurred_at","owner" };
                int i;
                for (i = 0; i < 8; i++) {
                    const char* v = (const char*)S.column_text(st, i);
                    cJSON_AddStringToObject(cobj, ks[i], v ? v : "");
                }
            }
            S.finalize(st);
        }
        cJSON_AddItemToObject(root, "case", cobj);
    }
    {
        cJSON* arr = cJSON_CreateArray();
        if (S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(code,''),COALESCE(type,''),COALESCE(status,''),"
                               "COALESCE(hash,''),COALESCE(description,''),COALESCE(collected_at,'') "
                               "FROM evidence WHERE case_id=?", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                const char* ks[7] = { "id","code","type","status","hash","description","collected_at" };
                int i;
                for (i = 0; i < 7; i++) {
                    const char* v = (const char*)S.column_text(st, i);
                    cJSON_AddStringToObject(o, ks[i], v ? v : "");
                }
                {
                    const char* eid = (const char*)S.column_text(st, 0);
                    sqlite3_stmt* cs = NULL;
                    cJSON* cust = cJSON_CreateArray();
                    if (eid && eid[0] &&
                        S.prepare_v2(g_db, "SELECT COALESCE(action,''),COALESCE(at,'') FROM evidence_custody "
                                           "WHERE evidence_id=? ORDER BY rowid", -1, &cs, NULL) == SQLITE_OK) {
                        S.bind_text(cs, 1, eid, -1, SQLITE_TRANSIENT);
                        while (S.step(cs) == SQLITE_ROW) {
                            cJSON* co = cJSON_CreateObject();
                            const char* v0 = (const char*)S.column_text(cs, 0);
                            const char* v1 = (const char*)S.column_text(cs, 1);
                            cJSON_AddStringToObject(co, "status", v0 ? v0 : "");
                            cJSON_AddStringToObject(co, "time", v1 ? v1 : "");
                            cJSON_AddItemToArray(cust, co);
                        }
                        S.finalize(cs);
                    }
                    if (cJSON_GetArraySize(cust) > 0) cJSON_AddItemToObject(o, "custody", cust);
                    else cJSON_Delete(cust);
                }
                cJSON_AddItemToArray(arr, o);
            }
            S.finalize(st);
        }
        cJSON_AddItemToObject(root, "evidences", arr);
    }
    {
        cJSON* arr = cJSON_CreateArray();
        if (S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(node_type,''),COALESCE(due_at,''),"
                               "COALESCE(status,''),COALESCE(legal_basis,'') FROM deadlines WHERE case_id=?",
                         -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                const char* ks[5] = { "id","node_type","due_at","status","legal_basis" };
                int i;
                for (i = 0; i < 5; i++) {
                    const char* v = (const char*)S.column_text(st, i);
                    cJSON_AddStringToObject(o, ks[i], v ? v : "");
                }
                cJSON_AddItemToArray(arr, o);
            }
            S.finalize(st);
        }
        cJSON_AddItemToObject(root, "deadlines", arr);
    }
    {
        cJSON* arr = cJSON_CreateArray();
        if (S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(type,''),COALESCE(status,''),COALESCE(start_at,'') "
                               "FROM measures WHERE case_id=?", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                const char* ks[4] = { "id","type","status","start_at" };
                int i;
                for (i = 0; i < 4; i++) {
                    const char* v = (const char*)S.column_text(st, i);
                    cJSON_AddStringToObject(o, ks[i], v ? v : "");
                }
                cJSON_AddItemToArray(arr, o);
            }
            S.finalize(st);
        }
        cJSON_AddItemToObject(root, "measures", arr);
    }
    {
        cJSON* arr = cJSON_CreateArray();
        if (S.prepare_v2(g_db, "SELECT COALESCE(p.id,''),COALESCE(p.name,''),COALESCE(cp.role,'') "
                               "FROM case_persons cp LEFT JOIN persons p ON p.id=cp.person_id WHERE cp.case_id=?",
                         -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                const char* ks[3] = { "id","name","role" };
                int i;
                for (i = 0; i < 3; i++) {
                    const char* v = (const char*)S.column_text(st, i);
                    cJSON_AddStringToObject(o, ks[i], v ? v : "");
                }
                cJSON_AddItemToArray(arr, o);
            }
            S.finalize(st);
        }
        cJSON_AddItemToObject(root, "persons", arr);
    }
    {
        cJSON* arr = cJSON_CreateArray();
        if (S.prepare_v2(g_db, "SELECT m.id,COALESCE(m.title,''),COALESCE(mn.id,''),COALESCE(mn.overview,''),"
                               "COALESCE(mn.actions,'') FROM meetings m LEFT JOIN minutes mn ON mn.meeting_id=m.id "
                               "WHERE m.case_id=?", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                const char* v0 = (const char*)S.column_text(st, 0);
                const char* v1 = (const char*)S.column_text(st, 1);
                const char* ov = (const char*)S.column_text(st, 3);
                const char* ac = (const char*)S.column_text(st, 4);
                cJSON* act = ac && ac[0] ? cJSON_Parse(ac) : NULL;
                cJSON_AddStringToObject(o, "id", v0 ? v0 : "");
                cJSON_AddStringToObject(o, "meeting_id", v0 ? v0 : "");
                cJSON_AddStringToObject(o, "title", v1 ? v1 : "");
                cJSON_AddStringToObject(o, "minutes_overview", ov ? ov : "");
                if (act && !cJSON_IsArray(act)) { cJSON_Delete(act); act = NULL; }
                cJSON_AddItemToObject(o, "actions", act ? act : cJSON_CreateArray());
                cJSON_AddItemToArray(arr, o);
            }
            S.finalize(st);
        }
        cJSON_AddItemToObject(root, "meetings", arr);
    }
    {
        cJSON* arr = cJSON_CreateArray();
        if (S.prepare_v2(g_db, "SELECT COALESCE(u.meeting_id,''),COALESCE(u.text,'') FROM utterances u "
                               "JOIN meetings m ON m.id=u.meeting_id WHERE m.case_id=? ORDER BY u.ms LIMIT 2000",
                         -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                const char* v0 = (const char*)S.column_text(st, 0);
                const char* v1 = (const char*)S.column_text(st, 1);
                cJSON_AddStringToObject(o, "meeting_id", v0 ? v0 : "");
                cJSON_AddStringToObject(o, "text", v1 ? v1 : "");
                cJSON_AddItemToArray(arr, o);
            }
            S.finalize(st);
        }
        cJSON_AddItemToObject(root, "utterances", arr);
    }
    DbUnlock();
    return root;
}

/* 收集 documents 表 + ingested_files 表的文档 */
static OjDoc* OjCollectDocs(const char* cid, int* out_n, int* out_cap) {
    OjDoc* docs = NULL;
    int n = 0, cap = 0;
    int ing_n = 0;
    sqlite3_stmt* st = NULL;
    DbLock();
    if (S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(type,''),COALESCE(title,''),COALESCE(status,''),"
                           "COALESCE(content,''),COALESCE(created_at,'') FROM documents WHERE case_id=?",
                     -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            OjDoc d;
            memset(&d, 0, sizeof(d));
            d.id = OjDup((const char*)S.column_text(st, 0));
            d.type = OjDup((const char*)S.column_text(st, 1));
            d.title = OjDup((const char*)S.column_text(st, 2));
            d.status = OjDup((const char*)S.column_text(st, 3));
            d.content = OjDup((const char*)S.column_text(st, 4));
            d.created_at = OjDup((const char*)S.column_text(st, 5));
            d.path = OjDup("");
            d.extracted = OjDup("");
            d.doc_ref = OjDup(d.id);
            d.doc_name = OjDup(d.title && d.title[0] ? d.title : d.id);
            if (n >= OJ_MAX_DOCS) { OjDocFree(&d); continue; }
            OjDocAdd(&docs, &n, &cap, &d);
        }
        S.finalize(st);
    }
    /* ingested_files（作为 doc_ref="ing:<id>"；若已关联 documents 且该文书 content 为空则合并） */
    if (S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(name,''),COALESCE(path,''),COALESCE(kind,''),"
                           "COALESCE(title,''),COALESCE(extracted_text,''),COALESCE(created_at,''),"
                           "COALESCE(linked_module,''),COALESCE(linked_id,'') "
                           "FROM ingested_files WHERE case_id=? ORDER BY created_at, rowid",
                     -1, &st, NULL) == SQLITE_OK) {
        struct {
            char* id; char* name; char* path; char* kind; char* title;
            char* text; char* created; char* lmod; char* lid;
        } ings[OJ_MAX_DOCS];
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            int i;
            if (ing_n >= OJ_MAX_DOCS) break;
            for (i = 0; i < 9; i++) ((char**)&ings[ing_n])[i] = OjDup((const char*)S.column_text(st, i));
            ing_n++;
        }
        S.finalize(st);
        {
            int ii;
            for (ii = 0; ii < ing_n; ii++) {
                int merged = 0;
                int di;
                /* 合并到已存在的 documents 记录（linked_module='documents' 或 linked_id 匹配且 content 为空） */
                if (ings[ii].lid && ings[ii].lid[0]) {
                    for (di = 0; di < n; di++) {
                        if (docs[di].id && strcmp(docs[di].id, ings[ii].lid) == 0 &&
                            (!docs[di].content || !docs[di].content[0]) &&
                            (!ings[ii].lmod || !ings[ii].lmod[0] || strcmp(ings[ii].lmod, "documents") == 0)) {
                            free(docs[di].path); docs[di].path = OjDup(ings[ii].path);
                            free(docs[di].extracted); docs[di].extracted = OjDup(ings[ii].text);
                            docs[di].file_used = 1;
                            merged = 1;
                            break;
                        }
                    }
                }
                if (!merged && n < OJ_MAX_DOCS) {
                    OjDoc d;
                    char ref[200];
                    memset(&d, 0, sizeof(d));
                    _snprintf(ref, sizeof(ref), "ing:%s", ings[ii].id ? ings[ii].id : "");
                    d.id = OjDup(ref);
                    d.doc_ref = OjDup(ref);
                    d.type = OjDup(ings[ii].kind);
                    d.title = OjDup(ings[ii].title && ings[ii].title[0] ? ings[ii].title : ings[ii].name);
                    d.status = OjDup("");
                    d.created_at = OjDup(ings[ii].created);
                    d.content = OjDup("");
                    d.path = OjDup(ings[ii].path);
                    d.extracted = OjDup(ings[ii].text);
                    d.doc_name = OjDup(d.title && d.title[0] ? d.title : (ings[ii].name ? ings[ii].name : ref));
                    d.from_ingest = 1;
                    OjDocAdd(&docs, &n, &cap, &d);
                }
                free(ings[ii].id); free(ings[ii].name); free(ings[ii].path); free(ings[ii].kind);
                free(ings[ii].title); free(ings[ii].text); free(ings[ii].created);
                free(ings[ii].lmod); free(ings[ii].lid);
            }
        }
    }
    DbUnlock();
    *out_n = n;
    *out_cap = cap;
    return docs;
}

/* 把脚本 pages 复制进结果 pages 数组（限制页数与字段） */
static void OjCopyScriptPages(cJSON* src_pages, cJSON* dst_pages, int* truncated, int* needs_ocr_cnt, int* needs_vision_cnt) {
    cJSON* pg;
    int idx = 0;
    cJSON_ArrayForEach(pg, src_pages) {
        cJSON* o;
        int pno = idx + 1;
        if (idx >= OJ_MAX_PAGES_PER_DOC) { *truncated = 1; break; }
        if (!pg || !cJSON_IsObject(pg)) continue;
        o = cJSON_CreateObject();
        {
            cJSON* pn = cJSON_GetObjectItemCaseSensitive(pg, "page_no");
            cJSON* tx = cJSON_GetObjectItemCaseSensitive(pg, "text");
            cJSON* mt = cJSON_GetObjectItemCaseSensitive(pg, "method");
            cJSON* cf = cJSON_GetObjectItemCaseSensitive(pg, "conf");
            cJSON* no = cJSON_GetObjectItemCaseSensitive(pg, "needs_ocr");
            cJSON* nv = cJSON_GetObjectItemCaseSensitive(pg, "needs_vision");
            if (pn && cJSON_IsNumber(pn) && pn->valueint > 0) pno = pn->valueint;
            cJSON_AddNumberToObject(o, "page_no", pno);
            cJSON_AddStringToObject(o, "text", (tx && cJSON_IsString(tx) && tx->valuestring) ? tx->valuestring : "");
            cJSON_AddStringToObject(o, "method", (mt && cJSON_IsString(mt) && mt->valuestring) ? mt->valuestring : "unknown");
            if (cf && cJSON_IsNumber(cf)) cJSON_AddNumberToObject(o, "conf", cf->valuedouble);
            if (no && cJSON_IsTrue(no)) { cJSON_AddBoolToObject(o, "needs_ocr", 1); (*needs_ocr_cnt)++; }
            if (nv && cJSON_IsTrue(nv)) { cJSON_AddBoolToObject(o, "needs_vision", 1); (*needs_vision_cnt)++; }
            {
                cJSON* nt = cJSON_GetObjectItemCaseSensitive(pg, "notes");
                if (nt && cJSON_IsString(nt) && nt->valuestring && nt->valuestring[0])
                    cJSON_AddStringToObject(o, "notes", nt->valuestring);
            }
        }
        cJSON_AddItemToArray(dst_pages, o);
        idx++;
    }
}

static void OjAddNote(cJSON* notes, const char* s) {
    if (!notes || !s || !*s) return;
    cJSON_AddItemToArray(notes, cJSON_CreateString(s));
}

/* 生成带 [[p:N]] 标记的拼接 content */
static char* OjJoinContent(cJSON* pages) {
    size_t cap = 256, len = 0;
    char* buf = (char*)malloc(cap);
    cJSON* pg;
    if (!buf) return NULL;
    buf[0] = 0;
    cJSON_ArrayForEach(pg, pages) {
        char marker[32];
        cJSON* pn = cJSON_GetObjectItemCaseSensitive(pg, "page_no");
        cJSON* tx = cJSON_GetObjectItemCaseSensitive(pg, "text");
        const char* t = (tx && cJSON_IsString(tx) && tx->valuestring) ? tx->valuestring : "";
        int pno = (pn && cJSON_IsNumber(pn)) ? pn->valueint : 1;
        size_t ml, tl;
        _snprintf(marker, sizeof(marker), "[[p:%d]]\n", pno);
        ml = strlen(marker);
        tl = strlen(t);
        while (len + ml + tl + 4 > cap) {
            cap *= 2;
            if (cap > 8u * 1024u * 1024u) break;
            {
                char* nb = (char*)realloc(buf, cap);
                if (!nb) break;
                buf = nb;
            }
        }
        if (len + ml + tl + 4 <= cap) {
            memcpy(buf + len, marker, ml); len += ml;
            memcpy(buf + len, t, tl); len += tl;
            buf[len++] = '\n';
            buf[len] = 0;
        }
    }
    return buf;
}

static cJSON* OjJobRowJson(const char* job_id, int* found) {
    cJSON* j = NULL;
    sqlite3_stmt* st = NULL;
    *found = 0;
    DbLock();
    if (S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(case_id,''),COALESCE(status,''),COALESCE(stage,''),"
                           "COALESCE(total_docs,0),COALESCE(done_docs,0),COALESCE(total_pages,0),"
                           "COALESCE(done_pages,0),COALESCE(error,''),COALESCE(created_at,''),"
                           "COALESCE(started_at,''),COALESCE(finished_at,'') "
                           "FROM case_review_jobs WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, job_id ? job_id : "", -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            j = cJSON_CreateObject();
            cJSON_AddStringToObject(j, "id", (const char*)S.column_text(st, 0));
            cJSON_AddStringToObject(j, "case_id", (const char*)S.column_text(st, 1));
            cJSON_AddStringToObject(j, "status", (const char*)S.column_text(st, 2));
            cJSON_AddStringToObject(j, "stage", (const char*)S.column_text(st, 3));
            cJSON_AddNumberToObject(j, "total_docs", S.column_int(st, 4));
            cJSON_AddNumberToObject(j, "done_docs", S.column_int(st, 5));
            cJSON_AddNumberToObject(j, "total_pages", S.column_int(st, 6));
            cJSON_AddNumberToObject(j, "done_pages", S.column_int(st, 7));
            cJSON_AddStringToObject(j, "error", (const char*)S.column_text(st, 8));
            cJSON_AddStringToObject(j, "created_at", (const char*)S.column_text(st, 9));
            cJSON_AddStringToObject(j, "started_at", (const char*)S.column_text(st, 10));
            cJSON_AddStringToObject(j, "finished_at", (const char*)S.column_text(st, 11));
            *found = 1;
        }
        S.finalize(st);
    }
    DbUnlock();
    return j;
}

/* ---- 主流程 -------------------------------------------------------------- */

int OcrReviewRun(const char* case_id, char** result_json_out) {
    char job_id[96] = "";
    char now[32];
    char err[512] = "";
    OjDoc* docs = NULL;
    int ndocs = 0, doccap = 0;
    cJSON* base = NULL;
    cJSON* review_docs = NULL;
    cJSON* pages_meta = NULL;
    cJSON* notes = NULL;
    cJSON* input = NULL;
    char* input_str = NULL;
    char* res_str = NULL;
    char* review_err = NULL;
    int total_docs = 0, done_docs = 0, total_pages = 0, done_pages = 0;
    int rc_final = -1;
    int i;

    if (result_json_out) *result_json_out = NULL;
    if (!g_db) {
        if (result_json_out) *result_json_out = OjFailJson("", "failed", "数据库未初始化");
        return -1;
    }
    if (!case_id || !*case_id) {
        if (result_json_out) *result_json_out = OjFailJson("", "failed", "缺少 case_id");
        return -1;
    }
    OcrReviewEnsureTables();
    NewId("crj", job_id, sizeof(job_id));
    NowStr(now, sizeof(now));
    {
        const char* ps[10] = { job_id, case_id, "queued", "init", "0", "0", "", now, now, "" };
        DbRun("INSERT INTO case_review_jobs(id,case_id,status,stage,total_docs,done_docs,total_pages,"
              "done_pages,result_json,error,created_at,started_at,finished_at) "
              "VALUES(?,?,?,?,?,?,0,0,'',?,?,?,?)", ps, 10);
    }
    OjJobUpdate(job_id, "parsing", "collect", 0, 0, 0, 0, "", 0);

    base = OjGatherBase(case_id);
    if (!base) {
        OjJobUpdate(job_id, "failed", "collect", 0, 0, 0, 0, "组装案件基础数据失败", 1);
        Audit("system", "CASE_REVIEW_JOB", "case", case_id, "status=failed error=组装案件基础数据失败");
        if (result_json_out) *result_json_out = OjFailJson(job_id, "failed", "组装案件基础数据失败");
        return -1;
    }

    docs = OjCollectDocs(case_id, &ndocs, &doccap);
    total_docs = ndocs;
    review_docs = cJSON_CreateArray();
    pages_meta = cJSON_CreateArray();
    notes = cJSON_CreateArray();
    if (!review_docs || !pages_meta || !notes) {
        err[0] = 0; OjCopy(err, sizeof(err), "内存分配失败");
        goto fail;
    }

    for (i = 0; i < ndocs; i++) {
        OjDoc* d = &docs[i];
        cJSON* pages = cJSON_CreateArray();
        cJSON* pmeta = cJSON_CreateObject();
        cJSON* rdoc;
        int used_script = 0;
        int needs_ocr_cnt = 0, needs_vision_cnt = 0, truncated = 0;

        cJSON_AddStringToObject(pmeta, "doc_ref", d->doc_ref ? d->doc_ref : "");
        cJSON_AddStringToObject(pmeta, "doc_name", d->doc_name ? d->doc_name : "");
        cJSON_AddStringToObject(pmeta, "title", d->title ? d->title : "");

        if (d->content && d->content[0]) {
            cJSON* pg = cJSON_CreateObject();
            cJSON_AddNumberToObject(pg, "page_no", 1);
            cJSON_AddStringToObject(pg, "text", d->content);
            cJSON_AddStringToObject(pg, "method", "text");
            cJSON_AddItemToArray(pages, pg);
        } else if (d->path && d->path[0]) {
            char serr[256] = "";
            cJSON* sj = OjRunPagesScript(job_id, d->path, serr, sizeof(serr));
            if (sj) {
                cJSON* okv = cJSON_GetObjectItemCaseSensitive(sj, "ok");
                cJSON* sp = cJSON_GetObjectItemCaseSensitive(sj, "pages");
                cJSON* sn = cJSON_GetObjectItemCaseSensitive(sj, "notes");
                if (okv && cJSON_IsTrue(okv) && sp && cJSON_IsArray(sp) && cJSON_GetArraySize(sp) > 0) {
                    OjCopyScriptPages(sp, pages, &truncated, &needs_ocr_cnt, &needs_vision_cnt);
                    used_script = 1;
                    if (truncated) {
                        char nb[256];
                        _snprintf(nb, sizeof(nb), "文档 %s 超过 %d 页上限，已截断", d->doc_ref ? d->doc_ref : "", OJ_MAX_PAGES_PER_DOC);
                        OjAddNote(notes, nb);
                    }
                    if (needs_ocr_cnt) {
                        char nb[256];
                        _snprintf(nb, sizeof(nb), "文档 %s 有 %d 页有效字符不足，已标记 needs_ocr", d->doc_ref ? d->doc_ref : "", needs_ocr_cnt);
                        OjAddNote(notes, nb);
                    }
                    if (needs_vision_cnt) {
                        char nb[256];
                        _snprintf(nb, sizeof(nb), "文档 %s 有 %d 页需要视觉/OCR（未识别，文本保持为空，不伪造）", d->doc_ref ? d->doc_ref : "", needs_vision_cnt);
                        OjAddNote(notes, nb);
                    }
                    if (sn && cJSON_IsString(sn) && sn->valuestring && sn->valuestring[0]) {
                        char nb[600];
                        _snprintf(nb, sizeof(nb), "文档 %s: %s", d->doc_ref ? d->doc_ref : "", sn->valuestring);
                        OjAddNote(notes, nb);
                    }
                } else {
                    cJSON* ev = cJSON_GetObjectItemCaseSensitive(sj, "error");
                    OjCopy(serr, sizeof(serr), (ev && cJSON_IsString(ev) && ev->valuestring) ? ev->valuestring : "解析未成功");
                }
                cJSON_Delete(sj);
            }
            if (!used_script) {
                char nb[600];
                if (d->extracted && d->extracted[0]) {
                    cJSON* pg = cJSON_CreateObject();
                    cJSON_AddNumberToObject(pg, "page_no", 1);
                    cJSON_AddStringToObject(pg, "text", d->extracted);
                    cJSON_AddStringToObject(pg, "method", "fallback_text");
                    cJSON_AddItemToArray(pages, pg);
                    _snprintf(nb, sizeof(nb), "文档 %s 页面解析失败（%s），回退使用已入库抽取文本单页", d->doc_ref ? d->doc_ref : "", serr[0] ? serr : "未知原因");
                } else {
                    cJSON* pg = cJSON_CreateObject();
                    cJSON_AddNumberToObject(pg, "page_no", 1);
                    cJSON_AddStringToObject(pg, "text", "");
                    cJSON_AddStringToObject(pg, "method", "empty");
                    cJSON_AddItemToArray(pages, pg);
                    _snprintf(nb, sizeof(nb), "文档 %s 页面解析失败（%s），且无已入库抽取文本", d->doc_ref ? d->doc_ref : "", serr[0] ? serr : "未知原因");
                }
                OjAddNote(notes, nb);
            }
        } else if (d->extracted && d->extracted[0]) {
            cJSON* pg = cJSON_CreateObject();
            cJSON_AddNumberToObject(pg, "page_no", 1);
            cJSON_AddStringToObject(pg, "text", d->extracted);
            cJSON_AddStringToObject(pg, "method", "fallback_text");
            cJSON_AddItemToArray(pages, pg);
        } else {
            cJSON* pg = cJSON_CreateObject();
            cJSON_AddNumberToObject(pg, "page_no", 1);
            cJSON_AddStringToObject(pg, "text", "");
            cJSON_AddStringToObject(pg, "method", "empty");
            cJSON_AddItemToArray(pages, pg);
        }

        /* 持久化页面文本到 case_review_pages + 统计 */
        {
            cJSON* pg;
            int pcnt = 0;
            cJSON_ArrayForEach(pg, pages) {
                cJSON* tx = cJSON_GetObjectItemCaseSensitive(pg, "text");
                cJSON* mt = cJSON_GetObjectItemCaseSensitive(pg, "method");
                cJSON* cf = cJSON_GetObjectItemCaseSensitive(pg, "conf");
                cJSON* pn = cJSON_GetObjectItemCaseSensitive(pg, "page_no");
                char pnbuf[16], cfbuf[32] = "";
                char at[32];
                const char* ps[8];
                _snprintf(pnbuf, sizeof(pnbuf), "%d", (pn && cJSON_IsNumber(pn)) ? pn->valueint : (pcnt + 1));
                if (cf && cJSON_IsNumber(cf)) _snprintf(cfbuf, sizeof(cfbuf), "%g", cf->valuedouble);
                NowStr(at, sizeof(at));
                ps[0] = job_id;
                ps[1] = d->doc_ref ? d->doc_ref : (d->id ? d->id : "");
                ps[2] = d->doc_name ? d->doc_name : "";
                ps[3] = pnbuf;
                ps[4] = (tx && cJSON_IsString(tx) && tx->valuestring) ? tx->valuestring : "";
                ps[5] = (mt && cJSON_IsString(mt) && mt->valuestring) ? mt->valuestring : "";
                ps[6] = cfbuf[0] ? cfbuf : NULL;
                ps[7] = at;
                if (cfbuf[0]) DbRun("INSERT INTO case_review_pages(job_id,doc_ref,doc_name,page_no,text,method,conf,created_at) "
                                    "VALUES(?,?,?,?,?,?,?,?)", ps, 8);
                else {
                    /* 该 SQL 只有 7 个占位符（conf 为 NULL 字面量），需重新对齐绑定参数，确保 created_at 写入 at */
                    const char* ps2[7];
                    ps2[0] = ps[0]; ps2[1] = ps[1]; ps2[2] = ps[2]; ps2[3] = ps[3];
                    ps2[4] = ps[4]; ps2[5] = ps[5]; ps2[6] = at;
                    DbRun("INSERT INTO case_review_pages(job_id,doc_ref,doc_name,page_no,text,method,conf,created_at) "
                          "VALUES(?,?,?,?,?,?,NULL,?)", ps2, 7);
                }
                pcnt++;
            }
            (void)0;
            total_pages += pcnt;
            done_pages += pcnt;
            cJSON_AddNumberToObject(pmeta, "pages", pcnt);
            cJSON_AddNumberToObject(pmeta, "needs_ocr", needs_ocr_cnt);
            cJSON_AddNumberToObject(pmeta, "needs_vision", needs_vision_cnt);
            cJSON_AddItemToArray(pages_meta, pmeta);
        }

        /* 组装审查输入中的 document 对象 */
        rdoc = cJSON_CreateObject();
        cJSON_AddStringToObject(rdoc, "id", d->doc_ref ? d->doc_ref : (d->id ? d->id : ""));
        cJSON_AddStringToObject(rdoc, "type", d->type ? d->type : "");
        cJSON_AddStringToObject(rdoc, "title", d->title ? d->title : "");
        cJSON_AddStringToObject(rdoc, "status", d->status ? d->status : "");
        cJSON_AddStringToObject(rdoc, "created_at", d->created_at ? d->created_at : "");
        {
            char* joined = OjJoinContent(pages);
            cJSON_AddStringToObject(rdoc, "content", joined ? joined : "");
            free(joined);
        }
        cJSON_AddItemToObject(rdoc, "pages", pages);
        cJSON_AddItemToArray(review_docs, rdoc);

        done_docs++;
        {
            char stg[300];
            _snprintf(stg, sizeof(stg), "parse:%s", d->doc_ref ? d->doc_ref : "");
            OjJobUpdate(job_id, "parsing", stg, total_docs, done_docs, total_pages, done_pages, "", 0);
        }
    }

    cJSON_AddItemToObject(base, "documents", review_docs);
    review_docs = NULL;

    OjJobUpdate(job_id, "review", "review", total_docs, done_docs, total_pages, done_pages, "", 0);

    input = base;
    base = NULL;
    input_str = cJSON_PrintUnformatted(input);
    cJSON_Delete(input);
    input = NULL; /* 已释放，避免失败路径重复删除 */
    if (!input_str) {
        OjCopy(err, sizeof(err), "组装审查输入失败");
        goto fail;
    }
    if (CaseReviewRun(input_str, &res_str, &review_err) != 0 || !res_str) {
        _snprintf(err, sizeof(err), "六维审查失败：%s", review_err ? review_err : "未知错误");
        free(review_err);
        free(input_str);
        goto fail;
    }
    free(review_err);
    free(input_str);

    /* 结果附加 job_id / pages 统计 / notes */
    {
        cJSON* res = cJSON_Parse(res_str);
        free(res_str);
        res_str = NULL;
        if (!res) {
            OjCopy(err, sizeof(err), "审查结果 JSON 解析失败");
            goto fail;
        }
        cJSON_AddStringToObject(res, "job_id", job_id);
        cJSON_AddStringToObject(res, "case_id", case_id);
        {
            cJSON* pobj = cJSON_CreateObject();
            cJSON_AddNumberToObject(pobj, "total_pages", total_pages);
            cJSON_AddNumberToObject(pobj, "done_pages", done_pages);
            cJSON_AddNumberToObject(pobj, "total_docs", total_docs);
            cJSON_AddNumberToObject(pobj, "done_docs", done_docs);
            cJSON_AddItemToObject(pobj, "documents", pages_meta);
            pages_meta = NULL;
            cJSON_AddItemToObject(pobj, "notes", notes);
            notes = NULL;
            cJSON_AddItemToObject(res, "pages", pobj);
        }
        res_str = cJSON_PrintUnformatted(res);
        cJSON_Delete(res);
    }
    if (!res_str) {
        OjCopy(err, sizeof(err), "审查结果序列化失败");
        goto fail;
    }

    {
        cJSON* pj = NULL;
        char at[32];
        NowStr(at, sizeof(at));
        pj = cJSON_Parse(res_str);
        if (pj) {
            char* rj = cJSON_PrintUnformatted(pj);
            const char* ps[10];
            char tdb[16], ddb[16], tpb[16], dpb[16];
            _snprintf(tdb, sizeof(tdb), "%d", total_docs);
            _snprintf(ddb, sizeof(ddb), "%d", done_docs);
            _snprintf(tpb, sizeof(tpb), "%d", total_pages);
            _snprintf(dpb, sizeof(dpb), "%d", done_pages);
            ps[0] = "done"; ps[1] = "done"; ps[2] = tdb; ps[3] = ddb; ps[4] = tpb; ps[5] = dpb;
            ps[6] = rj ? rj : res_str; ps[7] = ""; ps[8] = at; ps[9] = job_id;
            DbRun("UPDATE case_review_jobs SET status=?,stage=?,total_docs=?,done_docs=?,total_pages=?,"
                  "done_pages=?,result_json=?,error=?,finished_at=? WHERE id=?", ps, 10);
            free(rj);
            cJSON_Delete(pj);
        }
    }
    {
        char detail[300];
        _snprintf(detail, sizeof(detail), "job_id=%s docs=%d pages=%d", job_id, total_docs, total_pages);
        Audit("system", "CASE_REVIEW_JOB", "case", case_id, detail);
    }

    for (i = 0; i < ndocs; i++) OjDocFree(&docs[i]);
    free(docs);
    if (result_json_out) *result_json_out = res_str;
    else free(res_str);
    return 0;

fail:
    if (result_json_out) *result_json_out = OjFailJson(job_id, "failed", err[0] ? err : "审查失败");
    if (res_str) free(res_str);
    if (base) cJSON_Delete(base);
    if (review_docs) cJSON_Delete(review_docs);
    if (pages_meta) cJSON_Delete(pages_meta);
    if (notes) cJSON_Delete(notes);
    if (input && input != base) cJSON_Delete(input);
    if (docs) {
        for (i = 0; i < ndocs; i++) OjDocFree(&docs[i]);
        free(docs);
    }
    OjJobUpdate(job_id, "failed", "failed", total_docs, done_docs, total_pages, done_pages, err[0] ? err : "审查失败", 1);
    {
        char detail[400];
        _snprintf(detail, sizeof(detail), "job_id=%s status=failed error=%s", job_id, err[0] ? err : "审查失败");
        Audit("system", "CASE_REVIEW_JOB", "case", case_id, detail);
    }
    rc_final = -1;
    return rc_final;
}

/* ---- 状态 / 结果 / 取消 --------------------------------------------------- */

char* OcrReviewStatus(const char* job_id) {
    cJSON* out;
    cJSON* job;
    int found = 0;
    char* s;
    if (!g_db) return OjFailJson(job_id, "", "数据库未初始化");
    if (!job_id || !*job_id) return OjFailJson("", "", "缺少 job_id");
    OcrReviewEnsureTables();
    job = OjJobRowJson(job_id, &found);
    if (!found || !job) {
        if (job) cJSON_Delete(job);
        return OjFailJson(job_id, "", "任务不存在");
    }
    out = cJSON_CreateObject();
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddItemToObject(out, "job", job);
    s = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    return s;
}

char* OcrReviewResult(const char* job_id) {
    int found = 0;
    cJSON* job;
    cJSON* out;
    cJSON* rj = NULL;
    char* s;
    sqlite3_stmt* st = NULL;
    if (!g_db) return OjFailJson(job_id, "", "数据库未初始化");
    if (!job_id || !*job_id) return OjFailJson("", "", "缺少 job_id");
    OcrReviewEnsureTables();
    job = OjJobRowJson(job_id, &found);
    if (!found || !job) {
        if (job) cJSON_Delete(job);
        return OjFailJson(job_id, "", "任务不存在");
    }
    {
        cJSON* status = cJSON_GetObjectItemCaseSensitive(job, "status");
        if (status && cJSON_IsString(status) && strcmp(status->valuestring, "done") == 0) {
            DbLock();
            if (S.prepare_v2(g_db, "SELECT COALESCE(result_json,'') FROM case_review_jobs WHERE id=?",
                             -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, job_id, -1, SQLITE_TRANSIENT);
                if (S.step(st) == SQLITE_ROW) {
                    const char* txt = (const char*)S.column_text(st, 0);
                    if (txt && txt[0]) rj = cJSON_Parse(txt);
                }
                S.finalize(st);
            }
            DbUnlock();
            cJSON_Delete(job);
            if (rj) {
                s = cJSON_PrintUnformatted(rj);
                cJSON_Delete(rj);
                return s;
            }
            return OjFailJson(job_id, "done", "结果缺失");
        }
    }
    out = cJSON_CreateObject();
    cJSON_AddBoolToObject(out, "ok", 0);
    cJSON_AddStringToObject(out, "job_id", job_id);
    {
        cJSON* status = cJSON_GetObjectItemCaseSensitive(job, "status");
        cJSON* error = cJSON_GetObjectItemCaseSensitive(job, "error");
        cJSON_AddStringToObject(out, "status", (status && cJSON_IsString(status)) ? status->valuestring : "unknown");
        if (error && cJSON_IsString(error) && error->valuestring[0])
            cJSON_AddStringToObject(out, "error", error->valuestring);
        cJSON_AddStringToObject(out, "message", "任务尚未完成");
    }
    cJSON_AddItemToObject(out, "job", job);
    s = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    return s;
}

char* OcrReviewCancel(const char* job_id) {
    int found = 0;
    cJSON* job;
    cJSON* out;
    char* s;
    const char* cur = "";
    if (!g_db) return OjFailJson(job_id, "", "数据库未初始化");
    if (!job_id || !*job_id) return OjFailJson("", "", "缺少 job_id");
    OcrReviewEnsureTables();
    job = OjJobRowJson(job_id, &found);
    if (!found || !job) {
        if (job) cJSON_Delete(job);
        return OjFailJson(job_id, "", "任务不存在");
    }
    {
        cJSON* status = cJSON_GetObjectItemCaseSensitive(job, "status");
        if (status && cJSON_IsString(status) && status->valuestring) cur = status->valuestring;
    }
    out = cJSON_CreateObject();
    if (strcmp(cur, "queued") == 0 || strcmp(cur, "parsing") == 0 || strcmp(cur, "review") == 0) {
        /* 同步 MVP 下若任务仍在进行，标记为 canceled（运行线程完成时会覆盖为 done） */
        char now[32];
        const char* ps[3];
        NowStr(now, sizeof(now));
        ps[0] = "canceled";
        ps[1] = now;
        ps[2] = job_id;
        DbRun("UPDATE case_review_jobs SET status='canceled',finished_at=? WHERE id=? AND status IN ('queued','parsing','review')", ps + 1, 2);
        cJSON_AddBoolToObject(out, "ok", 1);
        cJSON_AddStringToObject(out, "job_id", job_id);
        cJSON_AddStringToObject(out, "status", "canceled");
        cJSON_AddStringToObject(out, "message", "任务已取消");
    } else {
        cJSON_AddBoolToObject(out, "ok", 0);
        cJSON_AddStringToObject(out, "job_id", job_id);
        cJSON_AddStringToObject(out, "status", cur);
        cJSON_AddStringToObject(out, "message", "任务已结束，无法取消");
    }
    cJSON_Delete(job);
    s = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    return s;
}
