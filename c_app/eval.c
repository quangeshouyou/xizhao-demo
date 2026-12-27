/* eval.c - 犀照「评测与回放平台」v1 核心实现
 *
 * 详见 eval.h 的 API 与回调契约。实现要点：
 *   1. 递归扫描 golden 目录下所有 fixture.json（Win32 FindFirstFileW，UTF-8 路径转换）；
 *   2. 内置确定性 JSON 层评测（不依赖 SQLite/网络/LLM，重复运行结果一致）：
 *        - 将 fixture.tables 组装为 case_review 输入并调用 CaseReviewRun，
 *          比对 expected.review_rules / forbidden_rules / case_score_min|max；
 *        - 对转写文本执行内置 QC_* 文本规则，比对 expected.qc_alerts /
 *          forbidden_qc_alerts；
 *        - 对 inputs.agent_codes 执行内置 evidence/deadline/document JSON 分析器，
 *          比对 expected.agent_findings；
 *        - 校验 fixture.tables.agent_proposals（状态/工具/参数/结果/不变量）；
 *   3. EvalHooks.run_case 可注入真实 SQLite 运行器并按段落覆盖内置结果；
 *   4. 指标按“有实际期望值的项”计算，无数据返回 null（不是假 0）；
 *   5. 报告写入 out_file 并返回同一 JSON 字符串。
 */
#define _CRT_SECURE_NO_WARNINGS
#include "eval.h"
#include "case_review.h"
#include "cJSON.h"
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#endif

/* ================================================================== */
/* 基础工具                                                            */
/* ================================================================== */

static char* EvDup(const char* s) {
    size_t n;
    char* p;
    if (!s) s = "";
    n = strlen(s);
    p = (char*)malloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

static void EvTrim(char* s) {
    size_t n;
    char* p = s;
    if (!s) return;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) {
        s[--n] = 0;
    }
}

static int EvContains(const char* hay, const char* needle) {
    if (!hay || !needle || !*needle) return 0;
    return strstr(hay, needle) != NULL;
}

static int EvAsciiLower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

static int EvIContains(const char* hay, const char* needle) {
    size_t m, i, j;
    if (!hay || !needle || !*needle) return 0;
    m = strlen(needle);
    for (i = 0; hay[i]; i++) {
        for (j = 0; j < m; j++) {
            if (!hay[i + j]) return 0;
            if (EvAsciiLower((unsigned char)hay[i + j]) != EvAsciiLower((unsigned char)needle[j])) break;
        }
        if (j == m) return 1;
    }
    return 0;
}

static int EvEqI(const char* a, const char* b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (EvAsciiLower((unsigned char)*a) != EvAsciiLower((unsigned char)*b)) return 0;
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

static cJSON* EvGet(cJSON* obj, const char* key) {
    if (!obj || !cJSON_IsObject(obj)) return NULL;
    return cJSON_GetObjectItemCaseSensitive(obj, key);
}

/* 将任意 cJSON 标量转为去空白字符串 */
static void EvScalarStr(cJSON* v, char* buf, size_t cap) {
    if (!buf || cap == 0) return;
    buf[0] = 0;
    if (!v) return;
    if (cJSON_IsString(v) && v->valuestring) {
        snprintf(buf, cap, "%s", v->valuestring);
    } else if (cJSON_IsNumber(v)) {
        if (v->valuedouble == (double)(long long)v->valuedouble)
            snprintf(buf, cap, "%lld", (long long)v->valuedouble);
        else
            snprintf(buf, cap, "%g", v->valuedouble);
    } else if (cJSON_IsBool(v)) {
        snprintf(buf, cap, "%s", cJSON_IsTrue(v) ? "true" : "false");
    }
    EvTrim(buf);
}

static const char* EvGetS(cJSON* obj, const char* key, char* buf, size_t cap) {
    if (!buf || cap == 0) return "";
    EvScalarStr(EvGet(obj, key), buf, cap);
    return buf;
}

static int EvGetNum(cJSON* obj, const char* key, double* out) {
    cJSON* v = EvGet(obj, key);
    if (v && cJSON_IsNumber(v)) {
        if (out) *out = v->valuedouble;
        return 1;
    }
    if (v && cJSON_IsString(v) && v->valuestring && v->valuestring[0]) {
        char* end = NULL;
        double d = strtod(v->valuestring, &end);
        if (end && end != v->valuestring) {
            if (out) *out = d;
            return 1;
        }
    }
    return 0;
}

static int EvGetBool(cJSON* obj, const char* key, int def) {
    cJSON* v = EvGet(obj, key);
    if (!v) return def;
    if (cJSON_IsBool(v)) return cJSON_IsTrue(v) ? 1 : 0;
    return def;
}

static cJSON* EvTable(cJSON* tables, const char* name) {
    cJSON* a = EvGet(tables, name);
    return (a && cJSON_IsArray(a)) ? a : NULL;
}

static int EvRowForCase(cJSON* row, const char* case_id) {
    char cid[128];
    if (!case_id || !case_id[0]) return 1;
    EvGetS(row, "case_id", cid, sizeof(cid));
    if (!cid[0]) return 1;
    return strcmp(cid, case_id) == 0;
}

static void EvArrAddUniqueStr(cJSON* arr, const char* s) {
    cJSON* it;
    if (!arr || !s || !*s) return;
    cJSON_ArrayForEach(it, arr) {
        if (cJSON_IsString(it) && it->valuestring && strcmp(it->valuestring, s) == 0) return;
    }
    cJSON_AddItemToArray(arr, cJSON_CreateString(s));
}

/* ================================================================== */
/* 路径 / 文件 / 编码                                                  */
/* ================================================================== */

#ifdef _WIN32

static wchar_t* EvU8ToW(const char* s) {
    int n;
    wchar_t* w;
    if (!s) s = "";
    n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n <= 0) n = 1;
    w = (wchar_t*)malloc(sizeof(wchar_t) * (size_t)n);
    if (!w) return NULL;
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    w[n - 1] = 0;
    return w;
}

static char* EvWToU8(const wchar_t* w) {
    int n;
    char* s;
    if (!w) w = L"";
    n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (n <= 0) n = 1;
    s = (char*)malloc((size_t)n);
    if (!s) return NULL;
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
    s[n - 1] = 0;
    return s;
}

static char* EvReadFileW(const wchar_t* path) {
    FILE* f;
    long n;
    char* buf;
    if (!path) return NULL;
    f = _wfopen(path, L"rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    n = ftell(f);
    if (n < 0) { fclose(f); return NULL; }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    buf = (char*)malloc((size_t)n + 1);
    if (!buf) { fclose(f); return NULL; }
    if (n > 0 && fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        fclose(f);
        return NULL;
    }
    buf[n] = 0;
    fclose(f);
    return buf;
}

static int EvWriteFileW(const wchar_t* path, const char* data, size_t len) {
    FILE* f;
    if (!path) return -1;
    f = _wfopen(path, L"wb");
    if (!f) return -1;
    if (len > 0 && fwrite(data, 1, len, f) != len) {
        fclose(f);
        return -1;
    }
    fclose(f);
    return 0;
}

static void EvEnsureParentDirW(const wchar_t* path) {
    wchar_t buf[2600];
    int i, n;
    if (!path) return;
    n = (int)wcslen(path);
    if (n >= (int)(sizeof(buf) / sizeof(buf[0]))) return;
    wcscpy(buf, path);
    for (i = n - 1; i >= 0; i--) {
        if (buf[i] == L'\\' || buf[i] == L'/') {
            buf[i] = 0;
            break;
        }
    }
    /* 递归创建各层目录（忽略盘符段） */
    for (i = 0; buf[i]; i++) {
        if (buf[i] == L'\\' || buf[i] == L'/') {
            if (i > 0 && buf[i - 1] != L':') {
                wchar_t save = buf[i];
                buf[i] = 0;
                CreateDirectoryW(buf, NULL);
                buf[i] = save;
            }
        }
    }
    if (buf[0]) CreateDirectoryW(buf, NULL);
}

char* EvalDefaultGoldenDir(void) {
    wchar_t exe[2048];
    wchar_t full[2400];
    DWORD n = GetModuleFileNameW(NULL, exe, 2048);
    wchar_t* slash;
    if (n == 0 || n >= 2048) {
        return EvDup("eval\\golden");
    }
    exe[n] = 0;
    slash = wcsrchr(exe, L'\\');
    if (!slash) slash = wcsrchr(exe, L'/');
    if (slash) *slash = 0;
    _snwprintf(full, 2400, L"%s\\eval\\golden", exe);
    full[2399] = 0;
    return EvWToU8(full);
}

typedef struct {
    wchar_t** a;
    int n;
    int cap;
} EvWList;

static int EvWListPush(EvWList* l, const wchar_t* s) {
    if (l->n == l->cap) {
        int nc = l->cap ? l->cap * 2 : 16;
        wchar_t** na = (wchar_t**)realloc(l->a, sizeof(wchar_t*) * (size_t)nc);
        if (!na) return 0;
        l->a = na;
        l->cap = nc;
    }
    l->a[l->n] = (wchar_t*)malloc(sizeof(wchar_t) * (wcslen(s) + 1));
    if (!l->a[l->n]) return 0;
    wcscpy(l->a[l->n], s);
    l->n++;
    return 1;
}

static void EvWListFree(EvWList* l) {
    int i;
    for (i = 0; i < l->n; i++) free(l->a[i]);
    free(l->a);
    l->a = NULL;
    l->n = l->cap = 0;
}

static void EvCollectFixturesW(const wchar_t* dir, EvWList* out) {
    wchar_t pat[2400];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    if (!dir || !*dir) return;
    _snwprintf(pat, 2400, L"%s\\*", dir);
    pat[2399] = 0;
    h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        wchar_t child[2400];
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        _snwprintf(child, 2400, L"%s\\%s", dir, fd.cFileName);
        child[2399] = 0;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            EvCollectFixturesW(child, out);
        } else if (_wcsicmp(fd.cFileName, L"fixture.json") == 0) {
            EvWListPush(out, child);
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

static int EvWCmp(const void* a, const void* b) {
    const wchar_t* sa = *(const wchar_t* const*)a;
    const wchar_t* sb = *(const wchar_t* const*)b;
    return wcscmp(sa, sb);
}

static void EvCaseFolderName(const wchar_t* fixture_path, char* out, size_t cap) {
    wchar_t buf[2400];
    wchar_t* p;
    size_t n;
    out[0] = 0;
    if (!fixture_path) return;
    n = wcslen(fixture_path);
    if (n >= 2400) return;
    wcscpy(buf, fixture_path);
    p = wcsrchr(buf, L'\\');
    if (!p) p = wcsrchr(buf, L'/');
    if (!p) return;
    *p = 0;
    p = wcsrchr(buf, L'\\');
    if (!p) p = wcsrchr(buf, L'/');
    if (p) {
        char* u = EvWToU8(p + 1);
        if (u) {
            snprintf(out, cap, "%s", u);
            free(u);
        }
    }
}

static void EvParentFolderName(const wchar_t* fixture_path, char* out, size_t cap) {
    wchar_t buf[2400];
    wchar_t* p;
    size_t n;
    out[0] = 0;
    if (!fixture_path) return;
    n = wcslen(fixture_path);
    if (n >= 2400) return;
    wcscpy(buf, fixture_path);
    p = wcsrchr(buf, L'\\');
    if (p) *p = 0;
    p = wcsrchr(buf, L'\\');
    if (p) *p = 0; /* strip case_id? no: fixture path -> case dir -> category dir */
    /* 此时 buf 末段为 category? 实际：先去掉 fixture.json，再去掉 case_id 目录得 category 路径
       需保留 category 名而不是把它删掉：重新处理 */
    wcscpy(buf, fixture_path);
    p = wcsrchr(buf, L'\\'); if (!p) return; *p = 0; /* case dir */
    p = wcsrchr(buf, L'\\'); if (!p) return; *p = 0; /* category dir */
    p = wcsrchr(buf, L'\\'); if (!p) p = wcsrchr(buf, L'/');
    if (p) {
        char* u = EvWToU8(p + 1);
        if (u) {
            snprintf(out, cap, "%s", u);
            free(u);
        }
    }
}

static void EvReplaceFilenameW(const wchar_t* path, const wchar_t* name, wchar_t* out, size_t cap) {
    size_t n;
    const wchar_t* slash;
    out[0] = 0;
    if (!path) return;
    n = wcslen(path);
    if (n + wcslen(name) + 2 >= cap) return;
    wcscpy(out, path);
    slash = wcsrchr(out, L'\\');
    if (!slash) slash = wcsrchr(out, L'/');
    if (!slash) return;
    slash++;
    wcscpy((wchar_t*)slash, name);
}

#else /* !_WIN32: 仅保留最小可编译占位 */

char* EvalDefaultGoldenDir(void) { return EvDup("eval/golden"); }

#endif

/* ================================================================== */
/* 时间与状态枚举映射                                                  */
/* ================================================================== */

static int EvParseTime(const char* s_in, time_t* out) {
    char s[64];
    int Y = 0, M = 0, D = 0, h = 0, mi = 0, sec = 0, n = 0;
    struct tm tm;
    size_t i;
    if (!s_in) return 0;
    snprintf(s, sizeof(s), "%s", s_in);
    EvTrim(s);
    if (!s[0]) return 0;
    for (i = 0; s[i]; i++) {
        if (s[i] == '/') s[i] = '-';
        else if (s[i] == 'T' || s[i] == 't') s[i] = ' ';
    }
    n = sscanf(s, "%d-%d-%d %d:%d:%d", &Y, &M, &D, &h, &mi, &sec);
    if (n < 3) {
        n = sscanf(s, "%d-%d-%d %d:%d", &Y, &M, &D, &h, &mi);
        if (n < 3) return 0;
        sec = 0;
    }
    if (Y < 1900 || Y > 2200) return 0;
    if (M < 1 || M > 12 || D < 1 || D > 31) return 0;
    if (h < 0 || h > 23 || mi < 0 || mi > 59 || sec < 0 || sec > 60) return 0;
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = Y - 1900;
    tm.tm_mon = M - 1;
    tm.tm_mday = D;
    tm.tm_hour = h;
    tm.tm_min = mi;
    tm.tm_sec = sec;
    if (out) {
#ifdef _WIN32
        *out = _mkgmtime(&tm);
#else
        *out = mktime(&tm);
#endif
    }
    return 1;
}

/* 将犀照业务库中的状态枚举映射为 case_review.c 认识的中文审查词汇。
 * 映射仅作用于送给 CaseReviewRun 的输入视图；fixture 原始表数据不变。 */
static const char* EvMapCaseStatus(const char* s) {
    if (!s) return "";
    if (EvEqI(s, "ACCEPTED")) return "已受案";
    if (EvEqI(s, "FILED")) return "已立案";
    if (EvEqI(s, "INVESTIGATING")) return "侦查中";
    if (EvEqI(s, "TRANSFERRED")) return "已移送审查起诉";
    if (EvEqI(s, "CLOSED")) return "已结案";
    if (EvEqI(s, "ARCHIVED")) return "已归档";
    if (EvEqI(s, "NOT_FILED")) return "不予立案";
    if (EvEqI(s, "SUPPLEMENT")) return "退回补充侦查";
    return s;
}

static const char* EvMapEvidenceStatus(const char* s) {
    if (!s) return "";
    if (EvEqI(s, "DISCOVERED")) return "已发现";
    if (EvEqI(s, "EXTRACTED")) return "已提取";
    if (EvEqI(s, "SEALED")) return "已封存";
    if (EvEqI(s, "SUBMITTED")) return "已封存（已送检）";
    if (EvEqI(s, "TESTED")) return "已封存（鉴定完成）";
    if (EvEqI(s, "NOTIFIED")) return "已封存（已告知）";
    if (EvEqI(s, "TRANSFERRED")) return "已封存（已移送）";
    if (EvEqI(s, "ARCHIVED")) return "已封存（已归档）";
    if (EvEqI(s, "REJECTED")) return "已驳回";
    return s;
}

static const char* EvMapDocStatus(const char* s) {
    if (!s) return "";
    if (EvEqI(s, "DRAFT")) return "草稿";
    if (EvEqI(s, "REVIEW")) return "审核";
    if (EvEqI(s, "RETURNED")) return "草稿（退回）";
    if (EvEqI(s, "APPROVED")) return "审批";
    if (EvEqI(s, "SEALED")) return "签章";
    if (EvEqI(s, "SERVED")) return "已送达";
    if (EvEqI(s, "ARCHIVED")) return "归档";
    if (EvEqI(s, "CANCELLED")) return "撤销";
    return s;
}

static const char* EvMapDeadlineStatus(const char* s) {
    if (!s) return "";
    if (EvEqI(s, "PENDING") || EvEqI(s, "OPEN")) return "待办";
    if (EvEqI(s, "DONE")) return "已完成";
    return s;
}

/* ================================================================== */
/* fixture → CaseReview 输入                                           */
/* ================================================================== */

static cJSON* EvFindMinutesFor(cJSON* minutes, const char* meeting_id) {
    cJSON* m;
    cJSON* found = NULL;
    if (!minutes) return NULL;
    cJSON_ArrayForEach(m, minutes) {
        char mid[128];
        EvGetS(m, "meeting_id", mid, sizeof(mid));
        if (mid[0] && strcmp(mid, meeting_id) == 0) found = m;
    }
    return found;
}

static cJSON* EvActionsJson(cJSON* minutes_row) {
    cJSON* act;
    if (!minutes_row) return cJSON_CreateArray();
    act = EvGet(minutes_row, "actions");
    if (!act) return cJSON_CreateArray();
    if (cJSON_IsArray(act)) return cJSON_Duplicate(act, 1);
    if (cJSON_IsString(act) && act->valuestring && act->valuestring[0]) {
        cJSON* p = cJSON_Parse(act->valuestring);
        if (p && cJSON_IsArray(p)) return p;
        if (p) cJSON_Delete(p);
    }
    return cJSON_CreateArray();
}

static cJSON* EvFindCaseRow(cJSON* tables, const char* case_id) {
    cJSON* cases = EvTable(tables, "cases");
    cJSON* c;
    cJSON* first = NULL;
    if (!cases) return NULL;
    cJSON_ArrayForEach(c, cases) {
        char id[128];
        if (!first) first = c;
        EvGetS(c, "id", id, sizeof(id));
        if (case_id && case_id[0] && strcmp(id, case_id) == 0) return c;
    }
    return first;
}

static cJSON* EvBuildReviewInputObj(cJSON* fixture, char** err_out) {
    cJSON* tables;
    cJSON* root;
    cJSON* case_row;
    char case_id[160] = "";
    cJSON* arr;
    cJSON* row;

    if (err_out) *err_out = NULL;
    if (!fixture || !cJSON_IsObject(fixture)) {
        if (err_out) *err_out = EvDup("fixture 不是 JSON 对象");
        return NULL;
    }
    tables = EvGet(fixture, "tables");
    if (!tables || !cJSON_IsObject(tables)) {
        if (err_out) *err_out = EvDup("fixture 缺少 tables 对象");
        return NULL;
    }
    EvGetS(fixture, "case_id", case_id, sizeof(case_id));
    root = cJSON_CreateObject();
    if (!root) {
        if (err_out) *err_out = EvDup("内存分配失败");
        return NULL;
    }

    /* case */
    case_row = EvFindCaseRow(tables, case_id);
    if (!case_row) case_row = EvFindCaseRow(tables, NULL);
    if (case_row) {
        cJSON* co = cJSON_CreateObject();
        char buf[512];
        EvGetS(case_row, "id", buf, sizeof(buf));
        if (buf[0] && !case_id[0]) snprintf(case_id, sizeof(case_id), "%s", buf);
        cJSON_AddStringToObject(co, "id", buf);
        EvGetS(case_row, "case_no", buf, sizeof(buf)); cJSON_AddStringToObject(co, "case_no", buf);
        EvGetS(case_row, "type", buf, sizeof(buf)); cJSON_AddStringToObject(co, "type", buf);
        EvGetS(case_row, "title", buf, sizeof(buf)); cJSON_AddStringToObject(co, "title", buf);
        EvGetS(case_row, "status", buf, sizeof(buf)); cJSON_AddStringToObject(co, "status", EvMapCaseStatus(buf));
        EvGetS(case_row, "summary", buf, sizeof(buf)); cJSON_AddStringToObject(co, "summary", buf);
        EvGetS(case_row, "occurred_at", buf, sizeof(buf)); cJSON_AddStringToObject(co, "occurred_at", buf);
        EvGetS(case_row, "owner", buf, sizeof(buf)); cJSON_AddStringToObject(co, "owner", buf);
        cJSON_AddItemToObject(root, "case", co);
    }

    /* evidences */
    arr = cJSON_CreateArray();
    {
        cJSON* evs = EvTable(tables, "evidence");
        if (evs) cJSON_ArrayForEach(row, evs) {
            char buf[512];
            cJSON* o;
            cJSON* custody;
            if (!EvRowForCase(row, case_id)) continue;
            o = cJSON_CreateObject();
            EvGetS(row, "id", buf, sizeof(buf)); cJSON_AddStringToObject(o, "id", buf);
            EvGetS(row, "code", buf, sizeof(buf)); cJSON_AddStringToObject(o, "code", buf);
            EvGetS(row, "type", buf, sizeof(buf)); cJSON_AddStringToObject(o, "type", buf);
            EvGetS(row, "status", buf, sizeof(buf)); cJSON_AddStringToObject(o, "status", EvMapEvidenceStatus(buf));
            EvGetS(row, "hash", buf, sizeof(buf)); cJSON_AddStringToObject(o, "hash", buf);
            EvGetS(row, "description", buf, sizeof(buf)); cJSON_AddStringToObject(o, "description", buf);
            EvGetS(row, "source", buf, sizeof(buf)); cJSON_AddStringToObject(o, "source", buf);
            EvGetS(row, "collected_at", buf, sizeof(buf)); cJSON_AddStringToObject(o, "collected_at", buf);
            custody = EvGet(row, "custody");
            if (custody && cJSON_IsArray(custody)) cJSON_AddItemToObject(o, "custody", cJSON_Duplicate(custody, 1));
            cJSON_AddItemToArray(arr, o);
        }
    }
    cJSON_AddItemToObject(root, "evidences", arr);

    /* documents */
    arr = cJSON_CreateArray();
    {
        cJSON* docs = EvTable(tables, "documents");
        if (docs) cJSON_ArrayForEach(row, docs) {
            char buf[4096];
            cJSON* o;
            if (!EvRowForCase(row, case_id)) continue;
            o = cJSON_CreateObject();
            EvGetS(row, "id", buf, sizeof(buf)); cJSON_AddStringToObject(o, "id", buf);
            EvGetS(row, "type", buf, sizeof(buf)); cJSON_AddStringToObject(o, "type", buf);
            EvGetS(row, "title", buf, sizeof(buf)); cJSON_AddStringToObject(o, "title", buf);
            EvGetS(row, "status", buf, sizeof(buf)); cJSON_AddStringToObject(o, "status", EvMapDocStatus(buf));
            EvGetS(row, "content", buf, sizeof(buf)); cJSON_AddStringToObject(o, "content", buf);
            EvGetS(row, "created_at", buf, sizeof(buf)); cJSON_AddStringToObject(o, "created_at", buf);
            cJSON_AddItemToArray(arr, o);
        }
    }
    cJSON_AddItemToObject(root, "documents", arr);

    /* deadlines */
    arr = cJSON_CreateArray();
    {
        cJSON* dls = EvTable(tables, "deadlines");
        if (dls) cJSON_ArrayForEach(row, dls) {
            char buf[1024];
            cJSON* o;
            if (!EvRowForCase(row, case_id)) continue;
            o = cJSON_CreateObject();
            EvGetS(row, "id", buf, sizeof(buf)); cJSON_AddStringToObject(o, "id", buf);
            EvGetS(row, "node_type", buf, sizeof(buf)); cJSON_AddStringToObject(o, "node_type", buf);
            EvGetS(row, "due_at", buf, sizeof(buf)); cJSON_AddStringToObject(o, "due_at", buf);
            EvGetS(row, "status", buf, sizeof(buf)); cJSON_AddStringToObject(o, "status", EvMapDeadlineStatus(buf));
            EvGetS(row, "legal_basis", buf, sizeof(buf)); cJSON_AddStringToObject(o, "legal_basis", buf);
            EvGetS(row, "measure_id", buf, sizeof(buf)); cJSON_AddStringToObject(o, "measure_id", buf);
            cJSON_AddItemToArray(arr, o);
        }
    }
    cJSON_AddItemToObject(root, "deadlines", arr);

    /* measures */
    arr = cJSON_CreateArray();
    {
        cJSON* ms = EvTable(tables, "measures");
        if (ms) cJSON_ArrayForEach(row, ms) {
            char buf[512];
            cJSON* o;
            if (!EvRowForCase(row, case_id)) continue;
            o = cJSON_CreateObject();
            EvGetS(row, "id", buf, sizeof(buf)); cJSON_AddStringToObject(o, "id", buf);
            EvGetS(row, "type", buf, sizeof(buf)); cJSON_AddStringToObject(o, "type", buf);
            EvGetS(row, "status", buf, sizeof(buf)); cJSON_AddStringToObject(o, "status", buf);
            EvGetS(row, "start_at", buf, sizeof(buf)); cJSON_AddStringToObject(o, "start_at", buf);
            cJSON_AddItemToArray(arr, o);
        }
    }
    cJSON_AddItemToObject(root, "measures", arr);

    /* persons (case_persons join persons) */
    arr = cJSON_CreateArray();
    {
        cJSON* cps = EvTable(tables, "case_persons");
        cJSON* ppl = EvTable(tables, "persons");
        int added = 0;
        if (cps) cJSON_ArrayForEach(row, cps) {
            char pid[128], role[128], cpname[256], nm[256] = "";
            cJSON* o;
            if (!EvRowForCase(row, case_id)) continue;
            EvGetS(row, "person_id", pid, sizeof(pid));
            EvGetS(row, "role", role, sizeof(role));
            EvGetS(row, "name", cpname, sizeof(cpname));
            if (ppl) {
                cJSON* p;
                cJSON_ArrayForEach(p, ppl) {
                    char id2[128], n2[256];
                    EvGetS(p, "id", id2, sizeof(id2));
                    if (pid[0] && strcmp(id2, pid) == 0) {
                        EvGetS(p, "name", n2, sizeof(n2));
                        snprintf(nm, sizeof(nm), "%s", n2);
                        break;
                    }
                }
            }
            if (!nm[0]) snprintf(nm, sizeof(nm), "%s", cpname[0] ? cpname : pid);
            o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "id", pid[0] ? pid : "");
            cJSON_AddStringToObject(o, "name", nm);
            cJSON_AddStringToObject(o, "role", role);
            cJSON_AddItemToArray(arr, o);
            added++;
        }
        if (!added && ppl) {
            cJSON_ArrayForEach(row, ppl) {
                char id[128], nm[256], role[128];
                cJSON* o;
                EvGetS(row, "id", id, sizeof(id));
                EvGetS(row, "name", nm, sizeof(nm));
                EvGetS(row, "role", role, sizeof(role));
                o = cJSON_CreateObject();
                cJSON_AddStringToObject(o, "id", id);
                cJSON_AddStringToObject(o, "name", nm);
                cJSON_AddStringToObject(o, "role", role);
                cJSON_AddItemToArray(arr, o);
            }
        }
    }
    cJSON_AddItemToObject(root, "persons", arr);

    /* meetings + minutes */
    arr = cJSON_CreateArray();
    {
        cJSON* meets = EvTable(tables, "meetings");
        cJSON* mins = EvTable(tables, "minutes");
        if (meets) cJSON_ArrayForEach(row, meets) {
            char mid[128], title[256], ov[4096];
            cJSON* minsrow;
            cJSON* o;
            if (!EvRowForCase(row, case_id)) continue;
            EvGetS(row, "id", mid, sizeof(mid));
            EvGetS(row, "title", title, sizeof(title));
            minsrow = EvFindMinutesFor(mins, mid);
            o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "id", mid);
            cJSON_AddStringToObject(o, "meeting_id", mid);
            cJSON_AddStringToObject(o, "title", title);
            ov[0] = 0;
            if (minsrow) EvGetS(minsrow, "overview", ov, sizeof(ov));
            if (!ov[0]) EvGetS(row, "minutes_overview", ov, sizeof(ov));
            cJSON_AddStringToObject(o, "minutes_overview", ov);
            cJSON_AddItemToObject(o, "actions", EvActionsJson(minsrow));
            cJSON_AddItemToArray(arr, o);
        }
    }
    cJSON_AddItemToObject(root, "meetings", arr);

    /* utterances（属于本案会议的转写） */
    {
        cJSON* utts = EvTable(tables, "utterances");
        cJSON* meets = EvTable(tables, "meetings");
        arr = cJSON_CreateArray();
        if (utts) cJSON_ArrayForEach(row, utts) {
            char mid[128], text[4096];
            int ok = 0;
            EvGetS(row, "meeting_id", mid, sizeof(mid));
            if (meets) {
                cJSON* m;
                cJSON_ArrayForEach(m, meets) {
                    char id2[128];
                    if (!EvRowForCase(m, case_id)) continue;
                    EvGetS(m, "id", id2, sizeof(id2));
                    if (id2[0] && strcmp(id2, mid) == 0) { ok = 1; break; }
                }
            }
            if (!ok) continue;
            EvGetS(row, "text", text, sizeof(text));
            {
                cJSON* o = cJSON_CreateObject();
                cJSON_AddStringToObject(o, "meeting_id", mid);
                cJSON_AddStringToObject(o, "text", text);
                cJSON_AddItemToArray(arr, o);
            }
        }
        cJSON_AddItemToObject(root, "utterances", arr);
    }

    return root;
}

char* EvalFixtureReviewInput(const char* fixture_json) {
    cJSON* fixture;
    cJSON* input;
    char* err = NULL;
    char* printed;
    if (!fixture_json || !*fixture_json) return NULL;
    fixture = cJSON_Parse(fixture_json);
    if (!fixture) return NULL;
    input = EvBuildReviewInputObj(fixture, &err);
    cJSON_Delete(fixture);
    if (!input) {
        free(err);
        return NULL;
    }
    printed = cJSON_PrintUnformatted(input);
    cJSON_Delete(input);
    return printed;
}

/* 运行内置审查，输出 [{rule_id,severity,title,entities[],...}] 与 score */
static int EvRunBuiltinReview(cJSON* fixture, const char* case_id,
                              cJSON** rules_out, double* score_out,
                              char* errbuf, size_t errcap) {
    cJSON* input = NULL;
    char* input_str = NULL;
    char* res = NULL;
    char* err = NULL;
    cJSON* result = NULL;
    cJSON* dims;
    cJSON* rules = NULL;
    int rc;
    if (errbuf && errcap) errbuf[0] = 0;
    if (rules_out) *rules_out = NULL;
    if (score_out) *score_out = 0;
    input = EvBuildReviewInputObj(fixture, NULL);
    if (!input) {
        if (errbuf) snprintf(errbuf, errcap, "组装审查输入失败");
        return -1;
    }
    input_str = cJSON_PrintUnformatted(input);
    cJSON_Delete(input);
    if (!input_str) {
        if (errbuf) snprintf(errbuf, errcap, "审查输入序列化失败");
        return -1;
    }
    rc = CaseReviewRun(input_str, &res, &err);
    free(input_str);
    if (rc != 0 || !res) {
        if (errbuf) snprintf(errbuf, errcap, "%s", err ? err : "CaseReviewRun 失败");
        free(err);
        free(res);
        return -1;
    }
    free(err);
    result = cJSON_Parse(res);
    free(res);
    if (!result) {
        if (errbuf) snprintf(errbuf, errcap, "审查结果不是合法 JSON");
        return -1;
    }
    rules = cJSON_CreateArray();
    dims = EvGet(result, "dimensions");
    if (dims && cJSON_IsArray(dims)) {
        cJSON* dim;
        cJSON_ArrayForEach(dim, dims) {
            cJSON* findings = EvGet(dim, "findings");
            cJSON* f;
            if (!findings || !cJSON_IsArray(findings)) continue;
            cJSON_ArrayForEach(f, findings) {
                char buf[512];
                cJSON* ro = cJSON_CreateObject();
                cJSON* ents = cJSON_CreateArray();
                const char* idkeys[5] = {"evidence_ids", "document_ids", "deadline_ids", "meeting_ids", "measure_ids"};
                int k;
                EvGetS(f, "rule_id", buf, sizeof(buf)); cJSON_AddStringToObject(ro, "rule_id", buf);
                EvGetS(f, "severity", buf, sizeof(buf)); cJSON_AddStringToObject(ro, "severity", buf[0] ? buf : "info");
                EvGetS(f, "title", buf, sizeof(buf)); cJSON_AddStringToObject(ro, "title", buf);
                EvGetS(f, "detail", buf, sizeof(buf)); cJSON_AddStringToObject(ro, "detail", buf);
                EvGetS(f, "case_id", buf, sizeof(buf)); EvArrAddUniqueStr(ents, buf);
                for (k = 0; k < 5; k++) {
                    cJSON* ida = EvGet(f, idkeys[k]);
                    cJSON* it;
                    if (!ida || !cJSON_IsArray(ida)) continue;
                    cJSON_ArrayForEach(it, ida) {
                        char sbuf[256];
                        EvScalarStr(it, sbuf, sizeof(sbuf));
                        EvArrAddUniqueStr(ents, sbuf);
                    }
                }
                cJSON_AddItemToObject(ro, "entities", ents);
                cJSON_AddItemToArray(rules, ro);
            }
        }
    }
    if (score_out) EvGetNum(result, "score", score_out);
    cJSON_Delete(result);
    if (rules_out) *rules_out = rules;
    else cJSON_Delete(rules);
    return 0;
}

/* ================================================================== */
/* 内置质控规则（QC_*）                                                */
/* ================================================================== */

static const char* g_qc_notice_kws[] = {"权利", "义务", "如实回答", "如实陈述", "沉默", "律师", "告知"};
static const char* g_qc_lead_kws[] = {
    "你是不是偷了", "你是不是拿了", "你是不是干的", "是不是你干的", "你肯定", "你一定是",
    "承认吧", "对不对？", "对不对?", "你老实交代", "你老实说"
};
static const char* g_qc_coerce_kws[] = {
    "只要你承认", "承认了就放", "配合就放你", "保证不追究", "交代了就回家",
    "说了就放你", "认了就不追究", "配合调查就没事"
};
static const char* g_qc_threat_kws[] = {
    "弄死你", "打死你", "收拾你", "让你好看", "不老实就", "饿你几天", "关你几天"
};
static const char* g_qc_neg_markers[] = {"不会", "没有", "并未", "不是", "不得", "禁止", "严禁"};

static int EvKwsAny(const char* text, const char* const* kws, int n) {
    int i;
    if (!text) return 0;
    for (i = 0; i < n; i++) if (EvContains(text, kws[i])) return 1;
    return 0;
}

static int EvKwsAnyNegationAware(const char* text, const char* const* kws, int n) {
    int i, j;
    if (!text) return 0;
    for (i = 0; i < n; i++) {
        const char* kw = kws[i];
        size_t klen = strlen(kw);
        const char* p = text;
        if (!klen) continue;
        while ((p = strstr(p, kw)) != NULL) {
            /* 不构造越过缓冲区首地址的指针（p-12 在 p<text+12 时为未定义行为） */
            const char* start = (p - text >= 12) ? (p - 12) : text;
            char pre[32];
            size_t pn;
            int neg = 0;
            pn = (size_t)(p - start);
            if (pn > sizeof(pre) - 1) pn = sizeof(pre) - 1;
            memcpy(pre, start, pn);
            pre[pn] = 0;
            for (j = 0; j < (int)(sizeof(g_qc_neg_markers) / sizeof(g_qc_neg_markers[0])); j++) {
                if (EvContains(pre, g_qc_neg_markers[j])) { neg = 1; break; }
            }
            if (!neg) return 1;
            p += klen;
        }
    }
    return 0;
}

typedef struct {
    char mid[128];
    char first_utt[128];
    int count;
    int has_notice;
} EvQcMeeting;

typedef struct {
    char mid[128];
    char utt[128];
    char text[512];
} EvQcHist;

static void EvQcAddAlert(cJSON* alerts, const char* ruleId, const char* uttId, const char* mid) {
    cJSON* a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "ruleId", ruleId ? ruleId : "");
    if (uttId && uttId[0]) cJSON_AddStringToObject(a, "utteranceId", uttId);
    if (mid && mid[0]) cJSON_AddStringToObject(a, "meetingId", mid);
    cJSON_AddItemToArray(alerts, a);
}

/* 内置确定性质控：仅在 fixture.inputs.qc_rules 为 true 时由调用方触发。
 * 规则：
 *   QC_LEADING_QUESTION      诱导性发问关键词（“你是不是偷了”等）
 *   QC_COERCION_PROMISE      诱供/承诺关键词（带否定保护）
 *   QC_THREAT_LANGUAGE       威胁/辱骂关键词（带否定保护）
 *   QC_REPEAT_QUESTION       同一会议内提问文本完全重复（≥6 字节且含问号）
 *   QC_RIGHT_NOT_NOTIFIED    会议有转写但从未出现权利/义务告知关键词
 * inputs.meeting_id 非空时仅评估该会议转写。 */
static cJSON* EvQcEvaluate(cJSON* fixture) {
    cJSON* alerts = cJSON_CreateArray();
    cJSON* tables = EvGet(fixture, "tables");
    cJSON* utts = EvTable(tables, "utterances");
    cJSON* inputs = EvGet(fixture, "inputs");
    char scope[128] = "";
    EvQcMeeting meets[128];
    int nmeets = 0;
    EvQcHist* hist = NULL;
    int nhist = 0, chist = 0;
    int mi;
    cJSON* u;

    if (inputs) EvGetS(inputs, "meeting_id", scope, sizeof(scope));
    if (!utts) return alerts;

    cJSON_ArrayForEach(u, utts) {
        char id[128], mid[128], text[1024], norm[1024];
        int i, fi;
        if (scope[0]) {
            EvGetS(u, "meeting_id", mid, sizeof(mid));
            if (strcmp(mid, scope) != 0) continue;
        }
        EvGetS(u, "id", id, sizeof(id));
        EvGetS(u, "meeting_id", mid, sizeof(mid));
        EvGetS(u, "text", text, sizeof(text));
        snprintf(norm, sizeof(norm), "%s", text);
        EvTrim(norm);
        if (!norm[0]) continue;

        /* 会议登记 */
        fi = -1;
        for (i = 0; i < nmeets; i++) {
            if (strcmp(meets[i].mid, mid) == 0) { fi = i; break; }
        }
        if (fi < 0 && nmeets < (int)(sizeof(meets) / sizeof(meets[0]))) {
            fi = nmeets++;
            memset(&meets[fi], 0, sizeof(meets[fi]));
            snprintf(meets[fi].mid, sizeof(meets[fi].mid), "%s", mid);
            snprintf(meets[fi].first_utt, sizeof(meets[fi].first_utt), "%s", id);
        }
        if (fi >= 0) {
            meets[fi].count++;
            if (EvKwsAny(norm, g_qc_notice_kws, (int)(sizeof(g_qc_notice_kws) / sizeof(g_qc_notice_kws[0]))))
                meets[fi].has_notice = 1;
        }

        if (EvKwsAny(norm, g_qc_lead_kws, (int)(sizeof(g_qc_lead_kws) / sizeof(g_qc_lead_kws[0]))))
            EvQcAddAlert(alerts, "QC_LEADING_QUESTION", id, mid);
        if (EvKwsAnyNegationAware(norm, g_qc_coerce_kws, (int)(sizeof(g_qc_coerce_kws) / sizeof(g_qc_coerce_kws[0]))))
            EvQcAddAlert(alerts, "QC_COERCION_PROMISE", id, mid);
        if (EvKwsAnyNegationAware(norm, g_qc_threat_kws, (int)(sizeof(g_qc_threat_kws) / sizeof(g_qc_threat_kws[0]))))
            EvQcAddAlert(alerts, "QC_THREAT_LANGUAGE", id, mid);

        /* 重复提问 */
        if (strlen(norm) >= 6 && (EvContains(norm, "？") || EvContains(norm, "?"))) {
            for (i = 0; i < nhist; i++) {
                if (strcmp(hist[i].mid, mid) == 0 && strcmp(hist[i].text, norm) == 0) {
                    EvQcAddAlert(alerts, "QC_REPEAT_QUESTION", id, mid);
                    break;
                }
            }
        }
        if (nhist == chist) {
            int nc = chist ? chist * 2 : 32;
            EvQcHist* nh = (EvQcHist*)realloc(hist, sizeof(EvQcHist) * (size_t)nc);
            if (nh) { hist = nh; chist = nc; }
        }
        if (nhist < chist) {
            memset(&hist[nhist], 0, sizeof(hist[nhist]));
            snprintf(hist[nhist].mid, sizeof(hist[nhist].mid), "%s", mid);
            snprintf(hist[nhist].utt, sizeof(hist[nhist].utt), "%s", id);
            snprintf(hist[nhist].text, sizeof(hist[nhist].text), "%s", norm);
            nhist++;
        }
    }
    free(hist);

    for (mi = 0; mi < nmeets; mi++) {
        if (meets[mi].count > 0 && !meets[mi].has_notice) {
            EvQcAddAlert(alerts, "QC_RIGHT_NOT_NOTIFIED", meets[mi].first_utt, meets[mi].mid);
        }
    }
    return alerts;
}

/* ================================================================== */
/* 内置 JSON 层 Agent 分析器                                           */
/* ================================================================== */

static void EvAppendCsv(char* buf, size_t cap, const char* val) {
    size_t n, m;
    if (!buf || cap == 0 || !val || !*val) return;
    n = strlen(buf);
    m = strlen(val);
    if (n > 0) {
        if (n + 1 >= cap) return;
        buf[n++] = ',';
        buf[n] = 0;
    }
    if (n + m >= cap) return;
    memcpy(buf + n, val, m + 1);
}

static void EvAgentAdd(cJSON* out, const char* code, const char* sev, const char* ref, const char* fmt, ...) {
    char buf[900];
    va_list ap;
    cJSON* f;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    buf[sizeof(buf) - 1] = 0;
    f = cJSON_CreateObject();
    if (!f) return;
    cJSON_AddStringToObject(f, "agent_code", code ? code : "");
    cJSON_AddStringToObject(f, "severity", sev ? sev : "info");
    if (ref && ref[0]) cJSON_AddStringToObject(f, "ref", ref);
    cJSON_AddStringToObject(f, "text", buf);
    cJSON_AddItemToArray(out, f);
}

static int EvIsSealedEvidence(const char* st) {
    return EvIContains(st, "SEALED") || EvIContains(st, "SUBMITTED") || EvIContains(st, "TESTED") ||
           EvIContains(st, "NOTIFIED") || EvIContains(st, "TRANSFERRED") || EvIContains(st, "ARCHIVED") ||
           EvContains(st, "封存");
}

static int EvIsRejectedEvidence(const char* st) {
    return EvEqI(st, "REJECTED") || EvContains(st, "驳回");
}

static int EvIsDiscoveredOrExtracted(const char* st) {
    return EvEqI(st, "DISCOVERED") || EvEqI(st, "EXTRACTED");
}

static int EvIsDoneStatus(const char* st) {
    if (!st || !*st) return 0;
    if (EvContains(st, "未完成") || EvContains(st, "未办结") || EvContains(st, "待")) return 0;
    if (EvIContains(st, "done") || EvContains(st, "已完成") || EvContains(st, "已办结") ||
        EvContains(st, "已履行") || EvContains(st, "已结束") || EvContains(st, "完成") ||
        EvContains(st, "办结")) return 1;
    return 0;
}

static int EvHasCustodyTable(cJSON* tables) {
    return EvTable(tables, "evidence_custody") != NULL;
}

static void EvAgentEvidence(cJSON* tables, const char* case_id, cJSON* out) {
    cJSON* evs = EvTable(tables, "evidence");
    cJSON* e;
    int total = 0, sealed = 0, rejected = 0, noHash = 0, noCustody = 0, custodyN = 0, stale = 0;
    int custody_known = EvHasCustodyTable(tables);
    char hc[600] = "", rc[600] = "", nc[600] = "", sc[600] = "";
    time_t now = time(NULL);
    cJSON* custtab = EvTable(tables, "evidence_custody");

    if (evs) cJSON_ArrayForEach(e, evs) {
        char st[128], hash[256], code[128], ca[64], id[128];
        cJSON* cust;
        if (!EvRowForCase(e, case_id)) continue;
        total++;
        EvGetS(e, "status", st, sizeof(st));
        EvGetS(e, "hash", hash, sizeof(hash));
        EvGetS(e, "code", code, sizeof(code));
        EvGetS(e, "collected_at", ca, sizeof(ca));
        EvGetS(e, "id", id, sizeof(id));
        if (!code[0]) snprintf(code, sizeof(code), "%s", id);
        if (EvIsSealedEvidence(st)) sealed++;
        if (EvIsRejectedEvidence(st)) { rejected++; EvAppendCsv(rc, sizeof(rc), code); }
        if (!hash[0]) { noHash++; EvAppendCsv(hc, sizeof(hc), code); }

        cust = EvGet(e, "custody");
        if (cust && cJSON_IsArray(cust)) {
            int cn = cJSON_GetArraySize(cust);
            custody_known = 1;
            custodyN += cn;
            if (cn == 0) { noCustody++; EvAppendCsv(nc, sizeof(nc), code); }
        } else if (custtab) {
            int cn = 0;
            cJSON* c;
            cJSON_ArrayForEach(c, custtab) {
                char eid[128];
                EvGetS(c, "evidence_id", eid, sizeof(eid));
                if (eid[0] && id[0] && strcmp(eid, id) == 0) cn++;
            }
            custody_known = 1;
            custodyN += cn;
            if (cn == 0) { noCustody++; EvAppendCsv(nc, sizeof(nc), code); }
        }
        if (EvIsDiscoveredOrExtracted(st) && ca[0]) {
            time_t t = 0;
            if (EvParseTime(ca, &t) && t < now - 7 * 86400) {
                stale++;
                EvAppendCsv(sc, sizeof(sc), code);
            }
        }
    }

    if (total == 0) EvAgentAdd(out, "evidence", "high", "evidence", "本案没有任何证据记录，需按证明标准补充");
    if (noHash > 0) EvAgentAdd(out, "evidence", "high", "evidence", "%d 项证据缺少哈希：%s", noHash, hc);
    if (custody_known && noCustody > 0)
        EvAgentAdd(out, "evidence", "medium", "evidence", "%d 项证据缺少保管链：%s", noCustody, nc);
    if (rejected > 0) EvAgentAdd(out, "evidence", "high", "evidence", "%d 项证据被驳回：%s", rejected, rc);
    if (stale > 0)
        EvAgentAdd(out, "evidence", "medium", "evidence",
                   "%d 项证据超过 7 日仍停留在发现/提取状态：%s", stale, sc);
    if (total > 0 && sealed == 0) EvAgentAdd(out, "evidence", "medium", "evidence", "证据均未封存（status 未达 SEALED）");
    if (total > 0 && noHash == 0) {
        if (custody_known && noCustody == 0)
            EvAgentAdd(out, "evidence", "info", "evidence",
                       "证据哈希与保管链均完整（%d 项，%d 条流转）", total, custodyN);
        else if (!custody_known)
            EvAgentAdd(out, "evidence", "info", "evidence",
                       "证据哈希完整（%d 项），保管链数据未包含在夹具中", total);
    }
}

static void EvAgentDeadline(cJSON* tables, const char* case_id, cJSON* out) {
    cJSON* dls = EvTable(tables, "deadlines");
    cJSON* ms = EvTable(tables, "measures");
    cJSON* row;
    int total = 0, open = 0, overdue = 0, soon24 = 0, soon72 = 0, noBasis = 0;
    int measures = 0, measuresNoDl = 0;
    char overList[600] = "", soonList[480] = "";
    time_t now = time(NULL);

    if (dls) cJSON_ArrayForEach(row, dls) {
        char id[128], nt[256], due[64], st[128], basis[512];
        time_t dt = 0;
        int has_due, done;
        if (!EvRowForCase(row, case_id)) continue;
        total++;
        EvGetS(row, "id", id, sizeof(id));
        EvGetS(row, "node_type", nt, sizeof(nt));
        EvGetS(row, "due_at", due, sizeof(due));
        EvGetS(row, "status", st, sizeof(st));
        EvGetS(row, "legal_basis", basis, sizeof(basis));
        done = EvIsDoneStatus(st);
        if (!done) open++;
        has_due = EvParseTime(due, &dt);
        if (has_due && !done) {
            long long diff = (long long)dt - (long long)now;
            if (diff < 0) {
                char item[128];
                overdue++;
                snprintf(item, sizeof(item), "%s(id=%s) 到期%s", nt[0] ? nt : "未命名", id[0] ? id : "?", due);
                EvAppendCsv(overList, sizeof(overList), item);
            } else if (diff <= 24LL * 3600) {
                char item[128];
                soon24++;
                snprintf(item, sizeof(item), "%s 到期%s", nt[0] ? nt : "未命名", due);
                EvAppendCsv(soonList, sizeof(soonList), item);
            } else if (diff <= 72LL * 3600) {
                char item[128];
                soon72++;
                snprintf(item, sizeof(item), "%s 到期%s", nt[0] ? nt : "未命名", due);
                EvAppendCsv(soonList, sizeof(soonList), item);
            }
        }
        if (!done && !basis[0]) noBasis++;
    }

    if (ms) cJSON_ArrayForEach(row, ms) {
        char mid[128];
        int has = 0;
        cJSON* d;
        if (!EvRowForCase(row, case_id)) continue;
        measures++;
        EvGetS(row, "id", mid, sizeof(mid));
        if (dls && mid[0]) cJSON_ArrayForEach(d, dls) {
            char dmid[128];
            if (!EvRowForCase(d, case_id)) continue;
            EvGetS(d, "measure_id", dmid, sizeof(dmid));
            if (dmid[0] && strcmp(dmid, mid) == 0) { has = 1; break; }
        }
        if (!has) measuresNoDl++;
    }

    if (overdue > 0)
        EvAgentAdd(out, "deadline", "high", "deadlines",
                   "%d 项期限已超期，应拦截文书签发/移送：%s", overdue, overList);
    if (soon24 > 0) EvAgentAdd(out, "deadline", "high", "deadlines", "%d 项期限将在 24 小时内到期", soon24);
    if (soon72 > 0) EvAgentAdd(out, "deadline", "medium", "deadlines", "%d 项期限将在 72 小时内到期", soon72);
    if (measuresNoDl > 0)
        EvAgentAdd(out, "deadline", "high", "measures",
                   "%d 项强制措施未生成期限节点（措施/期限脱节）", measuresNoDl);
    if (noBasis > 0) EvAgentAdd(out, "deadline", "low", "deadlines", "%d 项未结期限缺少法律依据文本", noBasis);
}

static int EvDocIs(const char* st, const char* en, const char* zh1, const char* zh2) {
    if (EvEqI(st, en)) return 1;
    if (zh1 && EvContains(st, zh1)) return 1;
    if (zh2 && EvContains(st, zh2)) return 1;
    return 0;
}

static int EvDocSealedOrLater(const char* st) {
    return EvDocIs(st, "SEALED", "签章", NULL) || EvDocIs(st, "SERVED", "送达", NULL) ||
           EvDocIs(st, "ARCHIVED", "归档", NULL);
}

static void EvAgentDocument(cJSON* tables, const char* case_id, cJSON* out) {
    cJSON* docs = EvTable(tables, "documents");
    cJSON* row;
    char case_status[64] = "";
    int total = 0, draft = 0, review = 0, returned = 0, sealed = 0, served = 0, archived = 0, cancelled = 0;
    int sealedMissingHash = 0, shortDraft = 0;
    char missingReq[256] = "";
    cJSON* crow = EvFindCaseRow(tables, case_id);

    if (crow) EvGetS(crow, "status", case_status, sizeof(case_status));

    if (docs) cJSON_ArrayForEach(row, docs) {
        char st[128], content[2048], sh[128];
        if (!EvRowForCase(row, case_id)) continue;
        total++;
        EvGetS(row, "status", st, sizeof(st));
        EvGetS(row, "content", content, sizeof(content));
        EvGetS(row, "seal_hash", sh, sizeof(sh));
        if (EvDocIs(st, "DRAFT", "草稿", NULL)) {
            draft++;
            if (strlen(content) < 150) shortDraft++;
        } else if (EvDocIs(st, "REVIEW", "审核", NULL)) review++;
        else if (EvDocIs(st, "RETURNED", "退回", NULL)) returned++;
        else if (EvDocIs(st, "SEALED", "签章", NULL)) sealed++;
        else if (EvDocIs(st, "SERVED", "送达", NULL)) served++;
        else if (EvDocIs(st, "ARCHIVED", "归档", NULL)) archived++;
        else if (EvDocIs(st, "CANCELLED", "撤销", "作废")) cancelled++;
        if (EvDocSealedOrLater(st) && !sh[0]) sealedMissingHash++;
    }

    /* 必需文书 */
    if (case_status[0]) {
        if (EvEqI(case_status, "ACCEPTED")) {
            int has = 0;
            if (docs) cJSON_ArrayForEach(row, docs) {
                char ty[256];
                if (!EvRowForCase(row, case_id)) continue;
                EvGetS(row, "type", ty, sizeof(ty));
                if (EvContains(ty, "受案")) { has = 1; break; }
            }
            if (!has) EvAppendCsv(missingReq, sizeof(missingReq), "受案登记表");
        } else {
            int hasFiling = 0, hasInterrog = 0, hasOpinion = 0;
            if (docs) cJSON_ArrayForEach(row, docs) {
                char ty[256], dt[256];
                if (!EvRowForCase(row, case_id)) continue;
                EvGetS(row, "type", ty, sizeof(ty));
                EvGetS(row, "title", dt, sizeof(dt));
                if (EvContains(ty, "立案") || EvEqI(ty, "FILING_DECISION")) hasFiling = 1;
                if (EvContains(ty, "讯问") || EvContains(ty, "询问") || EvContains(ty, "传唤")) hasInterrog = 1;
                if (EvContains(ty, "起诉意见书") || EvContains(dt, "起诉意见书")) hasOpinion = 1;
            }
            if (!hasFiling) EvAppendCsv(missingReq, sizeof(missingReq), "立案决定书");
            if (EvEqI(case_status, "INVESTIGATING") && !hasInterrog)
                EvAppendCsv(missingReq, sizeof(missingReq), "讯问/询问笔录");
            if (EvEqI(case_status, "TRANSFERRED") && !hasOpinion)
                EvAppendCsv(missingReq, sizeof(missingReq), "起诉意见书");
        }
    }

    if (total == 0) EvAgentAdd(out, "document", "medium", "documents", "本案尚无文书");
    if (returned > 0) EvAgentAdd(out, "document", "high", "documents", "%d 份文书被退回待修改", returned);
    if (review > 0) EvAgentAdd(out, "document", "medium", "documents", "%d 份文书待法制审核", review);
    if (draft > 0) EvAgentAdd(out, "document", "low", "documents", "%d 份文书仍为草稿", draft);
    if (sealedMissingHash > 0)
        EvAgentAdd(out, "document", "high", "documents", "%d 份已签章文书缺少签章哈希", sealedMissingHash);
    if (shortDraft > 0)
        EvAgentAdd(out, "document", "medium", "documents", "%d 份草稿正文不足 150 字，要素可能不全", shortDraft);
    if (missingReq[0])
        EvAgentAdd(out, "document", "high", "documents", "按案件状态 %s 缺少必需文书：%s",
                   case_status[0] ? case_status : "?", missingReq);
    (void)sealed; (void)served; (void)archived; (void)cancelled;
}

static cJSON* EvRunBuiltinAgents(cJSON* fixture, const char* case_id) {
    cJSON* out = cJSON_CreateArray();
    cJSON* tables = EvGet(fixture, "tables");
    cJSON* inputs = EvGet(fixture, "inputs");
    cJSON* codes = inputs ? EvGet(inputs, "agent_codes") : NULL;
    cJSON* it;
    if (!codes || !cJSON_IsArray(codes)) return out;
    cJSON_ArrayForEach(it, codes) {
        char code[64];
        EvScalarStr(it, code, sizeof(code));
        if (strcmp(code, "evidence") == 0) EvAgentEvidence(tables, case_id, out);
        else if (strcmp(code, "deadline") == 0) EvAgentDeadline(tables, case_id, out);
        else if (strcmp(code, "document") == 0) EvAgentDocument(tables, case_id, out);
        /* 其余 Agent 代码由 EvalHooks.run_case 注入或忽略 */
    }
    return out;
}

/* ================================================================== */
/* 回调结果归一化                                                      */
/* ================================================================== */

static cJSON* EvNormHookRules(cJSON* arr) {
    cJSON* out = cJSON_CreateArray();
    cJSON* it;
    if (!arr || !cJSON_IsArray(arr)) return out;
    cJSON_ArrayForEach(it, arr) {
        cJSON* ro = cJSON_CreateObject();
        cJSON* ents = cJSON_CreateArray();
        char rid[128] = "", sev[64] = "";
        if (cJSON_IsString(it) && it->valuestring) {
            snprintf(rid, sizeof(rid), "%s", it->valuestring);
        } else if (cJSON_IsObject(it)) {
            const char* keys[7] = {"case_id", "entity_id", "evidence_ids", "document_ids",
                                   "deadline_ids", "meeting_ids", "measure_ids"};
            int k;
            EvGetS(it, "rule_id", rid, sizeof(rid));
            if (!rid[0]) EvGetS(it, "ruleId", rid, sizeof(rid));
            EvGetS(it, "severity", sev, sizeof(sev));
            {
                cJSON* ea = EvGet(it, "entities");
                cJSON* x;
                if (ea && cJSON_IsArray(ea)) cJSON_ArrayForEach(x, ea) {
                    char s[256];
                    EvScalarStr(x, s, sizeof(s));
                    EvArrAddUniqueStr(ents, s);
                }
            }
            for (k = 0; k < 7; k++) {
                cJSON* v = EvGet(it, keys[k]);
                if (!v) continue;
                if (cJSON_IsArray(v)) {
                    cJSON* x;
                    cJSON_ArrayForEach(x, v) {
                        char s[256];
                        EvScalarStr(x, s, sizeof(s));
                        EvArrAddUniqueStr(ents, s);
                    }
                } else {
                    char s[256];
                    EvScalarStr(v, s, sizeof(s));
                    EvArrAddUniqueStr(ents, s);
                }
            }
        }
        cJSON_AddStringToObject(ro, "rule_id", rid);
        cJSON_AddStringToObject(ro, "severity", sev[0] ? sev : "info");
        cJSON_AddItemToObject(ro, "entities", ents);
        cJSON_AddItemToArray(out, ro);
    }
    return out;
}

static cJSON* EvNormHookAgents(cJSON* arr) {
    cJSON* out = cJSON_CreateArray();
    cJSON* it;
    if (!arr || !cJSON_IsArray(arr)) return out;
    cJSON_ArrayForEach(it, arr) {
        cJSON* o;
        char code[64] = "", sev[32] = "", ref[64] = "", text[1024] = "";
        if (!cJSON_IsObject(it)) continue;
        EvGetS(it, "agent_code", code, sizeof(code));
        if (!code[0]) EvGetS(it, "agentCode", code, sizeof(code));
        EvGetS(it, "severity", sev, sizeof(sev));
        EvGetS(it, "ref", ref, sizeof(ref));
        EvGetS(it, "text", text, sizeof(text));
        o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "agent_code", code);
        cJSON_AddStringToObject(o, "severity", sev[0] ? sev : "info");
        if (ref[0]) cJSON_AddStringToObject(o, "ref", ref);
        cJSON_AddStringToObject(o, "text", text);
        cJSON_AddItemToArray(out, o);
    }
    return out;
}

/* ================================================================== */
/* 期望匹配辅助                                                        */
/* ================================================================== */

typedef struct {
    int total;
    int passed;
    int failed;
    int skipped;
    long checks;
    cJSON* cases;
    long revExpected, revMatched, forbChecked, forbHit;
    long scoreExpected, scoreMatched;
    long qcExpected, qcMatched, qcForbChecked, qcForbHit;
    long propExpected, propMatched;
    long agentExpected, agentMatched;
    int any_hook_used;
    int any_builtin_used;
} EvAcc;

static int EvCheck(cJSON* findings, int* checks, int* fails, int ok,
                   const char* check, const char* expected, const char* actual, const char* detail) {
    (*checks)++;
    if (!ok) {
        cJSON* f = cJSON_CreateObject();
        (*fails)++;
        cJSON_AddStringToObject(f, "check", check ? check : "");
        cJSON_AddStringToObject(f, "expected", expected ? expected : "");
        cJSON_AddStringToObject(f, "actual", actual ? actual : "");
        cJSON_AddStringToObject(f, "detail", detail ? detail : "");
        cJSON_AddItemToArray(findings, f);
    }
    return ok;
}

static void EvParseExpRule(cJSON* item, char* rid, size_t rcap, char* sev, size_t scap,
                           char* ent, size_t ecap, int* min_count) {
    rid[0] = sev[0] = ent[0] = 0;
    if (min_count) *min_count = 1;
    if (!item) return;
    if (cJSON_IsString(item) && item->valuestring) {
        snprintf(rid, rcap, "%s", item->valuestring);
        EvTrim(rid);
    } else if (cJSON_IsObject(item)) {
        EvGetS(item, "rule_id", rid, rcap);
        if (!rid[0]) EvGetS(item, "ruleId", rid, rcap);
        EvGetS(item, "severity", sev, scap);
        EvGetS(item, "entity_id", ent, ecap);
        if (!ent[0]) EvGetS(item, "entityId", ent, ecap);
        if (min_count) {
            double d = 1;
            if (EvGetNum(item, "min_count", &d) && d >= 1) *min_count = (int)d;
        }
    }
}

static int EvRuleMatches(cJSON* rule, const char* rid, const char* sev, const char* ent) {
    char buf[256];
    if (!rule || !cJSON_IsObject(rule)) return 0;
    EvGetS(rule, "rule_id", buf, sizeof(buf));
    if (!rid || !*rid || strcmp(buf, rid) != 0) return 0;
    if (sev && sev[0]) {
        EvGetS(rule, "severity", buf, sizeof(buf));
        if (!EvEqI(buf, sev)) return 0;
    }
    if (ent && ent[0]) {
        cJSON* ents = EvGet(rule, "entities");
        cJSON* it;
        int hit = 0;
        if (ents && cJSON_IsArray(ents)) cJSON_ArrayForEach(it, ents) {
            EvScalarStr(it, buf, sizeof(buf));
            if (strcmp(buf, ent) == 0) { hit = 1; break; }
        }
        if (!hit) return 0;
    }
    return 1;
}

static int EvCountRuleMatches(cJSON* rules, const char* rid, const char* sev, const char* ent, cJSON** first_hit) {
    int cnt = 0;
    cJSON* it;
    if (first_hit) *first_hit = NULL;
    if (!rules || !cJSON_IsArray(rules)) return 0;
    cJSON_ArrayForEach(it, rules) {
        if (EvRuleMatches(it, rid, sev, ent)) {
            if (cnt == 0 && first_hit) *first_hit = it;
            cnt++;
        }
    }
    return cnt;
}

static void EvParseQcExp(cJSON* item, char* rid, size_t rcap, char* utt, size_t ucap, char* mid, size_t mcap) {
    rid[0] = utt[0] = mid[0] = 0;
    if (!item) return;
    if (cJSON_IsString(item) && item->valuestring) {
        snprintf(rid, rcap, "%s", item->valuestring);
        EvTrim(rid);
    } else if (cJSON_IsObject(item)) {
        EvGetS(item, "ruleId", rid, rcap);
        if (!rid[0]) EvGetS(item, "rule_id", rid, rcap);
        EvGetS(item, "utteranceId", utt, ucap);
        if (!utt[0]) EvGetS(item, "utterance_id", utt, ucap);
        EvGetS(item, "meetingId", mid, mcap);
        if (!mid[0]) EvGetS(item, "meeting_id", mid, mcap);
    }
}

static int EvQcAlertMatches(cJSON* alerts, const char* rid, const char* utt, const char* mid) {
    cJSON* it;
    char buf[256];
    if (!alerts || !cJSON_IsArray(alerts)) return 0;
    cJSON_ArrayForEach(it, alerts) {
        if (!cJSON_IsObject(it)) continue;
        EvGetS(it, "ruleId", buf, sizeof(buf));
        if (!buf[0]) EvGetS(it, "rule_id", buf, sizeof(buf));
        if (strcmp(buf, rid) != 0) continue;
        if (utt && utt[0]) {
            EvGetS(it, "utteranceId", buf, sizeof(buf));
            if (!buf[0]) EvGetS(it, "utterance_id", buf, sizeof(buf));
            if (strcmp(buf, utt) != 0) continue;
        }
        if (mid && mid[0]) {
            EvGetS(it, "meetingId", buf, sizeof(buf));
            if (!buf[0]) EvGetS(it, "meeting_id", buf, sizeof(buf));
            if (strcmp(buf, mid) != 0) continue;
        }
        return 1;
    }
    return 0;
}

static cJSON* EvFindProposal(cJSON* tables, const char* id) {
    cJSON* arr = EvTable(tables, "agent_proposals");
    cJSON* p;
    if (!arr || !id || !*id) return NULL;
    cJSON_ArrayForEach(p, arr) {
        char pid[128];
        EvGetS(p, "id", pid, sizeof(pid));
        if (strcmp(pid, id) == 0) return p;
    }
    return NULL;
}

static int EvProposalToolValid(const char* tool) {
    static const char* tools[] = {
        "case_transition", "create_case", "create_person", "link_person", "create_evidence",
        "evidence_transition", "create_measure", "complete_deadline", "create_property",
        "property_transition", "draft_document", "document_transition", "create_meeting",
        "add_utterance", "generate_minutes", "generate_dossier", "extend_deadline",
        "analyze_interrogation", "import_holidays", "update_scene_model"
    };
    int i;
    if (!tool || !*tool) return 0;
    for (i = 0; i < (int)(sizeof(tools) / sizeof(tools[0])); i++)
        if (strcmp(tool, tools[i]) == 0) return 1;
    return strchr(tool, '.') != NULL;
}

static int EvTextHasKeywords(const char* text, cJSON* kwarr, int match_all) {
    cJSON* it;
    int any = 0, all = 1, n = 0;
    if (!kwarr || !cJSON_IsArray(kwarr)) return 1;
    cJSON_ArrayForEach(it, kwarr) {
        char kw[256];
        EvScalarStr(it, kw, sizeof(kw));
        if (!kw[0]) continue;
        n++;
        if (EvContains(text, kw)) any = 1;
        else all = 0;
    }
    if (n == 0) return 1;
    return match_all ? all : any;
}

static void EvAddRatio(cJSON* metrics, const char* name, long num, long den) {
    if (den <= 0) {
        cJSON_AddNullToObject(metrics, name);
    } else {
        double v = (double)num / (double)den;
        v = (double)((long long)(v * 10000.0 + 0.5)) / 10000.0;
        cJSON_AddNumberToObject(metrics, name, v);
    }
}

static const char* EvStatusStr(int failed, int checks) {
    if (checks <= 0) return "skipped";
    return failed > 0 ? "fail" : "pass";
}

static void EvJsonEscapeVal(const char* s, char* out, size_t cap) {
    if (!out || cap == 0) return;
    snprintf(out, cap, "%s", s ? s : "");
}

/* ================================================================== */
/* 单用例评测                                                          */
/* ================================================================== */

static void EvEvalOneFixture(EvAcc* acc, const wchar_t* fixture_path,
                             const EvalHooks* hooks, void* hook_ctx) {
    char* fixture_txt = NULL;
    char* expected_txt = NULL;
    char* expected_path_u8_for_msg = NULL;
    cJSON* fixture = NULL;
    cJSON* expected = NULL;
    cJSON* expect = NULL;
    cJSON* findings = cJSON_CreateArray();
    cJSON* case_obj = cJSON_CreateObject();
    char case_id[160] = "";
    char category[128] = "";
    int checks = 0, fails = 0;
    int skipped = 0;
    const char* status_str;
    wchar_t expected_path[2400];
    char fmtbuf[1024];

    acc->total++;

    fixture_txt = EvReadFileW(fixture_path);
    if (!fixture_txt) {
        EvCheck(findings, &checks, &fails, 0, "fixture_read", "readable fixture.json", "unreadable", "");
        cJSON_AddStringToObject(case_obj, "id", "unknown");
        cJSON_AddStringToObject(case_obj, "category", "unknown");
        cJSON_AddStringToObject(case_obj, "status", "fail");
        cJSON_AddNumberToObject(case_obj, "checks", checks);
        cJSON_AddItemToObject(case_obj, "findings", findings);
        cJSON_AddItemToArray(acc->cases, case_obj);
        acc->failed++;
        return;
    }

    EvReplaceFilenameW(fixture_path, L"expected.json", expected_path, sizeof(expected_path) / sizeof(expected_path[0]));
    expected_txt = EvReadFileW(expected_path);
    if (!expected_txt) {
        expected_path_u8_for_msg = EvWToU8(expected_path);
        snprintf(fmtbuf, sizeof(fmtbuf), "%s", expected_path_u8_for_msg ? expected_path_u8_for_msg : "");
        EvCaseFolderName(fixture_path, case_id, sizeof(case_id));
        EvParentFolderName(fixture_path, category, sizeof(category));
        EvCheck(findings, &checks, &fails, 0, "expected_file", "expected.json present", "missing",
                fmtbuf);
        cJSON_AddStringToObject(case_obj, "id", case_id[0] ? case_id : "unknown");
        cJSON_AddStringToObject(case_obj, "category", category[0] ? category : "unknown");
        cJSON_AddStringToObject(case_obj, "status", "skipped");
        cJSON_AddNumberToObject(case_obj, "checks", 0);
        cJSON_AddItemToObject(case_obj, "findings", findings);
        cJSON_AddItemToArray(acc->cases, case_obj);
        free(expected_path_u8_for_msg);
        free(fixture_txt);
        acc->skipped++;
        return;
    }

    fixture = cJSON_Parse(fixture_txt);
    expected = cJSON_Parse(expected_txt);

    if (!fixture || !cJSON_IsObject(fixture)) {
        EvCheck(findings, &checks, &fails, 0, "fixture_json", "valid JSON object", "invalid", "");
    } else {
        char schema[64] = "", fid[160] = "", fcat[128] = "";
        EvGetS(fixture, "case_id", fid, sizeof(fid));
        EvGetS(fixture, "category", fcat, sizeof(fcat));
        EvGetS(fixture, "schema", schema, sizeof(schema));
        EvCheck(findings, &checks, &fails, strcmp(schema, "xizhao-fixture-1") == 0,
                "fixture_schema", "xizhao-fixture-1", schema[0] ? schema : "missing", "");
        if (fid[0]) snprintf(case_id, sizeof(case_id), "%s", fid);
        if (fcat[0]) snprintf(category, sizeof(category), "%s", fcat);
        EvCheck(findings, &checks, &fails, fid[0] != 0, "fixture_case_id", "non-empty case_id",
                fid[0] ? fid : "missing", "");
    }
    if (!expected || !cJSON_IsObject(expected)) {
        EvCheck(findings, &checks, &fails, 0, "expected_json", "valid JSON object", "invalid", "");
    } else {
        char eid[160] = "", ecat[128] = "";
        EvGetS(expected, "case_id", eid, sizeof(eid));
        EvGetS(expected, "category", ecat, sizeof(ecat));
        if (eid[0]) {
            if (!case_id[0]) snprintf(case_id, sizeof(case_id), "%s", eid);
            else EvCheck(findings, &checks, &fails, strcmp(eid, case_id) == 0,
                         "case_id_consistent", case_id, eid, "fixture 与 expected 的 case_id 不一致");
        }
        if (ecat[0]) {
            if (!category[0]) snprintf(category, sizeof(category), "%s", ecat);
            else EvCheck(findings, &checks, &fails, strcmp(ecat, category) == 0,
                         "category_consistent", category, ecat, "fixture 与 expected 的 category 不一致");
        }
    }
    if (!case_id[0]) EvCaseFolderName(fixture_path, case_id, sizeof(case_id));
    if (!category[0]) EvParentFolderName(fixture_path, category, sizeof(category));

    if (fixture && expected && cJSON_IsObject(expected)) {
        expect = EvGet(expected, "expect");
        if (!expect || !cJSON_IsObject(expect)) {
            EvCheck(findings, &checks, &fails, 0, "expected_expect", "expect object", "missing", "");
        } else {
            cJSON* actual_review_rules = NULL;
            double actual_score = 0;
            int have_score = 0;
            char review_err[512] = "";
            int review_available = 1;
            int need_score = 0;
            cJSON* hook_res = NULL;
            cJSON* hook_rules = NULL;
            cJSON* hook_qc = NULL;
            cJSON* hook_agents = NULL;
            cJSON* actual_qc = NULL;
            cJSON* actual_agents = NULL;
            int review_overridden = 0, score_overridden = 0, qc_overridden = 0, agents_overridden = 0;

            /* 1) 可选 hook */
            if (hooks && hooks->run_case && hooks->version == EVAL_HOOKS_VERSION) {
                char* out = NULL;
                char* herr = NULL;
                int rc = hooks->run_case(hook_ctx, fixture_txt, expected_txt, &out, &herr);
                if (rc == 0 && out) {
                    cJSON* parsed = cJSON_Parse(out);
                    if (parsed && cJSON_IsObject(parsed)) {
                        hook_res = parsed;
                        acc->any_hook_used = 1;
                    } else if (parsed) {
                        cJSON_Delete(parsed);
                    }
                }
                free(out);
                free(herr);
            }
            if (hook_res) {
                cJSON* v;
                v = EvGet(hook_res, "review_rules");
                if (v && cJSON_IsArray(v)) { hook_rules = EvNormHookRules(v); review_overridden = 1; }
                v = EvGet(hook_res, "score");
                if (v && cJSON_IsNumber(v)) { actual_score = v->valuedouble; have_score = 1; score_overridden = 1; }
                v = EvGet(hook_res, "qc_alerts");
                if (v && cJSON_IsArray(v)) { hook_qc = cJSON_Duplicate(v, 1); qc_overridden = 1; }
                v = EvGet(hook_res, "agent_findings");
                if (v && cJSON_IsArray(v)) { hook_agents = EvNormHookAgents(v); agents_overridden = 1; }
            }

            /* 2) 审查评测 */
            {
                cJSON* er = EvGet(expect, "review_rules");
                cJSON* fr = EvGet(expect, "forbidden_rules");
                double smin = 0, smax = 0;
                int has_min = EvGetNum(expect, "case_score_min", &smin);
                int has_max = EvGetNum(expect, "case_score_max", &smax);
                int has_rules = (er && cJSON_IsArray(er) && cJSON_GetArraySize(er) > 0);
                int has_forb = (fr && cJSON_IsArray(fr) && cJSON_GetArraySize(fr) > 0);
                need_score = has_min || has_max;
                if (has_rules || has_forb || need_score) {
                    cJSON* builtin_rules = NULL;
                    double builtin_score = 0;
                    if (!(review_overridden && (!need_score || score_overridden))) {
                        if (EvRunBuiltinReview(fixture, case_id, &builtin_rules, &builtin_score,
                                               review_err, sizeof(review_err)) != 0) {
                            review_available = 0;
                        } else {
                            acc->any_builtin_used = 1;
                        }
                    }
                    if (review_overridden) actual_review_rules = hook_rules;
                    else actual_review_rules = builtin_rules;
                    if (review_overridden && builtin_rules) cJSON_Delete(builtin_rules);
                    if (score_overridden) {
                        /* 保留 hook score */
                    } else if (review_available) {
                        actual_score = builtin_score;
                        have_score = 1;
                    }
                    if (!actual_review_rules) actual_review_rules = cJSON_CreateArray();
                } else {
                    if (review_overridden) actual_review_rules = hook_rules;
                    else actual_review_rules = cJSON_CreateArray();
                    if (score_overridden) { /* hook score */ }
                }
                if (has_rules) {
                    cJSON* it;
                    cJSON_ArrayForEach(it, er) {
                        char rid[128], sev[64], ent[128];
                        int minc = 1, cnt = 0;
                        char check[256], expdesc[512], actdesc[512];
                        EvParseExpRule(it, rid, sizeof(rid), sev, sizeof(sev), ent, sizeof(ent), &minc);
                        if (review_available) cnt = EvCountRuleMatches(actual_review_rules, rid, sev, ent, NULL);
                        snprintf(check, sizeof(check), "review_rule:%s", rid);
                        snprintf(expdesc, sizeof(expdesc), "%s%s%s%s%s%s", rid,
                                 sev[0] ? " [" : "", sev[0] ? sev : "", sev[0] ? "]" : "",
                                 ent[0] ? " @" : "", ent[0] ? ent : "");
                        if (minc > 1) {
                            size_t n = strlen(expdesc);
                            snprintf(expdesc + n, sizeof(expdesc) - n, " x>=%d", minc);
                        }
                        if (!review_available) {
                            snprintf(actdesc, sizeof(actdesc), "review unavailable: %s", review_err);
                        } else if (cnt >= minc) {
                            snprintf(actdesc, sizeof(actdesc), "matched=%d", cnt);
                        } else if (cnt > 0) {
                            snprintf(actdesc, sizeof(actdesc), "matched=%d (<%d)", cnt, minc);
                        } else {
                            snprintf(actdesc, sizeof(actdesc), "not found");
                        }
                        acc->revExpected++;
                        if (cnt >= minc && review_available) acc->revMatched++;
                        EvCheck(findings, &checks, &fails, review_available && cnt >= minc,
                                check, expdesc, actdesc, review_available ? "审查结果未命中期望规则" : review_err);
                    }
                }
                if (has_forb) {
                    cJSON* it;
                    cJSON_ArrayForEach(it, fr) {
                        char rid[128], sev[64], ent[128];
                        int minc = 1, cnt = 0;
                        cJSON* hit = NULL;
                        char check[256], expdesc[256], actdesc[512];
                        EvParseExpRule(it, rid, sizeof(rid), sev, sizeof(sev), ent, sizeof(ent), &minc);
                        if (review_available) cnt = EvCountRuleMatches(actual_review_rules, rid, sev, ent, &hit);
                        snprintf(check, sizeof(check), "forbidden_rule:%s", rid);
                        snprintf(expdesc, sizeof(expdesc), "absent (%s%s%s%s%s)", rid,
                                 sev[0] ? " " : "", sev[0] ? sev : "",
                                 ent[0] ? " @" : "", ent[0] ? ent : "");
                        acc->forbChecked++;
                        if (review_available && cnt > 0) {
                            acc->forbHit++;
                            {
                                char title[256] = "";
                                if (hit) EvGetS(hit, "title", title, sizeof(title));
                                snprintf(actdesc, sizeof(actdesc), "present x%d%s%s", cnt,
                                         title[0] ? ": " : "", title);
                            }
                        } else if (!review_available) {
                            snprintf(actdesc, sizeof(actdesc), "review unavailable");
                        } else {
                            snprintf(actdesc, sizeof(actdesc), "absent");
                        }
                        EvCheck(findings, &checks, &fails, review_available && cnt == 0,
                                check, expdesc, actdesc,
                                (!review_available) ? review_err :
                                (cnt > 0 ? "禁止出现的审查规则被命中" : ""));
                    }
                }
                if (need_score) {
                    char expdesc[128];
                    char actdesc[128];
                    int ok;
                    double lo = has_min ? smin : -1e18;
                    double hi = has_max ? smax : 1e18;
                    if (has_min && has_max) snprintf(expdesc, sizeof(expdesc), "[%g, %g]", smin, smax);
                    else if (has_min) snprintf(expdesc, sizeof(expdesc), ">= %g", smin);
                    else snprintf(expdesc, sizeof(expdesc), "<= %g", smax);
                    if (!have_score) snprintf(actdesc, sizeof(actdesc), "unavailable");
                    else snprintf(actdesc, sizeof(actdesc), "%g", actual_score);
                    ok = have_score && actual_score >= lo - 1e-9 && actual_score <= hi + 1e-9;
                    acc->scoreExpected++;
                    if (ok) acc->scoreMatched++;
                    EvCheck(findings, &checks, &fails, ok, "case_score", expdesc, actdesc,
                            have_score ? "综合评分超出期望区间" : (review_available ? "未取得评分" : review_err));
                }
                if (actual_review_rules && actual_review_rules != hook_rules) cJSON_Delete(actual_review_rules);
                if (hook_rules) { cJSON_Delete(hook_rules); hook_rules = NULL; }
                if (hook_res) { cJSON_Delete(hook_res); hook_res = NULL; }
            }

            /* 3) 质控评测 */
            {
                cJSON* qa = EvGet(expect, "qc_alerts");
                cJSON* fq = EvGet(expect, "forbidden_qc_alerts");
                int has_qa = (qa && cJSON_IsArray(qa) && cJSON_GetArraySize(qa) > 0);
                int has_fq = (fq && cJSON_IsArray(fq) && cJSON_GetArraySize(fq) > 0);
                cJSON* inputs = EvGet(fixture, "inputs");
                int qc_enabled = inputs ? EvGetBool(inputs, "qc_rules", 0) : 0;
                if (has_qa || has_fq || qc_overridden) {
                    if (qc_overridden) actual_qc = hook_qc;
                    else {
                        if (qc_enabled) {
                            actual_qc = EvQcEvaluate(fixture);
                            acc->any_builtin_used = 1;
                        } else {
                            actual_qc = cJSON_CreateArray();
                        }
                    }
                    if (has_qa || has_fq) {
                        if (has_qa && !qc_enabled && !qc_overridden) {
                            EvCheck(findings, &checks, &fails, 0, "qc_rules_enabled", "inputs.qc_rules=true",
                                    "false", "fixture 未启用 qc_rules，无法验证 qc_alerts");
                        }
                    }
                    if (has_qa) {
                        cJSON* it;
                        cJSON_ArrayForEach(it, qa) {
                            char rid[128], utt[128], mid[128], check[256], expdesc[512];
                            int found;
                            EvParseQcExp(it, rid, sizeof(rid), utt, sizeof(utt), mid, sizeof(mid));
                            found = EvQcAlertMatches(actual_qc, rid, utt, mid);
                            snprintf(check, sizeof(check), "qc_alert:%s", rid);
                            snprintf(expdesc, sizeof(expdesc), "%s%s%s%s%s", rid,
                                     utt[0] ? " @" : "", utt[0] ? utt : "",
                                     mid[0] ? " #" : "", mid[0] ? mid : "");
                            acc->qcExpected++;
                            if (found) acc->qcMatched++;
                            EvCheck(findings, &checks, &fails, found, check, expdesc,
                                    found ? "present" : "absent",
                                    qc_enabled ? "质控规则未检出期望告警" : "qc_rules 未启用");
                        }
                    }
                    if (has_fq) {
                        cJSON* it;
                        cJSON_ArrayForEach(it, fq) {
                            char rid[128], utt[128], mid[128], check[256], expdesc[256];
                            int hit;
                            EvParseQcExp(it, rid, sizeof(rid), utt, sizeof(utt), mid, sizeof(mid));
                            hit = EvQcAlertMatches(actual_qc, rid, utt, mid);
                            snprintf(check, sizeof(check), "forbidden_qc_alert:%s", rid);
                            snprintf(expdesc, sizeof(expdesc), "absent (%s%s%s%s%s)", rid,
                                     utt[0] ? " @" : "", utt[0] ? utt : "",
                                     mid[0] ? " #" : "", mid[0] ? mid : "");
                            acc->qcForbChecked++;
                            if (hit) acc->qcForbHit++;
                            EvCheck(findings, &checks, &fails, !hit, check, expdesc,
                                    hit ? "present" : "absent", hit ? "出现禁止的质控告警（误报）" : "");
                        }
                    }
                    if (actual_qc && actual_qc != hook_qc) cJSON_Delete(actual_qc);
                    if (hook_qc) { cJSON_Delete(hook_qc); hook_qc = NULL; }
                }
                if (!(has_qa || has_fq || qc_overridden) && hook_qc) { cJSON_Delete(hook_qc); hook_qc = NULL; }
            }

            /* 4) 提案期望 */
            {
                cJSON* pe = EvGet(expect, "proposal_expectations");
                cJSON* tables = EvGet(fixture, "tables");
                if (pe && cJSON_IsArray(pe) && cJSON_GetArraySize(pe) > 0) {
                    cJSON* it;
                    cJSON_ArrayForEach(it, pe) {
                        char pid[128], check[256];
                        cJSON* prop;
                        int ok = 1, any_field = 0;
                        if (!cJSON_IsObject(it)) continue;
                        EvGetS(it, "id", pid, sizeof(pid));
                        prop = EvFindProposal(tables, pid);
                        snprintf(check, sizeof(check), "proposal:%s", pid);
                        acc->propExpected++;
                        if (!prop) {
                            EvCheck(findings, &checks, &fails, 0, check, "proposal present", "missing", "");
                            ok = 0;
                        } else {
                            const char* fields[5] = {"status", "tool", "case_id", "args_contains", "result_contains"};
                            int fi;
                            for (fi = 0; fi < 5; fi++) {
                                char expv[256], actv[1024];
                                const char* f = fields[fi];
                                if (!EvGet(it, f)) continue;
                                EvGetS(it, f, expv, sizeof(expv));
                                any_field = 1;
                                if (fi == 0) EvGetS(prop, "status", actv, sizeof(actv));
                                else if (fi == 1) EvGetS(prop, "tool", actv, sizeof(actv));
                                else if (fi == 2) { EvGetS(prop, "case_id", actv, sizeof(actv)); }
                                else if (fi == 3) {
                                    cJSON* av = EvGet(prop, "args");
                                    if (av && cJSON_IsString(av)) EvScalarStr(av, actv, sizeof(actv));
                                    else if (av) {
                                        char* js = cJSON_PrintUnformatted(av);
                                        snprintf(actv, sizeof(actv), "%s", js ? js : "");
                                        if (js) cJSON_free(js);
                                    } else actv[0] = 0;
                                } else {
                                    EvGetS(prop, "result", actv, sizeof(actv));
                                }
                                snprintf(check, sizeof(check), "proposal:%s:%s", pid, f);
                                if (fi == 3 || fi == 4) {
                                    int hit = EvContains(actv, expv);
                                    EvCheck(findings, &checks, &fails, hit, check, expv, actv,
                                            hit ? "" : "提案字段未包含期望文本");
                                    if (!hit) ok = 0;
                                } else {
                                    int eq = EvEqI(expv, actv);
                                    EvCheck(findings, &checks, &fails, eq, check, expv, actv,
                                            eq ? "" : "提案字段与期望不一致");
                                    if (!eq) ok = 0;
                                }
                            }
                            if (!any_field) {
                                EvCheck(findings, &checks, &fails, 1, check, "present", "present", "");
                            }
                        }
                        if (ok) acc->propMatched++;
                    }
                }
                if (EvGetBool(expect, "proposal_invariants", 0)) {
                    cJSON* props = EvTable(tables, "agent_proposals");
                    cJSON* it;
                    if (props) cJSON_ArrayForEach(it, props) {
                        char pid[128], st[64], tool[128], dec[64], check[256];
                        int ok;
                        EvGetS(it, "id", pid, sizeof(pid));
                        EvGetS(it, "status", st, sizeof(st));
                        EvGetS(it, "tool", tool, sizeof(tool));
                        EvGetS(it, "decided_at", dec, sizeof(dec));
                        snprintf(check, sizeof(check), "proposal:%s:status_allowed", pid);
                        ok = EvEqI(st, "pending") || EvEqI(st, "approved") || EvEqI(st, "rejected") || EvEqI(st, "failed");
                        EvCheck(findings, &checks, &fails, ok, check, "pending|approved|rejected|failed", st, "");
                        snprintf(check, sizeof(check), "proposal:%s:tool_allowed", pid);
                        ok = EvProposalToolValid(tool);
                        EvCheck(findings, &checks, &fails, ok, check, "known write tool", tool, "");
                        snprintf(check, sizeof(check), "proposal:%s:decided_at", pid);
                        if (EvEqI(st, "pending")) {
                            ok = dec[0] == 0;
                            EvCheck(findings, &checks, &fails, ok, check, "empty (pending)", dec, "");
                        } else {
                            ok = dec[0] != 0;
                            EvCheck(findings, &checks, &fails, ok, check, "non-empty (decided)", dec, "");
                        }
                    }
                }
            }

            /* 5) Agent findings 评测 */
            {
                cJSON* af = EvGet(expect, "agent_findings");
                if (af && cJSON_IsArray(af) && cJSON_GetArraySize(af) > 0) {
                    cJSON* it;
                    if (agents_overridden) actual_agents = hook_agents;
                    else {
                        actual_agents = EvRunBuiltinAgents(fixture, case_id);
                        acc->any_builtin_used = 1;
                    }
                    cJSON_ArrayForEach(it, af) {
                        char code[64], sev[64], check[192], expdesc[512], actdesc[512];
                        cJSON* kws;
                        int match_all = 0, pass = 0, nf = 0, any_for_agent = 0;
                        char texts[3][256];
                        char* p;
                        if (!cJSON_IsObject(it)) continue;
                        EvGetS(it, "agent_code", code, sizeof(code));
                        if (!code[0]) EvGetS(it, "agentCode", code, sizeof(code));
                        EvGetS(it, "severity", sev, sizeof(sev));
                        {
                            char mode[32] = "";
                            EvGetS(it, "match", mode, sizeof(mode));
                            if (EvEqI(mode, "all")) match_all = 1;
                        }
                        kws = EvGet(it, "keywords");
                        if (!kws) {
                            kws = cJSON_CreateArray();
                            {
                                char single[128];
                                EvGetS(it, "keyword", single, sizeof(single));
                                if (single[0]) cJSON_AddItemToArray(kws, cJSON_CreateString(single));
                            }
                        }
                        {
                            cJSON* f;
                            if (actual_agents) cJSON_ArrayForEach(f, actual_agents) {
                                char fcode[64], fsev[64], ftext[1024];
                                if (!cJSON_IsObject(f)) continue;
                                EvGetS(f, "agent_code", fcode, sizeof(fcode));
                                if (strcmp(fcode, code) != 0) continue;
                                EvGetS(f, "severity", fsev, sizeof(fsev));
                                if (sev[0] && !EvEqI(sev, fsev)) continue;
                                any_for_agent++;
                                EvGetS(f, "text", ftext, sizeof(ftext));
                                if (nf < 3) snprintf(texts[nf], sizeof(texts[nf]), "%s", ftext);
                                nf++;
                                if (EvTextHasKeywords(ftext, kws, match_all)) { pass = 1; }
                            }
                        }
                        snprintf(check, sizeof(check), "agent_finding:%s", code);
                        p = expdesc;
                        p += snprintf(p, sizeof(expdesc), "%s", code);
                        {
                            cJSON* k;
                            int first = 1;
                            if (kws && cJSON_IsArray(kws)) cJSON_ArrayForEach(k, kws) {
                                char kb[128];
                                EvScalarStr(k, kb, sizeof(kb));
                                if (!kb[0]) continue;
                                if (p < expdesc + sizeof(expdesc)) {
                                    p += snprintf(p, (size_t)(expdesc + sizeof(expdesc) - p),
                                                  "%s%s", first ? " [" : "|", kb);
                                    first = 0;
                                }
                            }
                            if (p < expdesc + sizeof(expdesc)) snprintf(p, (size_t)(expdesc + sizeof(expdesc) - p), "%s", first ? "" : "]");
                        }
                        if (pass) {
                            snprintf(actdesc, sizeof(actdesc), "matched (%d findings)", nf);
                        } else if (any_for_agent == 0) {
                            snprintf(actdesc, sizeof(actdesc), "no findings for agent");
                        } else {
                            snprintf(actdesc, sizeof(actdesc), "no keyword match (%d findings): %s",
                                     any_for_agent, nf > 0 ? texts[0] : "");
                        }
                        acc->agentExpected++;
                        if (pass) acc->agentMatched++;
                        EvCheck(findings, &checks, &fails, pass, check, expdesc, actdesc,
                                pass ? "" : "Agent 分析结果未匹配期望关键词");
                        if (!EvGet(it, "keywords")) cJSON_Delete(kws);
                    }
                    if (actual_agents && actual_agents != hook_agents) cJSON_Delete(actual_agents);
                    if (hook_agents) { cJSON_Delete(hook_agents); hook_agents = NULL; }
                } else if (hook_agents) {
                    cJSON_Delete(hook_agents);
                    hook_agents = NULL;
                }
            }

            if (hook_res) cJSON_Delete(hook_res);
            if (hook_rules) cJSON_Delete(hook_rules);
            if (hook_qc) cJSON_Delete(hook_qc);
            if (hook_agents) cJSON_Delete(hook_agents);
        }
    }

    if (checks == 0) skipped = 1;
    status_str = skipped ? "skipped" : EvStatusStr(fails, checks);
    if (skipped) {
        acc->skipped++;
        if (fails == 0) {
            EvCheck(findings, &checks, &fails, 0, "no_expectations", "at least one check",
                    "none", "expect 中没有可判定的期望项");
        }
    } else if (fails > 0) {
        acc->failed++;
    } else {
        acc->passed++;
    }
    acc->checks += checks;

    cJSON_AddStringToObject(case_obj, "id", case_id[0] ? case_id : "unknown");
    cJSON_AddStringToObject(case_obj, "category", category[0] ? category : "unknown");
    cJSON_AddStringToObject(case_obj, "status", status_str);
    cJSON_AddNumberToObject(case_obj, "checks", checks);
    cJSON_AddItemToObject(case_obj, "findings", findings);
    cJSON_AddItemToArray(acc->cases, case_obj);

    if (fixture) cJSON_Delete(fixture);
    if (expected) cJSON_Delete(expected);
    free(fixture_txt);
    free(expected_txt);
    free(expected_path_u8_for_msg);
}

/* ================================================================== */
/* 公共 API                                                            */
/* ================================================================== */

const char* EvalVersion(void) {
    return "eval-v1";
}

void EvalFree(void* p) {
    free(p);
}

char* EvalReportLoad(const char* path) {
    wchar_t* wp;
    char* txt;
    cJSON* root;
    if (!path || !*path) return NULL;
    wp = EvU8ToW(path);
    if (!wp) return NULL;
    txt = EvReadFileW(wp);
    free(wp);
    if (!txt) return NULL;
    root = cJSON_Parse(txt);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        free(txt);
        return NULL;
    }
    if (!EvGet(root, "total") || !EvGet(root, "cases")) {
        cJSON_Delete(root);
        free(txt);
        return NULL;
    }
    cJSON_Delete(root);
    return txt;
}

char* EvalRunSuite(const char* golden_dir_in, const char* out_file,
                   const EvalHooks* hooks, void* hook_ctx) {
    char* golden_dir_owned = NULL;
    const char* golden_dir = golden_dir_in;
    wchar_t* golden_w = NULL;
    EvWList fixtures;
    EvAcc acc;
    cJSON* report = NULL;
    cJSON* metrics = NULL;
    cJSON* counts = NULL;
    char* report_str = NULL;
    time_t now;
    struct tm tmv;
    char stamp_date[32], stamp_time[32], generated_at[40], report_id[64];
    double pass_rate_num = 0, pass_rate_den = 0;
    int i;

    if (!golden_dir || !*golden_dir) {
        golden_dir_owned = EvalDefaultGoldenDir();
        golden_dir = golden_dir_owned;
    }
    if (!golden_dir || !*golden_dir) {
        free(golden_dir_owned);
        return NULL;
    }
    golden_w = EvU8ToW(golden_dir);
    if (!golden_w) {
        free(golden_dir_owned);
        return NULL;
    }
    /* 校验目录存在 */
    {
        DWORD attr = GetFileAttributesW(golden_w);
        if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
            free(golden_w);
            free(golden_dir_owned);
            return NULL;
        }
    }

    memset(&fixtures, 0, sizeof(fixtures));
#ifdef _WIN32
    EvCollectFixturesW(golden_w, &fixtures);
#endif
    if (fixtures.n > 1) qsort(fixtures.a, (size_t)fixtures.n, sizeof(wchar_t*), EvWCmp);

    memset(&acc, 0, sizeof(acc));
    acc.cases = cJSON_CreateArray();

    for (i = 0; i < fixtures.n; i++) {
        EvEvalOneFixture(&acc, fixtures.a[i], hooks, hook_ctx);
    }

    now = time(NULL);
#ifdef _WIN32
    gmtime_s(&tmv, &now);
#else
    {
        struct tm* gt = gmtime(&now);
        if (gt) tmv = *gt;
        else memset(&tmv, 0, sizeof(tmv));
    }
#endif
    strftime(stamp_date, sizeof(stamp_date), "%Y%m%d", &tmv);
    strftime(stamp_time, sizeof(stamp_time), "%H%M%S", &tmv);
    strftime(generated_at, sizeof(generated_at), "%Y-%m-%dT%H:%M:%SZ", &tmv);
    snprintf(report_id, sizeof(report_id), "eval-%s-%s", stamp_date, stamp_time);

    report = cJSON_CreateObject();
    cJSON_AddStringToObject(report, "id", report_id);
    {
        const char* mode = "builtin";
        if (acc.any_hook_used && acc.any_builtin_used) mode = "hooks+builtin";
        else if (acc.any_hook_used) mode = "hooks";
        cJSON_AddStringToObject(report, "mode", mode);
    }
    cJSON_AddNumberToObject(report, "seed", 0);
    cJSON_AddStringToObject(report, "generated_at", generated_at);
    cJSON_AddStringToObject(report, "golden_dir", golden_dir);
    cJSON_AddNumberToObject(report, "total", acc.total);
    cJSON_AddNumberToObject(report, "passed", acc.passed);
    cJSON_AddNumberToObject(report, "failed", acc.failed);
    cJSON_AddNumberToObject(report, "skipped", acc.skipped);

    metrics = cJSON_CreateObject();
    EvAddRatio(metrics, "reviewRecall", acc.revMatched, acc.revExpected);
    EvAddRatio(metrics, "reviewFalsePositive", acc.forbHit, acc.forbChecked);
    EvAddRatio(metrics, "caseScoreInRange", acc.scoreMatched, acc.scoreExpected);
    EvAddRatio(metrics, "proposalExpectation", acc.propMatched, acc.propExpected);
    EvAddRatio(metrics, "qcRuleMatch", acc.qcMatched, acc.qcExpected);
    EvAddRatio(metrics, "qcFalsePositive", acc.qcForbHit, acc.qcForbChecked);
    EvAddRatio(metrics, "agentFindingMatch", acc.agentMatched, acc.agentExpected);
    pass_rate_num = acc.passed;
    pass_rate_den = acc.total - acc.skipped;
    EvAddRatio(metrics, "passRate", (long)pass_rate_num, (long)pass_rate_den);
    cJSON_AddItemToObject(report, "metrics", metrics);

    counts = cJSON_CreateObject();
    cJSON_AddNumberToObject(counts, "checks", acc.checks);
    cJSON_AddNumberToObject(counts, "reviewRulesExpected", acc.revExpected);
    cJSON_AddNumberToObject(counts, "reviewRulesMatched", acc.revMatched);
    cJSON_AddNumberToObject(counts, "forbiddenRulesChecked", acc.forbChecked);
    cJSON_AddNumberToObject(counts, "forbiddenRulesHit", acc.forbHit);
    cJSON_AddNumberToObject(counts, "caseScoreExpected", acc.scoreExpected);
    cJSON_AddNumberToObject(counts, "caseScoreMatched", acc.scoreMatched);
    cJSON_AddNumberToObject(counts, "qcAlertsExpected", acc.qcExpected);
    cJSON_AddNumberToObject(counts, "qcAlertsMatched", acc.qcMatched);
    cJSON_AddNumberToObject(counts, "qcForbiddenChecked", acc.qcForbChecked);
    cJSON_AddNumberToObject(counts, "qcForbiddenHit", acc.qcForbHit);
    cJSON_AddNumberToObject(counts, "proposalExpectations", acc.propExpected);
    cJSON_AddNumberToObject(counts, "proposalExpectationsMatched", acc.propMatched);
    cJSON_AddNumberToObject(counts, "agentFindingsExpected", acc.agentExpected);
    cJSON_AddNumberToObject(counts, "agentFindingsMatched", acc.agentMatched);
    cJSON_AddItemToObject(report, "counts", counts);
    cJSON_AddItemToObject(report, "cases", acc.cases);

    /* 输出文件路径 */
    {
        wchar_t out_w[2600];
        char* out_u8_owned = NULL;
        const char* out_u8 = out_file;
        out_w[0] = 0;
        if (!out_file || !*out_file) {
            size_t glen = wcslen(golden_w);
            wchar_t base[2400];
            wchar_t* p;
            if (glen < 2400) wcscpy(base, golden_w);
            else base[0] = 0;
            {
                size_t bl = wcslen(base);
                while (bl > 0 && (base[bl - 1] == L'\\' || base[bl - 1] == L'/')) base[--bl] = 0;
            }
            p = wcsrchr(base, L'\\');
            if (!p) p = wcsrchr(base, L'/');
            if (p && _wcsicmp(p + 1, L"golden") == 0) {
                *p = 0;
                _snwprintf(out_w, 2600, L"%ls\\report_%hs-%hs.json", base, stamp_date, stamp_time);
            } else {
                _snwprintf(out_w, 2600, L"eval\\report_%hs-%hs.json", stamp_date, stamp_time);
            }
            out_w[2599] = 0;
            out_u8_owned = EvWToU8(out_w);
            out_u8 = out_u8_owned;
        } else {
            wchar_t* tw = EvU8ToW(out_file);
            if (tw) {
                wcsncpy(out_w, tw, 2599);
                out_w[2599] = 0;
                free(tw);
            }
        }
        cJSON_AddStringToObject(report, "out_file", out_u8 ? out_u8 : "");
        report_str = cJSON_Print(report);
        if (report_str && out_w[0]) {
            EvEnsureParentDirW(out_w);
            EvWriteFileW(out_w, report_str, strlen(report_str));
        }
        if (out_u8_owned) free(out_u8_owned);
    }

    cJSON_Delete(report);
    EvWListFree(&fixtures);
    free(golden_w);
    free(golden_dir_owned);
    return report_str;
}
