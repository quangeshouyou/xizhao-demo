#define _CRT_SECURE_NO_WARNINGS
#include "forensics.h"
#include "db.h"
#include "kg.h"
#include "cJSON.h"
#include "path_guard.h"

#include <windows.h>
#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <wchar.h>

#ifdef XIZHAO_OHOS
/* 鸿蒙无 Python：取证解析插件由纯 C 原生实现执行（ohos/xz_fx_dispatch.c） */
extern int XzForensicsRunPlugin(const char* pluginId, const char* jobJsonPath,
                                const char* outNdjsonPath, const char* errPath,
                                int timeoutSec, int* exitCode, int* timedOut,
                                char* err, int ecap);
#endif

#define FX_MAX_PLUGINS        32
#define FX_DEFAULT_TIMEOUT    60
#define FX_MAX_TIMEOUT        600
#define FX_MAX_OUTPUT         (50ULL * 1024ULL * 1024ULL)
#define FX_MAX_ENTITIES       100000
#define FX_MAX_LINK_ROWS      100000
#define FX_MAX_LINES          300000
#define FX_MAX_SCRIPT_BYTES   (5ULL * 1024ULL * 1024ULL)
#define FX_JOB_PROCESS_MEM    (1024ULL * 1024ULL * 1024ULL)
#define FX_JOB_ACTIVE_PROCS   16

/* ---- 基础工具 ------------------------------------------------------------ */

static void FxCopyS(char* d, int cap, const char* s) {
    if (!d || cap <= 0) return;
    _snprintf(d, (size_t)cap, "%s", s ? s : "");
    d[cap - 1] = 0;
}

static void FxSetErr(char* err, int cap, const char* fmt, ...) {
    if (!err || cap <= 0) return;
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf(err, (size_t)cap, fmt, ap);
    err[cap - 1] = 0;
    va_end(ap);
}

static char* FxStrDup(const char* s) {
    return _strdup(s ? s : "");
}

static const char* FxJStr(cJSON* o, const char* k) {
    if (!o) return "";
    cJSON* it = cJSON_GetObjectItemCaseSensitive(o, k);
    if (it && cJSON_IsString(it) && it->valuestring) return it->valuestring;
    return "";
}

static double FxJNum(cJSON* o, const char* k, double def) {
    if (!o) return def;
    cJSON* it = cJSON_GetObjectItemCaseSensitive(o, k);
    if (it && cJSON_IsNumber(it)) return it->valuedouble;
    return def;
}

static char* FxErrJson(const char* code, const char* message) {
    cJSON* o = cJSON_CreateObject();
    char* s;
    if (!o) return _strdup("{\"ok\":false,\"code\":\"E_INTERNAL\",\"message\":\"内存不足\"}");
    cJSON_AddBoolToObject(o, "ok", 0);
    cJSON_AddStringToObject(o, "code", code ? code : "E_INTERNAL");
    cJSON_AddStringToObject(o, "message", message ? message : "失败");
    s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s ? s : _strdup("{\"ok\":false,\"code\":\"E_INTERNAL\",\"message\":\"内存不足\"}");
}

static void FxEnsureDirW(const wchar_t* p) {
    if (p && p[0]) CreateDirectoryW(p, NULL);
}

static int FxFileExistsW(const wchar_t* p) {
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES;
}

static int FxIsDirW(const wchar_t* p) {
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

static void QuoteArgW(const wchar_t* in, wchar_t* out, int cap) {
    int j = 0;
    if (cap <= 2) { if (cap > 0) out[0] = 0; return; }
    out[j++] = L'"';
    int backslashes = 0;
    for (int i = 0; in[i] && j < cap - 4; i++) {
        if (in[i] == L'\\') {
            backslashes++;
            out[j++] = in[i];
        } else if (in[i] == L'"') {
            for (int k = 0; k < backslashes; k++) if (j < cap - 4) out[j++] = L'\\';
            if (j < cap - 4) out[j++] = L'\\';
            if (j < cap - 4) out[j++] = L'"';
            backslashes = 0;
        } else {
            backslashes = 0;
            out[j++] = in[i];
        }
    }
    for (int k = 0; k < backslashes; k++) if (j < cap - 3) out[j++] = L'\\';
    out[j++] = L'"';
    out[j] = 0;
}

static int ReadWholeFileW(const wchar_t* path, unsigned char** out, size_t* outn, size_t maxBytes) {
    *out = NULL; *outn = 0;
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(f, &sz) || sz.QuadPart < 0 || (unsigned long long)sz.QuadPart > maxBytes) {
        CloseHandle(f);
        return 0;
    }
    size_t n = (size_t)sz.QuadPart;
    unsigned char* buf = (unsigned char*)malloc(n + 1);
    if (!buf) { CloseHandle(f); return 0; }
    DWORD got = 0, total = 0;
    while (total < n) {
        DWORD want = (DWORD)((n - total) > 1048576 ? 1048576 : (n - total));
        if (!ReadFile(f, buf + total, want, &got, NULL) || got == 0) {
            free(buf); CloseHandle(f); return 0;
        }
        total += got;
    }
    buf[n] = 0;
    CloseHandle(f);
    *out = buf;
    *outn = n;
    return 1;
}

static int WriteUtf8FileW(const wchar_t* path, const char* data, size_t n) {
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    DWORD off = 0;
    int ok = 1;
    while (off < n) {
        DWORD w = 0;
        DWORD want = (DWORD)((n - off) > 1048576 ? 1048576 : (n - off));
        if (!WriteFile(f, data + off, want, &w, NULL) || w == 0) { ok = 0; break; }
        off += w;
    }
    CloseHandle(f);
    return ok;
}

/* ---- SHA-256 ------------------------------------------------------------- */

static int Sha256FileW(const wchar_t* path, char out[65]) {
    static const char* hx = "0123456789abcdef";
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE h = NULL;
    UCHAR hash[32];
    int ok = 0;
    out[0] = 0;
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) == 0) {
        if (BCryptCreateHash(alg, &h, NULL, 0, NULL, 0, 0) == 0) {
            unsigned char buf[65536];
            DWORD got = 0;
            int readok = 1;
            for (;;) {
                if (!ReadFile(f, buf, sizeof(buf), &got, NULL)) { readok = 0; break; }
                if (got == 0) break;
                if (BCryptHashData(h, buf, got, 0) != 0) { readok = 0; break; }
            }
            if (readok && BCryptFinishHash(h, hash, 32, 0) == 0) {
                for (int i = 0; i < 32; i++) {
                    out[i * 2] = hx[hash[i] >> 4];
                    out[i * 2 + 1] = hx[hash[i] & 15];
                }
                out[64] = 0;
                ok = 1;
            }
            BCryptDestroyHash(h);
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    CloseHandle(f);
    return ok;
}

typedef struct { char** items; int count; int cap; } StrList;

static void StrListAdd(StrList* l, const char* s) {
    if (!l || !s) return;
    if (l->count >= l->cap) {
        if (l->count >= 20000) return;
        int ncap = l->cap ? l->cap * 2 : 64;
        char** ni = (char**)realloc(l->items, (size_t)ncap * sizeof(char*));
        if (!ni) return;
        l->items = ni;
        l->cap = ncap;
    }
    l->items[l->count++] = FxStrDup(s);
}

static int StrListCmp(const void* a, const void* b) {
    return strcmp(*(const char* const*)a, *(const char* const*)b);
}

static void WalkDirCollect(const wchar_t* root, const wchar_t* rel, StrList* out, int depth) {
    if (depth > 8 || out->count >= 20000) return;
    wchar_t dir[1024];
    if (rel[0]) _snwprintf(dir, 1024, L"%s\\%s", root, rel);
    else _snwprintf(dir, 1024, L"%s", root);
    dir[1023] = 0;
    WIN32_FIND_DATAW fd;
    wchar_t pat[1100];
    _snwprintf(pat, 1100, L"%s\\*", dir);
    pat[1099] = 0;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        wchar_t nrel[1024];
        if (rel[0]) _snwprintf(nrel, 1024, L"%s/%s", rel, fd.cFileName);
        else _snwprintf(nrel, 1024, L"%s", fd.cFileName);
        nrel[1023] = 0;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            WalkDirCollect(root, nrel, out, depth + 1);
        } else {
            char* u8 = W2U8_Alloc(nrel);
            if (u8) {
                char line[1300];
                _snprintf(line, sizeof(line), "%s|%llu", u8, (unsigned long long)fd.nFileSizeLow |
                          ((unsigned long long)fd.nFileSizeHigh << 32));
                line[sizeof(line) - 1] = 0;
                StrListAdd(out, line);
                free(u8);
            }
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

static int Sha256DirW(const wchar_t* path, char out[65]) {
    StrList l;
    memset(&l, 0, sizeof(l));
    WalkDirCollect(path, L"", &l, 0);
    if (l.count > 0) qsort(l.items, (size_t)l.count, sizeof(char*), StrListCmp);
    size_t total = 1;
    for (int i = 0; i < l.count; i++) total += strlen(l.items[i]) + 1;
    if (total > 4 * 1024 * 1024) total = 4 * 1024 * 1024;
    char* buf = (char*)malloc(total);
    int ok = 0;
    if (buf) {
        size_t used = 0;
        for (int i = 0; i < l.count && used < total - 1; i++) {
            size_t n = strlen(l.items[i]);
            if (used + n + 1 > total - 1) n = total - 1 - used - 1;
            memcpy(buf + used, l.items[i], n);
            used += n;
            buf[used++] = '\n';
        }
        buf[used] = 0;
        /* Sha256Hex 内部使用 strlen，因此规范化缓冲中无 NUL */
        Sha256Hex(buf, out);
        ok = out[0] != 0;
        free(buf);
    }
    for (int i = 0; i < l.count; i++) free(l.items[i]);
    free(l.items);
    return ok;
}

/* ---- 表结构 -------------------------------------------------------------- */

void ForensicsEnsureTables(void) {
    if (!g_db) return;
    DbLock();
    DbRun("CREATE TABLE IF NOT EXISTS parser_plugins("
          "id TEXT PRIMARY KEY, name TEXT, version TEXT, dir_path TEXT, script_path TEXT, "
          "accepts_ext TEXT, accepts_magic TEXT, capabilities TEXT, limits_json TEXT, "
          "manifest_json TEXT, installed_at TEXT, manifest_sha256 TEXT, script_sha256 TEXT)", NULL, 0);
    DbRun("ALTER TABLE parser_plugins ADD COLUMN manifest_sha256 TEXT", NULL, 0);
    DbRun("ALTER TABLE parser_plugins ADD COLUMN script_sha256 TEXT", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS ingestion_plugins_jobs("
          "id TEXT PRIMARY KEY, case_id TEXT, evidence_id TEXT, input_path TEXT, source_file TEXT, "
          "input_sha256 TEXT, plugin_id TEXT, plugin_version TEXT, status TEXT, options_json TEXT, "
          "result_json TEXT, error TEXT, error_code TEXT, entity_count INTEGER DEFAULT 0, "
          "link_count INTEGER DEFAULT 0, summary_json TEXT, "
          "created_at TEXT, started_at TEXT, finished_at TEXT, updated_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_fx_jobs_case ON ingestion_plugins_jobs(case_id)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_fx_jobs_created ON ingestion_plugins_jobs(created_at)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS parser_entities("
          "seq INTEGER PRIMARY KEY AUTOINCREMENT, entity_id TEXT NOT NULL, job_id TEXT, "
          "case_id TEXT, type TEXT, source_file TEXT, source_sha256 TEXT, "
          "confidence REAL DEFAULT 0, confidence_basis TEXT, observed_at TEXT, time_raw TEXT, "
          "attrs_json TEXT, provenance_json TEXT, created_at TEXT, UNIQUE(job_id, entity_id))", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_fx_ent_case ON parser_entities(case_id)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_fx_ent_type ON parser_entities(type)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_fx_ent_job ON parser_entities(job_id)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS parser_entity_links("
          "id INTEGER PRIMARY KEY AUTOINCREMENT, job_id TEXT, case_id TEXT, "
          "from_id TEXT, to_id TEXT, rel TEXT, confidence REAL DEFAULT 0, basis TEXT, "
          "provenance_json TEXT, created_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_fx_link_job ON parser_entity_links(job_id)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_fx_link_case ON parser_entity_links(case_id)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS evidence_analysis("
          "id TEXT PRIMARY KEY, evidence_id TEXT, kind TEXT, result TEXT, created_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_evidence_analysis_ev ON evidence_analysis(evidence_id)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS case_events("
          "seq INTEGER PRIMARY KEY AUTOINCREMENT, case_id TEXT, actor TEXT, kind TEXT, "
          "detail TEXT, at TEXT, prev_hash TEXT, hash TEXT)", NULL, 0);
    DbUnlock();
}

/* ---- 插件扫描与匹配 ------------------------------------------------------ */

typedef struct {
    char id[64];
    char name[256];
    char version[64];
    char dir_path[1024];
    char script_path[1024];
    char accepts_ext[1024];
    char accepts_magic[1024];
    char capabilities[512];
    char limits_json[2048];
    char manifest_json[16384];
    char manifest_sha256[65];
    char script_sha256[65];
} FxPlugin;

static void JoinJsonStringArray(cJSON* arr, const char* prefix, char* out, int cap) {
    out[0] = 0;
    if (!arr || !cJSON_IsArray(arr)) return;
    int n = cJSON_GetArraySize(arr);
    size_t used = 0;
    for (int i = 0; i < n; i++) {
        cJSON* it = cJSON_GetArrayItem(arr, i);
        if (!it || !cJSON_IsString(it) || !it->valuestring) continue;
        if (used + strlen(it->valuestring) + strlen(prefix) + 3 >= (size_t)cap) break;
        if (used) out[used++] = ',';
        size_t pl = strlen(prefix);
        memcpy(out + used, prefix, pl);
        used += pl;
        size_t sl = strlen(it->valuestring);
        memcpy(out + used, it->valuestring, sl);
        used += sl;
    }
    out[used] = 0;
}

static void BuildMagicString(cJSON* arr, char* out, int cap) {
    out[0] = 0;
    if (!arr || !cJSON_IsArray(arr)) return;
    int n = cJSON_GetArraySize(arr);
    size_t used = 0;
    for (int i = 0; i < n; i++) {
        cJSON* it = cJSON_GetArrayItem(arr, i);
        const char* hex = NULL;
        long off = 0;
        char offbuf[32] = "0";
        if (it && cJSON_IsString(it) && it->valuestring) {
            hex = it->valuestring;
        } else if (it && cJSON_IsObject(it)) {
            hex = FxJStr(it, "hex");
            if (!hex[0]) hex = FxJStr(it, "magic");
            off = (long)FxJNum(it, "offset", 0);
            _snprintf(offbuf, sizeof(offbuf), "%ld", off);
        }
        if (!hex || !hex[0]) continue;
        /* 去掉冒号/空格 */
        char clean[256];
        int j = 0;
        for (int k = 0; hex[k] && j < (int)sizeof(clean) - 1; k++) {
            char c = hex[k];
            if (c == ':' || c == ' ' || c == '\t') continue;
            if (c >= 'A' && c <= 'F') c = (char)(c - 'A' + 'a');
            clean[j++] = c;
        }
        clean[j] = 0;
        if (used + strlen(offbuf) + strlen(clean) + 4 >= (size_t)cap) break;
        if (used) out[used++] = ',';
        used += (size_t)_snprintf(out + used, (size_t)cap - used, "%s:%s", offbuf, clean);
    }
    out[used] = 0;
}

/* 路径规范化/包含校验：所有插件目录与脚本必须落在 plugins 根目录内 */
static int FxCanonPathW(const wchar_t* in, wchar_t* out, int cap) {
    if (!in || !out || cap <= 0) return 0;
    DWORD n = GetFullPathNameW(in, (DWORD)cap, out, NULL);
    if (n == 0 || n >= (DWORD)cap) { out[0] = 0; return 0; }
    return 1;
}

static void FxStripTrailSlashW(wchar_t* p) {
    size_t n = p ? wcslen(p) : 0;
    while (n > 0 && (p[n - 1] == L'\\' || p[n - 1] == L'/')) p[--n] = 0;
}

static int FxPathUnderRootW(const wchar_t* path, const wchar_t* root) {
    if (!path || !path[0] || !root || !root[0]) return 0;
    size_t rl = wcslen(root);
    if (_wcsnicmp(path, root, rl) != 0) return 0;
    return path[rl] == L'\\' || path[rl] == L'/';
}

static int FxPluginsRootW(wchar_t* out, int cap) {
    wchar_t exedir[MAX_PATH] = { 0 };
    GetModuleFileNameW(NULL, exedir, MAX_PATH);
    wchar_t* sl = wcsrchr(exedir, L'\\');
    if (sl) sl[1] = 0;
    wchar_t pdir[1024];
    _snwprintf(pdir, 1024, L"%splugins", exedir);
    pdir[1023] = 0;
    /* 严格限定为 exe 目录下 plugins（拒绝任意绝对路径/上级目录逃逸），不再回退到硬编码路径 */
    if (!FxIsDirW(pdir)) return 0;
    if (!FxCanonPathW(pdir, out, cap)) return 0;
    FxStripTrailSlashW(out);
    return 1;
}

static int FxFileSizeOkW(const wchar_t* path, unsigned long long maxBytes, unsigned long long* sizeOut) {
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (sizeOut) *sizeOut = 0;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad)) return 0;
    if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return 0;
    if (fad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return 0;
    unsigned long long sz = ((unsigned long long)fad.nFileSizeHigh << 32) | (unsigned long long)fad.nFileSizeLow;
    if (sizeOut) *sizeOut = sz;
    return sz <= maxBytes;
}

/* 校验脚本：规范化后必须位于 dirRoot 内、存在、非目录、大小 <= 5MB */
static int FxValidateScriptInDirW(const wchar_t* dirRootCanon, const wchar_t* cand,
                                  wchar_t* canonOut, int canonCap, char* err, int ecap) {
    wchar_t canon[1200];
    if (!FxCanonPathW(cand, canon, 1200) || !FxPathUnderRootW(canon, dirRootCanon)) {
        FxSetErr(err, ecap, "插件脚本路径越界（必须位于插件目录内）");
        return 0;
    }
    if (!FxFileExistsW(canon)) {
        FxSetErr(err, ecap, "插件脚本不存在");
        return 0;
    }
    unsigned long long sz = 0;
    if (!FxFileSizeOkW(canon, FX_MAX_SCRIPT_BYTES, &sz)) {
        FxSetErr(err, ecap, "插件脚本超过 5MB 上限或不是普通文件");
        return 0;
    }
    if (canonOut && canonCap > 0) {
        wcsncpy_s(canonOut, (size_t)canonCap, canon, _TRUNCATE);
    }
    return 1;
}

/* 在 prefix(不含尾部 \) 下查找第一个 .py 文件 */
static int FindFirstPy(const wchar_t* dir, wchar_t* out, int cap) {
    wchar_t pat[1100];
    _snwprintf(pat, 1100, L"%s\\*.py", dir);
    pat[1099] = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int ok = 0;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            _snwprintf(out, (size_t)cap, L"%s\\%s", dir, fd.cFileName);
            out[cap - 1] = 0;
            ok = 1;
            break;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return ok;
}

#ifdef XIZHAO_OHOS
/* 鸿蒙没有 Python 与 plugins/ 脚本：注册 5 个内置原生解析插件（与桌面 manifest 元数据一致） */
static int XzRegisterBuiltinPlugins(char* err, int ecap) {
    static const struct {
        const char* id; const char* name; const char* ext; const char* magic; const char* cap;
    } B[] = {
        { "apk", "APK 安装包解析器", ".apk", "0:504b0304",
          "apk-manifest,permissions,dex-strings,file-inventory" },
        { "evtx", "Windows EVTX 日志解析器", ".evtx", "0:456c6646696c6500",
          "evtx-chunks,event-records,heuristic-event-fields" },
        { "mobile", "手机备份解析器（Android AB / iOS 备份）", ".ab,.zip",
          "0:414e44524f4944204241434b55500a",
          "android-ab,ios-backup-dir,ios-backup-zip,device,files,apps,accounts" },
        { "pcap", "PCAP 流量包解析器", ".pcap,.pcapng,.cap",
          "0:d4c3b2a1,0:a1b2c3d4,0:4d3cb2a1,0:a1b23c4d,0:0a0d0d0a",
          "pcap-classic,pcapng-minimal,flow-stats,dns,http-plaintext" },
        { "ufdr", "UFDR 取证报告解析器", ".ufdr", "0:504b0304",
          "ufdr-zip,report-xml,device,account,message,call,contact,file,location,event" },
    };
    if (err && ecap > 0) err[0] = 0;
    if (!g_db) {
        FxSetErr(err, ecap, "数据库未就绪");
        return 0;
    }
    ForensicsEnsureTables();
    char now[32];
    NowStr(now, sizeof(now));
    DbLock();
    S.exec(g_db, "DELETE FROM parser_plugins", NULL, NULL, NULL);
    for (int i = 0; i < (int)(sizeof(B) / sizeof(B[0])); i++) {
        char dirp[64], scriptp[64], man[512];
        _snprintf(dirp, sizeof(dirp), "builtin/%s", B[i].id);
        _snprintf(scriptp, sizeof(scriptp), "builtin:%s", B[i].id);
        _snprintf(man, sizeof(man),
                  "{\"id\":\"%s\",\"name\":\"%s\",\"version\":\"1.0.0\",\"script\":\"builtin\"}",
                  B[i].id, B[i].name);
        const char* ps[13] = {
            B[i].id, B[i].name, "1.0.0", dirp, scriptp, B[i].ext, B[i].magic, B[i].cap,
            "{\"timeout_sec\":60,\"max_output_bytes\":52428800,\"max_entities\":100000}",
            man, "", "", now
        };
        DbRun("INSERT OR REPLACE INTO parser_plugins(id,name,version,dir_path,script_path,"
              "accepts_ext,accepts_magic,capabilities,limits_json,manifest_json,"
              "manifest_sha256,script_sha256,installed_at) "
              "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)", ps, 13);
    }
    DbUnlock();
    return (int)(sizeof(B) / sizeof(B[0]));
}
#endif

int ForensicsScanPlugins(char* err, int ecap) {
    if (err && ecap > 0) err[0] = 0;
    wchar_t pdir[1024];
    if (!FxPluginsRootW(pdir, 1024)) {
#ifdef XIZHAO_OHOS
        return XzRegisterBuiltinPlugins(err, ecap);
#else
        FxSetErr(err, ecap, "未找到插件目录 plugins/");
        return 0;
#endif
    }
    if (!g_db) {
        FxSetErr(err, ecap, "数据库未就绪");
        return 0;
    }
    ForensicsEnsureTables();
    FxPlugin* list = (FxPlugin*)calloc(FX_MAX_PLUGINS, sizeof(FxPlugin));
    if (!list) {
        FxSetErr(err, ecap, "内存不足");
        return 0;
    }
    int count = 0;
    wchar_t pat[1100];
    _snwprintf(pat, 1100, L"%s\\*", pdir);
    pat[1099] = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue; /* 拒绝 junction/符号链接逃逸 */
            if (count >= FX_MAX_PLUGINS) break;
            wchar_t dirwRaw[1024], dirw[1200];
            _snwprintf(dirwRaw, 1024, L"%s\\%s", pdir, fd.cFileName);
            dirwRaw[1023] = 0;
            if (!FxCanonPathW(dirwRaw, dirw, 1200)) continue;
            FxStripTrailSlashW(dirw);
            if (!FxPathUnderRootW(dirw, pdir)) continue;
            wchar_t manw[1300];
            _snwprintf(manw, 1300, L"%s\\manifest.json", dirw);
            manw[1299] = 0;
            {
                wchar_t manCanon[1200];
                if (!FxCanonPathW(manw, manCanon, 1200) || !FxPathUnderRootW(manCanon, pdir)) continue;
            }
            unsigned char* raw = NULL;
            size_t rawn = 0;
            if (!ReadWholeFileW(manw, &raw, &rawn, 262144)) continue;
            cJSON* m = cJSON_Parse((const char*)raw);
            if (!m) { free(raw); continue; }
            FxPlugin* p = &list[count];
            memset(p, 0, sizeof(*p));
            {
                char msha[65] = { 0 };
                if (Sha256FileW(manw, msha)) FxCopyS(p->manifest_sha256, sizeof(p->manifest_sha256), msha);
            }
            char* dirU8 = W2U8_Alloc(dirw);
            char* dirnameU8 = W2U8_Alloc(fd.cFileName);
            FxCopyS(p->id, sizeof(p->id), FxJStr(m, "id"));
            if (!p->id[0] && dirnameU8) {
                FxCopyS(p->id, sizeof(p->id), dirnameU8);
                for (char* q = p->id; *q; q++) *q = (char)tolower((unsigned char)*q);
            }
            FxCopyS(p->name, sizeof(p->name), FxJStr(m, "name"));
            if (!p->name[0]) FxCopyS(p->name, sizeof(p->name), p->id);
            FxCopyS(p->version, sizeof(p->version), FxJStr(m, "version"));
            if (!p->version[0]) FxCopyS(p->version, sizeof(p->version), "0.0.0");
            FxCopyS(p->dir_path, sizeof(p->dir_path), dirU8 ? dirU8 : "");
            JoinJsonStringArray(cJSON_GetObjectItemCaseSensitive(m, "accepts_extensions"), "", p->accepts_ext, sizeof(p->accepts_ext));
            BuildMagicString(cJSON_GetObjectItemCaseSensitive(m, "accepts_magic"), p->accepts_magic, sizeof(p->accepts_magic));
            JoinJsonStringArray(cJSON_GetObjectItemCaseSensitive(m, "capabilities"), "", p->capabilities, sizeof(p->capabilities));
            cJSON* lim = cJSON_GetObjectItemCaseSensitive(m, "limits");
            if (lim && cJSON_IsObject(lim)) {
                char* ls = cJSON_PrintUnformatted(lim);
                if (ls) { FxCopyS(p->limits_json, sizeof(p->limits_json), ls); free(ls); }
            }
            if (!p->limits_json[0]) FxCopyS(p->limits_json, sizeof(p->limits_json), "{}");
            /* manifest_json 重新序列化保证安全 */
            {
                char* ms = cJSON_PrintUnformatted(m);
                if (ms) { FxCopyS(p->manifest_json, sizeof(p->manifest_json), ms); free(ms); }
            }
            /* 脚本路径：manifest 指定的脚本名必须为纯文件名（拒绝 .. / 绝对路径 / 分隔符），
             * 且规范化后必须位于插件目录内；缺省按 <id>_parser.py / 首个 .py 查找。 */
            {
                const char* sname = FxJStr(m, "script");
                wchar_t sw[1300];
                sw[0] = 0;
                int found = 0;
                int manifestScriptBad = 0;
                if (sname[0]) {
                    size_t sn = strlen(sname);
                    if (sn > 200) manifestScriptBad = 1;
                    for (size_t k = 0; k < sn && !manifestScriptBad; k++) {
                        unsigned char c = (unsigned char)sname[k];
                        if (c == '/' || c == '\\' || c == ':' || c < 0x20 || c == 0x7f) manifestScriptBad = 1;
                    }
                    if (strstr(sname, "..")) manifestScriptBad = 1;
                    if (!manifestScriptBad) {
                        wchar_t* swtmp = (wchar_t*)U82W_Alloc(sname);
                        if (swtmp) {
                            wchar_t cand[1300];
                            _snwprintf(cand, 1300, L"%s\\%ls", dirw, swtmp);
                            cand[1299] = 0;
                            free(swtmp);
                            char verr[128] = { 0 };
                            if (FxValidateScriptInDirW(dirw, cand, sw, 1300, verr, (int)sizeof(verr)))
                                found = 1;
                        }
                    }
                } else {
                    wchar_t cand[1300];
                    _snwprintf(cand, 1300, L"%s\\%hs_parser.py", dirw, p->id);
                    cand[1299] = 0;
                    char verr[128] = { 0 };
                    if (FxValidateScriptInDirW(dirw, cand, sw, 1300, verr, (int)sizeof(verr))) {
                        found = 1;
                    } else {
                        wchar_t first[1300];
                        if (FindFirstPy(dirw, first, 1300) &&
                            FxValidateScriptInDirW(dirw, first, sw, 1300, verr, (int)sizeof(verr))) {
                            found = 1;
                        }
                    }
                }
                if (manifestScriptBad || !found || !sw[0]) {
                    /* 非法/越界/缺失/超限的脚本直接拒绝该插件 */
                    free(dirU8);
                    free(dirnameU8);
                    cJSON_Delete(m);
                    free(raw);
                    continue;
                }
                {
                    char* su8 = W2U8_Alloc(sw);
                    FxCopyS(p->script_path, sizeof(p->script_path), su8 ? su8 : "");
                    free(su8);
                    char ssha[65] = { 0 };
                    if (Sha256FileW(sw, ssha)) FxCopyS(p->script_sha256, sizeof(p->script_sha256), ssha);
                }
            }
            free(dirU8);
            free(dirnameU8);
            cJSON_Delete(m);
            free(raw);
            if (!p->script_path[0]) continue; /* 无脚本的 manifest 跳过 */
            count++;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    char now[32];
    NowStr(now, sizeof(now));
    DbLock();
    if (g_db) {
        S.exec(g_db, "DELETE FROM parser_plugins", NULL, NULL, NULL);
        for (int i = 0; i < count; i++) {
            FxPlugin* p = &list[i];
            const char* ps[13] = {
                p->id, p->name, p->version, p->dir_path, p->script_path,
                p->accepts_ext, p->accepts_magic, p->capabilities, p->limits_json,
                p->manifest_json, p->manifest_sha256, p->script_sha256, now
            };
            DbRun("INSERT OR REPLACE INTO parser_plugins(id,name,version,dir_path,script_path,"
                  "accepts_ext,accepts_magic,capabilities,limits_json,manifest_json,"
                  "manifest_sha256,script_sha256,installed_at) "
                  "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)", ps, 13);
        }
    }
    DbUnlock();
    free(list);
    if (count == 0) {
#ifdef XIZHAO_OHOS
        return XzRegisterBuiltinPlugins(err, ecap);
#else
        FxSetErr(err, ecap, "plugins/ 下没有有效插件（需 manifest.json + 解析脚本）");
        return 0;
#endif
    }
    return count;
}

static int LoadPlugins(FxPlugin* arr, int max) {
    int n = 0;
    if (!g_db) return 0;
    DbLock();
    sqlite3_stmt* st = NULL;
    if (S.prepare_v2(g_db,
            "SELECT id,name,version,dir_path,script_path,accepts_ext,accepts_magic,"
            "capabilities,limits_json,manifest_json,COALESCE(manifest_sha256,''),"
            "COALESCE(script_sha256,'') FROM parser_plugins ORDER BY id",
            -1, &st, NULL) == SQLITE_OK) {
        while (S.step(st) == SQLITE_ROW && n < max) {
            FxPlugin* p = &arr[n];
            memset(p, 0, sizeof(*p));
            const char* cols[12] = { p->id, p->name, p->version, p->dir_path, p->script_path,
                p->accepts_ext, p->accepts_magic, p->capabilities, p->limits_json, p->manifest_json,
                p->manifest_sha256, p->script_sha256 };
            const int caps[12] = { (int)sizeof(p->id), (int)sizeof(p->name), (int)sizeof(p->version),
                (int)sizeof(p->dir_path), (int)sizeof(p->script_path), (int)sizeof(p->accepts_ext),
                (int)sizeof(p->accepts_magic), (int)sizeof(p->capabilities),
                (int)sizeof(p->limits_json), (int)sizeof(p->manifest_json),
                (int)sizeof(p->manifest_sha256), (int)sizeof(p->script_sha256) };
            for (int i = 0; i < 12; i++) {
                const unsigned char* t = S.column_text(st, i);
                FxCopyS((char*)cols[i], caps[i], t ? (const char*)t : "");
            }
            n++;
        }
        S.finalize(st);
    }
    DbUnlock();
    return n;
}

static const char* FileExtLower(const char* name, char* out, int cap) {
    out[0] = 0;
    if (!name) return out;
    const char* dot = strrchr(name, '.');
    if (!dot) return out;
    int j = 0;
    for (const char* p = dot; *p && j < cap - 1; p++) out[j++] = (char)tolower((unsigned char)*p);
    out[j] = 0;
    return out;
}

static int ExtInList(const char* ext, const char* list) {
    if (!ext[0] || !list[0]) return 0;
    const char* p = list;
    size_t el = strlen(ext);
    while (*p) {
        while (*p == ',' || *p == ' ') p++;
        const char* e = p;
        while (*e && *e != ',') e++;
        size_t n = (size_t)(e - p);
        while (n > 0 && p[n - 1] == ' ') n--;
        if (n == el && _strnicmp(p, ext, el) == 0) return 1;
        p = (*e) ? e + 1 : e;
    }
    return 0;
}

static int MagicMatches(const wchar_t* inputPath, const char* magicList) {
    if (!magicList[0] || !FxFileExistsW(inputPath) || FxIsDirW(inputPath)) return 0;
    unsigned char head[64];
    HANDLE f = CreateFileW(inputPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    DWORD got = 0;
    ReadFile(f, head, sizeof(head), &got, NULL);
    CloseHandle(f);
    if (!got) return 0;
    const char* p = magicList;
    while (*p) {
        const char* e = strchr(p, ',');
        size_t segn = e ? (size_t)(e - p) : strlen(p);
        char seg[256];
        if (segn >= sizeof(seg)) segn = sizeof(seg) - 1;
        memcpy(seg, p, segn);
        seg[segn] = 0;
        char* colon = strchr(seg, ':');
        long off = 0;
        const char* hex = seg;
        if (colon) { *colon = 0; off = atol(seg); hex = colon + 1; }
        size_t hl = strlen(hex);
        if (hl >= 2 && hl % 2 == 0 && off >= 0 && (DWORD)(off + (long)(hl / 2)) <= got) {
            int ok = 1;
            for (size_t i = 0; i < hl / 2; i++) {
                unsigned v = 0;
                for (int k = 0; k < 2; k++) {
                    char c = hex[i * 2 + k];
                    unsigned d = (c >= '0' && c <= '9') ? (unsigned)(c - '0') :
                                 (c >= 'a' && c <= 'f') ? (unsigned)(c - 'a' + 10) :
                                 (c >= 'A' && c <= 'F') ? (unsigned)(c - 'A' + 10) : 99;
                    if (d > 15) { ok = 0; break; }
                    v = (v << 4) | d;
                }
                if (!ok || head[off + (long)i] != (unsigned char)v) { ok = 0; break; }
            }
            if (ok) return 1;
        }
        if (!e) break;
        p = e + 1;
    }
    return 0;
}

static int FindPluginById(FxPlugin* arr, int n, const char* id) {
    for (int i = 0; i < n; i++)
        if (_stricmp(arr[i].id, id) == 0) return i;
    return -1;
}

/* ---- 运行 Python 插件 ---------------------------------------------------- */

static int FindPythonExe(wchar_t* out, int cap) {
    wchar_t exedir[MAX_PATH] = { 0 };
    GetModuleFileNameW(NULL, exedir, MAX_PATH);
    wchar_t* sl = wcsrchr(exedir, L'\\');
    if (sl) sl[1] = 0;
    wchar_t cand[MAX_PATH + 64];
    _snwprintf(cand, MAX_PATH + 64, L"%spython\\python.exe", exedir);
    cand[MAX_PATH + 63] = 0;
    if (FxFileExistsW(cand)) {
        wcsncpy_s(out, (size_t)cap, cand, _TRUNCATE);
        return 1;
    }
    /* PATH 上的 python.exe 解析为绝对路径，便于构造最小 PATH 环境 */
    wchar_t found[MAX_PATH + 64];
    DWORD n = SearchPathW(NULL, L"python.exe", NULL, (DWORD)(sizeof(found) / sizeof(found[0])), found, NULL);
    if (n > 0 && n < (sizeof(found) / sizeof(found[0]))) {
        wcsncpy_s(out, (size_t)cap, found, _TRUNCATE);
        return 1;
    }
    wcscpy_s(out, (size_t)cap, L"python");
    return 1;
}

/* 构造白名单环境块（Unicode，按变量名 ASCII 不区分大小写排序，双 NUL 结尾） */
static int BuildPluginEnvW(const wchar_t* pyExe, const wchar_t* jobDir,
                           wchar_t* env, int cap) {
    wchar_t sysRoot[512] = L"C:\\Windows";
    DWORD sn = GetEnvironmentVariableW(L"SYSTEMROOT", sysRoot, 511);
    if (sn == 0 || sn >= 511) wcscpy_s(sysRoot, 512, L"C:\\Windows");
    wchar_t pyDir[MAX_PATH + 4] = { 0 };
    const wchar_t* lastSl = wcsrchr(pyExe, L'\\');
    if (lastSl) {
        size_t dl = (size_t)(lastSl - pyExe);
        if (dl >= (sizeof(pyDir) / sizeof(pyDir[0])) - 1) dl = (sizeof(pyDir) / sizeof(pyDir[0])) - 2;
        wmemcpy(pyDir, pyExe, dl);
        pyDir[dl] = 0;
    }
    wchar_t pathVal[1600];
    if (pyDir[0]) {
        _snwprintf(pathVal, 1600, L"%ls;%ls\\System32;%ls", pyDir, sysRoot, sysRoot);
    } else {
        _snwprintf(pathVal, 1600, L"%ls\\System32;%ls", sysRoot, sysRoot);
    }
    pathVal[1599] = 0;
    /* 变量名排序: PATH, PYTHONDONTWRITEBYTECODE, PYTHONIOENCODING, SYSTEMROOT, TEMP, TMP */
    const wchar_t* pairs[6][2] = {
        { L"PATH", pathVal },
        { L"PYTHONDONTWRITEBYTECODE", L"1" },
        { L"PYTHONIOENCODING", L"utf-8" },
        { L"SYSTEMROOT", sysRoot },
        { L"TEMP", jobDir },
        { L"TMP", jobDir }
    };
    int pos = 0;
    for (int i = 0; i < 6; i++) {
        int need = (int)wcslen(pairs[i][0]) + 1 + (int)wcslen(pairs[i][1]) + 1;
        if (pos + need + 2 > cap) return 0;
        pos += _snwprintf(env + pos, (size_t)(cap - pos), L"%ls=%ls", pairs[i][0], pairs[i][1]);
        env[pos++] = L'\0';
    }
    env[pos] = L'\0';
    return 1;
}

/* 返回 1 表示成功启动并结束（*exitCode 有效，*timedOut 标记超时）；0 表示无法启动 python。
 * 安全加固：Job Object 限制进程数/内存并 KILL_ON_JOB_CLOSE，超时或结束后 TerminateJobObject
 * 杀整棵进程树；工作目录隔离为 jobDir；最小白名单环境变量（不继承敏感环境）。 */
static int RunPluginProcess(const wchar_t* script, const wchar_t* jobJson,
                            const wchar_t* outNdjson, const wchar_t* errFile,
                            int timeoutSec, int* exitCode, int* timedOut,
                            char* err, int ecap) {
    *exitCode = -1;
    *timedOut = 0;
    wchar_t pyExe[MAX_PATH + 64];
    FindPythonExe(pyExe, MAX_PATH + 64);
    wchar_t qPy[MAX_PATH * 2 + 32], qScript[MAX_PATH * 4 + 16];
    wchar_t qJob[MAX_PATH * 4 + 16], qOut[MAX_PATH * 4 + 16];
    QuoteArgW(pyExe, qPy, (int)(sizeof(qPy) / sizeof(qPy[0])));
    QuoteArgW(script, qScript, (int)(sizeof(qScript) / sizeof(qScript[0])));
    QuoteArgW(jobJson, qJob, (int)(sizeof(qJob) / sizeof(qJob[0])));
    QuoteArgW(outNdjson, qOut, (int)(sizeof(qOut) / sizeof(qOut[0])));
    wchar_t cmd[MAX_PATH * 8 + 128];
    _snwprintf(cmd, sizeof(cmd) / sizeof(cmd[0]), L"%s %s --job %s --out %s",
               qPy, qScript, qJob, qOut);
    cmd[(sizeof(cmd) / sizeof(cmd[0])) - 1] = 0;

    /* 工作目录 = job 目录（job.json 所在目录） */
    wchar_t jobDirW[1300];
    wcsncpy_s(jobDirW, 1300, jobJson, _TRUNCATE);
    {
        wchar_t* sl = wcsrchr(jobDirW, L'\\');
        if (sl) *sl = 0;
    }

    /* 白名单环境变量 */
    wchar_t envBlock[8192];
    envBlock[0] = 0;
    if (!BuildPluginEnvW(pyExe, jobDirW, envBlock, (int)(sizeof(envBlock) / sizeof(envBlock[0])))) {
        FxSetErr(err, ecap, "构造插件运行环境失败");
        return 0;
    }

    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE nulIn = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                               OPEN_EXISTING, 0, NULL);
    HANDLE nulOut = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                OPEN_EXISTING, 0, NULL);
    HANDLE errH = CreateFileW(errFile, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (nulIn == INVALID_HANDLE_VALUE || nulOut == INVALID_HANDLE_VALUE || errH == INVALID_HANDLE_VALUE) {
        if (nulIn != INVALID_HANDLE_VALUE) CloseHandle(nulIn);
        if (nulOut != INVALID_HANDLE_VALUE) CloseHandle(nulOut);
        if (errH != INVALID_HANDLE_VALUE) CloseHandle(errH);
        FxSetErr(err, ecap, "无法创建插件运行管道");
        return 0;
    }

    /* Job Object：KILL_ON_JOB_CLOSE + 活动进程数/单进程内存上限 */
    HANDLE hJob = CreateJobObjectW(NULL, NULL);
    if (!hJob) {
        CloseHandle(nulIn); CloseHandle(nulOut); CloseHandle(errH);
        FxSetErr(err, ecap, "无法创建 Job Object");
        return 0;
    }
    {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli;
        memset(&jeli, 0, sizeof(jeli));
        jeli.BasicLimitInformation.LimitFlags =
            JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE |
            JOB_OBJECT_LIMIT_ACTIVE_PROCESS |
            JOB_OBJECT_LIMIT_PROCESS_MEMORY;
        jeli.BasicLimitInformation.ActiveProcessLimit = FX_JOB_ACTIVE_PROCS;
        jeli.ProcessMemoryLimit = (SIZE_T)FX_JOB_PROCESS_MEM;
        if (!SetInformationJobObject(hJob, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli))) {
            CloseHandle(hJob); CloseHandle(nulIn); CloseHandle(nulOut); CloseHandle(errH);
            FxSetErr(err, ecap, "无法配置 Job Object 限制");
            return 0;
        }
    }

    STARTUPINFOW si;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = nulIn;
    si.hStdOutput = nulOut;
    si.hStdError = errH;
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));

    /* CREATE_SUSPENDED：先加入 Job 再恢复执行，防止子进程在归组前逃逸 */
    BOOL ok = CreateProcessW(NULL, cmd, NULL, NULL, TRUE,
                             CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT,
                             envBlock, jobDirW, &si, &pi);
    CloseHandle(nulIn);
    CloseHandle(nulOut);
    CloseHandle(errH);
    if (!ok) {
        CloseHandle(hJob);
        FxSetErr(err, ecap, "无法启动 python（PATH 与 exe\\python 均不可用）");
        return 0;
    }
    if (!AssignProcessToJobObject(hJob, pi.hProcess)) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 2000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        CloseHandle(hJob);
        FxSetErr(err, ecap, "无法将插件进程加入 Job Object");
        return 0;
    }
    ResumeThread(pi.hThread);

    DWORD start = GetTickCount();
    DWORD waitMs = (DWORD)timeoutSec * 1000u;
    int exited = 0;
    while (1) {
        DWORD wr = WaitForSingleObject(pi.hProcess, 50);
        if (wr == WAIT_OBJECT_0) { exited = 1; break; }
        if (GetTickCount() - start > waitMs) break;
    }
    if (!exited) {
        *timedOut = 1;
        TerminateJobObject(hJob, 1);
        WaitForSingleObject(pi.hProcess, 5000);
        FxSetErr(err, ecap, "插件执行超时（%d 秒），已终止进程树", timeoutSec);
    } else {
        DWORD code = 0;
        if (GetExitCodeProcess(pi.hProcess, &code)) *exitCode = (int)code;
        /* 即使主进程已退出，也终止 Job 内可能残留的子孙进程（如 sleep/后台子进程） */
        TerminateJobObject(hJob, 1);
        WaitForSingleObject(pi.hProcess, 1000);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(hJob);
    return 1;
}

static char* ReadTextFileCapW(const wchar_t* path, size_t maxBytes, size_t* outn) {
    if (outn) *outn = 0;
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return NULL;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(f, &sz) || sz.QuadPart < 0) { CloseHandle(f); return NULL; }
    size_t n = (size_t)sz.QuadPart;
    if (n > maxBytes) { CloseHandle(f); return NULL; }
    char* buf = (char*)malloc(n + 1);
    if (!buf) { CloseHandle(f); return NULL; }
    DWORD got = 0, total = 0;
    while (total < n) {
        DWORD want = (DWORD)((n - total) > 1048576 ? 1048576 : (n - total));
        if (!ReadFile(f, buf + total, want, &got, NULL) || got == 0) break;
        total += got;
    }
    buf[total] = 0;
    CloseHandle(f);
    if (outn) *outn = total;
    return buf;
}

/* ---- NDJSON 输出收集与校验 ------------------------------------------------ */

typedef struct {
    char** lines;
    int count;
    int cap;
} LineList;

static int LineListAdd(LineList* l, const char* s) {
    if (l->count >= FX_MAX_LINES) return 0;
    if (l->count >= l->cap) {
        int ncap = l->cap ? l->cap * 2 : 256;
        char** nl = (char**)realloc(l->lines, (size_t)ncap * sizeof(char*));
        if (!nl) return 0;
        l->lines = nl;
        l->cap = ncap;
    }
    l->lines[l->count] = FxStrDup(s);
    if (!l->lines[l->count]) return 0;
    l->count++;
    return 1;
}

static void LineListFree(LineList* l) {
    for (int i = 0; i < l->count; i++) free(l->lines[i]);
    free(l->lines);
    l->lines = NULL;
    l->count = 0;
    l->cap = 0;
}

/* 校验单行 NDJSON，成功返回 record 类型字符串(静态)，失败写 errCode/errMsg 返回 NULL */
static const char* ValidateLine(const char* line, int lineNo, int* isEntity, int* isLink,
                                char* errCode, int ecodeCap, char* errMsg, int emsgCap) {
    *isEntity = 0;
    *isLink = 0;
    cJSON* o = cJSON_Parse(line);
    if (!o) {
        FxCopyS(errCode, ecodeCap, "E_BAD_OUTPUT");
        FxSetErr(errMsg, emsgCap, "第 %d 行不是合法 JSON", lineNo);
        return NULL;
    }
    const char* rec = FxJStr(o, "record");
    if (!rec[0]) {
        FxCopyS(errCode, ecodeCap, "E_BAD_OUTPUT");
        FxSetErr(errMsg, emsgCap, "第 %d 行缺少 record 字段", lineNo);
        cJSON_Delete(o);
        return NULL;
    }
    const char* ret = NULL;
    if (strcmp(rec, "meta") == 0) {
        ret = "meta";
    } else if (strcmp(rec, "summary") == 0) {
        ret = "summary";
    } else if (strcmp(rec, "error") == 0) {
        ret = "error";
    } else if (strcmp(rec, "entity") == 0) {
        const char* id = FxJStr(o, "id");
        const char* type = FxJStr(o, "type");
        cJSON* conf = cJSON_GetObjectItemCaseSensitive(o, "confidence");
        cJSON* attrs = cJSON_GetObjectItemCaseSensitive(o, "attrs");
        cJSON* prov = cJSON_GetObjectItemCaseSensitive(o, "provenance");
        if (!id[0] || !type[0]) {
            FxCopyS(errCode, ecodeCap, "E_BAD_OUTPUT");
            FxSetErr(errMsg, emsgCap, "第 %d 行实体缺少 id/type", lineNo);
        } else if (!conf || !cJSON_IsNumber(conf)) {
            FxCopyS(errCode, ecodeCap, "E_BAD_OUTPUT");
            FxSetErr(errMsg, emsgCap, "第 %d 行实体缺少数值 confidence", lineNo);
        } else if (!attrs || !cJSON_IsObject(attrs)) {
            FxCopyS(errCode, ecodeCap, "E_BAD_OUTPUT");
            FxSetErr(errMsg, emsgCap, "第 %d 行实体缺少对象 attrs", lineNo);
        } else if (!prov || !cJSON_IsObject(prov)) {
            FxCopyS(errCode, ecodeCap, "E_BAD_OUTPUT");
            FxSetErr(errMsg, emsgCap, "第 %d 行实体缺少对象 provenance", lineNo);
        } else {
            *isEntity = 1;
            ret = "entity";
        }
    } else if (strcmp(rec, "link") == 0) {
        const char* from = FxJStr(o, "from");
        const char* to = FxJStr(o, "to");
        if (!from[0] || !to[0]) {
            FxCopyS(errCode, ecodeCap, "E_BAD_OUTPUT");
            FxSetErr(errMsg, emsgCap, "第 %d 行 link 缺少 from/to", lineNo);
        } else {
            *isLink = 1;
            ret = "link";
        }
    } else {
        FxCopyS(errCode, ecodeCap, "E_BAD_OUTPUT");
        FxSetErr(errMsg, emsgCap, "第 %d 行未知 record 类型: %s", lineNo, rec);
    }
    cJSON_Delete(o);
    return ret;
}

/* ---- 案件/关联写入辅助 ---------------------------------------------------- */

static char* ResolveCaseId(const char* cin) {
    if (!cin || !cin[0] || !g_db) return NULL;
    const char* ps[2] = { cin, cin };
    char* id = DbScalar("SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", ps, 2);
    if (id && id[0]) return id;
    free(id);
    return NULL;
}

static void InsertCaseEventLocked(const char* caseid, const char* actor, const char* kind,
                                  const char* detail, const char* at) {
    if (!caseid || !caseid[0] || !g_db) return;
    const char* ps0[1] = { caseid };
    char* prev = DbScalar("SELECT hash FROM case_events WHERE case_id=? ORDER BY seq DESC LIMIT 1", ps0, 1);
    if (!prev || !prev[0]) { free(prev); prev = _strdup("GENESIS"); }
    char canon[2600];
    char h[65] = { 0 };
    _snprintf(canon, sizeof(canon), "%s|%s|%s|%s|%s", prev ? prev : "GENESIS", caseid,
              actor ? actor : "", kind ? kind : "", detail ? detail : "");
    canon[sizeof(canon) - 1] = 0;
    Sha256Hex(canon, h);
    const char* ps[7] = { caseid, actor ? actor : "取证插件", kind ? kind : "取证解析",
                          detail ? detail : "", at ? at : "", prev ? prev : "GENESIS", h };
    DbRun("INSERT INTO case_events(case_id,actor,kind,detail,at,prev_hash,hash) VALUES(?,?,?,?,?,?,?)", ps, 7);
    free(prev);
}

static char* BuildSummaryForAnalysis(const char* jobid, const char* plugin_id, int ents, int links,
                                     const char* summary_json) {
    cJSON* o = cJSON_CreateObject();
    char* s;
    if (!o) return _strdup("{}");
    cJSON_AddStringToObject(o, "job_id", jobid ? jobid : "");
    cJSON_AddStringToObject(o, "plugin_id", plugin_id ? plugin_id : "");
    cJSON_AddNumberToObject(o, "entity_count", ents);
    cJSON_AddNumberToObject(o, "link_count", links);
    if (summary_json && summary_json[0]) {
        cJSON* sj = cJSON_Parse(summary_json);
        if (sj) cJSON_AddItemToObject(o, "summary", sj);
    }
    s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s ? s : _strdup("{}");
}

static void AddParsedJsonField(cJSON* dst, const char* key, const char* text) {
    if (!text || !text[0]) {
        cJSON_AddStringToObject(dst, key, "");
        return;
    }
    cJSON* p = cJSON_Parse(text);
    if (p) cJSON_AddItemToObject(dst, key, p);
    else cJSON_AddStringToObject(dst, key, text);
}

/* ---- 插件解析主流程 ------------------------------------------------------ */

int ForensicsParse(const char* evidence_id, const char* path, const char* case_id,
                   const char* plugin_id, const char* options_json, char** result_json) {
    *result_json = NULL;
    char errmsg[1024] = { 0 };
    char errcode[64] = "E_INTERNAL";
    if (!g_db) {
        *result_json = FxErrJson("E_NO_DB", "数据库未就绪");
        return 0;
    }
    ForensicsEnsureTables();
    {
        char serr[512] = { 0 };
        if (ForensicsScanPlugins(serr, sizeof(serr)) <= 0) {
            *result_json = FxErrJson("E_NO_PLUGIN", serr[0] ? serr : "未找到插件");
            return 0;
        }
    }

    /* 1) 解析输入路径与案件 */
    char inputPathU8[2048] = { 0 };
    char resolvedCase[256] = { 0 };
    char evidenceRef[256] = { 0 };
    char ingestSha[65] = { 0 };
    if (evidence_id && evidence_id[0]) FxCopyS(evidenceRef, sizeof(evidenceRef), evidence_id);
    if (path && path[0]) {
        if (strlen(path) >= sizeof(inputPathU8)) {
            *result_json = FxErrJson("E_BAD_INPUT", "path 过长");
            return 0;
        }
        FxCopyS(inputPathU8, sizeof(inputPathU8), path);
    } else if (evidence_id && evidence_id[0]) {
        char* p = DbScalar("SELECT path FROM ingested_files WHERE id=? LIMIT 1",
                           (const char*[]){ evidence_id }, 1);
        if (p && p[0]) {
            FxCopyS(inputPathU8, sizeof(inputPathU8), p);
        }
        free(p);
        if (!inputPathU8[0]) {
            /* evidence 表: 用 hash 反查 ingested_files */
            char* hsh = DbScalar("SELECT hash FROM evidence WHERE id=? LIMIT 1",
                                 (const char*[]){ evidence_id }, 1);
            if (hsh && hsh[0]) {
                FxCopyS(ingestSha, sizeof(ingestSha), hsh);
                char* p2 = DbScalar("SELECT path FROM ingested_files WHERE sha256=? LIMIT 1",
                                    (const char*[]){ hsh }, 1);
                if (p2 && p2[0]) FxCopyS(inputPathU8, sizeof(inputPathU8), p2);
                free(p2);
            }
            free(hsh);
        }
        if (!inputPathU8[0]) {
            *result_json = FxErrJson("E_NO_INPUT", "未找到证据对应的本地文件，请改传 path");
            return 0;
        }
    } else {
        *result_json = FxErrJson("E_BAD_INPUT", "缺少 evidence_id 或 path");
        return 0;
    }
    /* 路径白名单校验：只允许 data\ingest 或 data\forensics\inputs；目录模式仅允许 ingest 子目录；
     * 同时拒绝符号链接/junction 等重解析点逃逸。 */
    if (g_dataDir[0]) {
        wchar_t ingestRoot[1024], fxInputRoot[1024], resolvedW[4096];
        wchar_t* tmpW = (wchar_t*)U82W_Alloc(inputPathU8);
        int allowed = 0;
        _snwprintf(ingestRoot, 1024, L"%s\\ingest", g_dataDir);
        ingestRoot[1023] = 0;
        _snwprintf(fxInputRoot, 1024, L"%s\\forensics\\inputs", g_dataDir);
        fxInputRoot[1023] = 0;
        if (tmpW) {
            DWORD attr = GetFileAttributesW(tmpW);
            int isDir = (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY));
            if (isDir) {
                if (!PgPathHasReparseW(ingestRoot) &&
                    PgSafeWithinW(ingestRoot, tmpW, 1, resolvedW, 4096)) allowed = 1;
            } else {
                if (!PgPathHasReparseW(ingestRoot) &&
                    PgSafeWithinW(ingestRoot, tmpW, 1, resolvedW, 4096)) allowed = 1;
                else if (!PgPathHasReparseW(fxInputRoot) &&
                         PgSafeWithinW(fxInputRoot, tmpW, 1, resolvedW, 4096)) allowed = 1;
            }
            if (allowed) {
                char* u8 = W2U8_Alloc(resolvedW);
                if (u8) {
                    FxCopyS(inputPathU8, sizeof(inputPathU8), u8);
                    free(u8);
                }
            }
            free(tmpW);
        }
        if (!allowed) {
            *result_json = FxErrJson("E_PATH_FORBIDDEN", "输入路径必须位于 data\\ingest 或 data\\forensics\\inputs 白名单目录内（目录模式仅允许 ingest 子目录），且不得包含重解析点");
            return 0;
        }
    }
    if (!case_id || !case_id[0]) {
        *result_json = FxErrJson("E_BAD_INPUT", "缺少 case_id");
        return 0;
    }
    {
        char* cid = ResolveCaseId(case_id);
        if (!cid) {
            *result_json = FxErrJson("E_CASE_NOT_FOUND", "案件不存在");
            return 0;
        }
        FxCopyS(resolvedCase, sizeof(resolvedCase), cid);
        free(cid);
    }
    wchar_t* inputW = (wchar_t*)U82W_Alloc(inputPathU8);
    if (!inputW || !FxFileExistsW(inputW)) {
        free(inputW);
        *result_json = FxErrJson("E_BAD_INPUT", "输入路径不存在");
        return 0;
    }
    /* 若 evidence_id 指向 ingested_files，补充 evidence_id 关联 */
    if (evidence_id && evidence_id[0] && !evidenceRef[0])
        FxCopyS(evidenceRef, sizeof(evidenceRef), evidence_id);

    /* 2) 选择插件（FxPlugin 约 24KB，32 个插件不能放栈上：鸿蒙线程栈较小会栈溢出崩溃） */
    FxPlugin* pluginsHeap = (FxPlugin*)calloc(FX_MAX_PLUGINS, sizeof(FxPlugin));
    if (!pluginsHeap) {
        free(inputW);
        *result_json = FxErrJson("E_INTERNAL", "内存不足");
        return 0;
    }
    int pn = LoadPlugins(pluginsHeap, FX_MAX_PLUGINS);
    if (pn <= 0) {
        free(pluginsHeap);
        free(inputW);
        *result_json = FxErrJson("E_NO_PLUGIN", "没有已安装插件");
        return 0;
    }
    int sel = -1;
    if (plugin_id && plugin_id[0]) {
        sel = FindPluginById(pluginsHeap, pn, plugin_id);
    } else {
        const char* base = inputPathU8;
        const char* sl1 = strrchr(base, '\\');
        const char* sl2 = strrchr(base, '/');
        if (sl1) base = sl1 + 1;
        if (sl2 && sl2 + 1 > base) base = sl2 + 1;
        char ext[64] = { 0 };
        FileExtLower(base, ext, sizeof(ext));
        if (ext[0]) {
            for (int i = 0; i < pn; i++) {
                if (ExtInList(ext, pluginsHeap[i].accepts_ext)) { sel = i; break; }
            }
        }
        if (sel < 0) {
            for (int i = 0; i < pn; i++) {
                if (MagicMatches(inputW, pluginsHeap[i].accepts_magic)) { sel = i; break; }
            }
        }
    }
    if (sel < 0) {
        free(pluginsHeap);
        free(inputW);
        *result_json = FxErrJson("E_NO_PLUGIN", "没有匹配该文件类型/指定 ID 的插件");
        return 0;
    }
    FxPlugin plCopy;
    memcpy(&plCopy, &pluginsHeap[sel], sizeof(FxPlugin));
    free(pluginsHeap);
    FxPlugin* pl = &plCopy;
    int isBuiltin = 0;
#ifdef XIZHAO_OHOS
    if (strncmp(pl->script_path, "builtin:", 8) == 0) isBuiltin = 1;
#else
    (void)isBuiltin;
#endif
    wchar_t* scriptW = (wchar_t*)U82W_Alloc(isBuiltin ? "builtin" : pl->script_path);
    if (!scriptW || (!isBuiltin && !FxFileExistsW(scriptW))) {
        free(scriptW);
        free(inputW);
        *result_json = FxErrJson("E_NO_PLUGIN", "插件脚本不存在");
        return 0;
    }
    /* 执行前校验：脚本规范化后必须位于 plugins 根目录内、存在、大小 <= 5MB，且摘要与登记一致 */
    if (!isBuiltin) {
        wchar_t rootW[1024], canonScript[1200];
        char verr[160] = { 0 };
        if (!FxPluginsRootW(rootW, 1024) ||
            !FxValidateScriptInDirW(rootW, scriptW, canonScript, 1200, verr, (int)sizeof(verr))) {
            free(scriptW); free(inputW);
            *result_json = FxErrJson("E_NO_PLUGIN", verr[0] ? verr : "插件脚本路径非法");
            return 0;
        }
        char sh[65] = { 0 };
        if (!Sha256FileW(canonScript, sh) || !sh[0]) {
            free(scriptW); free(inputW);
            *result_json = FxErrJson("E_NO_PLUGIN", "无法计算插件脚本摘要");
            return 0;
        }
        if (pl->script_sha256[0] && _stricmp(sh, pl->script_sha256) != 0) {
            free(scriptW); free(inputW);
            *result_json = FxErrJson("E_PLUGIN_TAMPERED", "插件脚本摘要与登记不一致（疑似被篡改）");
            return 0;
        }
        free(scriptW);
        scriptW = _wcsdup(canonScript);
        if (!scriptW) {
            free(inputW);
            *result_json = FxErrJson("E_INTERNAL", "内存不足");
            return 0;
        }
    }

    /* options 校验 */
    char optionsClean[8192] = "{}";
    if (options_json && options_json[0]) {
        cJSON* oj = cJSON_Parse(options_json);
        if (!oj) {
            free(scriptW); free(inputW);
            *result_json = FxErrJson("E_BAD_INPUT", "options 不是有效 JSON");
            return 0;
        }
        char* os = cJSON_PrintUnformatted(oj);
        cJSON_Delete(oj);
        if (os) { FxCopyS(optionsClean, sizeof(optionsClean), os); free(os); }
    }

    /* 3) 源文件摘要 + 文件名 */
    char srcSha[65] = { 0 };
    if (FxIsDirW(inputW)) {
        if (!Sha256DirW(inputW, srcSha)) FxCopyS(srcSha, sizeof(srcSha), ingestSha);
    } else {
        if (!Sha256FileW(inputW, srcSha)) FxCopyS(srcSha, sizeof(srcSha), ingestSha);
    }
    if (!srcSha[0]) FxCopyS(srcSha, sizeof(srcSha), "0");
    char srcFile[512] = { 0 };
    {
        const char* b = inputPathU8;
        const char* s1 = strrchr(b, '\\'); if (s1) b = s1 + 1;
        const char* s2 = strrchr(b, '/'); if (s2) b = s2 + 1;
        FxCopyS(srcFile, sizeof(srcFile), b);
    }

    /* 限制（插件可更低，不可超过硬上限） */
    int timeoutSec = FX_DEFAULT_TIMEOUT;
    unsigned long long maxOut = FX_MAX_OUTPUT;
    int maxEnt = FX_MAX_ENTITIES;
    {
        cJSON* lim = cJSON_Parse(pl->limits_json[0] ? pl->limits_json : "{}");
        if (lim) {
            double t = FxJNum(lim, "timeout_sec", FX_DEFAULT_TIMEOUT);
            if (t >= 5 && t <= FX_MAX_TIMEOUT) timeoutSec = (int)t;
            double mo = FxJNum(lim, "max_output_bytes", (double)FX_MAX_OUTPUT);
            if (mo > 1024 && mo < (double)maxOut) maxOut = (unsigned long long)mo;
            double me = FxJNum(lim, "max_entities", FX_MAX_ENTITIES);
            if (me >= 1 && me < FX_MAX_ENTITIES) maxEnt = (int)me;
            cJSON_Delete(lim);
        }
    }

    /* 4) 创建 job 目录、job.json 与任务记录 */
    char jobId[128] = { 0 };
    NewId("fjob", jobId, sizeof(jobId));
    char created[32] = { 0 }, started[32] = { 0 }, finished[32] = { 0 };
    NowStr(created, sizeof(created));
    FxCopyS(started, sizeof(started), created);

    wchar_t fxRoot[1024], jobDir[1200], jobJsonW[1300], outNdW[1300], errFileW[1300];
    _snwprintf(fxRoot, 1024, L"%s\\forensics", g_dataDir);
    fxRoot[1023] = 0;
    FxEnsureDirW(fxRoot);
    _snwprintf(jobDir, 1200, L"%s\\%hs", fxRoot, jobId);
    jobDir[1199] = 0;
    FxEnsureDirW(jobDir);
    _snwprintf(jobJsonW, 1300, L"%s\\job.json", jobDir);
    _snwprintf(outNdW, 1300, L"%s\\out.ndjson", jobDir);
    _snwprintf(errFileW, 1300, L"%s\\stderr.txt", jobDir);
    jobJsonW[1299] = outNdW[1299] = errFileW[1299] = 0;

    cJSON* jobObj = cJSON_CreateObject();
    cJSON* optObj = cJSON_Parse(optionsClean);
    cJSON* limObj = cJSON_CreateObject();
    cJSON_AddStringToObject(jobObj, "job_id", jobId);
    cJSON_AddStringToObject(jobObj, "plugin_id", pl->id);
    cJSON_AddStringToObject(jobObj, "plugin_version", pl->version);
    cJSON_AddStringToObject(jobObj, "input_path", inputPathU8);
    cJSON_AddStringToObject(jobObj, "input_sha256", srcSha);
    cJSON_AddStringToObject(jobObj, "case_id", resolvedCase);
    cJSON_AddStringToObject(jobObj, "evidence_id", evidenceRef);
    cJSON_AddStringToObject(jobObj, "source_file", srcFile);
    cJSON_AddItemToObject(jobObj, "options", optObj ? optObj : cJSON_CreateObject());
    cJSON_AddNumberToObject(limObj, "timeout_sec", timeoutSec);
    cJSON_AddNumberToObject(limObj, "max_output_bytes", (double)maxOut);
    cJSON_AddNumberToObject(limObj, "max_entities", maxEnt);
    cJSON_AddItemToObject(jobObj, "limits", limObj);
    char* jobJsonText = cJSON_PrintUnformatted(jobObj);
    cJSON_Delete(jobObj);
    if (!jobJsonText) {
        free(scriptW); free(inputW);
        *result_json = FxErrJson("E_INTERNAL", "job.json 生成失败");
        return 0;
    }
    if (!WriteUtf8FileW(jobJsonW, jobJsonText, strlen(jobJsonText))) {
        free(jobJsonText); free(scriptW); free(inputW);
        *result_json = FxErrJson("E_INTERNAL", "job.json 写入失败");
        return 0;
    }
    free(jobJsonText);

    /* 插入 running 任务记录 */
    {
        DbRun("INSERT INTO ingestion_plugins_jobs(id,case_id,evidence_id,input_path,source_file,"
              "input_sha256,plugin_id,plugin_version,status,options_json,result_json,error,error_code,"
              "created_at,started_at,updated_at) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
              (const char*[]){ jobId, resolvedCase, evidenceRef, inputPathU8, srcFile, srcSha,
                  pl->id, pl->version, "running", optionsClean, "", "", "",
                  created, started, started }, 16);
    }

    /* 5) 执行插件子进程 */
    int exitCode = -1, timedOut = 0;
    char runErr[512] = { 0 };
    int startedOk = 0;
#ifdef XIZHAO_OHOS
    {
        char* jobU8 = W2U8_Alloc(jobJsonW);
        char* outU8 = W2U8_Alloc(outNdW);
        char* errU8 = W2U8_Alloc(errFileW);
        if (jobU8 && outU8) {
            startedOk = XzForensicsRunPlugin(pl->id, jobU8, outU8, errU8, timeoutSec,
                                             &exitCode, &timedOut, runErr, sizeof(runErr));
            if (!startedOk && !runErr[0]) FxSetErr(runErr, sizeof(runErr), "原生插件执行失败");
        } else {
            FxSetErr(runErr, sizeof(runErr), "内存不足");
        }
        free(jobU8); free(outU8); free(errU8);
    }
#else
    startedOk = RunPluginProcess(scriptW, jobJsonW, outNdW, errFileW, timeoutSec,
                                 &exitCode, &timedOut, runErr, sizeof(runErr));
#endif
    free(scriptW);

    /* 收集输出、校验、入库 */
    char code[64] = "E_INTERNAL";
    char emsg[1024] = { 0 };
    LineList entLines = { 0 }, linkLines = { 0 };
    int entityCount = 0, linkCount = 0;
    char* summaryJson = NULL;
    int success = 0;
    size_t outBytes = 0;
    char* outText = NULL;

    if (!startedOk) {
        FxCopyS(code, sizeof(code), "E_PYTHON");
        FxCopyS(emsg, sizeof(emsg), runErr[0] ? runErr : "无法启动 python");
    } else if (timedOut) {
        FxCopyS(code, sizeof(code), "E_TIMEOUT");
        FxCopyS(emsg, sizeof(emsg), runErr[0] ? runErr : "插件执行超时");
    } else {
        /* 输出文件大小检查 */
        HANDLE f = CreateFileW(outNdW, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        LARGE_INTEGER fsz;
        int sizeOk = 0;
        if (f != INVALID_HANDLE_VALUE) {
            if (GetFileSizeEx(f, &fsz) && fsz.QuadPart >= 0) {
                sizeOk = 1;
                if ((unsigned long long)fsz.QuadPart > maxOut) {
                    FxCopyS(code, sizeof(code), "E_OUTPUT_TOO_LARGE");
                    FxSetErr(emsg, sizeof(emsg), "插件输出 %llu 字节超过上限 %llu",
                             (unsigned long long)fsz.QuadPart, maxOut);
                    sizeOk = 0;
                }
            }
            CloseHandle(f);
        }
        if (sizeOk) {
            outText = ReadTextFileCapW(outNdW, (size_t)maxOut, &outBytes);
            if (!outText) {
                FxCopyS(code, sizeof(code), "E_BAD_OUTPUT");
                FxCopyS(emsg, sizeof(emsg), "无法读取插件输出");
            }
        } else if (!emsg[0]) {
            FxCopyS(code, sizeof(code), "E_BAD_OUTPUT");
            FxCopyS(emsg, sizeof(emsg), "插件未生成输出文件");
        }
        if (outText) {
            /* 逐行解析 */
            int lineNo = 0;
            char* p = outText;
            int failed = 0;
            char firstErrCode[64] = { 0 }, firstErrMsg[512] = { 0 };
            while (*p && !failed) {
                char* nl = strchr(p, '\n');
                size_t len = nl ? (size_t)(nl - p) : strlen(p);
                if (len > 0 && p[len - 1] == '\r') len--;
                if (len == 0) {
                    /* 行尾仅剩 '\r'（无 '\n' 结尾）时已到输出末尾，必须退出避免死循环 */
                    if (!nl) break;
                    p = nl + 1;
                    continue;
                }
                lineNo++;
                if (len > (size_t)maxOut) { failed = 1; break; }
                char* line = (char*)malloc(len + 1);
                if (!line) { failed = 1; break; }
                memcpy(line, p, len);
                line[len] = 0;
                int isE = 0, isL = 0;
                char lc[64] = { 0 }, lm[512] = { 0 };
                const char* rec = ValidateLine(line, lineNo, &isE, &isL, lc, sizeof(lc), lm, sizeof(lm));
                if (!rec) {
                    failed = 1;
                    FxCopyS(firstErrCode, sizeof(firstErrCode), lc);
                    FxCopyS(firstErrMsg, sizeof(firstErrMsg), lm);
                    free(line);
                    break;
                }
                if (strcmp(rec, "error") == 0) {
                    cJSON* eo = cJSON_Parse(line);
                    FxCopyS(firstErrCode, sizeof(firstErrCode), eo ? FxJStr(eo, "code") : "E_PLUGIN_FAILED");
                    FxCopyS(firstErrMsg, sizeof(firstErrMsg), eo ? FxJStr(eo, "message") : "插件返回错误");
                    if (!firstErrCode[0]) FxCopyS(firstErrCode, sizeof(firstErrCode), "E_PLUGIN_FAILED");
                    if (eo) cJSON_Delete(eo);
                    failed = 1;
                    free(line);
                    break;
                }
                if (isE) {
                    entityCount++;
                    if (entityCount > maxEnt) {
                        failed = 1;
                        FxCopyS(firstErrCode, sizeof(firstErrCode), "E_ENTITY_LIMIT");
                        FxSetErr(firstErrMsg, sizeof(firstErrMsg), "实体数量超过上限 %d", maxEnt);
                        free(line);
                        break;
                    }
                    if (!LineListAdd(&entLines, line)) { failed = 1; free(line); break; }
                } else if (isL) {
                    linkCount++;
                    if (linkCount > FX_MAX_LINK_ROWS) {
                        failed = 1;
                        FxCopyS(firstErrCode, sizeof(firstErrCode), "E_LINK_LIMIT");
                        FxSetErr(firstErrMsg, sizeof(firstErrMsg), "关系数量超过上限");
                        free(line);
                        break;
                    }
                    if (!LineListAdd(&linkLines, line)) { failed = 1; free(line); break; }
                } else if (strcmp(rec, "summary") == 0) {
                    free(summaryJson);
                    summaryJson = FxStrDup(line);
                }
                free(line);
                if (!nl) break;
                p = nl + 1;
            }
            if (failed) {
                FxCopyS(code, sizeof(code), firstErrCode[0] ? firstErrCode : "E_BAD_OUTPUT");
                FxCopyS(emsg, sizeof(emsg), firstErrMsg[0] ? firstErrMsg : "插件输出校验失败");
            } else {
                /* stderr 尾部用于非零退出诊断 */
                char* se = ReadTextFileCapW(errFileW, 4096, NULL);
                if (exitCode != 0) {
                    FxCopyS(code, sizeof(code), "E_PLUGIN_FAILED");
                    if (se && se[0]) {
                        size_t sl = strlen(se);
                        const char* tail = (sl > 400) ? (se + (sl - 400)) : se;
                        FxSetErr(emsg, sizeof(emsg), "插件退出码 %d: %s", exitCode, tail);
                    } else {
                        FxSetErr(emsg, sizeof(emsg), "插件退出码 %d", exitCode);
                    }
                } else {
                    success = 1;
                }
                free(se);
            }
        }
    }
    free(outText);

    /* 6) 入库与联动 */
    NowStr(finished, sizeof(finished));
    if (success) {
        char createdAt[32];
        FxCopyS(createdAt, sizeof(createdAt), created);
        char analysisId[160];
        _snprintf(analysisId, sizeof(analysisId), "fa_%s", jobId);
        char* analysisResult = BuildSummaryForAnalysis(jobId, pl->id, entityCount, linkCount,
                                                       summaryJson ? summaryJson : "{}");
        int dbok = 1;
        char dbErr[256] = { 0 };
        DbLock();
        if (!g_db) { dbok = 0; FxCopyS(dbErr, sizeof(dbErr), "数据库未就绪"); }
        else {
            if (S.exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
                dbok = 0;
                FxCopyS(dbErr, sizeof(dbErr), "无法开启事务");
            }
            if (dbok) {
                /* 实体插入 */
                for (int i = 0; i < entLines.count && dbok; i++) {
                    cJSON* eo = cJSON_Parse(entLines.lines[i]);
                    if (!eo) { dbok = 0; FxCopyS(dbErr, sizeof(dbErr), "实体行解析失败"); break; }
                    cJSON* attrs = cJSON_GetObjectItemCaseSensitive(eo, "attrs");
                    cJSON* prov = cJSON_GetObjectItemCaseSensitive(eo, "provenance");
                    char* attrsS = attrs ? cJSON_PrintUnformatted(attrs) : FxStrDup("{}");
                    char* provS = prov ? cJSON_PrintUnformatted(prov) : FxStrDup("{}");
                    const char* eCase = FxJStr(eo, "case_id");
                    if (!eCase[0]) eCase = resolvedCase;
                    const char* eSrc = FxJStr(eo, "source_file");
                    if (!eSrc[0]) eSrc = srcFile;
                    const char* eSha = FxJStr(eo, "source_sha256");
                    if (!eSha[0]) eSha = srcSha;
                    double conf = FxJNum(eo, "confidence", 0);
                    const char* ps[14] = {
                        FxJStr(eo, "id"), jobId, eCase, FxJStr(eo, "type"),
                        eSrc, eSha, "", FxJStr(eo, "confidence_basis"),
                        FxJStr(eo, "observed_at"), FxJStr(eo, "time_raw"),
                        attrsS ? attrsS : "{}", provS ? provS : "{}", createdAt, NULL
                    };
                    char confBuf[32];
                    _snprintf(confBuf, sizeof(confBuf), "%.6f", conf);
                    ps[6] = confBuf;
                    sqlite3_stmt* st = NULL;
                    if (S.prepare_v2(g_db,
                            "INSERT INTO parser_entities(entity_id,job_id,case_id,type,source_file,"
                            "source_sha256,confidence,confidence_basis,observed_at,time_raw,"
                            "attrs_json,provenance_json,created_at) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)",
                            -1, &st, NULL) != SQLITE_OK) {
                        dbok = 0;
                        FxCopyS(dbErr, sizeof(dbErr), "实体表写入准备失败");
                    } else {
                        const char* ps13[13];
                        for (int k = 0; k < 13; k++) ps13[k] = ps[k];
                        for (int k = 0; k < 13; k++)
                            S.bind_text(st, k + 1, ps13[k] ? ps13[k] : "", -1, SQLITE_TRANSIENT);
                        if (S.step(st) != SQLITE_DONE) {
                            dbok = 0;
                            FxSetErr(dbErr, sizeof(dbErr), "实体写入失败: %s",
                                     S.errmsg ? S.errmsg(g_db) : "sqlite error");
                        }
                        S.finalize(st);
                    }
                    free(attrsS);
                    free(provS);
                    cJSON_Delete(eo);
                }
                /* 关系插入 */
                for (int i = 0; i < linkLines.count && dbok; i++) {
                    cJSON* lo = cJSON_Parse(linkLines.lines[i]);
                    if (!lo) continue;
                    char confBuf[32];
                    _snprintf(confBuf, sizeof(confBuf), "%.6f", FxJNum(lo, "confidence", 0));
                    const char* ps[9] = {
                        jobId, resolvedCase, FxJStr(lo, "from"), FxJStr(lo, "to"),
                        FxJStr(lo, "rel"), confBuf, FxJStr(lo, "basis"), "", createdAt
                    };
                    sqlite3_stmt* st = NULL;
                    if (S.prepare_v2(g_db,
                            "INSERT INTO parser_entity_links(job_id,case_id,from_id,to_id,rel,"
                            "confidence,basis,provenance_json,created_at) VALUES(?,?,?,?,?,?,?,?,?)",
                            -1, &st, NULL) == SQLITE_OK) {
                        for (int k = 0; k < 9; k++)
                            S.bind_text(st, k + 1, ps[k] ? ps[k] : "", -1, SQLITE_TRANSIENT);
                        if (S.step(st) != SQLITE_DONE) {
                            dbok = 0;
                            FxSetErr(dbErr, sizeof(dbErr), "关系写入失败: %s",
                                     S.errmsg ? S.errmsg(g_db) : "sqlite error");
                        }
                        S.finalize(st);
                    }
                    cJSON_Delete(lo);
                }
                /* 任务结果更新 */
                if (dbok) {
                    char entBuf[32], linkBuf[32];
                    _snprintf(entBuf, sizeof(entBuf), "%d", entityCount);
                    _snprintf(linkBuf, sizeof(linkBuf), "%d", linkCount);
                    const char* ps[7] = {
                        summaryJson ? summaryJson : "{}", "succeeded", "", "",
                        entBuf, linkBuf, jobId
                    };
                    if (!DbRun("UPDATE ingestion_plugins_jobs SET result_json=?,status=?,error=?,"
                               "error_code=?,entity_count=?,link_count=?,finished_at=?,updated_at=? "
                               "WHERE id=?",
                               (const char*[]){ summaryJson ? summaryJson : "{}", "succeeded", "", "",
                                   entBuf, linkBuf, finished, finished, jobId }, 9)) {
                        dbok = 0;
                        FxCopyS(dbErr, sizeof(dbErr), "任务状态更新失败");
                    }
                }
                /* evidence_analysis 摘要 */
                if (dbok && evidenceRef[0]) {
                    if (!DbRun("INSERT OR REPLACE INTO evidence_analysis(id,evidence_id,kind,result,created_at) "
                               "VALUES(?,?,?,?,?)",
                               (const char*[]){ analysisId, evidenceRef, "forensics_summary",
                                   analysisResult ? analysisResult : "{}", createdAt }, 5)) {
                        dbok = 0;
                        FxCopyS(dbErr, sizeof(dbErr), "分析摘要写入失败");
                    }
                }
                /* case_events：摘要 + event 类实体 */
                if (dbok && resolvedCase[0]) {
                    char sumDetail[1024];
                    _snprintf(sumDetail, sizeof(sumDetail),
                              "插件 %s v%s 解析 %s：实体 %d，关系 %d",
                              pl->id, pl->version, srcFile, entityCount, linkCount);
                    sumDetail[sizeof(sumDetail) - 1] = 0;
                    InsertCaseEventLocked(resolvedCase, "取证插件", "取证解析", sumDetail, createdAt);
                    int evAdded = 0;
                    sqlite3_stmt* st = NULL;
                    if (S.prepare_v2(g_db,
                            "SELECT entity_id,COALESCE(type,''),COALESCE(attrs_json,'{}') "
                            "FROM parser_entities WHERE job_id=? AND lower(type) LIKE '%event%' "
                            "ORDER BY seq LIMIT 200", -1, &st, NULL) == SQLITE_OK) {
                        S.bind_text(st, 1, jobId, -1, SQLITE_TRANSIENT);
                        while (S.step(st) == SQLITE_ROW && evAdded < 200) {
                            const unsigned char* eid = S.column_text(st, 0);
                            const unsigned char* etype = S.column_text(st, 1);
                            const unsigned char* attrs = S.column_text(st, 2);
                            char detail[900];
                            char clip[400];
                            FxCopyS(clip, sizeof(clip), attrs ? (const char*)attrs : "{}");
                            if (strlen(clip) > 300) { clip[300] = 0; }
                            _snprintf(detail, sizeof(detail), "%s %s: %s",
                                      etype ? (const char*)etype : "", eid ? (const char*)eid : "", clip);
                            detail[sizeof(detail) - 1] = 0;
                            InsertCaseEventLocked(resolvedCase, "取证插件", "取证事件", detail, createdAt);
                            evAdded++;
                        }
                        S.finalize(st);
                    }
                }
                if (dbok) {
                    if (S.exec(g_db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
                        dbok = 0;
                        FxCopyS(dbErr, sizeof(dbErr), "事务提交失败");
                    }
                }
                if (!dbok) S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
            }
        }
        DbUnlock();
        if (!dbok) {
            success = 0;
            FxCopyS(code, sizeof(code), "E_DB");
            FxCopyS(emsg, sizeof(emsg), dbErr[0] ? dbErr : "结果入库失败");
            DbRun("UPDATE ingestion_plugins_jobs SET status='failed',error=?,error_code=?,"
                  "finished_at=?,updated_at=? WHERE id=?",
                  (const char*[]){ emsg, code, finished, finished, jobId }, 5);
        } else {
            /* KG 联动（可选，失败不影响任务） */
            if (resolvedCase[0]) {
                char* kgjson = NULL;
                if (KgRebuildCase(resolvedCase, &kgjson)) { /* 成功，丢弃结果 */ }
                free(kgjson);
            }
            {
                char detail[256];
                _snprintf(detail, sizeof(detail), "%s/%d/%d", pl->id, entityCount, linkCount);
                detail[sizeof(detail) - 1] = 0;
                Audit("取证", "FORENSICS_PARSE", "forensics_job", jobId, detail);
            }
        }
        free(analysisResult);
    } else {
        /* 失败：确保 code/emsg 有值并更新任务记录 */
        if (!code[0]) FxCopyS(code, sizeof(code), "E_PLUGIN_FAILED");
        if (!emsg[0]) FxCopyS(emsg, sizeof(emsg), "插件解析失败");
        char fullErr[1200];
        _snprintf(fullErr, sizeof(fullErr), "%s: %s", code, emsg);
        fullErr[sizeof(fullErr) - 1] = 0;
        DbRun("UPDATE ingestion_plugins_jobs SET status='failed',error=?,error_code=?,"
              "finished_at=?,updated_at=? WHERE id=?",
              (const char*[]){ fullErr, code, finished, finished, jobId }, 5);
    }

    /* 清理临时 job 目录 */
    DeleteFileW(jobJsonW);
    DeleteFileW(outNdW);
    DeleteFileW(errFileW);
    RemoveDirectoryW(jobDir);

    /* 7) 返回 result_json */
    {
        cJSON* o = cJSON_CreateObject();
        if (!o) {
            *result_json = FxErrJson("E_INTERNAL", "内存不足");
            LineListFree(&entLines);
            LineListFree(&linkLines);
            free(summaryJson);
            free(inputW);
            return 0;
        }
        cJSON_AddBoolToObject(o, "ok", success ? 1 : 0);
        cJSON_AddStringToObject(o, "job_id", jobId);
        cJSON_AddStringToObject(o, "status", success ? "succeeded" : "failed");
        cJSON_AddStringToObject(o, "case_id", resolvedCase);
        cJSON_AddStringToObject(o, "evidence_id", evidenceRef);
        cJSON_AddStringToObject(o, "plugin_id", pl->id);
        cJSON_AddStringToObject(o, "plugin_name", pl->name);
        cJSON_AddStringToObject(o, "plugin_version", pl->version);
        cJSON_AddStringToObject(o, "source_file", srcFile);
        cJSON_AddStringToObject(o, "input_path", inputPathU8);
        cJSON_AddStringToObject(o, "input_sha256", srcSha);
        cJSON_AddNumberToObject(o, "entity_count", entityCount);
        cJSON_AddNumberToObject(o, "link_count", linkCount);
        if (success) {
            if (summaryJson) AddParsedJsonField(o, "summary", summaryJson);
            else cJSON_AddNullToObject(o, "summary");
            cJSON_AddStringToObject(o, "error_code", "");
            cJSON_AddStringToObject(o, "error", "");
        } else {
            char fullErr[1200];
            _snprintf(fullErr, sizeof(fullErr), "%s: %s", code, emsg);
            fullErr[sizeof(fullErr) - 1] = 0;
            cJSON_AddStringToObject(o, "error_code", code);
            cJSON_AddStringToObject(o, "error", fullErr);
            cJSON_AddStringToObject(o, "message", emsg);
            if (summaryJson) AddParsedJsonField(o, "summary", summaryJson);
            else cJSON_AddNullToObject(o, "summary");
        }
        *result_json = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
    }
    LineListFree(&entLines);
    LineListFree(&linkLines);
    free(summaryJson);
    free(inputW);
    return success ? 1 : 0;
}

/* ---- 查询接口 ------------------------------------------------------------ */

static cJSON* BuildJobObjectFromStmt(sqlite3_stmt* st) {
    /* 列顺序: id,case_id,evidence_id,input_path,source_file,input_sha256,plugin_id,
       plugin_version,status,options_json,result_json,error,error_code,entity_count,
       link_count,summary_json,created_at,started_at,finished_at */
    cJSON* j = cJSON_CreateObject();
    if (!j) return NULL;
    const char* cols[19];
    const char* keys[19] = {
        "id", "case_id", "evidence_id", "input_path", "source_file", "input_sha256",
        "plugin_id", "plugin_version", "status", "options_json", "result_json",
        "error", "error_code", "entity_count", "link_count", "summary_json",
        "created_at", "started_at", "finished_at"
    };
    for (int i = 0; i < 19; i++) {
        const unsigned char* t = S.column_text(st, i);
        cols[i] = t ? (const char*)t : "";
    }
    for (int i = 0; i < 19; i++) {
        if (strcmp(keys[i], "entity_count") == 0 || strcmp(keys[i], "link_count") == 0) {
            cJSON_AddNumberToObject(j, keys[i], atoi(cols[i]));
        } else if (strcmp(keys[i], "options_json") == 0) {
            AddParsedJsonField(j, "options", cols[i]);
        } else if (strcmp(keys[i], "summary_json") == 0) {
            AddParsedJsonField(j, "summary", cols[i]);
        } else if (strcmp(keys[i], "result_json") == 0) {
            AddParsedJsonField(j, "result", cols[i]);
        } else {
            cJSON_AddStringToObject(j, keys[i], cols[i]);
        }
    }
    return j;
}

#define JOB_SELECT_COLS \
    "id,COALESCE(case_id,''),COALESCE(evidence_id,''),COALESCE(input_path,'')," \
    "COALESCE(source_file,''),COALESCE(input_sha256,''),COALESCE(plugin_id,'')," \
    "COALESCE(plugin_version,''),COALESCE(status,''),COALESCE(options_json,'{}')," \
    "COALESCE(result_json,''),COALESCE(error,''),COALESCE(error_code,'')," \
    "COALESCE(entity_count,0),COALESCE(link_count,0),COALESCE(summary_json,'')," \
    "COALESCE(created_at,''),COALESCE(started_at,''),COALESCE(finished_at,'')"

char* ForensicsJobJson(const char* job_id) {
    if (!g_db) return FxErrJson("E_NO_DB", "数据库未就绪");
    if (!job_id || !job_id[0]) return FxErrJson("E_BAD_INPUT", "缺少任务 id");
    ForensicsEnsureTables();
    cJSON* root = cJSON_CreateObject();
    if (!root) return FxErrJson("E_INTERNAL", "内存不足");
    int found = 0;
    DbLock();
    sqlite3_stmt* st = NULL;
    if (S.prepare_v2(g_db, "SELECT " JOB_SELECT_COLS " FROM ingestion_plugins_jobs WHERE id=?",
                     -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, job_id, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            cJSON* j = BuildJobObjectFromStmt(st);
            if (j) { cJSON_AddItemToObject(root, "job", j); found = 1; }
        }
        S.finalize(st);
    }
    DbUnlock();
    cJSON_AddBoolToObject(root, "ok", found ? 1 : 0);
    if (!found) cJSON_AddStringToObject(root, "message", "任务不存在");
    {
        char* s = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        return s ? s : FxErrJson("E_INTERNAL", "内存不足");
    }
}

char* ForensicsJobsJson(const char* case_id, int limit) {
    if (!g_db) return FxErrJson("E_NO_DB", "数据库未就绪");
    if (limit <= 0) limit = 20;
    if (limit > 200) limit = 200;
    ForensicsEnsureTables();
    cJSON* root = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    int count = 0;
    char filt[256] = { 0 };
    if (case_id && case_id[0]) {
        char* cid = ResolveCaseId(case_id);
        FxCopyS(filt, sizeof(filt), cid ? cid : case_id);
        free(cid);
    }
    DbLock();
    sqlite3_stmt* st = NULL;
    char sql[1024];
    if (filt[0]) {
        _snprintf(sql, sizeof(sql),
                  "SELECT " JOB_SELECT_COLS " FROM ingestion_plugins_jobs WHERE case_id=? "
                  "ORDER BY created_at DESC, id DESC LIMIT %d", limit);
    } else {
        _snprintf(sql, sizeof(sql),
                  "SELECT " JOB_SELECT_COLS " FROM ingestion_plugins_jobs "
                  "ORDER BY created_at DESC, id DESC LIMIT %d", limit);
    }
    sql[sizeof(sql) - 1] = 0;
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        if (filt[0]) S.bind_text(st, 1, filt, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* j = BuildJobObjectFromStmt(st);
            if (j) { cJSON_AddItemToArray(arr, j); count++; }
        }
        S.finalize(st);
    }
    DbUnlock();
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddNumberToObject(root, "count", count);
    cJSON_AddItemToObject(root, "jobs", arr);
    {
        char* s = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        return s ? s : FxErrJson("E_INTERNAL", "内存不足");
    }
}

char* ForensicsEntitiesJson(const char* case_id, const char* type, int limit, int offset) {
    if (!g_db) return FxErrJson("E_NO_DB", "数据库未就绪");
    if (limit <= 0) limit = 50;
    if (limit > 500) limit = 500;
    if (offset < 0) offset = 0;
    ForensicsEnsureTables();
    char filtCase[256] = { 0 };
    if (case_id && case_id[0]) {
        char* cid = ResolveCaseId(case_id);
        FxCopyS(filtCase, sizeof(filtCase), cid ? cid : case_id);
        free(cid);
    }
    const char* ftype = type ? type : "";
    cJSON* root = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    int total = 0, returned = 0;
    DbLock();
    /* total */
    {
        sqlite3_stmt* st = NULL;
        char sql[512];
        int where = 0;
        _snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM parser_entities WHERE 1=1");
        if (filtCase[0]) strncat(sql, " AND case_id=?", sizeof(sql) - strlen(sql) - 1);
        if (ftype[0]) strncat(sql, " AND type=?", sizeof(sql) - strlen(sql) - 1);
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            int bi = 1;
            if (filtCase[0]) S.bind_text(st, bi++, filtCase, -1, SQLITE_TRANSIENT);
            if (ftype[0]) S.bind_text(st, bi++, ftype, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) total = S.column_int(st, 0);
            S.finalize(st);
        }
        (void)where;
    }
    {
        sqlite3_stmt* st = NULL;
        char sql[1200];
        _snprintf(sql, sizeof(sql),
                  "SELECT entity_id,job_id,COALESCE(case_id,''),COALESCE(type,''),"
                  "COALESCE(source_file,''),COALESCE(source_sha256,''),COALESCE(confidence,0),"
                  "COALESCE(confidence_basis,''),COALESCE(observed_at,''),COALESCE(time_raw,''),"
                  "COALESCE(attrs_json,'{}'),COALESCE(provenance_json,'{}'),COALESCE(created_at,'') "
                  "FROM parser_entities WHERE 1=1");
        if (filtCase[0]) strncat(sql, " AND case_id=?", sizeof(sql) - strlen(sql) - 1);
        if (ftype[0]) strncat(sql, " AND type=?", sizeof(sql) - strlen(sql) - 1);
        {
            char tail[128];
            _snprintf(tail, sizeof(tail), " ORDER BY seq LIMIT %d OFFSET %d", limit, offset);
            tail[sizeof(tail) - 1] = 0;
            strncat(sql, tail, sizeof(sql) - strlen(sql) - 1);
        }
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            int bi = 1;
            if (filtCase[0]) S.bind_text(st, bi++, filtCase, -1, SQLITE_TRANSIENT);
            if (ftype[0]) S.bind_text(st, bi++, ftype, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* e = cJSON_CreateObject();
                if (!e) continue;
                const char* eid = (const char*)(S.column_text(st, 0) ? (const char*)S.column_text(st, 0) : "");
                const char* jid = (const char*)(S.column_text(st, 1) ? (const char*)S.column_text(st, 1) : "");
                const char* cid = (const char*)(S.column_text(st, 2) ? (const char*)S.column_text(st, 2) : "");
                const char* etype = (const char*)(S.column_text(st, 3) ? (const char*)S.column_text(st, 3) : "");
                const char* sfile = (const char*)(S.column_text(st, 4) ? (const char*)S.column_text(st, 4) : "");
                const char* ssha = (const char*)(S.column_text(st, 5) ? (const char*)S.column_text(st, 5) : "");
                double conf = 0;
                {
                    const unsigned char* ct = S.column_text(st, 6);
                    if (ct) conf = atof((const char*)ct);
                }
                const char* basis = (const char*)(S.column_text(st, 7) ? (const char*)S.column_text(st, 7) : "");
                const char* obs = (const char*)(S.column_text(st, 8) ? (const char*)S.column_text(st, 8) : "");
                const char* traw = (const char*)(S.column_text(st, 9) ? (const char*)S.column_text(st, 9) : "");
                const char* attrs = (const char*)(S.column_text(st, 10) ? (const char*)S.column_text(st, 10) : "{}");
                const char* prov = (const char*)(S.column_text(st, 11) ? (const char*)S.column_text(st, 11) : "{}");
                const char* cat = (const char*)(S.column_text(st, 12) ? (const char*)S.column_text(st, 12) : "");
                cJSON_AddStringToObject(e, "id", eid);
                cJSON_AddStringToObject(e, "job_id", jid);
                cJSON_AddStringToObject(e, "type", etype);
                cJSON_AddStringToObject(e, "case_id", cid);
                cJSON_AddStringToObject(e, "source_file", sfile);
                cJSON_AddStringToObject(e, "source_sha256", ssha);
                cJSON_AddNumberToObject(e, "confidence", conf);
                cJSON_AddStringToObject(e, "confidence_basis", basis);
                cJSON_AddStringToObject(e, "observed_at", obs);
                cJSON_AddStringToObject(e, "time_raw", traw);
                AddParsedJsonField(e, "attrs", attrs);
                AddParsedJsonField(e, "provenance", prov);
                cJSON_AddStringToObject(e, "created_at", cat);
                cJSON_AddItemToArray(arr, e);
                returned++;
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddNumberToObject(root, "total", total);
    cJSON_AddNumberToObject(root, "limit", limit);
    cJSON_AddNumberToObject(root, "offset", offset);
    cJSON_AddNumberToObject(root, "count", returned);
    cJSON_AddItemToObject(root, "entities", arr);
    {
        char* s = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        return s ? s : FxErrJson("E_INTERNAL", "内存不足");
    }
}

char* ForensicsPluginsJson(void) {
    if (!g_db) return FxErrJson("E_NO_DB", "数据库未就绪");
    char serr[256] = { 0 };
    ForensicsScanPlugins(serr, sizeof(serr));
    cJSON* root = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    int count = 0;
    DbLock();
    sqlite3_stmt* st = NULL;
    if (S.prepare_v2(g_db,
            "SELECT id,COALESCE(name,''),COALESCE(version,''),COALESCE(dir_path,''),"
            "COALESCE(script_path,''),COALESCE(accepts_ext,''),COALESCE(accepts_magic,''),"
            "COALESCE(capabilities,''),COALESCE(limits_json,'{}'),COALESCE(installed_at,''),"
            "COALESCE(manifest_sha256,''),COALESCE(script_sha256,'') "
            "FROM parser_plugins ORDER BY id", -1, &st, NULL) == SQLITE_OK) {
        while (S.step(st) == SQLITE_ROW) {
            cJSON* p = cJSON_CreateObject();
            if (!p) continue;
            const char* id = (const char*)(S.column_text(st, 0) ? (const char*)S.column_text(st, 0) : "");
            const char* name = (const char*)(S.column_text(st, 1) ? (const char*)S.column_text(st, 1) : "");
            const char* ver = (const char*)(S.column_text(st, 2) ? (const char*)S.column_text(st, 2) : "");
            const char* dp = (const char*)(S.column_text(st, 3) ? (const char*)S.column_text(st, 3) : "");
            const char* sp = (const char*)(S.column_text(st, 4) ? (const char*)S.column_text(st, 4) : "");
            const char* ext = (const char*)(S.column_text(st, 5) ? (const char*)S.column_text(st, 5) : "");
            const char* magic = (const char*)(S.column_text(st, 6) ? (const char*)S.column_text(st, 6) : "");
            const char* caps = (const char*)(S.column_text(st, 7) ? (const char*)S.column_text(st, 7) : "");
            const char* lim = (const char*)(S.column_text(st, 8) ? (const char*)S.column_text(st, 8) : "{}");
            const char* inst = (const char*)(S.column_text(st, 9) ? (const char*)S.column_text(st, 9) : "");
            cJSON_AddStringToObject(p, "id", id);
            cJSON_AddStringToObject(p, "name", name);
            cJSON_AddStringToObject(p, "version", ver);
            cJSON_AddStringToObject(p, "dir_path", dp);
            cJSON_AddStringToObject(p, "script_path", sp);
            cJSON* ea = cJSON_CreateArray();
            if (ext[0]) {
                char tmp[1024];
                FxCopyS(tmp, sizeof(tmp), ext);
                char* tok = tmp;
                while (tok && *tok) {
                    char* comma = strchr(tok, ',');
                    if (comma) *comma = 0;
                    if (*tok) cJSON_AddItemToArray(ea, cJSON_CreateString(tok));
                    tok = comma ? comma + 1 : NULL;
                }
            }
            cJSON_AddItemToObject(p, "accepts_extensions", ea);
            cJSON_AddStringToObject(p, "accepts_magic", magic);
            cJSON* ca = cJSON_CreateArray();
            if (caps[0]) {
                char tmp[512];
                FxCopyS(tmp, sizeof(tmp), caps);
                char* tok = tmp;
                while (tok && *tok) {
                    char* comma = strchr(tok, ',');
                    if (comma) *comma = 0;
                    if (*tok) cJSON_AddItemToArray(ca, cJSON_CreateString(tok));
                    tok = comma ? comma + 1 : NULL;
                }
            }
            cJSON_AddItemToObject(p, "capabilities", ca);
            AddParsedJsonField(p, "limits", lim);
            cJSON_AddStringToObject(p, "installed_at", inst);
            {
                const char* msha = (const char*)(S.column_text(st, 10) ? (const char*)S.column_text(st, 10) : "");
                const char* ssha = (const char*)(S.column_text(st, 11) ? (const char*)S.column_text(st, 11) : "");
                cJSON_AddStringToObject(p, "manifest_sha256", msha);
                cJSON_AddStringToObject(p, "script_sha256", ssha);
            }
            cJSON_AddItemToArray(arr, p);
            count++;
        }
        S.finalize(st);
    }
    DbUnlock();
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddNumberToObject(root, "count", count);
    if (serr[0]) cJSON_AddStringToObject(root, "scan_error", serr);
    cJSON_AddItemToObject(root, "plugins", arr);
    {
        char* s = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        return s ? s : FxErrJson("E_INTERNAL", "内存不足");
    }
}
