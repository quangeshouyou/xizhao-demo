/* scans.c - 多设备协同现场扫描：会话/参与者/分片上传/点云融合编排（真实实现） */
#define _CRT_SECURE_NO_WARNINGS
#include "db.h"
#include "scans.h"
#include "scan_fusion.h"
#include "cJSON.h"

#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wchar.h>

/* 融合串行锁（懒初始化） */
static CRITICAL_SECTION g_merge_cs;
static INIT_ONCE g_merge_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK InitMergeCs(PINIT_ONCE once, PVOID param, PVOID* ctx) {
    (void)once; (void)param; (void)ctx;
    InitializeCriticalSection(&g_merge_cs);
    return TRUE;
}
static CRITICAL_SECTION* MergeCs(void) {
    InitOnceExecuteOnce(&g_merge_once, InitMergeCs, NULL, NULL);
    return &g_merge_cs;
}

/* ---- 通用小工具 ---------------------------------------------------------- */

static char* DupS(const char* s) { return _strdup(s ? s : ""); }

static void CopyS(char* d, int cap, const char* s) {
    if (!d || cap <= 0) return;
    _snprintf(d, (size_t)cap, "%s", s ? s : "");
    d[cap - 1] = 0;
}

static char* ErrJson(int status, int* hs, const char* code, const char* msg) {
    cJSON* o = cJSON_CreateObject();
    if (hs) *hs = status;
    if (!o) return DupS("{\"ok\":false,\"code\":\"E_INTERNAL\",\"message\":\"内存不足\"}");
    cJSON_AddBoolToObject(o, "ok", 0);
    cJSON_AddStringToObject(o, "code", code ? code : "E_ERROR");
    cJSON_AddStringToObject(o, "message", msg ? msg : "");
    char* s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s ? s : DupS("{\"ok\":false,\"code\":\"E_INTERNAL\",\"message\":\"内存不足\"}");
}

static char* TakeJson(cJSON* o, int status, int* hs) {
    if (hs) *hs = status;
    if (!o) return DupS("{\"ok\":false,\"code\":\"E_INTERNAL\",\"message\":\"内存不足\"}");
    char* s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s ? s : DupS("{\"ok\":false,\"code\":\"E_INTERNAL\",\"message\":\"内存不足\"}");
}

static void NowStrLocal(char* out, int cap) {
    time_t t = time(NULL);
    struct tm tmv;
    localtime_s(&tmv, &t);
    strftime(out, (size_t)cap, "%Y-%m-%d %H:%M:%S", &tmv);
}

/* base 为 "%Y-%m-%d %H:%M:%S"，加 hours 小时；解析失败则取当前时间加 hours */
static time_t ParseTimeStr(const char* s) {
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, sec = 0;
    if (!s || sscanf(s, "%d-%d-%d %d:%d:%d", &y, &mo, &d, &h, &mi, &sec) != 6)
        return (time_t)-1;
    struct tm tmv;
    memset(&tmv, 0, sizeof(tmv));
    tmv.tm_year = y - 1900; tmv.tm_mon = mo - 1; tmv.tm_mday = d;
    tmv.tm_hour = h; tmv.tm_min = mi; tmv.tm_sec = sec; tmv.tm_isdst = -1;
    return mktime(&tmv);
}

/* 截止时间串是否已过期（到达/超过截止时刻即视为过期）；无法解析返回 0 */
static int TimeStrExpired(const char* expiresStr) {
    time_t t = ParseTimeStr(expiresStr);
    if (t == (time_t)-1) return 0;
    return time(NULL) >= t ? 1 : 0;
}

static void AddHoursStr(const char* base, int hours, char* out, int cap) {
    time_t t = ParseTimeStr(base);
    struct tm tmv;
    memset(&tmv, 0, sizeof(tmv));
    if (t == (time_t)-1) t = time(NULL);
    t += (time_t)hours * 3600;
    localtime_s(&tmv, &t);
    strftime(out, (size_t)cap, "%Y-%m-%d %H:%M:%S", &tmv);
}

static const char* JStrP(cJSON* o, const char* k) {
    if (!o) return "";
    cJSON* it = cJSON_GetObjectItemCaseSensitive(o, k);
    if (it && cJSON_IsString(it) && it->valuestring) return it->valuestring;
    return "";
}
#define AStr(o, k) JStrP((o), (k))

static int AHas(cJSON* o, const char* k) {
    if (!o) return 0;
    cJSON* it = cJSON_GetObjectItemCaseSensitive(o, k);
    return it && !cJSON_IsNull(it);
}

/* 数字/整数字段：返回 0 缺省，1 有效，-1 类型错误 */
static int AIntField(cJSON* o, const char* k, long long* out) {
    cJSON* it = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (!it || cJSON_IsNull(it)) return 0;
    if (!cJSON_IsNumber(it)) return -1;
    double d = it->valuedouble;
    if (d != d || d > 9.0e15 || d < -9.0e15) return -1;
    *out = (long long)d;
    return 1;
}

static int AIntAny(cJSON* o, const char* k, int def) {
    long long v = 0;
    if (AIntField(o, k, &v) == 1) return (int)v;
    return def;
}
static int ATrue(cJSON* o, const char* k) {
    cJSON* it = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    return it && (cJSON_IsTrue(it) || (cJSON_IsNumber(it) && it->valuedouble != 0));
}

/* 把 args[key] 既可为 JSON 对象/数组也可为 JSON 字符串的字段取出为规范 JSON 文本。
 * 缺省/空 -> def；不是有效 JSON -> 返回 0。 */
static int JsonFieldText(cJSON* args, const char* key, const char* def, char** out) {
    *out = NULL;
    cJSON* it = args ? cJSON_GetObjectItemCaseSensitive(args, key) : NULL;
    if (!it || cJSON_IsNull(it)) {
        *out = DupS(def ? def : "");
        return *out != NULL;
    }
    if (cJSON_IsString(it)) {
        const char* s = it->valuestring ? it->valuestring : "";
        if (!s[0]) { *out = DupS(def ? def : ""); return *out != NULL; }
        cJSON* t = cJSON_Parse(s);
        if (!t) return 0;
        cJSON_Delete(t);
        *out = DupS(s);
        return *out != NULL;
    }
    *out = cJSON_PrintUnformatted(it);
    return *out != NULL;
}

static void AddJsonField(cJSON* parent, const char* key, const char* json) {
    cJSON* p = (json && json[0]) ? cJSON_Parse(json) : NULL;
    if (p) cJSON_AddItemToObject(parent, key, p);
    else cJSON_AddItemToObject(parent, key, cJSON_CreateNull());
}

static int IsSafeId(const char* s) {
    if (!s || !s[0]) return 0;
    int n = 0;
    for (const char* p = s; *p; p++, n++) {
        if (n >= 96) return 0;
        unsigned char c = (unsigned char)*p;
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return 0;
    }
    return n > 0;
}

static void SanitizeName(const char* in, char* out, int cap) {
    if (!out || cap <= 0) return;
    out[0] = 0;
    const char* p = in ? in : "";
    int j = 0;
    while (*p == ' ' || *p == '\t') p++;
    for (; *p && j < cap - 1; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        if (c < 0x20 || c == 0x7f) c = '_';
        if (c < 0x80 && (c == '/' || c == '\\')) c = '_';
        out[j++] = (char)c;
    }
    while (j > 0 && (out[j - 1] == ' ')) j--;
    out[j] = 0;
    if (!out[0]) CopyS(out, cap, "fragment.ply");
}

static int NormSha(const char* in, char out[65]) {
    if (!in || !in[0]) return 0;
    int n = (int)strlen(in);
    if (n != 64) return 0;
    for (int i = 0; i < 64; i++) {
        char c = in[i];
        if (c >= 'A' && c <= 'F') c = (char)(c - 'A' + 'a');
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return 0;
        out[i] = c;
    }
    out[64] = 0;
    return 1;
}

static void NormalizeJoinCode(const char* in, char* out, int cap) {
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!in) return;
    while (*in == ' ' || *in == '\t') in++;
    int j = 0;
    for (; *in && *in != ' ' && *in != '\t' && j < cap - 1; in++) {
        char c = *in;
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        out[j++] = c;
    }
    out[j] = 0;
}

static void GenJoinCode(char out[7]) {
    static const char* A = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ";
    unsigned char rnd[6] = {0};
    BCryptGenRandom(NULL, rnd, 6, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    for (int i = 0; i < 6; i++) out[i] = A[rnd[i] % 36];
    out[6] = 0;
}

/* ---- 文件系统 ------------------------------------------------------------ */

static void EnsureDirW_(const wchar_t* p) { if (p && p[0]) CreateDirectoryW(p, NULL); }

static void EnsureScanDirs(void) {
    if (!g_dataDir[0]) return;
    wchar_t p[1024];
    _snwprintf(p, 1024, L"%s\\scan", g_dataDir); p[1023] = 0; EnsureDirW_(p);
    _snwprintf(p, 1024, L"%s\\scan\\uploads", g_dataDir); p[1023] = 0; EnsureDirW_(p);
    _snwprintf(p, 1024, L"%s\\scan\\fragments", g_dataDir); p[1023] = 0; EnsureDirW_(p);
    _snwprintf(p, 1024, L"%s\\models", g_dataDir); p[1023] = 0; EnsureDirW_(p);
}

static int WidenUtf8(const char* s, wchar_t* out, int cap) {
    if (!s) s = "";
    return MultiByteToWideChar(CP_UTF8, 0, s, -1, out, cap) > 0;
}

static int PathPartW(const char* fid, wchar_t* out, int cap) {
    wchar_t wf[256];
    if (!WidenUtf8(fid, wf, 256)) return 0;
    _snwprintf(out, (size_t)cap, L"%s\\scan\\uploads\\%s.part", g_dataDir, wf);
    out[cap - 1] = 0;
    return 1;
}
static int PathFragPlyW(const char* fid, wchar_t* out, int cap) {
    wchar_t wf[256];
    if (!WidenUtf8(fid, wf, 256)) return 0;
    _snwprintf(out, (size_t)cap, L"%s\\scan\\fragments\\%s.ply", g_dataDir, wf);
    out[cap - 1] = 0;
    return 1;
}
static int PathModelW(const char* sid, wchar_t* out, int cap) {
    wchar_t wf[256];
    if (!WidenUtf8(sid, wf, 256)) return 0;
    _snwprintf(out, (size_t)cap, L"%s\\models\\scan_%s.ply", g_dataDir, wf);
    out[cap - 1] = 0;
    return 1;
}

static int WriteAtW(const wchar_t* path, long long offset, const unsigned char* data, size_t len) {
    HANDLE f = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER li;
    li.QuadPart = offset;
    if (!SetFilePointerEx(f, li, NULL, FILE_BEGIN)) { CloseHandle(f); return 0; }
    size_t off = 0;
    int ok = 1;
    while (off < len) {
        DWORD want = (DWORD)((len - off) > 1048576 ? 1048576 : (len - off));
        DWORD w = 0;
        if (!WriteFile(f, data + off, want, &w, NULL) || w == 0) { ok = 0; break; }
        off += w;
    }
    CloseHandle(f);
    return ok;
}

static int FileSha256W(const wchar_t* path, char out[65], long long* sizeOut) {
    if (out) out[0] = 0;
    if (sizeOut) *sizeOut = 0;
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE h = NULL;
    int ok = 0;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) != 0) { CloseHandle(f); return 0; }
    if (BCryptCreateHash(alg, &h, NULL, 0, NULL, 0, 0) != 0) {
        BCryptCloseAlgorithmProvider(alg, 0); CloseHandle(f); return 0;
    }
    unsigned char buf[65536];
    DWORD got = 0;
    long long total = 0;
    ok = 1;
    for (;;) {
        if (!ReadFile(f, buf, sizeof(buf), &got, NULL)) { ok = 0; break; }
        if (got == 0) break;
        if (BCryptHashData(h, buf, got, 0) != 0) { ok = 0; break; }
        total += (long long)got;
    }
    if (ok) {
        unsigned char hash[32];
        if (BCryptFinishHash(h, hash, 32, 0) == 0) {
            static const char* hx = "0123456789abcdef";
            for (int i = 0; i < 32; i++) {
                out[i * 2] = hx[hash[i] >> 4];
                out[i * 2 + 1] = hx[hash[i] & 15];
            }
            out[64] = 0;
            if (sizeOut) *sizeOut = total;
        } else ok = 0;
    }
    BCryptDestroyHash(h);
    BCryptCloseAlgorithmProvider(alg, 0);
    CloseHandle(f);
    if (!ok) out[0] = 0;
    return ok;
}

/* 分块写入串行锁：保证"重放检查 + 写入 + 更新 received_json"原子 */
static CRITICAL_SECTION g_chunk_cs;
static INIT_ONCE g_chunk_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK InitChunkCs(PINIT_ONCE once, PVOID param, PVOID* ctx) {
    (void)once; (void)param; (void)ctx;
    InitializeCriticalSection(&g_chunk_cs);
    return TRUE;
}
static CRITICAL_SECTION* ChunkCs(void) {
    InitOnceExecuteOnce(&g_chunk_once, InitChunkCs, NULL, NULL);
    return &g_chunk_cs;
}

static int ReadAtW(const wchar_t* path, long long offset, unsigned char* out, size_t len) {
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER li;
    li.QuadPart = offset;
    int ok = 0;
    if (SetFilePointerEx(f, li, NULL, FILE_BEGIN)) {
        size_t off = 0;
        while (off < len) {
            DWORD want = (DWORD)((len - off) > 1048576 ? 1048576 : (len - off));
            DWORD got = 0;
            if (!ReadFile(f, out + off, want, &got, NULL) || got == 0) { off = 0; break; }
            off += got;
        }
        ok = (off == len);
    }
    CloseHandle(f);
    return ok;
}

static int Sha256BufHex(const unsigned char* data, size_t len, char out[65]) {
    if (out) out[0] = 0;
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE h = NULL;
    int ok = 0;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) != 0) return 0;
    if (BCryptCreateHash(alg, &h, NULL, 0, NULL, 0, 0) == 0) {
        const unsigned char* p = data;
        size_t rem = len;
        int stepOk = 1;
        while (rem > 0) {
            ULONG chunk = (ULONG)(rem > 1048576 ? 1048576 : rem);
            if (BCryptHashData(h, (PUCHAR)p, chunk, 0) != 0) { stepOk = 0; break; }
            p += chunk; rem -= chunk;
        }
        unsigned char hash[32];
        if (stepOk && BCryptFinishHash(h, hash, 32, 0) == 0) {
            static const char* hx = "0123456789abcdef";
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
    if (!ok) out[0] = 0;
    return ok;
}

static int ReadHeadW(const wchar_t* path, unsigned char* out, int cap) {
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD got = 0;
    if (f == INVALID_HANDLE_VALUE) return 0;
    int ok = ReadFile(f, out, (DWORD)cap, &got, NULL) ? (int)got : 0;
    CloseHandle(f);
    return ok;
}

/* ---- 表结构 -------------------------------------------------------------- */

void ScanEnsureTables(void) {
    if (!g_db) return;
    DbRun("CREATE TABLE IF NOT EXISTS scan_sessions("
          "id TEXT PRIMARY KEY, case_id TEXT, title TEXT, status TEXT DEFAULT 'open', "
          "join_code TEXT, world_frame_json TEXT, anchors_json TEXT, "
          "merge_rev INTEGER DEFAULT 0, result_json TEXT, created_at TEXT, updated_at TEXT, "
          "join_expires_at TEXT)", NULL, 0);
    /* 旧库补列（列已存在时失败可忽略） */
    DbRun("ALTER TABLE scan_sessions ADD COLUMN join_expires_at TEXT", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_scan_sessions_case ON scan_sessions(case_id)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_scan_sessions_code ON scan_sessions(join_code)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS scan_participants("
          "session_id TEXT, device_id TEXT, name TEXT, token_hash TEXT, slice_label TEXT, "
          "caps_json TEXT, status TEXT DEFAULT 'joined', last_hb_at TEXT, progress_json TEXT, "
          "token_expires_at TEXT, PRIMARY KEY(session_id, device_id))", NULL, 0);
    DbRun("ALTER TABLE scan_participants ADD COLUMN token_expires_at TEXT", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS scan_fragments("
          "id TEXT PRIMARY KEY, session_id TEXT, device_id TEXT, seq INTEGER, kind TEXT, name TEXT, "
          "bytes INTEGER, sha256 TEXT, chunk_size INTEGER, chunks_total INTEGER, "
          "received_json TEXT, status TEXT, ply_path TEXT, meta_json TEXT, bbox_json TEXT, "
          "metrics_json TEXT, report_json TEXT, created_at TEXT, uploaded_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_scan_frag_session ON scan_fragments(session_id)", NULL, 0);
}

/* ---- 数据库行读取 -------------------------------------------------------- */

typedef struct {
    char* id;
    char* case_id;
    char* title;
    char* status;
    char* join_code;
    char* world_frame_json;
    char* anchors_json;
    char* result_json;
    int merge_rev;
    char* created_at;
    char* updated_at;
    char* join_expires_at;
} SessionRow;

static void FreeSessionRow(SessionRow* r) {
    if (!r) return;
    free(r->id); free(r->case_id); free(r->title); free(r->status); free(r->join_code);
    free(r->world_frame_json); free(r->anchors_json); free(r->result_json);
    free(r->created_at); free(r->updated_at); free(r->join_expires_at);
    memset(r, 0, sizeof(*r));
}

static char* ColDup(sqlite3_stmt* st, int i) {
    const unsigned char* t = S.column_text(st, i);
    return DupS(t ? (const char*)t : "");
}

static int LoadSession(const char* sid, SessionRow* r) {
    memset(r, 0, sizeof(*r));
    int found = 0;
    DbLock();
    if (g_db) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
            "SELECT id,COALESCE(case_id,''),COALESCE(title,''),COALESCE(status,''),"
            "COALESCE(join_code,''),COALESCE(world_frame_json,'{}'),COALESCE(anchors_json,'[]'),"
            "COALESCE(merge_rev,0),COALESCE(result_json,''),COALESCE(created_at,''),COALESCE(updated_at,''),"
            "COALESCE(join_expires_at,'') "
            "FROM scan_sessions WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, sid ? sid : "", -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                r->id = ColDup(st, 0);
                r->case_id = ColDup(st, 1);
                r->title = ColDup(st, 2);
                r->status = ColDup(st, 3);
                r->join_code = ColDup(st, 4);
                r->world_frame_json = ColDup(st, 5);
                r->anchors_json = ColDup(st, 6);
                r->merge_rev = (int)S.column_int64(st, 7);
                r->result_json = ColDup(st, 8);
                r->created_at = ColDup(st, 9);
                r->updated_at = ColDup(st, 10);
                r->join_expires_at = ColDup(st, 11);
                found = 1;
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    return found;
}

typedef struct {
    char* session_id;
    char* device_id;
    char* sha256;
    char* status;
    char* received_json;
    char* ply_path;
    char* kind;
    long long bytes;
    long long chunk_size;
    long long chunks_total;
} FragRow;

static void FreeFragRow(FragRow* r) {
    if (!r) return;
    free(r->session_id); free(r->device_id); free(r->sha256); free(r->status); free(r->received_json);
    free(r->ply_path); free(r->kind);
    memset(r, 0, sizeof(*r));
}

static int LoadFragment(const char* fid, FragRow* r) {
    memset(r, 0, sizeof(*r));
    int found = 0;
    DbLock();
    if (g_db) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
            "SELECT COALESCE(session_id,''),COALESCE(device_id,''),COALESCE(sha256,''),COALESCE(status,''),"
            "COALESCE(received_json,'[]'),COALESCE(ply_path,''),COALESCE(kind,''),"
            "COALESCE(bytes,0),COALESCE(chunk_size,0),COALESCE(chunks_total,0) "
            "FROM scan_fragments WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, fid ? fid : "", -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                r->session_id = ColDup(st, 0);
                r->device_id = ColDup(st, 1);
                r->sha256 = ColDup(st, 2);
                r->status = ColDup(st, 3);
                r->received_json = ColDup(st, 4);
                r->ply_path = ColDup(st, 5);
                r->kind = ColDup(st, 6);
                r->bytes = S.column_int64(st, 7);
                r->chunk_size = S.column_int64(st, 8);
                r->chunks_total = S.column_int64(st, 9);
                found = 1;
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    return found;
}

/* 设备令牌校验：X-Device-Token 的 SHA256 与 participant.token_hash 匹配；
 * debug_ok!=0（本机回环，且已过同步令牌校验）时允许免设备令牌调试，device_id 记为 loopback。 */
static int AuthDevice(const char* session_id, const char* token, int debug_ok,
                      char* dev_id, int cap, int* debug_out) {
    if (debug_out) *debug_out = 0;
    if (token && token[0]) {
        /* 提供了设备令牌就必须匹配该会话下的 participant，且令牌未过期（不允许回环降级绕过） */
        char h[65] = {0};
        Sha256Hex(token, h);
        const char* ps[2] = { session_id ? session_id : "", h };
        char* did = DbScalar("SELECT device_id FROM scan_participants WHERE session_id=? AND token_hash=? LIMIT 1", ps, 2);
        if (did && did[0]) {
            char* exp = DbScalar("SELECT COALESCE(token_expires_at,'') FROM scan_participants WHERE session_id=? AND token_hash=? LIMIT 1", ps, 2);
            int expired = (!exp || !exp[0] || TimeStrExpired(exp));
            free(exp);
            if (expired) { free(did); return 0; }
            CopyS(dev_id, cap, did);
            free(did);
            return 1;
        }
        free(did);
        return 0;
    }
    if (debug_ok) {
        CopyS(dev_id, cap, "loopback");
        if (debug_out) *debug_out = 1;
        return 1;
    }
    return 0;
}

static int SessionIsClosed(const char* sid) {
    if (!sid || !sid[0]) return 0;
    char* st = DbScalar("SELECT COALESCE(status,'') FROM scan_sessions WHERE id=? LIMIT 1",
                        (const char*[]){ sid }, 1);
    int closed = (st && !strcmp(st, "closed"));
    free(st);
    return closed;
}

/* ---- 整型数组（received_json） ------------------------------------------- */

static int CmpInt(const void* a, const void* b) {
    int x = *(const int*)a, y = *(const int*)b;
    return (x > y) - (x < y);
}

static int ParseReceived(const char* json, int** outArr) {
    *outArr = NULL;
    if (!json || !json[0]) return 0;
    cJSON* a = cJSON_Parse(json);
    if (!a) return 0;
    if (!cJSON_IsArray(a)) { cJSON_Delete(a); return 0; }
    int n = cJSON_GetArraySize(a);
    if (n <= 0) { cJSON_Delete(a); return 0; }
    int* arr = (int*)malloc((size_t)n * sizeof(int));
    if (!arr) { cJSON_Delete(a); return 0; }
    int k = 0;
    cJSON* it;
    cJSON_ArrayForEach(it, a) {
        if (cJSON_IsNumber(it) && k < n) arr[k++] = (int)it->valuedouble;
    }
    cJSON_Delete(a);
    if (k == 0) { free(arr); return 0; }
    qsort(arr, (size_t)k, sizeof(int), CmpInt);
    /* 去重排序 */
    int w = 0;
    for (int i = 0; i < k; i++) {
        if (w == 0 || arr[i] != arr[w - 1]) arr[w++] = arr[i];
    }
    *outArr = arr;
    return w;
}

static char* PrintReceived(const int* arr, int n) {
    cJSON* a = cJSON_CreateArray();
    if (!a) return DupS("[]");
    for (int i = 0; i < n; i++) cJSON_AddItemToArray(a, cJSON_CreateNumber(arr[i]));
    char* s = cJSON_PrintUnformatted(a);
    cJSON_Delete(a);
    return s ? s : DupS("[]");
}

/* ---- 创建/加入/心跳 ------------------------------------------------------ */

char* ScanCreateSessionJson(cJSON* args, int* http_status) {
    if (http_status) *http_status = 200;
    ScanEnsureTables();
    const char* case_id = AStr(args, "case_id");
    if (!case_id[0]) return ErrJson(400, http_status, "E_BAD_INPUT", "缺少 case_id");
    char* anchors = NULL;
    char* wf = NULL;
    if (!JsonFieldText(args, "anchors", "[]", &anchors))
        return ErrJson(400, http_status, "E_BAD_INPUT", "anchors 不是有效 JSON");
    if (!JsonFieldText(args, "world_frame", "{}", &wf)) {
        free(anchors);
        return ErrJson(400, http_status, "E_BAD_INPUT", "world_frame 不是有效 JSON");
    }
    char title[256] = {0};
    const char* t = AStr(args, "title");
    SanitizeName(t[0] ? t : "现场扫描", title, (int)sizeof(title));

    char* cid = DbScalar("SELECT id FROM cases WHERE id=? LIMIT 1", (const char*[]){ case_id }, 1);
    if (!cid || !cid[0]) {
        free(cid); free(anchors); free(wf);
        return ErrJson(404, http_status, "E_NOT_FOUND", "案件不存在");
    }
    free(cid);

    char sid[128] = {0};
    {
        char rnd[17] = {0};
        RandomHex(8, rnd, sizeof(rnd));
        _snprintf(sid, sizeof(sid), "scan_%08lx%s", (unsigned long)time(NULL), rnd);
        sid[sizeof(sid) - 1] = 0;
    }
    char join_code[8] = {0};
    {
        int tries = 0;
        for (; tries < 64; tries++) {
            GenJoinCode(join_code);
            char* ex = DbScalar("SELECT id FROM scan_sessions WHERE join_code=? LIMIT 1",
                                (const char*[]){ join_code }, 1);
            if (!ex || !ex[0]) { free(ex); break; }
            free(ex);
        }
        if (tries >= 64) {
            free(anchors); free(wf);
            return ErrJson(500, http_status, "E_INTERNAL", "无法生成唯一加入码");
        }
    }
    char now[32] = {0};
    char expires[32] = {0};
    NowStrLocal(now, (int)sizeof(now));
    AddHoursStr(now, 2, expires, (int)sizeof(expires));
    const char* ps[10] = { sid, case_id, title, join_code, wf, anchors, "", now, now, expires };
    /* 列顺序: id,case_id,title,status='open',join_code,world_frame_json,anchors_json,
     * merge_rev=0,result_json,created_at,updated_at,join_expires_at */
    int ok = DbRun("INSERT INTO scan_sessions(id,case_id,title,status,join_code,world_frame_json,"
                   "anchors_json,merge_rev,result_json,created_at,updated_at,join_expires_at) "
                   "VALUES(?,?,?,'open',?,?,?,0,?,?,?,?)", ps, 10);
    if (!ok) {
        free(anchors); free(wf);
        return ErrJson(500, http_status, "E_INTERNAL", "会话创建失败");
    }
    /* 审计不写 join_code 明文（仅创建响应返回给创建者） */
    Audit("system", "SCAN_SESSION_CREATED", "scan_session", sid, "join_code=******");

    cJSON* o = cJSON_CreateObject();
    if (!o) { free(anchors); free(wf); return ErrJson(500, http_status, "E_INTERNAL", "内存不足"); }
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddStringToObject(o, "session_id", sid);
    cJSON_AddStringToObject(o, "case_id", case_id);
    cJSON_AddStringToObject(o, "title", title);
    cJSON_AddStringToObject(o, "status", "open");
    cJSON_AddStringToObject(o, "join_code", join_code);
    cJSON_AddStringToObject(o, "join_expires_at", expires);
    cJSON_AddNumberToObject(o, "chunk_size", SCAN_CHUNK_SIZE_DEFAULT);
    cJSON_AddNumberToObject(o, "max_fragment_mb", SCAN_MAX_FRAGMENT_MB);
    AddJsonField(o, "anchors", anchors);
    AddJsonField(o, "world_frame", wf);
    cJSON_AddNumberToObject(o, "merge_rev", 0);
    cJSON_AddStringToObject(o, "created_at", now);
    free(anchors);
    free(wf);
    return TakeJson(o, 201, http_status);
}

char* ScanJoinSessionJson(cJSON* args, int* http_status) {
    if (http_status) *http_status = 200;
    ScanEnsureTables();
    char jc[32] = {0};
    NormalizeJoinCode(AStr(args, "join_code"), jc, (int)sizeof(jc));
    if (!jc[0]) return ErrJson(400, http_status, "E_BAD_INPUT", "缺少 join_code");

    char* sid = NULL;
    {
        char* rsid = NULL;
        char* rstatus = NULL;
        char* rexp = NULL;
        char* rcreated = NULL;
        DbLock();
        if (g_db) {
            sqlite3_stmt* st = NULL;
            if (S.prepare_v2(g_db,
                "SELECT COALESCE(id,''),COALESCE(status,''),COALESCE(join_expires_at,''),"
                "COALESCE(created_at,'') FROM scan_sessions WHERE join_code=? LIMIT 1",
                -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, jc, -1, SQLITE_TRANSIENT);
                if (S.step(st) == SQLITE_ROW) {
                    rsid = DupS((const char*)S.column_text(st, 0));
                    rstatus = DupS((const char*)S.column_text(st, 1));
                    rexp = DupS((const char*)S.column_text(st, 2));
                    rcreated = DupS((const char*)S.column_text(st, 3));
                }
                S.finalize(st);
            }
        }
        DbUnlock();
        if (!rsid || !rsid[0]) {
            free(rsid); free(rstatus); free(rexp); free(rcreated);
            return ErrJson(401, http_status, "E_JOIN_CODE", "join_code 无效");
        }
        if (rstatus && !strcmp(rstatus, "closed")) {
            free(rsid); free(rstatus); free(rexp); free(rcreated);
            return ErrJson(409, http_status, "E_SESSION_CLOSED", "会话已关闭");
        }
        {
            /* 优先读取 DB 字段 join_expires_at；旧数据为空时按 created_at+2h 兜底 */
            char fallback[32] = {0};
            const char* exp = (rexp && rexp[0]) ? rexp : NULL;
            if (!exp) {
                AddHoursStr(rcreated && rcreated[0] ? rcreated : NULL, 2, fallback, (int)sizeof(fallback));
                exp = fallback;
            }
            if (TimeStrExpired(exp)) {
                free(rsid); free(rstatus); free(rexp); free(rcreated);
                return ErrJson(403, http_status, "JOIN_EXPIRED", "加入码已过期，请联系会话创建者重新获取");
            }
        }
        sid = rsid;
        free(rstatus); free(rexp); free(rcreated);
    }
    char* mergeRevS = DbScalar("SELECT COALESCE(merge_rev,0) FROM scan_sessions WHERE id=?",
                               (const char*[]){ sid }, 1);
    int merge_rev = mergeRevS ? atoi(mergeRevS) : 0;
    free(mergeRevS);

    char dev_name[128] = {0};
    SanitizeName(AStr(args, "device_name")[0] ? AStr(args, "device_name") : "设备", dev_name, (int)sizeof(dev_name));

    char* caps = NULL;
    if (!JsonFieldText(args, "caps", "{}", &caps)) {
        free(sid);
        return ErrJson(400, http_status, "E_BAD_INPUT", "caps 不是有效 JSON");
    }

    char* sliceIn = NULL;
    if (AHas(args, "slice_label")) {
        char tmp[64] = {0};
        SanitizeName(AStr(args, "slice_label"), tmp, (int)sizeof(tmp));
        if (tmp[0]) sliceIn = DupS(tmp);
    }

    char device_id[128] = {0};
    {
        char rnd[17] = {0};
        RandomHex(8, rnd, sizeof(rnd));
        _snprintf(device_id, sizeof(device_id), "dev_%08lx%s", (unsigned long)time(NULL), rnd);
        device_id[sizeof(device_id) - 1] = 0;
    }
    /* 参与者上限：每会话最多 16 个设备 */
    {
        int pcnt = DbInt("SELECT COUNT(*) FROM scan_participants WHERE session_id=?", (const char*[]){ sid }, 1);
        if (pcnt >= 16) {
            free(caps); free(sid);
            return ErrJson(409, http_status, "E_SESSION_FULL", "会话参与设备数量已达上限（16）");
        }
    }
    char device_token[33] = {0};
    RandomHex(16, device_token, (int)sizeof(device_token));
    char token_hash[65] = {0};
    Sha256Hex(device_token, token_hash);
    char now[32] = {0};
    NowStrLocal(now, (int)sizeof(now));
    char token_expires[32] = {0};
    AddHoursStr(now, 24, token_expires, (int)sizeof(token_expires));

    char slice_label[64] = {0};
    if (sliceIn) {
        CopyS(slice_label, (int)sizeof(slice_label), sliceIn);
        free(sliceIn);
    } else {
        int cnt = DbInt("SELECT COUNT(*) FROM scan_participants WHERE session_id=?",
                        (const char*[]){ sid }, 1);
        _snprintf(slice_label, sizeof(slice_label), "区域%d", cnt + 1);
        slice_label[sizeof(slice_label) - 1] = 0;
    }

    const char* ps[10] = { sid, device_id, dev_name, token_hash, slice_label, caps, now, "", token_expires };
    int ok = DbRun("INSERT INTO scan_participants(session_id,device_id,name,token_hash,slice_label,"
                   "caps_json,status,last_hb_at,progress_json,token_expires_at) VALUES(?,?,?,?,?,?,'joined',?,?,?)", ps, 10);
    if (!ok) {
        free(caps); free(sid);
        return ErrJson(500, http_status, "E_INTERNAL", "加入会话失败");
    }
    DbRun("UPDATE scan_sessions SET status=CASE WHEN status='open' THEN 'scanning' ELSE status END, "
          "updated_at=? WHERE id=?", (const char*[]){ now, sid }, 2);

    cJSON* o = cJSON_CreateObject();
    if (!o) { free(caps); free(sid); return ErrJson(500, http_status, "E_INTERNAL", "内存不足"); }
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddStringToObject(o, "session_id", sid);
    cJSON_AddStringToObject(o, "device_id", device_id);
    cJSON_AddStringToObject(o, "device_token", device_token);
    cJSON_AddStringToObject(o, "token_expires_at", token_expires);
    cJSON_AddStringToObject(o, "slice_label", slice_label);
    cJSON_AddNumberToObject(o, "session_rev", merge_rev);
    cJSON* up = cJSON_CreateObject();
    cJSON_AddNumberToObject(up, "chunk_size", SCAN_CHUNK_SIZE_DEFAULT);
    cJSON_AddNumberToObject(up, "max_fragment_mb", SCAN_MAX_FRAGMENT_MB);
    cJSON_AddItemToObject(o, "upload", up);
    free(caps);
    free(sid);
    return TakeJson(o, 200, http_status);
}

char* ScanHeartbeatJson(const char* device_token, int debug_ok, cJSON* args, int* http_status) {
    if (http_status) *http_status = 200;
    ScanEnsureTables();
    const char* sid = AStr(args, "session_id");
    if (!sid[0]) return ErrJson(400, http_status, "E_BAD_INPUT", "缺少 session_id");
    SessionRow sr;
    if (!LoadSession(sid, &sr)) return ErrJson(404, http_status, "E_NOT_FOUND", "会话不存在");
    if (!strcmp(sr.status, "closed")) {
        FreeSessionRow(&sr);
        return ErrJson(409, http_status, "E_SESSION_CLOSED", "会话已关闭");
    }

    char devid[128] = {0};
    if (!AuthDevice(sid, device_token, debug_ok, devid, (int)sizeof(devid), NULL)) {
        FreeSessionRow(&sr);
        return ErrJson(401, http_status, "E_DEVICE_TOKEN", "设备令牌校验失败");
    }
    char now[32] = {0};
    NowStrLocal(now, (int)sizeof(now));

    /* 进度 / qc 合并存储 */
    char* prog = NULL;
    {
        cJSON* pIt = args ? cJSON_GetObjectItemCaseSensitive(args, "progress") : NULL;
        cJSON* qIt = args ? cJSON_GetObjectItemCaseSensitive(args, "qc") : NULL;
        int hp = pIt && !cJSON_IsNull(pIt);
        int hq = qIt && !cJSON_IsNull(qIt);
        if (hp && hq) {
            if (cJSON_IsObject(pIt)) {
                cJSON* w = cJSON_Duplicate(pIt, 1);
                cJSON_AddItemToObject(w, "qc", cJSON_Duplicate(qIt, 1));
                prog = cJSON_PrintUnformatted(w);
                cJSON_Delete(w);
            } else {
                cJSON* w = cJSON_CreateObject();
                cJSON_AddItemToObject(w, "progress", cJSON_Duplicate(pIt, 1));
                cJSON_AddItemToObject(w, "qc", cJSON_Duplicate(qIt, 1));
                prog = cJSON_PrintUnformatted(w);
                cJSON_Delete(w);
            }
        } else if (hp) {
            prog = cJSON_PrintUnformatted(pIt);
        } else if (hq) {
            cJSON* w = cJSON_CreateObject();
            cJSON_AddItemToObject(w, "qc", cJSON_Duplicate(qIt, 1));
            prog = cJSON_PrintUnformatted(w);
            cJSON_Delete(w);
        }
    }
    const char* reqStatus = AStr(args, "status");
    int statusOk = (!strcmp(reqStatus, "joined") || !strcmp(reqStatus, "uploading") || !strcmp(reqStatus, "idle"));

    DbRun("UPDATE scan_participants SET last_hb_at=? WHERE session_id=? AND device_id=?",
          (const char*[]){ now, sid, devid }, 3);
    if (prog) {
        DbRun("UPDATE scan_participants SET progress_json=? WHERE session_id=? AND device_id=?",
              (const char*[]){ prog, sid, devid }, 3);
    }
    if (statusOk) {
        DbRun("UPDATE scan_participants SET status=? WHERE session_id=? AND device_id=?",
              (const char*[]){ reqStatus, sid, devid }, 3);
    }
    free(prog);
    DbRun("UPDATE scan_sessions SET status=CASE WHEN status='open' THEN 'scanning' ELSE status END, "
          "updated_at=? WHERE id=?", (const char*[]){ now, sid }, 2);

    cJSON* o = cJSON_CreateObject();
    if (!o) { FreeSessionRow(&sr); return ErrJson(500, http_status, "E_INTERNAL", "内存不足"); }
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddStringToObject(o, "session_id", sid);
    cJSON_AddNumberToObject(o, "session_rev", sr.merge_rev);
    cJSON* ps = cJSON_CreateArray();
    DbLock();
    if (g_db) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
            "SELECT COALESCE(device_id,''),COALESCE(name,''),COALESCE(slice_label,''),"
            "COALESCE(caps_json,'{}'),COALESCE(status,''),COALESCE(last_hb_at,''),COALESCE(progress_json,'{}') "
            "FROM scan_participants WHERE session_id=? ORDER BY rowid", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, sid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* p = cJSON_CreateObject();
                if (!p) continue;
                cJSON_AddStringToObject(p, "device_id", (const char*)S.column_text(st, 0) ? (const char*)S.column_text(st, 0) : "");
                if (strcmp((const char*)S.column_text(st, 0), devid) == 0) cJSON_AddBoolToObject(p, "self", 1);
                cJSON_AddStringToObject(p, "name", (const char*)S.column_text(st, 1) ? (const char*)S.column_text(st, 1) : "");
                cJSON_AddStringToObject(p, "slice_label", (const char*)S.column_text(st, 2) ? (const char*)S.column_text(st, 2) : "");
                AddJsonField(p, "caps", (const char*)S.column_text(st, 3) ? (const char*)S.column_text(st, 3) : "{}");
                cJSON_AddStringToObject(p, "status", (const char*)S.column_text(st, 4) ? (const char*)S.column_text(st, 4) : "");
                cJSON_AddStringToObject(p, "last_hb_at", (const char*)S.column_text(st, 5) ? (const char*)S.column_text(st, 5) : "");
                AddJsonField(p, "progress", (const char*)S.column_text(st, 6) ? (const char*)S.column_text(st, 6) : "{}");
                cJSON_AddItemToArray(ps, p);
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    cJSON_AddItemToObject(o, "participants", ps);
    cJSON_AddStringToObject(o, "merge_status", sr.status);
    cJSON_AddItemToObject(o, "notices", cJSON_CreateArray());
    FreeSessionRow(&sr);
    return TakeJson(o, 200, http_status);
}

/* ---- 分片上传 ------------------------------------------------------------ */

char* ScanFragmentBeginJson(const char* device_token, int debug_ok, cJSON* args, int* http_status) {
    if (http_status) *http_status = 200;
    ScanEnsureTables();
    const char* sid = AStr(args, "session_id");
    if (!sid[0]) return ErrJson(400, http_status, "E_BAD_INPUT", "缺少 session_id");
    SessionRow sr;
    if (!LoadSession(sid, &sr)) return ErrJson(404, http_status, "E_NOT_FOUND", "会话不存在");
    if (!strcmp(sr.status, "closed")) {
        FreeSessionRow(&sr);
        return ErrJson(409, http_status, "E_SESSION_CLOSED", "会话已关闭");
    }
    char devid[128] = {0};
    if (!AuthDevice(sid, device_token, debug_ok, devid, (int)sizeof(devid), NULL)) {
        FreeSessionRow(&sr);
        return ErrJson(401, http_status, "E_DEVICE_TOKEN", "设备令牌校验失败");
    }
    FreeSessionRow(&sr);

    const char* reqFid = AStr(args, "fragment_id");
    if (reqFid[0] && !IsSafeId(reqFid))
        return ErrJson(400, http_status, "E_BAD_INPUT", "fragment_id 非法（仅允许字母数字_-，最长96）");

    long long bytes = 0;
    int br = AIntField(args, "bytes", &bytes);
    if (br != 1) return ErrJson(400, http_status, "E_BAD_INPUT", "缺少或非法的 bytes");
    if (bytes <= 0) return ErrJson(400, http_status, "E_BAD_INPUT", "bytes 必须大于 0");
    if (bytes > SCAN_MAX_FRAGMENT_BYTES)
        return ErrJson(413, http_status, "E_TOO_LARGE", "片段超过 256MB 限制");

    char sha[65] = {0};
    if (!NormSha(AStr(args, "sha256"), sha))
        return ErrJson(400, http_status, "E_BAD_INPUT", "sha256 必须为 64 位十六进制");

    long long cs = 0;
    int cr = AIntField(args, "chunk_size", &cs);
    if (cr < 0) return ErrJson(400, http_status, "E_BAD_INPUT", "chunk_size 非法");
    if (cr == 0 || cs <= 0) cs = SCAN_CHUNK_SIZE_DEFAULT;
    if (cs > SCAN_CHUNK_SIZE_MAX)
        return ErrJson(400, http_status, "E_BAD_INPUT", "chunk_size 超过 8MB 上限");
    long long total = (bytes + cs - 1) / cs;
    if (total > 200000) return ErrJson(400, http_status, "E_BAD_INPUT", "分块数量过多");

    char name[256] = {0};
    SanitizeName(AStr(args, "name")[0] ? AStr(args, "name") : "fragment.ply", name, (int)sizeof(name));

    char* meta = NULL;
    if (!JsonFieldText(args, "meta", "{}", &meta))
        return ErrJson(400, http_status, "E_BAD_INPUT", "meta 不是有效 JSON");

    /* 复用检查 */
    if (reqFid[0]) {
        FragRow fr;
        if (LoadFragment(reqFid, &fr)) {
            if (strcmp(fr.session_id, sid) != 0 || strcmp(fr.device_id, devid) != 0) {
                FreeFragRow(&fr); free(meta);
                return ErrJson(403, http_status, "FORBIDDEN", "fragment_id 属于其他会话/设备");
            }
            if (strcmp(fr.sha256, sha) != 0) {
                FreeFragRow(&fr); free(meta);
                return ErrJson(409, http_status, "E_FRAGMENT_CONFLICT", "fragment_id 已存在且内容不一致");
            }
            if (!strcmp(fr.status, "uploading")) {
                int* arr = NULL;
                int n = ParseReceived(fr.received_json, &arr);
                cJSON* o = cJSON_CreateObject();
                cJSON_AddBoolToObject(o, "ok", 1);
                cJSON_AddStringToObject(o, "upload_id", reqFid);
                cJSON_AddStringToObject(o, "fragment_id", reqFid);
                cJSON_AddBoolToObject(o, "reused", 1);
                cJSON_AddNumberToObject(o, "chunk_size", (double)fr.chunk_size);
                cJSON_AddNumberToObject(o, "chunks_total", (double)fr.chunks_total);
                cJSON_AddNumberToObject(o, "bytes", (double)fr.bytes);
                cJSON* ra = cJSON_CreateArray();
                for (int i = 0; i < n; i++) cJSON_AddItemToArray(ra, cJSON_CreateNumber(arr[i]));
                cJSON_AddItemToObject(o, "received", ra);
                free(arr); FreeFragRow(&fr); free(meta);
                return TakeJson(o, 200, http_status);
            }
            char msg[160];
            _snprintf(msg, sizeof(msg), "fragment_id 已存在（状态: %s）", fr.status);
            FreeFragRow(&fr); free(meta);
            return ErrJson(409, http_status, "E_FRAGMENT_CONFLICT", msg);
        }
    }

    char fid[128] = {0};
    if (reqFid[0]) CopyS(fid, (int)sizeof(fid), reqFid);
    else {
        char rnd[17] = {0};
        RandomHex(8, rnd, sizeof(rnd));
        _snprintf(fid, sizeof(fid), "frag_%08lx%s", (unsigned long)time(NULL), rnd);
        fid[sizeof(fid) - 1] = 0;
    }
    char* seqS = DbScalar("SELECT COALESCE(MAX(seq),0)+1 FROM scan_fragments WHERE session_id=?",
                          (const char*[]){ sid }, 1);
    long long seq = seqS ? atoll(seqS) : 0;
    free(seqS);
    char now[32] = {0};
    NowStrLocal(now, (int)sizeof(now));

    if (!g_dataDir[0]) { free(meta); return ErrJson(500, http_status, "E_INTERNAL", "数据目录未初始化"); }
    EnsureScanDirs();
    {
        wchar_t partW[1024];
        if (PathPartW(fid, partW, 1024)) DeleteFileW(partW);
    }

    char bytesS[32], csS[32], totalS[32], seqS2[32];
    _snprintf(bytesS, sizeof(bytesS), "%lld", bytes);
    _snprintf(csS, sizeof(csS), "%lld", cs);
    _snprintf(totalS, sizeof(totalS), "%lld", total);
    _snprintf(seqS2, sizeof(seqS2), "%lld", seq);
    const char* ps[13] = { fid, sid, devid, seqS2, name, bytesS, sha, csS, totalS, meta, now, "", "" };
    /* 列：id,session_id,device_id,seq,kind,name,bytes,sha256,chunk_size,chunks_total,
     * received_json,status,ply_path,meta_json,bbox_json,metrics_json,report_json,created_at,uploaded_at
     * 参数 11 个：fid,sid,devid,seq,name,bytes,sha,cs,total,meta,now */
    int ok = DbRun("INSERT INTO scan_fragments(id,session_id,device_id,seq,kind,name,bytes,sha256,"
                   "chunk_size,chunks_total,received_json,status,ply_path,meta_json,bbox_json,metrics_json,"
                   "report_json,created_at,uploaded_at) VALUES(?,?,?,?,'',?,?,?,?,?,'[]','uploading','',?,'','','',?,'')",
                   ps, 11);
    if (!ok) { free(meta); return ErrJson(500, http_status, "E_INTERNAL", "片段创建失败"); }
    DbRun("UPDATE scan_participants SET status='uploading' WHERE session_id=? AND device_id=?",
          (const char*[]){ sid, devid }, 2);
    DbRun("UPDATE scan_sessions SET status=CASE WHEN status='open' THEN 'scanning' ELSE status END, "
          "updated_at=? WHERE id=?", (const char*[]){ now, sid }, 2);
    free(meta);

    cJSON* o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddStringToObject(o, "upload_id", fid);
    cJSON_AddStringToObject(o, "fragment_id", fid);
    cJSON_AddNumberToObject(o, "chunk_size", (double)cs);
    cJSON_AddNumberToObject(o, "chunks_total", (double)total);
    cJSON_AddNumberToObject(o, "bytes", (double)bytes);
    cJSON_AddItemToObject(o, "received", cJSON_CreateArray());
    return TakeJson(o, 200, http_status);
}

char* ScanFragmentChunkRawEx(const char* device_token, int debug_ok,
                             const char* upload_id, int index,
                             const unsigned char* data, size_t len,
                             const char* expected_sha256_header, int* http_status) {
    if (http_status) *http_status = 200;
    ScanEnsureTables();
    if (!upload_id || !IsSafeId(upload_id))
        return ErrJson(400, http_status, "E_BAD_INPUT", "缺少或非法的 upload_id");
    FragRow fr;
    if (!LoadFragment(upload_id, &fr))
        return ErrJson(404, http_status, "E_NOT_FOUND", "片段不存在");
    if (strcmp(fr.status, "uploading") != 0) {
        char msg[128];
        _snprintf(msg, sizeof(msg), "片段状态不可写入: %s", fr.status);
        FreeFragRow(&fr);
        return ErrJson(409, http_status, "E_FRAGMENT_STATE", msg);
    }
    char devid[128] = {0};
    if (!AuthDevice(fr.session_id, device_token, debug_ok, devid, (int)sizeof(devid), NULL)) {
        FreeFragRow(&fr);
        return ErrJson(401, http_status, "E_DEVICE_TOKEN", "设备令牌校验失败");
    }
    if (strcmp(fr.device_id, devid) != 0) {
        FreeFragRow(&fr);
        return ErrJson(403, http_status, "FORBIDDEN", "片段不属于当前设备");
    }
    if (SessionIsClosed(fr.session_id)) {
        FreeFragRow(&fr);
        return ErrJson(409, http_status, "E_SESSION_CLOSED", "会话已关闭");
    }
    if (index < 0 || (long long)index >= fr.chunks_total) {
        char msg[128];
        _snprintf(msg, sizeof(msg), "分片序号越界（有效 0..%lld）", fr.chunks_total - 1);
        FreeFragRow(&fr);
        return ErrJson(416, http_status, "E_RANGE", msg);
    }
    long long offset = (long long)index * fr.chunk_size;
    long long remain = fr.bytes - offset;
    long long expected = remain < fr.chunk_size ? remain : fr.chunk_size;
    /* 可选的 X-Chunk-SHA256 头：若提供则必须合法且与数据一致 */
    char hdrSha[65] = {0};
    int hasHdrSha = 0;
    if (expected_sha256_header && expected_sha256_header[0]) {
        if (!NormSha(expected_sha256_header, hdrSha)) {
            FreeFragRow(&fr);
            return ErrJson(400, http_status, "E_BAD_INPUT", "X-Chunk-SHA256 必须为 64 位十六进制");
        }
        hasHdrSha = 1;
    }
    if ((long long)len != expected) {
        /* 已收到该 index 且重放长度不同 -> 冲突；未收到 -> 长度非法 */
        int already = 0;
        int* ra = NULL;
        int rn = ParseReceived(fr.received_json, &ra);
        for (int i = 0; i < rn; i++) if (ra[i] == index) { already = 1; break; }
        free(ra);
        FreeFragRow(&fr);
        if (already)
            return ErrJson(409, http_status, "E_CHUNK_CONFLICT", "同一分块序号重放长度不一致");
        {
            char msg[160];
            _snprintf(msg, sizeof(msg), "分片长度不符（期望 %lld，实际 %zu）", expected, len);
            return ErrJson(400, http_status, "E_CHUNK_SIZE", msg);
        }
    }
    if (hasHdrSha) {
        char actual[65] = {0};
        if (!Sha256BufHex(data, len, actual) || strcmp(actual, hdrSha) != 0) {
            FreeFragRow(&fr);
            return ErrJson(409, http_status, "E_CHUNK_CONFLICT", "分块内容与 X-Chunk-SHA256 不一致");
        }
    }
    if (!g_dataDir[0]) { FreeFragRow(&fr); return ErrJson(500, http_status, "E_INTERNAL", "数据目录未初始化"); }
    EnsureScanDirs();
    long long total = fr.chunks_total;
    char sidCopy[128] = {0};
    CopyS(sidCopy, (int)sizeof(sidCopy), fr.session_id);
    FreeFragRow(&fr);

    CRITICAL_SECTION* cs = ChunkCs();
    EnterCriticalSection(cs);
    /* 锁内重新读取片段最新状态与已接收集合，避免与 finish/并发块竞争 */
    FragRow fr2;
    if (!LoadFragment(upload_id, &fr2)) {
        LeaveCriticalSection(cs);
        return ErrJson(404, http_status, "E_NOT_FOUND", "片段不存在");
    }
    if (strcmp(fr2.status, "uploading") != 0) {
        char msg[128];
        _snprintf(msg, sizeof(msg), "片段状态不可写入: %s", fr2.status);
        FreeFragRow(&fr2);
        LeaveCriticalSection(cs);
        return ErrJson(409, http_status, "E_FRAGMENT_STATE", msg);
    }
    if (strcmp(fr2.device_id, devid) != 0 || strcmp(fr2.session_id, sidCopy) != 0) {
        FreeFragRow(&fr2);
        LeaveCriticalSection(cs);
        return ErrJson(403, http_status, "FORBIDDEN", "片段不属于当前会话/设备");
    }
    wchar_t partW[1024];
    if (!PathPartW(upload_id, partW, 1024)) {
        FreeFragRow(&fr2);
        LeaveCriticalSection(cs);
        return ErrJson(500, http_status, "E_INTERNAL", "路径构造失败");
    }
    int* arr = NULL;
    int n = ParseReceived(fr2.received_json, &arr);
    int found = 0;
    for (int i = 0; i < n; i++) if (arr[i] == index) { found = 1; break; }
    cJSON* o = NULL;
    int resultStatus = 200;
    if (found) {
        /* 同 index 重放：逐字节比对已写入内容；一致则幂等成功，不一致则冲突不覆盖 */
        unsigned char* oldBuf = (unsigned char*)malloc(len > 0 ? len : 1);
        int same = 0;
        if (oldBuf && ReadAtW(partW, offset, oldBuf, len) && len > 0)
            same = (memcmp(oldBuf, data, len) == 0);
        else if (oldBuf && len == 0)
            same = 1;
        free(oldBuf);
        if (!same) {
            free(arr);
            FreeFragRow(&fr2);
            LeaveCriticalSection(cs);
            return ErrJson(409, http_status, "E_CHUNK_CONFLICT", "同一分块序号内容不一致（重放冲突）");
        }
        o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddNumberToObject(o, "received_count", n);
        cJSON_AddNumberToObject(o, "total_chunks", (double)total);
        cJSON_AddBoolToObject(o, "replayed", 1);
        free(arr);
        FreeFragRow(&fr2);
        LeaveCriticalSection(cs);
        return TakeJson(o, 200, http_status);
    }
    if (!WriteAtW(partW, offset, data, len)) {
        free(arr);
        FreeFragRow(&fr2);
        LeaveCriticalSection(cs);
        return ErrJson(500, http_status, "E_IO", "写入分片失败");
    }
    {
        int* narr = (int*)malloc((size_t)(n + 1) * sizeof(int));
        int nn = n;
        if (narr) {
            for (int i = 0; i < n; i++) narr[i] = arr[i];
            narr[n] = index;
            nn = n + 1;
            qsort(narr, (size_t)nn, sizeof(int), CmpInt);
            int w = 0;
            for (int i = 0; i < nn; i++) if (w == 0 || narr[i] != narr[w - 1]) narr[w++] = narr[i];
            nn = w;
            free(arr);
            arr = narr;
        }
        char* js = PrintReceived(arr, nn);
        if (js) {
            DbRun("UPDATE scan_fragments SET received_json=? WHERE id=?",
                  (const char*[]){ js, upload_id }, 2);
            free(js);
        }
        o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddNumberToObject(o, "received_count", nn);
        cJSON_AddNumberToObject(o, "total_chunks", (double)total);
        free(arr);
    }
    FreeFragRow(&fr2);
    LeaveCriticalSection(cs);
    (void)resultStatus;
    return TakeJson(o, 200, http_status);
}

char* ScanFragmentChunkRaw(const char* device_token, int debug_ok,
                           const char* upload_id, int index,
                           const unsigned char* data, size_t len, int* http_status) {
    return ScanFragmentChunkRawEx(device_token, debug_ok, upload_id, index, data, len, NULL, http_status);
}

char* ScanFragmentFinishJson(const char* device_token, int debug_ok, cJSON* args, int* http_status) {
    if (http_status) *http_status = 200;
    ScanEnsureTables();
    const char* upload_id = AStr(args, "upload_id");
    if (!upload_id[0]) upload_id = AStr(args, "fragment_id");
    if (!upload_id[0] || !IsSafeId(upload_id))
        return ErrJson(400, http_status, "E_BAD_INPUT", "缺少或非法的 upload_id");
    FragRow fr;
    if (!LoadFragment(upload_id, &fr))
        return ErrJson(404, http_status, "E_NOT_FOUND", "片段不存在");
    char devid[128] = {0};
    if (!AuthDevice(fr.session_id, device_token, debug_ok, devid, (int)sizeof(devid), NULL)) {
        FreeFragRow(&fr);
        return ErrJson(401, http_status, "E_DEVICE_TOKEN", "设备令牌校验失败");
    }
    if (strcmp(fr.device_id, devid) != 0) {
        FreeFragRow(&fr);
        return ErrJson(403, http_status, "FORBIDDEN", "片段不属于当前设备");
    }
    if (SessionIsClosed(fr.session_id)) {
        FreeFragRow(&fr);
        return ErrJson(409, http_status, "E_SESSION_CLOSED", "会话已关闭");
    }
    /* 完成校验/移动/置 verified 与分块写入共用 ChunkCs，避免并发分块写入或重复 finish 竞争 */
    {
    CRITICAL_SECTION* finCs = ChunkCs();
    EnterCriticalSection(finCs);
#define SCAN_FIN_RET(x) do { LeaveCriticalSection(finCs); return (x); } while (0)
    {
        /* 锁内重新读取片段最新状态，避免与并发分块/重复 finish 竞争 */
        FragRow frFresh;
        if (!LoadFragment(upload_id, &frFresh)) {
            FreeFragRow(&fr);
            SCAN_FIN_RET(ErrJson(404, http_status, "E_NOT_FOUND", "片段不存在"));
        }
        FreeFragRow(&fr);
        fr = frFresh;
    }
    if (strcmp(fr.status, "verified") == 0) {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "status", "verified");
        cJSON_AddStringToObject(o, "fragment_id", upload_id);
        cJSON_AddStringToObject(o, "upload_id", upload_id);
        cJSON_AddStringToObject(o, "kind", fr.kind);
        cJSON_AddBoolToObject(o, "already", 1);
        cJSON_AddBoolToObject(o, "merge_queued", 0);
        FreeFragRow(&fr);
        SCAN_FIN_RET(TakeJson(o, 200, http_status));
    }
    if (strcmp(fr.status, "uploading") != 0) {
        char msg[128];
        _snprintf(msg, sizeof(msg), "片段状态不可完成: %s", fr.status);
        FreeFragRow(&fr);
        SCAN_FIN_RET(ErrJson(409, http_status, "E_FRAGMENT_STATE", msg));
    }
    {
        int* arr = NULL;
        int n = ParseReceived(fr.received_json, &arr);
        free(arr);
        if ((long long)n < fr.chunks_total) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddBoolToObject(o, "ok", 0);
            cJSON_AddStringToObject(o, "code", "E_INCOMPLETE");
            cJSON_AddStringToObject(o, "message", "分片未完整接收");
            cJSON_AddNumberToObject(o, "received_count", n);
            cJSON_AddNumberToObject(o, "total_chunks", (double)fr.chunks_total);
            FreeFragRow(&fr);
            SCAN_FIN_RET(TakeJson(o, 400, http_status));
        }
    }
    char sid[128] = {0};
    CopyS(sid, (int)sizeof(sid), fr.session_id);
    long long expBytes = fr.bytes;
    long long chunk_sum = fr.chunks_total; (void)chunk_sum;
    char expSha[65] = {0};
    CopyS(expSha, (int)sizeof(expSha), fr.sha256);
    FreeFragRow(&fr);

    if (!g_dataDir[0]) SCAN_FIN_RET(ErrJson(500, http_status, "E_INTERNAL", "数据目录未初始化"));
    EnsureScanDirs();
    wchar_t partW[1024], finalW[1024];
    if (!PathPartW(upload_id, partW, 1024) || !PathFragPlyW(upload_id, finalW, 1024))
        SCAN_FIN_RET(ErrJson(500, http_status, "E_INTERNAL", "路径构造失败"));

    char actualSha[65] = {0};
    long long actualSize = 0;
    if (!FileSha256W(partW, actualSha, &actualSize)) {
        DbRun("UPDATE scan_fragments SET status='rejected', report_json=? WHERE id=?",
              (const char*[]){ "{\"ok\":false,\"reason\":\"PART_MISSING\"}", upload_id }, 2);
        SCAN_FIN_RET(ErrJson(400, http_status, "E_NO_FILE", "上传分片文件不存在"));
    }
    if (actualSize != expBytes) {
        DeleteFileW(partW);
        char rep[160];
        _snprintf(rep, sizeof(rep), "{\"ok\":false,\"reason\":\"SIZE_MISMATCH\",\"expected\":%lld,\"actual\":%lld}",
                  expBytes, actualSize);
        DbRun("UPDATE scan_fragments SET status='rejected', report_json=? WHERE id=?",
              (const char*[]){ rep, upload_id }, 2);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 0);
        cJSON_AddStringToObject(o, "code", "E_SIZE_MISMATCH");
        cJSON_AddStringToObject(o, "message", "文件大小与声明不一致");
        cJSON_AddNumberToObject(o, "expected_bytes", (double)expBytes);
        cJSON_AddNumberToObject(o, "actual_bytes", (double)actualSize);
        SCAN_FIN_RET(TakeJson(o, 400, http_status));
    }
    if (strcmp(actualSha, expSha) != 0) {
        DeleteFileW(partW);
        char rep[256];
        _snprintf(rep, sizeof(rep), "{\"ok\":false,\"reason\":\"SHA_MISMATCH\",\"expected\":\"%s\",\"actual\":\"%s\"}",
                  expSha, actualSha);
        DbRun("UPDATE scan_fragments SET status='rejected', report_json=? WHERE id=?",
              (const char*[]){ rep, upload_id }, 2);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 0);
        cJSON_AddStringToObject(o, "code", "E_SHA_MISMATCH");
        cJSON_AddStringToObject(o, "message", "sha256 校验失败");
        cJSON_AddStringToObject(o, "expected", expSha);
        cJSON_AddStringToObject(o, "actual", actualSha);
        SCAN_FIN_RET(TakeJson(o, 400, http_status));
    }
    /* PLY 头校验：前 64 字节内须以 "ply\n" 或 "ply\r\n" 起始 */
    unsigned char head[64] = {0};
    int hn = ReadHeadW(partW, head, (int)sizeof(head));
    int isPly = (hn >= 4 && head[0] == 'p' && head[1] == 'l' && head[2] == 'y' &&
                 (head[3] == '\n' || (head[3] == '\r' && hn > 4 && head[4] == '\n')));
    if (!isPly) {
        DeleteFileW(partW);
        DbRun("UPDATE scan_fragments SET status='rejected', report_json=? WHERE id=?",
              (const char*[]){ "{\"ok\":false,\"reason\":\"NOT_PLY\"}", upload_id }, 2);
        SCAN_FIN_RET(ErrJson(400, http_status, "E_NOT_PLY", "文件前 64 字节不是有效的 PLY 头"));
    }
    const char* kind = "ply_other";
    {
        size_t lim = (size_t)(hn < 64 ? hn : 64);
        for (size_t i = 0; i + 12 <= lim; i++) {
            if (memcmp(head + i, "format ascii", 12) == 0) { kind = "ply_ascii"; break; }
        }
        if (strcmp(kind, "ply_other") == 0) {
            for (size_t i = 0; i + 13 <= lim; i++) {
                if (memcmp(head + i, "format binary", 13) == 0) { kind = "ply_binary"; break; }
            }
        }
    }
    if (!MoveFileExW(partW, finalW, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        SCAN_FIN_RET(ErrJson(500, http_status, "E_IO", "无法移动分片文件到 fragments 目录"));
    }
    char* finalU8 = W2U8_Alloc(finalW);
    char now[32] = {0};
    NowStrLocal(now, (int)sizeof(now));
    DbRun("UPDATE scan_fragments SET status='verified', ply_path=?, kind=?, uploaded_at=? WHERE id=?",
          (const char*[]){ finalU8 ? finalU8 : "", kind, now, upload_id }, 4);
    free(finalU8);
    DbRun("UPDATE scan_participants SET status='idle' WHERE session_id=? AND device_id=?",
          (const char*[]){ sid, devid }, 2);
    DbRun("UPDATE scan_sessions SET status=CASE WHEN status='open' THEN 'scanning' ELSE status END, "
          "updated_at=? WHERE id=?", (const char*[]){ now, sid }, 2);

    cJSON* o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddStringToObject(o, "status", "verified");
    cJSON_AddStringToObject(o, "fragment_id", upload_id);
    cJSON_AddStringToObject(o, "upload_id", upload_id);
    cJSON_AddStringToObject(o, "kind", kind);
    cJSON_AddNumberToObject(o, "bytes", (double)actualSize);
    cJSON_AddStringToObject(o, "sha256", actualSha);
    cJSON_AddBoolToObject(o, "merge_queued", 0);
    SCAN_FIN_RET(TakeJson(o, 200, http_status));
    }
}
#undef SCAN_FIN_RET

/* ---- 锚点匹配 ------------------------------------------------------------ */

typedef struct { char label[96]; float x, y, z; } AnchorPt;

static int CollectAnchors(const char* json, const char* nestedKey, AnchorPt* out, int max) {
    if (!json || !json[0] || !out || max <= 0) return 0;
    cJSON* root = cJSON_Parse(json);
    if (!root) return 0;
    cJSON* src = root;
    if (nestedKey && nestedKey[0] && cJSON_IsObject(root)) {
        cJSON* n = cJSON_GetObjectItemCaseSensitive(root, nestedKey);
        if (n) src = n;
    }
    int n = 0;
    if (cJSON_IsArray(src)) {
        int idx = 0;
        cJSON* it;
        cJSON_ArrayForEach(it, src) {
            if (n >= max) break;
            if (cJSON_IsObject(it)) {
                cJSON* l = cJSON_GetObjectItemCaseSensitive(it, "label");
                if (!l) l = cJSON_GetObjectItemCaseSensitive(it, "name");
                if (!l) l = cJSON_GetObjectItemCaseSensitive(it, "id");
                cJSON* p = cJSON_GetObjectItemCaseSensitive(it, "point");
                if (!p) p = cJSON_GetObjectItemCaseSensitive(it, "pos");
                if (!p) p = cJSON_GetObjectItemCaseSensitive(it, "xyz");
                if (!p) p = cJSON_GetObjectItemCaseSensitive(it, "p");
                if (p && cJSON_IsArray(p) && cJSON_GetArraySize(p) >= 3) {
                    cJSON* x = cJSON_GetArrayItem(p, 0);
                    cJSON* y = cJSON_GetArrayItem(p, 1);
                    cJSON* z = cJSON_GetArrayItem(p, 2);
                    if (cJSON_IsNumber(x) && cJSON_IsNumber(y) && cJSON_IsNumber(z)) {
                        char lbl[96];
                        if (l && cJSON_IsString(l) && l->valuestring && l->valuestring[0])
                            CopyS(lbl, (int)sizeof(lbl), l->valuestring);
                        else
                            _snprintf(lbl, sizeof(lbl), "#%d", idx), lbl[sizeof(lbl) - 1] = 0;
                        CopyS(out[n].label, (int)sizeof(out[n].label), lbl);
                        out[n].x = (float)x->valuedouble;
                        out[n].y = (float)y->valuedouble;
                        out[n].z = (float)z->valuedouble;
                        n++;
                    }
                }
            } else if (cJSON_IsArray(it) && cJSON_GetArraySize(it) >= 3) {
                cJSON* x = cJSON_GetArrayItem(it, 0);
                cJSON* y = cJSON_GetArrayItem(it, 1);
                cJSON* z = cJSON_GetArrayItem(it, 2);
                if (cJSON_IsNumber(x) && cJSON_IsNumber(y) && cJSON_IsNumber(z)) {
                    _snprintf(out[n].label, sizeof(out[n].label), "#%d", idx);
                    out[n].label[sizeof(out[n].label) - 1] = 0;
                    out[n].x = (float)x->valuedouble;
                    out[n].y = (float)y->valuedouble;
                    out[n].z = (float)z->valuedouble;
                    n++;
                }
            }
            idx++;
        }
    } else if (cJSON_IsObject(src)) {
        cJSON* ch;
        cJSON_ArrayForEach(ch, src) {
            if (n >= max) break;
            if (!cJSON_IsArray(ch) || cJSON_GetArraySize(ch) < 3) continue;
            cJSON* x = cJSON_GetArrayItem(ch, 0);
            cJSON* y = cJSON_GetArrayItem(ch, 1);
            cJSON* z = cJSON_GetArrayItem(ch, 2);
            if (!cJSON_IsNumber(x) || !cJSON_IsNumber(y) || !cJSON_IsNumber(z)) continue;
            CopyS(out[n].label, (int)sizeof(out[n].label), ch->string ? ch->string : "");
            out[n].x = (float)x->valuedouble;
            out[n].y = (float)y->valuedouble;
            out[n].z = (float)z->valuedouble;
            n++;
        }
    }
    cJSON_Delete(root);
    return n;
}

static int MatchAnchorLists(const AnchorPt* la, int na, const AnchorPt* lb, int nb,
                            float** aOut, float** bOut, int* countOut) {
    int cap = na < nb ? na : nb;
    if (cap < 3) return 0;
    float* aa = (float*)malloc((size_t)cap * 3 * sizeof(float));
    float* bb = (float*)malloc((size_t)cap * 3 * sizeof(float));
    if (!aa || !bb) { free(aa); free(bb); return 0; }
    int used[64];
    if (nb > 64) nb = 64;
    memset(used, 0, sizeof(used));
    int k = 0;
    for (int i = 0; i < na && k < cap; i++) {
        for (int j = 0; j < nb; j++) {
            if (used[j]) continue;
            if (_stricmp(la[i].label, lb[j].label) == 0) {
                aa[k * 3] = la[i].x; aa[k * 3 + 1] = la[i].y; aa[k * 3 + 2] = la[i].z;
                bb[k * 3] = lb[j].x; bb[k * 3 + 1] = lb[j].y; bb[k * 3 + 2] = lb[j].z;
                used[j] = 1;
                k++;
                break;
            }
        }
    }
    if (k < 3) { free(aa); free(bb); return 0; }
    *aOut = aa;
    *bOut = bb;
    *countOut = k;
    return 1;
}

/* baseMeta/sessionAnchors 对应基准帧 A；bMeta 对应片段 B 局部帧 */
static int BuildAnchorPairs(const char* baseMeta, const char* bMeta, const char* sessionAnchors,
                            float** aOut, float** bOut, int* countOut) {
    AnchorPt* A = (AnchorPt*)calloc(32, sizeof(AnchorPt));
    AnchorPt* B = (AnchorPt*)calloc(32, sizeof(AnchorPt));
    AnchorPt* S = (AnchorPt*)calloc(32, sizeof(AnchorPt));
    if (!A || !B || !S) { free(A); free(B); free(S); return 0; }
    int nb = CollectAnchors(bMeta, "anchors", B, 32);
    int na = CollectAnchors(baseMeta, "anchors", A, 32);
    int ok = 0;
    if (na >= 3 && nb >= 3) ok = MatchAnchorLists(A, na, B, nb, aOut, bOut, countOut);
    if (!ok) {
        int ns = CollectAnchors(sessionAnchors, "anchors", S, 32);
        if (ns >= 3 && nb >= 3) ok = MatchAnchorLists(S, ns, B, nb, aOut, bOut, countOut);
    }
    free(A); free(B); free(S);
    return ok;
}

/* ---- 融合 merge ---------------------------------------------------------- */

typedef struct {
    char* id;
    char* ply_path;
    char* status;
    char* meta_json;
    char* kind;
    long long bytes;
} MergeFrag;

#define SCAN_MERGE_MAX_FRAGS   16
#define SCAN_MERGE_MAX_POINTS  30000000LL
#define SCAN_MERGE_MAX_BYTES   (1024LL * 1024LL * 1024LL)
#define SCAN_MERGE_MAX_MS      120000ULL

typedef struct {
    char* report_json;
    char status[24];
    char reason[64];
    int has_metrics;
    double overlap;
    double inlier_ratio;
    double rmse;
} MergeRes;

static void ReportMetrics(const char* reportJson, double* overlap, double* inlier, double* rmse,
                          char* reason, int rcap) {
    *overlap = 0; *inlier = 0; *rmse = 0;
    if (reason && rcap > 0) reason[0] = 0;
    if (!reportJson || !reportJson[0]) return;
    cJSON* r = cJSON_Parse(reportJson);
    if (!r) return;
    cJSON* j;
    j = cJSON_GetObjectItemCaseSensitive(r, "overlap"); if (j && cJSON_IsNumber(j)) *overlap = j->valuedouble;
    j = cJSON_GetObjectItemCaseSensitive(r, "inlier_ratio"); if (j && cJSON_IsNumber(j)) *inlier = j->valuedouble;
    j = cJSON_GetObjectItemCaseSensitive(r, "rmse"); if (j && cJSON_IsNumber(j)) *rmse = j->valuedouble;
    j = cJSON_GetObjectItemCaseSensitive(r, "reason");
    if (j && cJSON_IsString(j) && j->valuestring && reason && rcap > 0)
        CopyS(reason, rcap, j->valuestring);
    cJSON_Delete(r);
}

static char* MakeBaseReport(int baseCount) {
    cJSON* r = cJSON_CreateObject();
    if (!r) return DupS("{\"ok\":true,\"accepted\":true,\"base\":true,\"reason\":\"BASE\"}");
    cJSON_AddBoolToObject(r, "ok", 1);
    cJSON_AddBoolToObject(r, "accepted", 1);
    cJSON_AddBoolToObject(r, "base", 1);
    cJSON_AddNumberToObject(r, "overlap", 0);
    cJSON_AddNumberToObject(r, "inlier_ratio", 0);
    cJSON_AddNumberToObject(r, "rmse", 0);
    cJSON_AddNumberToObject(r, "iterations", 0);
    cJSON* arr = cJSON_CreateArray();
    float I[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };
    for (int i = 0; i < 16; i++) cJSON_AddItemToArray(arr, cJSON_CreateNumber(I[i]));
    cJSON_AddItemToObject(r, "transform", arr);
    cJSON_AddNumberToObject(r, "source_points", baseCount);
    cJSON_AddNumberToObject(r, "target_points", baseCount);
    cJSON_AddNumberToObject(r, "merged_points", baseCount);
    cJSON_AddStringToObject(r, "reason", "BASE");
    cJSON_AddNumberToObject(r, "processed_source_points", baseCount);
    cJSON_AddNumberToObject(r, "processed_target_points", baseCount);
    char* s = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return s ? s : DupS("{\"ok\":true,\"accepted\":true,\"base\":true,\"reason\":\"BASE\"}");
}

static char* MakeMsgReport(const char* reason, const char* msg) {
    cJSON* r = cJSON_CreateObject();
    if (!r) return DupS("{\"ok\":false,\"accepted\":false,\"reason\":\"ERROR\"}");
    cJSON_AddBoolToObject(r, "ok", 0);
    cJSON_AddBoolToObject(r, "accepted", 0);
    cJSON_AddStringToObject(r, "reason", reason ? reason : "ERROR");
    if (msg) cJSON_AddStringToObject(r, "message", msg);
    float I[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };
    cJSON* arr = cJSON_CreateArray();
    for (int i = 0; i < 16; i++) cJSON_AddItemToArray(arr, cJSON_CreateNumber(I[i]));
    cJSON_AddItemToObject(r, "transform", arr);
    cJSON_AddNumberToObject(r, "overlap", 0);
    cJSON_AddNumberToObject(r, "inlier_ratio", 0);
    cJSON_AddNumberToObject(r, "rmse", 0);
    char* s = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return s ? s : DupS("{\"ok\":false,\"accepted\":false,\"reason\":\"ERROR\"}");
}

static char* ScanMergeInternal(const char* sid, int force, int* http_status) {
    ScanEnsureTables();
    SessionRow sr;
    if (!LoadSession(sid, &sr)) return ErrJson(404, http_status, "E_NOT_FOUND", "会话不存在");
    if (!strcmp(sr.status, "closed")) {
        FreeSessionRow(&sr);
        return ErrJson(409, http_status, "E_SESSION_CLOSED", "会话已关闭");
    }
    char prevStatus[32] = {0};
    CopyS(prevStatus, (int)sizeof(prevStatus), sr.status);
    char* sessionAnchors = DupS(sr.anchors_json);
    FreeSessionRow(&sr);

    /* 读取可融合片段；force=true 时把上次 conflict 的片段重新纳入评估 */
    MergeFrag* frags = NULL;
    int nf = 0;
    int tooMany = 0;
    long long totalBytes = 0;
    {
        int cap = SCAN_MERGE_MAX_FRAGS;
        frags = (MergeFrag*)calloc((size_t)cap, sizeof(MergeFrag));
        int okAlloc = frags != NULL;
        DbLock();
        if (okAlloc && g_db) {
            sqlite3_stmt* st = NULL;
            const char* sql = force
                ? "SELECT id,COALESCE(ply_path,''),COALESCE(status,''),COALESCE(meta_json,'{}'),COALESCE(kind,''),COALESCE(bytes,0) "
                  "FROM scan_fragments WHERE session_id=? AND status IN ('verified','merged','aligned','conflict') "
                  "ORDER BY rowid"
                : "SELECT id,COALESCE(ply_path,''),COALESCE(status,''),COALESCE(meta_json,'{}'),COALESCE(kind,''),COALESCE(bytes,0) "
                  "FROM scan_fragments WHERE session_id=? AND status IN ('verified','merged','aligned') "
                  "ORDER BY rowid";
            if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, sid, -1, SQLITE_TRANSIENT);
                while (S.step(st) == SQLITE_ROW) {
                    if (nf >= SCAN_MERGE_MAX_FRAGS) { tooMany = 1; break; }
                    frags[nf].id = ColDup(st, 0);
                    frags[nf].ply_path = ColDup(st, 1);
                    frags[nf].status = ColDup(st, 2);
                    frags[nf].meta_json = ColDup(st, 3);
                    frags[nf].kind = ColDup(st, 4);
                    frags[nf].bytes = S.column_int64(st, 5);
                    if (frags[nf].bytes > 0) totalBytes += frags[nf].bytes;
                    nf++;
                }
                S.finalize(st);
            }
        }
        DbUnlock();
    }
    if (tooMany) {
        for (int i = 0; i < nf; i++) {
            free(frags[i].id); free(frags[i].ply_path); free(frags[i].status);
            free(frags[i].meta_json); free(frags[i].kind);
        }
        free(frags); free(sessionAnchors);
        return ErrJson(413, http_status, "E_TOO_MANY_FRAGMENTS", "融合片段数超过上限（16）");
    }
    if (totalBytes > SCAN_MERGE_MAX_BYTES) {
        for (int i = 0; i < nf; i++) {
            free(frags[i].id); free(frags[i].ply_path); free(frags[i].status);
            free(frags[i].meta_json); free(frags[i].kind);
        }
        free(frags); free(sessionAnchors);
        return ErrJson(413, http_status, "E_TOO_LARGE", "融合片段总字节超过 1GB 上限");
    }
    if (nf == 0) {
        free(frags); free(sessionAnchors);
        return ErrJson(400, http_status, "E_NO_FRAGMENTS", "没有可融合的已验证片段");
    }
    {
        char now0[32] = {0};
        int ch0 = 0;
        int dbok0;
        NowStrLocal(now0, (int)sizeof(now0));
        /* 仅当会话未关闭时进入 merging，避免覆盖并发 close 的结果 */
        dbok0 = DbRunEx("UPDATE scan_sessions SET status='merging', updated_at=? WHERE id=? AND status<>'closed'",
                        (const char*[]){ now0, sid }, 2, &ch0);
        if (!dbok0 || ch0 <= 0) {
            for (int i = 0; i < nf; i++) {
                free(frags[i].id); free(frags[i].ply_path); free(frags[i].status);
                free(frags[i].meta_json); free(frags[i].kind);
            }
            free(frags); free(sessionAnchors);
            if (!dbok0) return ErrJson(500, http_status, "E_INTERNAL", "会话状态更新失败");
            return ErrJson(409, http_status, "E_SESSION_CLOSED", "会话已关闭");
        }
    }

    MergeRes* res = (MergeRes*)calloc((size_t)nf, sizeof(MergeRes));
    if (!res) {
        DbRun("UPDATE scan_sessions SET status=CASE WHEN status='closed' THEN 'closed' ELSE ? END, updated_at=? WHERE id=?",
              (const char*[]){ prevStatus, "", sid }, 3);
        for (int i = 0; i < nf; i++) {
            free(frags[i].id); free(frags[i].ply_path); free(frags[i].status);
            free(frags[i].meta_json); free(frags[i].kind);
        }
        free(frags); free(sessionAnchors);
        return ErrJson(500, http_status, "E_INTERNAL", "内存不足");
    }

    SfCloud current = {0};
    int baseIdx = -1;
    int failStatus = 0;
    char failMsg[256] = {0};
    ULONGLONG mergeStart = GetTickCount64();
    int abortLimit = 0;
    int abortHttp = 413;
    const char* abortCode = "E_POINT_LIMIT";
    const char* abortMsg = "融合总点数超过上限（30000000）";
    const char* abortReason = "POINT_LIMIT";

    for (int i = 0; i < nf; i++) {
        SfCloud c = {0};
        if (abortLimit) {
            CopyS(res[i].status, (int)sizeof(res[i].status), "conflict");
            CopyS(res[i].reason, (int)sizeof(res[i].reason), abortReason);
            res[i].report_json = MakeMsgReport(abortReason, abortMsg);
            res[i].has_metrics = 0;
            continue;
        }
        if (GetTickCount64() - mergeStart > SCAN_MERGE_MAX_MS) {
            abortLimit = 1;
            abortHttp = 504;
            abortCode = "E_MERGE_TIMEOUT";
            abortMsg = "融合超过整体时间上限";
            abortReason = "TIME_LIMIT";
            CopyS(res[i].status, (int)sizeof(res[i].status), "conflict");
            CopyS(res[i].reason, (int)sizeof(res[i].reason), abortReason);
            res[i].report_json = MakeMsgReport(abortReason, abortMsg);
            res[i].has_metrics = 0;
            continue;
        }
        if (!frags[i].ply_path[0] || !SfLoadPlyAscii(frags[i].ply_path, &c) || c.count <= 0) {
            SfFreeCloud(&c);
            CopyS(res[i].status, (int)sizeof(res[i].status), "conflict");
            if (strcmp(frags[i].kind, "ply_binary") == 0)
                CopyS(res[i].reason, (int)sizeof(res[i].reason), "UNSUPPORTED_BINARY_PLY");
            else
                CopyS(res[i].reason, (int)sizeof(res[i].reason), "LOAD_FAILED");
            res[i].report_json = MakeMsgReport(res[i].reason, "无法加载 ASCII PLY 片段");
            res[i].has_metrics = 0;
            continue;
        }
        if (c.count > SCAN_MERGE_MAX_POINTS ||
            (baseIdx >= 0 && (long long)current.count + (long long)c.count > SCAN_MERGE_MAX_POINTS)) {
            SfFreeCloud(&c);
            abortLimit = 1;
            abortHttp = 413;
            abortCode = "E_POINT_LIMIT";
            abortMsg = "融合总点数超过上限（30000000）";
            abortReason = "POINT_LIMIT";
            CopyS(res[i].status, (int)sizeof(res[i].status), "conflict");
            CopyS(res[i].reason, (int)sizeof(res[i].reason), abortReason);
            res[i].report_json = MakeMsgReport(abortReason, abortMsg);
            res[i].has_metrics = 0;
            continue;
        }
        if (baseIdx < 0) {
            baseIdx = i;
            current = c;
            CopyS(res[i].status, (int)sizeof(res[i].status), "aligned");
            CopyS(res[i].reason, (int)sizeof(res[i].reason), "BASE");
            res[i].report_json = MakeBaseReport(current.count);
            res[i].has_metrics = 0;
            continue;
        }
        /* 与当前累积基准 A 对齐合并 */
        float* anchorA = NULL;
        float* anchorB = NULL;
        int anchorCount = 0;
        BuildAnchorPairs(frags[baseIdx].meta_json, frags[i].meta_json, sessionAnchors,
                         &anchorA, &anchorB, &anchorCount);
        char* report = NULL;
        SfCloud outMerged = {0};
        float T[16];
        int r = SfAlignAndMerge(&current, &c, anchorA, anchorB, anchorCount, &report, &outMerged, T);
        free(anchorA); free(anchorB);
        SfFreeCloud(&c);
        if (r == 1) {
            SfFreeCloud(&current);
            current = outMerged;
            memset(&outMerged, 0, sizeof(outMerged));
            CopyS(res[i].status, (int)sizeof(res[i].status), "merged");
            res[i].report_json = report ? report : MakeMsgReport("OK", "");
            ReportMetrics(res[i].report_json, &res[i].overlap, &res[i].inlier_ratio, &res[i].rmse,
                          res[i].reason, (int)sizeof(res[i].reason));
            if (!res[i].reason[0]) CopyS(res[i].reason, (int)sizeof(res[i].reason), "OK");
            res[i].has_metrics = 1;
        } else {
            SfFreeCloud(&outMerged);
            CopyS(res[i].status, (int)sizeof(res[i].status), "conflict");
            res[i].report_json = report ? report : MakeMsgReport("ALIGN_FAILED", "");
            ReportMetrics(res[i].report_json, &res[i].overlap, &res[i].inlier_ratio, &res[i].rmse,
                          res[i].reason, (int)sizeof(res[i].reason));
            if (!res[i].reason[0]) CopyS(res[i].reason, (int)sizeof(res[i].reason), "CONFLICT");
            res[i].has_metrics = 1;
        }
    }

    if (abortLimit) {
        SfFreeCloud(&current);
        DbLock();
        for (int i = 0; i < nf; i++) {
            if (strcmp(res[i].status, "conflict") == 0) {
                char metrics[256];
                _snprintf(metrics, sizeof(metrics),
                          "{\"overlap\":0.0,\"inlier_ratio\":0.0,\"rmse\":0.0}");
                metrics[sizeof(metrics) - 1] = 0;
                const char* ps[4] = { "conflict", res[i].report_json ? res[i].report_json : "{}", metrics, frags[i].id };
                DbRun("UPDATE scan_fragments SET status=?, report_json=?, metrics_json=? WHERE id=?", ps, 4);
            }
        }
        {
            char nowAbort[32] = {0};
            NowStrLocal(nowAbort, (int)sizeof(nowAbort));
            DbRun("UPDATE scan_sessions SET status=CASE WHEN status='closed' THEN 'closed' ELSE ? END, updated_at=? WHERE id=?",
                  (const char*[]){ prevStatus, nowAbort, sid }, 3);
        }
        DbUnlock();
        for (int i = 0; i < nf; i++) {
            free(frags[i].id); free(frags[i].ply_path); free(frags[i].status);
            free(frags[i].meta_json); free(frags[i].kind);
            free(res[i].report_json);
        }
        free(frags); free(res); free(sessionAnchors);
        return ErrJson(abortHttp, http_status, abortCode, abortMsg);
    }

    if (baseIdx < 0 || current.count <= 0) {
        failStatus = 400;
        CopyS(failMsg, (int)sizeof(failMsg), "没有可加载的 ASCII PLY 片段（binary PLY 不支持）");
        SfFreeCloud(&current);
        for (int i = 0; i < nf; i++) {
            free(frags[i].id); free(frags[i].ply_path); free(frags[i].status);
            free(frags[i].meta_json); free(frags[i].kind);
            free(res[i].report_json);
        }
        free(frags); free(res); free(sessionAnchors);
        DbRun("UPDATE scan_sessions SET status=CASE WHEN status='closed' THEN 'closed' ELSE ? END, updated_at=? WHERE id=?",
              (const char*[]){ prevStatus, "", sid }, 3);
        return ErrJson(failStatus, http_status, "E_NO_LOADABLE", failMsg);
    }

    /* 保存合并结果点云 */
    EnsureScanDirs();
    wchar_t modelW[1024], tmpW[1200];
    char* modelU8 = NULL;
    char* tmpU8 = NULL;
    int saved = 0;
    if (PathModelW(sid, modelW, 1024)) {
        modelU8 = W2U8_Alloc(modelW);
        /* 原子写：先写临时文件，再 MoveFileExW 替换；失败保留旧结果 */
        _snwprintf(tmpW, 1200, L"%s.tmp.%lu.%lu", modelW,
                   (unsigned long)GetCurrentProcessId(), (unsigned long)GetCurrentThreadId());
        tmpW[1199] = 0;
        DeleteFileW(tmpW);
        tmpU8 = W2U8_Alloc(tmpW);
        if (modelU8 && tmpU8 && SfSavePlyAscii(tmpU8, &current)) {
            if (MoveFileExW(tmpW, modelW, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) saved = 1;
            else DeleteFileW(tmpW);
        } else {
            DeleteFileW(tmpW);
        }
    }
    if (!saved) {
        SfFreeCloud(&current);
        for (int i = 0; i < nf; i++) {
            free(frags[i].id); free(frags[i].ply_path); free(frags[i].status);
            free(frags[i].meta_json); free(frags[i].kind);
            free(res[i].report_json);
        }
        free(frags); free(res); free(sessionAnchors); free(modelU8); free(tmpU8);
        DbRun("UPDATE scan_sessions SET status=CASE WHEN status='closed' THEN 'closed' ELSE ? END, updated_at=? WHERE id=?",
              (const char*[]){ prevStatus, "", sid }, 3);
        return ErrJson(500, http_status, "E_IO", "保存合并结果 PLY 失败");
    }

    /* 构建结果 JSON 并写回数据库（不含重计算，短锁） */
    int mergedPoints = current.count;
    SfFreeCloud(&current);
    char now[32] = {0};
    NowStrLocal(now, (int)sizeof(now));
    int newRev = 1;

    cJSON* result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", 1);
    cJSON_AddNumberToObject(result, "merged_points", mergedPoints);
    cJSON* farr = cJSON_CreateArray();
    int conflicts = 0;
    for (int i = 0; i < nf; i++) {
        if (strcmp(res[i].status, "conflict") == 0) conflicts++;
        cJSON* fo = cJSON_CreateObject();
        cJSON_AddStringToObject(fo, "id", frags[i].id);
        cJSON_AddStringToObject(fo, "status", res[i].status);
        if (res[i].has_metrics) {
            cJSON_AddNumberToObject(fo, "overlap", res[i].overlap);
            cJSON_AddNumberToObject(fo, "inlier_ratio", res[i].inlier_ratio);
            cJSON_AddNumberToObject(fo, "rmse", res[i].rmse);
        } else {
            cJSON_AddItemToObject(fo, "overlap", cJSON_CreateNull());
            cJSON_AddItemToObject(fo, "inlier_ratio", cJSON_CreateNull());
            cJSON_AddItemToObject(fo, "rmse", cJSON_CreateNull());
        }
        cJSON_AddStringToObject(fo, "reason", res[i].reason);
        cJSON_AddItemToArray(farr, fo);
    }
    cJSON_AddItemToObject(result, "fragments", farr);
    cJSON_AddNumberToObject(result, "conflicts", conflicts);
    cJSON_AddStringToObject(result, "result_path", modelU8 ? modelU8 : "");
    cJSON_AddStringToObject(result, "merged_at", now);
    char* resultJson = cJSON_PrintUnformatted(result);
    cJSON_Delete(result);

    DbLock();
    for (int i = 0; i < nf; i++) {
        char metrics[256];
        _snprintf(metrics, sizeof(metrics),
                  "{\"overlap\":%.6f,\"inlier_ratio\":%.6f,\"rmse\":%.6f}",
                  res[i].has_metrics ? res[i].overlap : 0.0,
                  res[i].has_metrics ? res[i].inlier_ratio : 0.0,
                  res[i].has_metrics ? res[i].rmse : 0.0);
        metrics[sizeof(metrics) - 1] = 0;
        const char* ps[4] = { res[i].status, res[i].report_json ? res[i].report_json : "", metrics, frags[i].id };
        DbRun("UPDATE scan_fragments SET status=?, report_json=?, metrics_json=? WHERE id=?", ps, 4);
    }
    if (g_db) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(merge_rev,0) FROM scan_sessions WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, sid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) newRev = (int)S.column_int64(st, 0) + 1;
            S.finalize(st);
        }
    }
    char revS[32];
    _snprintf(revS, sizeof(revS), "%d", newRev);
    if (resultJson) {
        cJSON* r = cJSON_Parse(resultJson);
        if (r) {
            cJSON_AddNumberToObject(r, "merge_rev", newRev);
            free(resultJson);
            resultJson = cJSON_PrintUnformatted(r);
            cJSON_Delete(r);
        }
    }
    /* 合并期间若会话已被关闭，保持 closed 状态不回退为 done */
    DbRun("UPDATE scan_sessions SET result_json=?, status=CASE WHEN status='closed' THEN 'closed' ELSE 'done' END, merge_rev=?, updated_at=? WHERE id=?",
          (const char*[]){ resultJson ? resultJson : "{}", revS, now, sid }, 4);
    DbUnlock();

    int conflictsFinal = conflicts;
    (void)conflictsFinal;
    Audit("system", "SCAN_MERGED", "scan_session", sid, resultJson ? resultJson : "");

    for (int i = 0; i < nf; i++) {
        free(frags[i].id); free(frags[i].ply_path); free(frags[i].status);
        free(frags[i].meta_json); free(frags[i].kind);
        free(res[i].report_json);
    }
    free(frags); free(res); free(sessionAnchors); free(modelU8); free(tmpU8);
    if (http_status) *http_status = 200;
    return resultJson ? resultJson : DupS("{\"ok\":true}");
}

/* 融合权限：仅受信任入口（回环或 X-Sync-Token 校验通过的上层）可执行；
 * force 仅为合并策略参数，不能绕过身份/权限校验。 */
char* ScanMergeSessionJsonWithAuth(cJSON* args, int is_trusted, int* http_status) {
    if (!is_trusted)
        return ErrJson(403, http_status, "FORBIDDEN", "普通设备/参与者无权触发融合，仅受信任同步端可执行");
    const char* sid = AStr(args, "session_id");
    if (!sid[0]) return ErrJson(400, http_status, "E_BAD_INPUT", "缺少 session_id");
    int force = ATrue(args, "force");
    CRITICAL_SECTION* cs = MergeCs();
    EnterCriticalSection(cs);
    char* r = ScanMergeInternal(sid, force, http_status);
    LeaveCriticalSection(cs);
    return r;
}

char* ScanMergeTrustedJson(cJSON* args, int* http_status) {
    return ScanMergeSessionJsonWithAuth(args, 1, http_status);
}

char* ScanMergeFromDeviceJson(cJSON* args, int* http_status) {
    return ScanMergeSessionJsonWithAuth(args, 0, http_status);
}

/* 兼容旧调用（本机 data 命令 / 已完成 X-Sync-Token 校验的 8767 路由）：视为受信任入口 */
char* ScanMergeSessionJson(cJSON* args, int* http_status) {
    return ScanMergeSessionJsonWithAuth(args, 1, http_status);
}

/* 需求命名别名 */
char* ScansMergeTrusted(cJSON* args, int* http_status) {
    return ScanMergeSessionJsonWithAuth(args, 1, http_status);
}
char* ScansMergeFromDevice(cJSON* args, int* http_status) {
    return ScanMergeSessionJsonWithAuth(args, 0, http_status);
}

/* ---- 查询状态 / 列表 / 加入码 -------------------------------------------- */

char* ScanSessionStatusJson(const char* session_id, int* http_status) {
    if (http_status) *http_status = 200;
    ScanEnsureTables();
    if (!session_id || !session_id[0])
        return ErrJson(400, http_status, "E_BAD_INPUT", "缺少 session_id");
    SessionRow sr;
    if (!LoadSession(session_id, &sr))
        return ErrJson(404, http_status, "E_NOT_FOUND", "会话不存在");

    cJSON* o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON* so = cJSON_CreateObject();
    cJSON_AddStringToObject(so, "id", sr.id);
    cJSON_AddStringToObject(so, "case_id", sr.case_id);
    cJSON_AddStringToObject(so, "title", sr.title);
    cJSON_AddStringToObject(so, "status", sr.status);
    cJSON_AddNumberToObject(so, "merge_rev", sr.merge_rev);
    AddJsonField(so, "world_frame", sr.world_frame_json);
    AddJsonField(so, "anchors", sr.anchors_json);
    AddJsonField(so, "result", sr.result_json);
    cJSON_AddStringToObject(so, "result_json", sr.result_json ? sr.result_json : "");
    cJSON_AddStringToObject(so, "created_at", sr.created_at);
    cJSON_AddStringToObject(so, "updated_at", sr.updated_at);
    cJSON_AddItemToObject(o, "session", so);

    cJSON* parr = cJSON_CreateArray();
    cJSON* farr = cJSON_CreateArray();
    DbLock();
    if (g_db) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
            "SELECT COALESCE(device_id,''),COALESCE(name,''),COALESCE(slice_label,''),"
            "COALESCE(caps_json,'{}'),COALESCE(status,''),COALESCE(last_hb_at,''),COALESCE(progress_json,'{}') "
            "FROM scan_participants WHERE session_id=? ORDER BY rowid", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, session_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* p = cJSON_CreateObject();
                if (!p) continue;
                cJSON_AddStringToObject(p, "device_id", (const char*)S.column_text(st, 0) ? (const char*)S.column_text(st, 0) : "");
                cJSON_AddStringToObject(p, "name", (const char*)S.column_text(st, 1) ? (const char*)S.column_text(st, 1) : "");
                cJSON_AddStringToObject(p, "slice_label", (const char*)S.column_text(st, 2) ? (const char*)S.column_text(st, 2) : "");
                AddJsonField(p, "caps", (const char*)S.column_text(st, 3) ? (const char*)S.column_text(st, 3) : "{}");
                cJSON_AddStringToObject(p, "status", (const char*)S.column_text(st, 4) ? (const char*)S.column_text(st, 4) : "");
                cJSON_AddStringToObject(p, "last_hb_at", (const char*)S.column_text(st, 5) ? (const char*)S.column_text(st, 5) : "");
                AddJsonField(p, "progress", (const char*)S.column_text(st, 6) ? (const char*)S.column_text(st, 6) : "{}");
                cJSON_AddItemToArray(parr, p);
            }
            S.finalize(st);
        }
        st = NULL;
        if (S.prepare_v2(g_db,
            "SELECT COALESCE(id,''),COALESCE(device_id,''),COALESCE(seq,0),COALESCE(kind,''),"
            "COALESCE(name,''),COALESCE(bytes,0),COALESCE(sha256,''),COALESCE(chunk_size,0),"
            "COALESCE(chunks_total,0),COALESCE(received_json,'[]'),COALESCE(status,''),"
            "COALESCE(meta_json,'{}'),COALESCE(bbox_json,''),COALESCE(metrics_json,''),"
            "COALESCE(report_json,''),COALESCE(created_at,''),COALESCE(uploaded_at,'') "
            "FROM scan_fragments WHERE session_id=? ORDER BY rowid", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, session_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* f = cJSON_CreateObject();
                if (!f) continue;
                const char* idv = (const char*)S.column_text(st, 0);
                cJSON_AddStringToObject(f, "id", idv ? idv : "");
                cJSON_AddStringToObject(f, "device_id", (const char*)S.column_text(st, 1) ? (const char*)S.column_text(st, 1) : "");
                cJSON_AddNumberToObject(f, "seq", (double)S.column_int64(st, 2));
                cJSON_AddStringToObject(f, "kind", (const char*)S.column_text(st, 3) ? (const char*)S.column_text(st, 3) : "");
                cJSON_AddStringToObject(f, "name", (const char*)S.column_text(st, 4) ? (const char*)S.column_text(st, 4) : "");
                cJSON_AddNumberToObject(f, "bytes", (double)S.column_int64(st, 5));
                cJSON_AddStringToObject(f, "sha256", (const char*)S.column_text(st, 6) ? (const char*)S.column_text(st, 6) : "");
                cJSON_AddNumberToObject(f, "chunk_size", (double)S.column_int64(st, 7));
                cJSON_AddNumberToObject(f, "chunks_total", (double)S.column_int64(st, 8));
                {
                    const char* rj = (const char*)S.column_text(st, 9);
                    int* arr = NULL;
                    int rc = ParseReceived(rj, &arr);
                    free(arr);
                    cJSON_AddNumberToObject(f, "received_count", rc);
                }
                cJSON_AddStringToObject(f, "status", (const char*)S.column_text(st, 10) ? (const char*)S.column_text(st, 10) : "");
                AddJsonField(f, "meta", (const char*)S.column_text(st, 11) ? (const char*)S.column_text(st, 11) : "{}");
                AddJsonField(f, "bbox", (const char*)S.column_text(st, 12) ? (const char*)S.column_text(st, 12) : "");
                AddJsonField(f, "metrics", (const char*)S.column_text(st, 13) ? (const char*)S.column_text(st, 13) : "");
                AddJsonField(f, "report", (const char*)S.column_text(st, 14) ? (const char*)S.column_text(st, 14) : "");
                cJSON_AddStringToObject(f, "created_at", (const char*)S.column_text(st, 15) ? (const char*)S.column_text(st, 15) : "");
                cJSON_AddStringToObject(f, "uploaded_at", (const char*)S.column_text(st, 16) ? (const char*)S.column_text(st, 16) : "");
                cJSON_AddItemToArray(farr, f);
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    cJSON_AddItemToObject(o, "participants", parr);
    cJSON_AddItemToObject(o, "fragments", farr);
    /* 顶层补 merge_status / result（鸿蒙端解析兼容；session.status 保留） */
    cJSON_AddStringToObject(o, "merge_status", sr.status);
    {
        cJSON* resTop = NULL;
        if (sr.result_json && sr.result_json[0]) resTop = cJSON_Parse(sr.result_json);
        cJSON_AddItemToObject(o, "result", resTop ? resTop : cJSON_CreateObject());
    }
    FreeSessionRow(&sr);
    return TakeJson(o, 200, http_status);
}

char* ScanSessionsListJson(const char* case_id, int* http_status) {
    if (http_status) *http_status = 200;
    ScanEnsureTables();
    cJSON* o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON* arr = cJSON_CreateArray();
    int hasCase = case_id && case_id[0];
    DbLock();
    if (g_db) {
        sqlite3_stmt* st = NULL;
        const char* sql =
            "SELECT s.id,COALESCE(s.case_id,''),COALESCE(s.title,''),COALESCE(s.status,''),"
            "COALESCE(s.merge_rev,0),COALESCE(s.created_at,''),COALESCE(s.updated_at,''),"
            "(SELECT COUNT(*) FROM scan_participants p WHERE p.session_id=s.id),"
            "(SELECT COUNT(*) FROM scan_fragments f WHERE f.session_id=s.id),"
            "(SELECT COUNT(*) FROM scan_fragments f WHERE f.session_id=s.id AND f.status IN ('verified','merged','aligned')),"
            "(SELECT COUNT(*) FROM scan_fragments f WHERE f.session_id=s.id AND f.status='conflict'),"
            "COALESCE(s.result_json,'') "
            "FROM scan_sessions s ";
        if (hasCase) {
            char sqlb[2048];
            _snprintf(sqlb, sizeof(sqlb), "%sWHERE s.case_id=? ORDER BY s.created_at DESC, s.rowid DESC LIMIT 200", sql);
            sqlb[sizeof(sqlb) - 1] = 0;
            if (S.prepare_v2(g_db, sqlb, -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, case_id, -1, SQLITE_TRANSIENT);
                while (S.step(st) == SQLITE_ROW) {
                    cJSON* s = cJSON_CreateObject();
                    if (!s) continue;
                    cJSON_AddStringToObject(s, "id", (const char*)S.column_text(st, 0) ? (const char*)S.column_text(st, 0) : "");
                    cJSON_AddStringToObject(s, "case_id", (const char*)S.column_text(st, 1) ? (const char*)S.column_text(st, 1) : "");
                    cJSON_AddStringToObject(s, "title", (const char*)S.column_text(st, 2) ? (const char*)S.column_text(st, 2) : "");
                    cJSON_AddStringToObject(s, "status", (const char*)S.column_text(st, 3) ? (const char*)S.column_text(st, 3) : "");
                    cJSON_AddNumberToObject(s, "merge_rev", (double)S.column_int64(st, 4));
                    cJSON_AddStringToObject(s, "created_at", (const char*)S.column_text(st, 5) ? (const char*)S.column_text(st, 5) : "");
                    cJSON_AddStringToObject(s, "updated_at", (const char*)S.column_text(st, 6) ? (const char*)S.column_text(st, 6) : "");
                    cJSON_AddNumberToObject(s, "participant_count", (double)S.column_int64(st, 7));
                    cJSON_AddNumberToObject(s, "fragment_count", (double)S.column_int64(st, 8));
                    cJSON_AddNumberToObject(s, "verified_fragment_count", (double)S.column_int64(st, 9));
                    cJSON_AddNumberToObject(s, "conflict_count", (double)S.column_int64(st, 10));
                    const char* rj = (const char*)S.column_text(st, 11);
                    if (rj && rj[0]) {
                        cJSON* r = cJSON_Parse(rj);
                        if (r) {
                            cJSON* mp = cJSON_GetObjectItemCaseSensitive(r, "merged_points");
                            if (mp && cJSON_IsNumber(mp)) cJSON_AddNumberToObject(s, "merged_points", mp->valuedouble);
                            cJSON* rp = cJSON_GetObjectItemCaseSensitive(r, "result_path");
                            if (rp && cJSON_IsString(rp) && rp->valuestring[0])
                                cJSON_AddStringToObject(s, "result_path", rp->valuestring);
                            cJSON_Delete(r);
                        }
                    }
                    cJSON_AddItemToArray(arr, s);
                }
                S.finalize(st);
            }
        } else {
            char sqlb[2048];
            _snprintf(sqlb, sizeof(sqlb), "%sORDER BY s.created_at DESC, s.rowid DESC LIMIT 200", sql);
            sqlb[sizeof(sqlb) - 1] = 0;
            if (S.prepare_v2(g_db, sqlb, -1, &st, NULL) == SQLITE_OK) {
                while (S.step(st) == SQLITE_ROW) {
                    cJSON* s = cJSON_CreateObject();
                    if (!s) continue;
                    cJSON_AddStringToObject(s, "id", (const char*)S.column_text(st, 0) ? (const char*)S.column_text(st, 0) : "");
                    cJSON_AddStringToObject(s, "case_id", (const char*)S.column_text(st, 1) ? (const char*)S.column_text(st, 1) : "");
                    cJSON_AddStringToObject(s, "title", (const char*)S.column_text(st, 2) ? (const char*)S.column_text(st, 2) : "");
                    cJSON_AddStringToObject(s, "status", (const char*)S.column_text(st, 3) ? (const char*)S.column_text(st, 3) : "");
                    cJSON_AddNumberToObject(s, "merge_rev", (double)S.column_int64(st, 4));
                    cJSON_AddStringToObject(s, "created_at", (const char*)S.column_text(st, 5) ? (const char*)S.column_text(st, 5) : "");
                    cJSON_AddStringToObject(s, "updated_at", (const char*)S.column_text(st, 6) ? (const char*)S.column_text(st, 6) : "");
                    cJSON_AddNumberToObject(s, "participant_count", (double)S.column_int64(st, 7));
                    cJSON_AddNumberToObject(s, "fragment_count", (double)S.column_int64(st, 8));
                    cJSON_AddNumberToObject(s, "verified_fragment_count", (double)S.column_int64(st, 9));
                    cJSON_AddNumberToObject(s, "conflict_count", (double)S.column_int64(st, 10));
                    const char* rj = (const char*)S.column_text(st, 11);
                    if (rj && rj[0]) {
                        cJSON* r = cJSON_Parse(rj);
                        if (r) {
                            cJSON* mp = cJSON_GetObjectItemCaseSensitive(r, "merged_points");
                            if (mp && cJSON_IsNumber(mp)) cJSON_AddNumberToObject(s, "merged_points", mp->valuedouble);
                            cJSON* rp = cJSON_GetObjectItemCaseSensitive(r, "result_path");
                            if (rp && cJSON_IsString(rp) && rp->valuestring[0])
                                cJSON_AddStringToObject(s, "result_path", rp->valuestring);
                            cJSON_Delete(r);
                        }
                    }
                    cJSON_AddItemToArray(arr, s);
                }
                S.finalize(st);
            }
        }
    }
    DbUnlock();
    cJSON_AddItemToObject(o, "sessions", arr);
    return TakeJson(o, 200, http_status);
}

char* ScanJoinCodeJson(const char* session_id, int* http_status) {
    if (http_status) *http_status = 200;
    ScanEnsureTables();
    if (!session_id || !session_id[0])
        return ErrJson(400, http_status, "E_BAD_INPUT", "缺少 id");
    SessionRow sr;
    if (!LoadSession(session_id, &sr))
        return ErrJson(404, http_status, "E_NOT_FOUND", "会话不存在");
    char expires[32] = {0};
    if (sr.join_expires_at && sr.join_expires_at[0])
        CopyS(expires, (int)sizeof(expires), sr.join_expires_at);
    else
        AddHoursStr(sr.created_at, 2, expires, (int)sizeof(expires));
    cJSON* o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddStringToObject(o, "session_id", sr.id);
    cJSON_AddStringToObject(o, "join_code", sr.join_code);
    cJSON_AddStringToObject(o, "join_expires_at", expires);
    cJSON_AddStringToObject(o, "status", sr.status);
    FreeSessionRow(&sr);
    return TakeJson(o, 200, http_status);
}

/* POST /scan/session/close 或本机动作 scan.close：关闭会话并回收（拒绝新加入/上传/融合） */
char* ScanCloseSessionJson(const char* session_id, int* http_status) {
    if (http_status) *http_status = 200;
    ScanEnsureTables();
    if (!session_id || !session_id[0])
        return ErrJson(400, http_status, "E_BAD_INPUT", "缺少 session_id");
    SessionRow sr;
    if (!LoadSession(session_id, &sr))
        return ErrJson(404, http_status, "E_NOT_FOUND", "会话不存在");
    FreeSessionRow(&sr);
    char now[32] = {0};
    NowStrLocal(now, (int)sizeof(now));
    DbRun("UPDATE scan_sessions SET status='closed', updated_at=? WHERE id=?",
          (const char*[]){ now, session_id }, 2);
    DbRun("UPDATE scan_participants SET status='closed' WHERE session_id=?",
          (const char*[]){ session_id }, 1);
    Audit("system", "SCAN_SESSION_CLOSED", "scan_session", session_id, "");
    cJSON* o = cJSON_CreateObject();
    if (!o) return ErrJson(500, http_status, "E_INTERNAL", "内存不足");
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddStringToObject(o, "session_id", session_id);
    cJSON_AddStringToObject(o, "status", "closed");
    cJSON_AddStringToObject(o, "closed_at", now);
    return TakeJson(o, 200, http_status);
}
