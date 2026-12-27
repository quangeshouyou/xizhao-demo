#define _CRT_SECURE_NO_WARNINGS
#include "db.h"
#include "ai_defaults.h"
#include "cJSON.h"
#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wincrypt.h>

sqlite3* g_db = NULL;
#ifdef XIZHAO_OHOS
extern void XzOhosBootLog(const char* msg);
#define DB_BOOTLOG(m) XzOhosBootLog(m)
#else
#define DB_BOOTLOG(m) ((void)0)
#endif
wchar_t g_dataDir[MAX_PATH] = {0};

/* ---- 全局数据库锁（懒初始化，跨 8765/8766/8767/8768/UI 共用） ---- */
static CRITICAL_SECTION g_global_db_cs;
static INIT_ONCE g_db_cs_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK InitGlobalDbCs(PINIT_ONCE once, PVOID param, PVOID* ctx) {
    (void)once; (void)param; (void)ctx;
    InitializeCriticalSection(&g_global_db_cs);
    return TRUE;
}
CRITICAL_SECTION* DbGlobalLock(void) {
    InitOnceExecuteOnce(&g_db_cs_once, InitGlobalDbCs, NULL, NULL);
    return &g_global_db_cs;
}
void DbLock(void) { EnterCriticalSection(DbGlobalLock()); }
void DbUnlock(void) { LeaveCriticalSection(DbGlobalLock()); }

static void Hex(const unsigned char* in, int n, char* out) {
    static const char* h = "0123456789abcdef";
    for (int i = 0; i < n; i++) { out[i*2] = h[in[i]>>4]; out[i*2+1] = h[in[i]&15]; }
    out[n*2] = 0;
}

void RandomHex(int bytes, char* out, int cap) {
    unsigned char buf[64];
    if (bytes > 64) bytes = 64;
    BCryptGenRandom(NULL, buf, bytes, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (cap < bytes*2+1) bytes = (cap-1)/2;
    Hex(buf, bytes, out);
}

void Sha256Hex(const char* data, char out[65]) {
    BCRYPT_ALG_HANDLE alg = NULL; BCRYPT_HASH_HANDLE h = NULL;
    UCHAR hash[64]; ULONG got = 0;
    if (out) out[0] = 0;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) == 0) {
        if (BCryptCreateHash(alg, &h, NULL, 0, NULL, 0, 0) == 0) {
            BCryptHashData(h, (PUCHAR)data, (ULONG)strlen(data), 0);
            if (BCryptFinishHash(h, hash, 32, 0) == 0) Hex(hash, 32, out);
            BCryptDestroyHash(h);
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    } else out[0] = 0;
}

static void Pbkdf2Hex(const char* password, const char* saltHex, int iterations, char out[65]) {
    unsigned char salt[64]; int sn = (int)strlen(saltHex)/2;
    if (sn > 64) sn = 64;
    for (int i = 0; i < sn; i++) {
        unsigned v; sscanf(saltHex + i*2, "%2x", &v); salt[i] = (unsigned char)v;
    }
    BCRYPT_ALG_HANDLE alg = NULL; unsigned char key[32]; ULONG got = 0;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, BCRYPT_ALG_HANDLE_HMAC_FLAG) == 0) {
        if (BCryptDeriveKeyPBKDF2(alg, (PUCHAR)password, (ULONG)strlen(password), salt, sn,
                (ULONGLONG)iterations, key, 32, 0) == 0) Hex(key, 32, out);
        else out[0] = 0;
        BCryptCloseAlgorithmProvider(alg, 0);
    } else out[0] = 0;
    (void)got;
}

void DbPasswordHash(const char* password, char* saltHex, int scap, char* hashHex, int hcap) {
    char salt[33], hash[65];
    if (saltHex && scap > 0) saltHex[0] = 0;
    if (hashHex && hcap > 0) hashHex[0] = 0;
    RandomHex(16, salt, (int)sizeof(salt));
    Pbkdf2Hex(password ? password : "", salt, 120000, hash);
    if (saltHex && scap > 0) _snprintf(saltHex, (size_t)scap, "%s", salt);
    if (hashHex && hcap > 0) _snprintf(hashHex, (size_t)hcap, "%s", hash);
}

char* W2U8_Alloc(const wchar_t* s) {
    if (!s) return _strdup("");
    int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, NULL, 0, NULL, NULL);
    char* out = (char*)malloc(n + 1);
    if (!out) return NULL;
    WideCharToMultiByte(CP_UTF8, 0, s, -1, out, n, NULL, NULL);
#ifdef XIZHAO_OHOS
    /* 鸿蒙 POSIX 路径：把 Windows 路径分隔符反斜杠转为正斜杠 */
    for (char* q = out; *q; ++q) if (*q == '\\') *q = '/';
#endif
    return out;
}
char* U82W_Alloc(const char* s) {
    if (!s) s = "";
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t* out = (wchar_t*)malloc((n + 1) * sizeof(wchar_t));
    if (!out) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, s, -1, out, n);
    return (char*)out;
}

void SqlEscape(const char* in, char* out, int cap) {
    if (!in) { out[0] = 0; return; }
    int j = 0;
    for (int i = 0; in[i] && j < cap-2; i++) {
        if (in[i] == '\'') out[j++] = '\'';
        out[j++] = in[i];
    }
    out[j] = 0;
}

void NewId(const char* prefix, char* out, int cap) {
    char rnd[17]; RandomHex(8, rnd, sizeof(rnd));
    _snprintf(out, cap, "%s_%08lx%s", prefix, (unsigned long)time(NULL), rnd);
}

void NowStr(char* out, int cap) {
    time_t t = time(NULL); struct tm tmv; localtime_s(&tmv, &t);
    strftime(out, cap, "%Y-%m-%d %H:%M:%S", &tmv);
}

static int DbBindAny(sqlite3_stmt* st, const char* params[], int n) {
    for (int i = 0; i < n; i++) S.bind_text(st, i+1, params[i] ? params[i] : "", -1, SQLITE_TRANSIENT);
    return 1;
}

int DbRun(const char* sql, const char* params[], int n) {
    if (!g_db) return 0;
    DbLock();
    sqlite3_stmt* st = NULL;
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) { DbUnlock(); return 0; }
    DbBindAny(st, params, n);
    int rc = S.step(st);
    S.finalize(st);
    DbUnlock();
    return rc == SQLITE_DONE || rc == SQLITE_ROW;
}

/* 在锁内读取 S.changes 后返回，避免调用方在锁外读取被其他线程污染的行数 */
int DbRunEx(const char* sql, const char* params[], int n, int* changes_out) {
    if (changes_out) *changes_out = 0;
    if (!g_db) return 0;
    DbLock();
    sqlite3_stmt* st = NULL;
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) { DbUnlock(); return 0; }
    DbBindAny(st, params, n);
    int rc = S.step(st);
    int ch = (S.changes ? S.changes(g_db) : 0);
    S.finalize(st);
    DbUnlock();
    int ok = (rc == SQLITE_DONE || rc == SQLITE_ROW);
    if (changes_out) *changes_out = ok ? ch : 0;
    return ok;
}

char* DbScalar(const char* sql, const char* params[], int n) {
    if (!g_db) return NULL;
    DbLock();
    sqlite3_stmt* st = NULL;
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) { DbUnlock(); return NULL; }
    DbBindAny(st, params, n);
    char* out = NULL;
    if (S.step(st) == SQLITE_ROW) {
        const unsigned char* t = S.column_text(st, 0);
        out = _strdup(t ? (const char*)t : "");
    }
    S.finalize(st);
    DbUnlock();
    return out;
}
char* DbScalar2(const char* sql, const char* p1, const char* p2) {
    const char* ps[2] = {p1, p2}; return DbScalar(sql, ps, 2);
}
int DbInt(const char* sql, const char* params[], int n) {
    char* s = DbScalar(sql, params, n); int v = s ? atoi(s) : 0; free(s); return v;
}

static void EnsureDir(const wchar_t* path) { CreateDirectoryW(path, NULL); }

/* 为历史保管链记录补齐哈希（按证据分别成链），保证校验可重现；分页处理全部记录，不受 4096 上限限制 */
typedef struct { long long rowid; char id[64], ev[96], act[32], from[64], to[64], at[32], hash[65]; } CustRow;
#define CUSTODY_PAGE 256
typedef struct { char ev[96]; char hash[65]; } CustChainHead;
static void BackfillCustody(void) {
    /* 按 evidence_id 分别维护链头（hash/prev），不同证据交错存储也互不干扰 */
    CustChainHead* heads = NULL;
    int nheads = 0, capheads = 0;
    long long lastRowid = 0;
    CustRow* rows = (CustRow*)calloc(CUSTODY_PAGE, sizeof(CustRow));
    if (!rows) return;
    for (;;) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
            "SELECT rowid,id,evidence_id,action,COALESCE(from_party,''),COALESCE(to_party,''),COALESCE(at,''),COALESCE(hash,'') "
            "FROM evidence_custody WHERE rowid>? ORDER BY rowid LIMIT ?", -1, &st, NULL) != SQLITE_OK) break;
        S.bind_int64(st, 1, lastRowid);
        S.bind_int64(st, 2, CUSTODY_PAGE);
        int n = 0;
        while (n < CUSTODY_PAGE && S.step(st) == SQLITE_ROW) {
            const char* v[8]; int i;
            for (i = 0; i < 8; i++) v[i] = (const char*)S.column_text(st, i);
            rows[n].rowid = S.column_int64(st, 0);
            snprintf(rows[n].id, sizeof(rows[n].id), "%s", v[1] ? v[1] : "");
            snprintf(rows[n].ev, sizeof(rows[n].ev), "%s", v[2] ? v[2] : "");
            snprintf(rows[n].act, sizeof(rows[n].act), "%s", v[3] ? v[3] : "");
            snprintf(rows[n].from, sizeof(rows[n].from), "%s", v[4] ? v[4] : "");
            snprintf(rows[n].to, sizeof(rows[n].to), "%s", v[5] ? v[5] : "");
            snprintf(rows[n].at, sizeof(rows[n].at), "%s", v[6] ? v[6] : "");
            snprintf(rows[n].hash, sizeof(rows[n].hash), "%s", v[7] ? v[7] : "");
            n++;
        }
        S.finalize(st);
        if (n == 0) break;
        for (int i = 0; i < n; i++) {
            CustChainHead* hd = NULL;
            for (int k = 0; k < nheads; k++) {
                if (strcmp(heads[k].ev, rows[i].ev) == 0) { hd = &heads[k]; break; }
            }
            if (!hd) {
                if (nheads >= capheads) {
                    int nc = capheads ? capheads * 2 : 64;
                    CustChainHead* nh = (CustChainHead*)realloc(heads, (size_t)nc * sizeof(CustChainHead));
                    if (!nh) break;
                    heads = nh; capheads = nc;
                }
                hd = &heads[nheads++];
                snprintf(hd->ev, sizeof(hd->ev), "%s", rows[i].ev);
                strcpy(hd->hash, "GENESIS");
            }
            if (!rows[i].hash[0]) {
                char canon[512], h[65];
                snprintf(canon, sizeof(canon), "%s|%s|%s|%s|%s|%s", hd->hash, rows[i].ev, rows[i].act, rows[i].from, rows[i].to, rows[i].at);
                Sha256Hex(canon, h);
                const char* ps[3] = { hd->hash, h, rows[i].id };
                DbRun("UPDATE evidence_custody SET prev_hash=?, hash=? WHERE id=?", ps, 3);
                snprintf(rows[i].hash, sizeof(rows[i].hash), "%s", h);
            }
            snprintf(hd->hash, sizeof(hd->hash), "%s", rows[i].hash);
        }
        lastRowid = rows[n - 1].rowid;
        if (n < CUSTODY_PAGE) break;
    }
    free(heads);
    free(rows);
}

/* ---- SQLite Online Backup API 封装（需要 sqlite_dyn 暴露 backup_init/step/finish） ---- */
int DbBackupTo(const wchar_t* destPath, char* err, int ecap) {
    sqlite3* dst = NULL;
    sqlite3_backup* bk = NULL;
    char* up = NULL;
    int ok = 0;
    if (err && ecap > 0) err[0] = 0;
    if (!destPath || !destPath[0]) { if (err && ecap > 0) _snprintf(err, (size_t)ecap, "%s", "备份路径为空"); return 0; }
    if (!S.backup_init || !S.backup_step || !S.backup_finish) {
        if (err && ecap > 0) _snprintf(err, (size_t)ecap, "%s", "当前 SQLite 运行库不支持 Online Backup API");
        return 0;
    }
    DbLock();
    if (!g_db) {
        DbUnlock();
        if (err && ecap > 0) _snprintf(err, (size_t)ecap, "%s", "数据库未打开");
        return 0;
    }
    up = W2U8_Alloc(destPath);
    if (!up) {
        DbUnlock();
        if (err && ecap > 0) _snprintf(err, (size_t)ecap, "%s", "内存不足");
        return 0;
    }
    if (S.open_v2(up, &dst, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) != SQLITE_OK || !dst) {
        if (err && ecap > 0) _snprintf(err, (size_t)ecap, "打开备份目标失败：%s", dst ? S.errmsg(dst) : "unknown");
        if (dst) S.close(dst);
        free(up);
        DbUnlock();
        return 0;
    }
    bk = S.backup_init(dst, "main", g_db, "main");
    if (!bk) {
        if (err && ecap > 0) _snprintf(err, (size_t)ecap, "初始化备份失败：%s", S.errmsg(dst));
    } else {
        int sr;
        do {
            sr = S.backup_step(bk, 128);
        } while (sr == SQLITE_OK || sr == SQLITE_BUSY || sr == SQLITE_LOCKED);
        if (sr != SQLITE_DONE) {
            if (err && ecap > 0) _snprintf(err, (size_t)ecap, "备份步骤失败：%s", S.errmsg(dst));
        } else {
            ok = 1;
        }
        {
            int fr = S.backup_finish(bk);
            if (fr != SQLITE_OK) {
                if (err && ecap > 0) _snprintf(err, (size_t)ecap, "完成备份失败：%s", S.errmsg(dst));
                ok = 0;
            }
        }
    }
    /* 备份产物转为单文件 DELETE 日志模式，避免被外部以只读打开时生成 -shm/-wal */
    if (ok) S.exec(dst, "PRAGMA journal_mode=DELETE", NULL, NULL, NULL);
    S.close(dst);
    free(up);
    DbUnlock();
    return ok;
}

/* ---- 结构迁移框架：每个迁移函数在一个事务内执行，升级前自动备份 ---- */
typedef int (*DbMigFn)(void);

/* v1：基线版本，确保 Agent 行动账本（检查点）表存在（幂等） */
static int DbMig1_Checkpoints(void) {
    const char* sql =
        "CREATE TABLE IF NOT EXISTS agent_checkpoints("
        "id TEXT PRIMARY KEY, run_id TEXT, step_key TEXT, scope TEXT, "
        "target_table TEXT, target_id TEXT, before_json TEXT, undo_spec TEXT, created_at TEXT);"
        "CREATE INDEX IF NOT EXISTS ix_agent_checkpoints_run ON agent_checkpoints(run_id);";
    return S.exec(g_db, sql, NULL, NULL, NULL) == SQLITE_OK;
}

static const DbMigFn g_dbMigrations[] = { DbMig1_Checkpoints };
#define DB_SCHEMA_VERSION ((int)(sizeof(g_dbMigrations) / sizeof(g_dbMigrations[0])))

static int DbReadUserVersion(void) {
    sqlite3_stmt* st = NULL;
    int v = 0;
    if (!g_db) return 0;
    if (S.prepare_v2(g_db, "PRAGMA user_version", -1, &st, NULL) == SQLITE_OK) {
        if (S.step(st) == SQLITE_ROW) v = S.column_int(st, 0);
        S.finalize(st);
    }
    return v;
}

int DbVersion(void) {
    int v;
    DbLock();
    if (!g_db) { DbUnlock(); return 0; }
    v = DbReadUserVersion();
    DbUnlock();
    return v;
}

int DbMigrate(void) {
    int cur, target = DB_SCHEMA_VERSION;
    DbLock();
    if (!g_db) { DbUnlock(); return 0; }
    cur = DbReadUserVersion();
    if (cur < 0) cur = 0;
    if (cur >= target) { DbUnlock(); return 1; }
    for (int v = cur + 1; v <= target; v++) {
        wchar_t exports[MAX_PATH * 2], prePath[MAX_PATH * 2];
        char ts[32];
        struct tm tmv;
        time_t tt = time(NULL);
        char berr[256] = "";
        char pv[64];
        _snwprintf(exports, (size_t)(MAX_PATH * 2), L"%s\\exports", g_dataDir);
        exports[MAX_PATH * 2 - 1] = 0;
        CreateDirectoryW(exports, NULL);
        localtime_s(&tmv, &tt);
        strftime(ts, sizeof(ts), "%Y%m%d_%H%M%S", &tmv);
        _snwprintf(prePath, (size_t)(MAX_PATH * 2), L"%s\\pre_migrate_v%d_%hs.db", exports, v, ts);
        prePath[MAX_PATH * 2 - 1] = 0;
        if (GetFileAttributesW(prePath) != INVALID_FILE_ATTRIBUTES) {
            char rnd[9];
            RandomHex(4, rnd, sizeof(rnd));
            _snwprintf(prePath, (size_t)(MAX_PATH * 2), L"%s\\pre_migrate_v%d_%hs_%hs.db", exports, v, ts, rnd);
            prePath[MAX_PATH * 2 - 1] = 0;
        }
        if (!DbBackupTo(prePath, berr, (int)sizeof(berr))) {
            DbUnlock();
            return 0;
        }
        if (S.exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
            DbUnlock();
            return 0;
        }
        if (!g_dbMigrations[v - 1]()) {
            S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
            DbUnlock();
            return 0;
        }
        _snprintf(pv, sizeof(pv), "PRAGMA user_version=%d", v);
        if (S.exec(g_db, pv, NULL, NULL, NULL) != SQLITE_OK) {
            S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
            DbUnlock();
            return 0;
        }
        if (S.exec(g_db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
            S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
            DbUnlock();
            return 0;
        }
    }
    DbUnlock();
    return 1;
}

#ifdef XIZHAO_OHOS
/* 鸿蒙端：种子库中记录的历史 Windows 绝对路径（E:\yixiang\c_app\data\...）改写为当前
 * 数据目录（正斜杠），使随包种子文件（证据原件、3D 模型等）在鸿蒙端可直接访问。 */
static void XzMigrateLegacyPaths(void) {
    char dirU8[1024] = {0};
    char* u = W2U8_Alloc(g_dataDir);
    size_t dl;
    char sql[4096];
    if (!u) return;
    snprintf(dirU8, sizeof(dirU8), "%s", u);
    free(u);
    dl = strlen(dirU8);
    while (dl > 0 && (dirU8[dl - 1] == '/' || dirU8[dl - 1] == '\\')) dirU8[--dl] = 0;
    if (!dirU8[0] || strchr(dirU8, '\'')) return;
    snprintf(sql, sizeof(sql),
             "UPDATE ingested_files SET path=replace(replace(path,'E:\\yixiang\\c_app\\data','%s'),'\\','/') "
             "WHERE path LIKE 'E:\\yixiang\\c_app\\data%%'", dirU8);
    S.exec(g_db, sql, NULL, NULL, NULL);
    snprintf(sql, sizeof(sql),
             "UPDATE scene_models SET model_path=replace(replace(model_path,'E:\\yixiang\\c_app\\data','%s'),'\\','/') "
             "WHERE model_path LIKE 'E:\\yixiang\\c_app\\data%%'", dirU8);
    S.exec(g_db, sql, NULL, NULL, NULL);
    snprintf(sql, sizeof(sql),
             "UPDATE scene_annotations SET media_url=replace(replace(media_url,'E:\\yixiang\\c_app\\data','%s'),'\\','/') "
             "WHERE media_url LIKE 'E:\\yixiang\\c_app\\data%%'", dirU8);
    S.exec(g_db, sql, NULL, NULL, NULL);
    snprintf(sql, sizeof(sql),
             "UPDATE evidence_items SET model_path=replace(replace(model_path,'E:\\yixiang\\c_app\\data','%s'),'\\','/') "
             "WHERE model_path LIKE 'E:\\yixiang\\c_app\\data%%'", dirU8);
    S.exec(g_db, sql, NULL, NULL, NULL);
}
#else
/* Windows：种子库中记录的路径若指向其他机器/其他目录的 data 目录（如 E:\yixiang\c_app\data\...），
 * 统一改写为当前安装位置的数据目录，保证安装包预置的测试案件文件（3D 模型、导入文件等）
 * 在任意安装路径下都可直接访问；已位于当前数据目录下的路径保持不变。 */
static int XzLegacyPathFix(const char* in, const char* dirU8, char* out, int cap) {
    const char* hit = NULL;
    const char* p;
    int n;
    size_t dl;
    if (!in || !in[0] || !dirU8 || !dirU8[0] || !out || cap <= 0) return 0;
    dl = strlen(dirU8);
    if (_strnicmp(in, dirU8, dl) == 0 && (in[dl] == '\\' || in[dl] == '/' || in[dl] == 0)) return 0;
    for (p = in; *p; p++) {
        if ((*p == '\\' || *p == '/') && _strnicmp(p + 1, "data", 4) == 0 && (p[5] == '\\' || p[5] == '/')) hit = p;
    }
    if (!hit) return 0;
    n = _snprintf(out, (size_t)cap, "%s\\%s", dirU8, hit + 6);
    return n > 0 && n < cap;
}
static void XzMigrateLegacyPaths(void) {
    static const char* cols[][2] = {
        { "scene_models", "model_path" },
        { "ingested_files", "path" },
        { "scene_annotations", "media_url" },
        { "evidence_items", "model_path" }
    };
    char dirU8[1024] = {0};
    char* u = W2U8_Alloc(g_dataDir);
    int ci;
    if (!u || !u[0]) { free(u); return; }
    _snprintf(dirU8, sizeof(dirU8), "%s", u);
    dirU8[sizeof(dirU8) - 1] = 0;
    free(u);
    for (ci = 0; ci < 4; ci++) {
        char sql[256];
        sqlite3_stmt* st = NULL;
        long long* rids = NULL;
        char** fixes = NULL;
        int n = 0, capn = 0;
        _snprintf(sql, sizeof(sql), "SELECT rowid,\"%s\" FROM \"%s\" WHERE \"%s\" IS NOT NULL AND \"%s\"<>''",
                  cols[ci][1], cols[ci][0], cols[ci][1], cols[ci][1]);
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) continue;
        while (st && S.step(st) == SQLITE_ROW) {
            long long rid = S.column_int64(st, 0);
            const char* v = (const char*)S.column_text(st, 1);
            char fixed[2048];
            if (v && XzLegacyPathFix(v, dirU8, fixed, (int)sizeof(fixed))) {
                if (n >= capn) {
                    int nc = capn ? capn * 2 : 16;
                    long long* nr = (long long*)realloc(rids, (size_t)nc * sizeof(long long));
                    char** nf = (char**)realloc(fixes, (size_t)nc * sizeof(char*));
                    if (!nr || !nf) { free(nr); free(nf); break; }
                    rids = nr; fixes = nf; capn = nc;
                }
                fixes[n] = _strdup(fixed);
                if (fixes[n]) { rids[n] = rid; n++; }
            }
        }
        S.finalize(st);
        for (int i = 0; i < n; i++) {
            char usql[256];
            char ridb[32];
            _snprintf(ridb, sizeof(ridb), "%lld", rids[i]);
            _snprintf(usql, sizeof(usql), "UPDATE \"%s\" SET \"%s\"=? WHERE rowid=?", cols[ci][0], cols[ci][1]);
            DbRun(usql, (const char*[]){ fixes[i], ridb }, 2);
            free(fixes[i]);
        }
        free(rids);
        free(fixes);
    }
}
#endif

int DbOpen(void) {
    wchar_t exe[MAX_PATH]; GetModuleFileNameW(NULL, exe, MAX_PATH);
    wchar_t* slash = wcsrchr(exe, L'\\'); if (slash) *slash = 0;
    _snwprintf(g_dataDir, MAX_PATH, L"%s\\data", exe);
    EnsureDir(g_dataDir);
    wchar_t dbpath[MAX_PATH]; _snwprintf(dbpath, MAX_PATH, L"%s\\xizhao.db", g_dataDir);
    char* upath = W2U8_Alloc(dbpath);
    DB_BOOTLOG("d1 path computed");
    DbLock();
    if (S.open_v2(upath, &g_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) != SQLITE_OK) { free(upath); DbUnlock(); return 0; }
    free(upath);
    S.exec(g_db, "PRAGMA journal_mode=WAL; PRAGMA foreign_keys=ON; PRAGMA busy_timeout=5000;", NULL, NULL, NULL);
    DB_BOOTLOG("d2 pragma ok");
    const char* schema =
        "CREATE TABLE IF NOT EXISTS users(id TEXT PRIMARY KEY, account TEXT UNIQUE, name TEXT, salt TEXT, hash TEXT, roles TEXT);"
        "CREATE TABLE IF NOT EXISTS cases(id TEXT PRIMARY KEY, case_no TEXT, type TEXT, title TEXT, status TEXT, severity TEXT, org_id TEXT, owner TEXT, summary TEXT, occurred_at TEXT, created_at TEXT);"
        "CREATE TABLE IF NOT EXISTS persons(id TEXT PRIMARY KEY, name TEXT, gender TEXT, id_no TEXT, tags TEXT, created_at TEXT);"
        "CREATE TABLE IF NOT EXISTS case_persons(id TEXT PRIMARY KEY, case_id TEXT, person_id TEXT, role TEXT);"
        "CREATE TABLE IF NOT EXISTS evidence(id TEXT PRIMARY KEY, case_id TEXT, code TEXT, type TEXT, status TEXT, source TEXT, hash TEXT, description TEXT, collected_at TEXT);"
        "CREATE TABLE IF NOT EXISTS evidence_custody(id TEXT PRIMARY KEY, evidence_id TEXT, action TEXT, from_party TEXT, to_party TEXT, at TEXT, signature TEXT, prev_hash TEXT, hash TEXT);"
        "CREATE TABLE IF NOT EXISTS case_events(seq INTEGER PRIMARY KEY AUTOINCREMENT, case_id TEXT, actor TEXT, kind TEXT, detail TEXT, at TEXT, prev_hash TEXT, hash TEXT);"
        "CREATE TABLE IF NOT EXISTS document_events(id TEXT PRIMARY KEY, document_id TEXT, case_id TEXT, actor TEXT, from_status TEXT, to_status TEXT, detail TEXT, at TEXT, hash TEXT);"
        "CREATE TABLE IF NOT EXISTS deadline_events(id TEXT PRIMARY KEY, deadline_id TEXT, actor TEXT, action TEXT, detail TEXT, at TEXT);"
        "CREATE TABLE IF NOT EXISTS documents(id TEXT PRIMARY KEY, case_id TEXT, type TEXT, title TEXT, status TEXT, content TEXT, version INTEGER DEFAULT 1, seal_hash TEXT, created_at TEXT);"
        "CREATE TABLE IF NOT EXISTS document_versions(id TEXT PRIMARY KEY, document_id TEXT, version INTEGER, content TEXT, actor TEXT, at TEXT, hash TEXT);"
        "CREATE INDEX IF NOT EXISTS ix_doc_versions_doc ON document_versions(document_id, version);"
        "CREATE TABLE IF NOT EXISTS measures(id TEXT PRIMARY KEY, case_id TEXT, person_id TEXT, type TEXT, status TEXT, start_at TEXT, legal_basis TEXT);"
        "CREATE TABLE IF NOT EXISTS deadlines(id TEXT PRIMARY KEY, case_id TEXT, measure_id TEXT, node_type TEXT, due_at TEXT, status TEXT, legal_basis TEXT);"
        "CREATE TABLE IF NOT EXISTS properties(id TEXT PRIMARY KEY, case_id TEXT, code TEXT, name TEXT, category TEXT, status TEXT, value TEXT, created_at TEXT);"
        "CREATE TABLE IF NOT EXISTS agents(code TEXT PRIMARY KEY, name TEXT, role TEXT);"
        "CREATE TABLE IF NOT EXISTS agent_tasks(id TEXT PRIMARY KEY, agent_code TEXT, case_id TEXT, input TEXT, status TEXT, priority TEXT, output TEXT, created_at TEXT);"
        "CREATE TABLE IF NOT EXISTS agent_suggestions(id TEXT PRIMARY KEY, task_id TEXT, type TEXT, content TEXT, confidence TEXT);"
        "CREATE TABLE IF NOT EXISTS meetings(id TEXT PRIMARY KEY, title TEXT, kind TEXT, case_id TEXT, status TEXT, created_at TEXT);"
        "CREATE TABLE IF NOT EXISTS utterances(id TEXT PRIMARY KEY, meeting_id TEXT, speaker INTEGER, text TEXT, ms INTEGER);"
        "CREATE TABLE IF NOT EXISTS minutes(id TEXT PRIMARY KEY, meeting_id TEXT, overview TEXT, topics TEXT, decisions TEXT, actions TEXT, created_at TEXT);"
        "CREATE TABLE IF NOT EXISTS finance_transactions(id TEXT PRIMARY KEY, case_id TEXT, account_from TEXT, account_to TEXT, amount TEXT, at TEXT, source TEXT);"
        "CREATE TABLE IF NOT EXISTS audit_events(seq INTEGER PRIMARY KEY AUTOINCREMENT, actor TEXT, action TEXT, resource TEXT, resource_id TEXT, at TEXT, prev_hash TEXT, hash TEXT, detail TEXT);"
        "CREATE TABLE IF NOT EXISTS settings(key TEXT PRIMARY KEY, value TEXT);"
        "CREATE TABLE IF NOT EXISTS app_settings(k TEXT PRIMARY KEY, v TEXT);"
        "CREATE TABLE IF NOT EXISTS auth_sessions(token TEXT PRIMARY KEY, account TEXT, role TEXT, display_name TEXT, created_at TEXT, expires_at TEXT, last_seen_at TEXT);"
        "CREATE TABLE IF NOT EXISTS approvals(id TEXT PRIMARY KEY, case_id TEXT, action TEXT, payload_json TEXT, requested_by TEXT, status TEXT DEFAULT 'pending', reviewed_by TEXT, review_note TEXT, created_at TEXT, reviewed_at TEXT);"
        "CREATE INDEX IF NOT EXISTS ix_auth_sessions_account ON auth_sessions(account);"
        "CREATE INDEX IF NOT EXISTS ix_approvals_status ON approvals(status, created_at);"
        "CREATE TABLE IF NOT EXISTS ingested_files(id TEXT PRIMARY KEY, case_id TEXT, name TEXT, mime TEXT, size INTEGER, sha256 TEXT, path TEXT, kind TEXT, title TEXT, summary TEXT, extracted_text TEXT, meta_json TEXT, linked_module TEXT, linked_id TEXT, status TEXT, error TEXT, created_at TEXT);"
        "CREATE INDEX IF NOT EXISTS ix_ingested_case ON ingested_files(case_id);"
        "CREATE INDEX IF NOT EXISTS ix_ingested_sha ON ingested_files(sha256);"
        "CREATE INDEX IF NOT EXISTS ix_cases_status ON cases(status);"
        "CREATE INDEX IF NOT EXISTS ix_evidence_case ON evidence(case_id);"
        "CREATE INDEX IF NOT EXISTS ix_deadlines_due ON deadlines(due_at);"
        "CREATE INDEX IF NOT EXISTS ix_audit_at ON audit_events(at);"
        "CREATE INDEX IF NOT EXISTS ix_custody_ev ON evidence_custody(evidence_id);"
        "CREATE INDEX IF NOT EXISTS ix_case_events_case ON case_events(case_id);"
        "CREATE INDEX IF NOT EXISTS ix_doc_events_doc ON document_events(document_id);"
        "CREATE INDEX IF NOT EXISTS ix_deadline_events_dl ON deadline_events(deadline_id);";
    if (S.exec(g_db, schema, NULL, NULL, NULL) != SQLITE_OK) { DbUnlock(); return 0; }
    DB_BOOTLOG("d3 schema ok");
    /* 旧库补列（失败表示列已存在，可忽略） */
    S.exec(g_db, "ALTER TABLE evidence_custody ADD COLUMN prev_hash TEXT", NULL, NULL, NULL);
    S.exec(g_db, "ALTER TABLE users ADD COLUMN must_change_pwd INTEGER DEFAULT 0", NULL, NULL, NULL);
    /* RBAC 迁移：旧 users 表扩展角色/显示名/禁用/时间戳列（username 沿用 account，
     * password_hash 沿用 salt+hash 的 PBKDF2-SHA256 加盐存储） */
    S.exec(g_db, "ALTER TABLE users ADD COLUMN role TEXT DEFAULT 'admin'", NULL, NULL, NULL);
    S.exec(g_db, "ALTER TABLE users ADD COLUMN display_name TEXT DEFAULT ''", NULL, NULL, NULL);
    S.exec(g_db, "ALTER TABLE users ADD COLUMN disabled INTEGER DEFAULT 0", NULL, NULL, NULL);
    S.exec(g_db, "ALTER TABLE users ADD COLUMN created_at TEXT", NULL, NULL, NULL);
    S.exec(g_db, "ALTER TABLE users ADD COLUMN updated_at TEXT", NULL, NULL, NULL);
    S.exec(g_db, "UPDATE users SET role='admin' WHERE role IS NULL OR trim(role)='' OR lower(role)='admin'", NULL, NULL, NULL);
    S.exec(g_db, "UPDATE users SET role='operator' WHERE lower(role)='operator'", NULL, NULL, NULL);
    S.exec(g_db, "UPDATE users SET role='viewer' WHERE role IS NULL OR trim(role)='' OR lower(role)='viewer'", NULL, NULL, NULL);
    S.exec(g_db, "UPDATE users SET display_name=COALESCE(NULLIF(display_name,''),NULLIF(name,''),account) WHERE COALESCE(display_name,'')=''", NULL, NULL, NULL);
    S.exec(g_db, "UPDATE users SET created_at=COALESCE(NULLIF(created_at,''),datetime('now','localtime')), updated_at=COALESCE(NULLIF(updated_at,''),datetime('now','localtime')) WHERE created_at IS NULL OR created_at=''", NULL, NULL, NULL);
    DB_BOOTLOG("d4 alters ok");
    /* 结构版本迁移：0 -> 1，升级前自动备份，失败回滚并拒绝继续打开 */
    DB_BOOTLOG("d5 before DbMigrate");
    if (!DbMigrate()) {
        if (g_db) { S.close(g_db); g_db = NULL; }
        DbUnlock();
        return 0;
    }
    BackfillCustody();
    DB_BOOTLOG("d6 after BackfillCustody");

    /* 首次启动：sync_token 为空则生成随机 32 hex 令牌；已有非空值保持不变 */
    {
        char* curTok = DbScalar("SELECT v FROM app_settings WHERE k='sync_token'", NULL, 0);
        if (!curTok || !curTok[0]) {
            char tok[64] = {0};
            snprintf(tok, sizeof(tok), "%s", XZ_DEF_SYNC_TOKEN);
            if (!tok[0]) RandomHex(16, tok, sizeof(tok));
            const char* tps[2] = { "sync_token", tok };
            DbRun("INSERT INTO app_settings(k,v) VALUES(?,?) ON CONFLICT(k) DO UPDATE SET v=excluded.v", tps, 2);
        }
        free(curTok);
    }

    int users = DbInt("SELECT COUNT(*) FROM users", NULL, 0);
    if (users == 0) {
        char salt[33], hash[65]; RandomHex(16, salt, sizeof(salt));
        DB_BOOTLOG("d7 before Pbkdf2Hex 120k");
        Pbkdf2Hex("Admin@123456", salt, 120000, hash);
        DB_BOOTLOG("d8 after Pbkdf2Hex");
        char id[64]; NewId("user", id, sizeof(id));
        char now[32]; NowStr(now, (int)sizeof(now));
        const char* ps5[7] = { id, "admin", "系统管理员", salt, hash, now, now };
        DbRun("INSERT INTO users(id,account,name,salt,hash,roles,must_change_pwd,role,display_name,disabled,created_at,updated_at) VALUES(?,?,?,?,?,'ADMIN',1,'admin','系统管理员',0,?,?)", ps5, 7);
        const char* ps2[1] = { "ADMIN" };
        DbRun("UPDATE users SET roles='ADMIN' WHERE account='admin'", ps2, 1); // roles fixed
    } else {
        /* 默认 admin 账号保持 role=admin 且未被误禁用（若之前为旧版无 role 列） */
        S.exec(g_db, "UPDATE users SET role='admin' WHERE account='admin' AND (role IS NULL OR role='' OR lower(role)='admin')", NULL, NULL, NULL);
    }
    int agents = DbInt("SELECT COUNT(*) FROM agents", NULL, 0);
    if (agents < 18) {
        DbRun("DELETE FROM agents", NULL, 0);
        const char* defs[18][3] = {
            {"intake","接处警 Agent","警情结构、重复合并、分级"},
            {"filing","受立案 Agent","罪名/管辖候选、文书草稿"},
            {"intelligence","情报 Agent","关系图、轨迹、串并"},
            {"portrait","画像 Agent","特征槽位、候选"},
            {"scene","勘查 Agent","清单、物证提取建议"},
            {"reconstruction","重建 Agent","3DGS 任务与证据卡片"},
            {"video","视频 Agent","结构化检索、轨迹"},
            {"cyber","电子数据 Agent","数据摘要、检查笔录"},
            {"interrogation","审讯 Agent","矛盾点、追问建议"},
            {"evidence","证据 Agent","缺口、合法性、补正"},
            {"finance","资金 Agent","穿透、可疑交易"},
            {"property","财物 Agent","到期、处置建议"},
            {"deadline","期限 Agent","节点、预警、拦截"},
            {"document","文书 Agent","草稿、六项校验"},
            {"dossier","组卷 Agent","三卷、缺件、移送"},
            {"supervision","监督 Agent","评查、整改"},
            {"command","指挥 Agent","派发、资源建议"},
            {"training","培训 Agent","复盘、训练计划"}
        };
        for (int i = 0; i < 18; i++) {
            const char* ps[3] = { defs[i][0], defs[i][1], defs[i][2] };
            DbRun("INSERT INTO agents(code,name,role) VALUES(?,?,?)", ps, 3);
        }
    }
    DbRun("INSERT OR REPLACE INTO settings(key,value) VALUES('version','1.0-c')", NULL, 0);
    XzMigrateLegacyPaths();
    DB_BOOTLOG("d9 before unlock");
    DbUnlock();
    return 1;
}

void DbClose(void) { DbLock(); if (g_db) { S.close(g_db); g_db = NULL; } DbUnlock(); }

int VerifyLogin(const char* account, const char* password) {
    DbLock();
    char* salt = DbScalar2("SELECT salt FROM users WHERE account=?", account, NULL);
    char* hash = DbScalar2("SELECT hash FROM users WHERE account=?", account, NULL);
    char* dis = DbScalar2("SELECT COALESCE(disabled,0) FROM users WHERE account=?", account, NULL);
    DbUnlock();
    if (!salt || !hash) { free(salt); free(hash); free(dis); return 0; }
    if (dis && dis[0] && strcmp(dis, "0") != 0) { free(salt); free(hash); free(dis); return 0; }
    char calc[65]; Pbkdf2Hex(password, salt, 120000, calc);
    int ok = _stricmp(calc, hash) == 0;
    free(salt); free(hash); free(dis); return ok;
}

void UserRoleNorm(const char* in, char* out, int cap) {
    char buf[32] = "";
    if (!out || cap <= 0) return;
    if (in) _snprintf(buf, sizeof(buf), "%s", in);
    buf[sizeof(buf) - 1] = 0;
    for (char* p = buf; *p; p++) if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
    if (!strcmp(buf, "admin")) _snprintf(out, (size_t)cap, "admin");
    else if (!strcmp(buf, "operator")) _snprintf(out, (size_t)cap, "operator");
    else if (!strcmp(buf, "viewer")) _snprintf(out, (size_t)cap, "viewer");
    else _snprintf(out, (size_t)cap, "viewer");
}

int UserRoleValid(const char* role) {
    if (!role || !role[0]) return 0;
    if (_stricmp(role, "admin") == 0 || _stricmp(role, "operator") == 0 || _stricmp(role, "viewer") == 0) return 1;
    return 0;
}

int UserGet(const char* account, char* role, int rcap, char* display, int dcap, int* disabled) {
    if (role && rcap > 0) role[0] = 0;
    if (display && dcap > 0) display[0] = 0;
    if (disabled) *disabled = 0;
    if (!account || !account[0]) return 0;
    DbLock();
    char* r = DbScalar2("SELECT COALESCE(role,'') FROM users WHERE account=?", account, NULL);
    char* d = DbScalar2("SELECT COALESCE(NULLIF(display_name,''),NULLIF(name,''),account) FROM users WHERE account=?", account, NULL);
    char* dis = DbScalar2("SELECT COALESCE(disabled,0) FROM users WHERE account=?", account, NULL);
    DbUnlock();
    if (!r && !d && !dis) return 0;
    int exists = (r != NULL) || (d != NULL);
    if (role && rcap > 0) {
        if (r && r[0]) UserRoleNorm(r, role, rcap);
        else if (exists) _snprintf(role, (size_t)rcap, "admin");
    }
    if (display && dcap > 0 && d) _snprintf(display, (size_t)dcap, "%s", d);
    if (disabled && dis) *disabled = (strcmp(dis, "0") != 0) ? 1 : 0;
    free(r); free(d); free(dis);
    return exists ? 1 : 0;
}

int UserSetPassword(const char* account, const char* newp) {
    if (!account || !account[0] || !newp || !newp[0]) return 0;
    char salt[33], hash[65], at[32];
    DbPasswordHash(newp, salt, (int)sizeof(salt), hash, (int)sizeof(hash));
    NowStr(at, (int)sizeof(at));
    const char* ps[4] = { salt, hash, at, account };
    return DbRun("UPDATE users SET salt=?, hash=?, must_change_pwd=0, updated_at=? WHERE account=?", ps, 4);
}

int AuthSessionCreate(const char* account, const char* role, const char* display,
                      char* tok, int tcap, char* exp, int ecap) {
    char t[65], now[32], expb[32], rn[16];
    time_t et;
    struct tm tmv;
    if (tok && tcap > 0) tok[0] = 0;
    if (exp && ecap > 0) exp[0] = 0;
    if (!account || !account[0]) return 0;
    RandomHex(24, t, (int)sizeof(t)); /* 48 hex 字符 */
    NowStr(now, (int)sizeof(now));
    et = time(NULL) + 12 * 3600;
    localtime_s(&tmv, &et);
    strftime(expb, sizeof(expb), "%Y-%m-%d %H:%M:%S", &tmv);
    UserRoleNorm(role, rn, (int)sizeof(rn));
    DbRun("CREATE TABLE IF NOT EXISTS auth_sessions(token TEXT PRIMARY KEY, account TEXT, role TEXT, display_name TEXT, created_at TEXT, expires_at TEXT, last_seen_at TEXT)", NULL, 0);
    {
        const char* ps[7] = { t, account, rn, display ? display : "", now, expb, now };
        if (!DbRun("INSERT INTO auth_sessions(token,account,role,display_name,created_at,expires_at,last_seen_at) VALUES(?,?,?,?,?,?,?)", ps, 7))
            return 0;
    }
    if (tok && tcap > 0) _snprintf(tok, (size_t)tcap, "%s", t);
    if (exp && ecap > 0) _snprintf(exp, (size_t)ecap, "%s", expb);
    return 1;
}

int AuthSessionCheck(const char* token, char* account, int acap, char* role, int rcap) {
    if (account && acap > 0) account[0] = 0;
    if (role && rcap > 0) role[0] = 0;
    if (!token || !token[0]) return 0;
    {
        char now[32];
        char a[128] = "", r[32] = "", dbexp[32] = "";
        int ok = 0;
        NowStr(now, (int)sizeof(now));
        DbLock();
        if (g_db) {
            {
                sqlite3_stmt* st = NULL;
                if (S.prepare_v2(g_db, "SELECT account, role, expires_at FROM auth_sessions WHERE token=?", -1, &st, NULL) == SQLITE_OK) {
                    S.bind_text(st, 1, token, -1, SQLITE_TRANSIENT);
                    if (S.step(st) == SQLITE_ROW) {
                        const char* va = (const char*)S.column_text(st, 0);
                        const char* vr = (const char*)S.column_text(st, 1);
                        const char* ve = (const char*)S.column_text(st, 2);
                        if (va) _snprintf(a, sizeof(a), "%s", va);
                        if (vr) _snprintf(r, sizeof(r), "%s", vr);
                        if (ve) _snprintf(dbexp, sizeof(dbexp), "%s", ve);
                        if (a[0] && dbexp[0] && strcmp(dbexp, now) > 0) ok = 1;
                    }
                    S.finalize(st);
                }
            }
        }
        DbUnlock();
        if (!ok) return 0;
        {
            const char* ps[2] = { now, token };
            DbRun("UPDATE auth_sessions SET last_seen_at=? WHERE token=?", ps, 2);
        }
        if (account && acap > 0) _snprintf(account, (size_t)acap, "%s", a);
        if (role && rcap > 0) UserRoleNorm(r, role, rcap);
        return 1;
    }
}

int AuthSessionDelete(const char* token) {
    if (!token || !token[0]) return 0;
    const char* ps[1] = { token };
    return DbRun("DELETE FROM auth_sessions WHERE token=?", ps, 1);
}

int AuthSessionDeleteByAccount(const char* account) {
    if (!account || !account[0]) return 0;
    const char* ps[1] = { account };
    return DbRun("DELETE FROM auth_sessions WHERE account=?", ps, 1);
}

int ChangePassword(const char* account, const char* oldp, const char* newp) {
    if (!VerifyLogin(account, oldp)) return 0;
    char salt[33], hash[65]; RandomHex(16, salt, sizeof(salt));
    Pbkdf2Hex(newp, salt, 120000, hash);
    const char* ps[3] = { salt, hash, account };
    return DbRun("UPDATE users SET salt=?, hash=?, must_change_pwd=0 WHERE account=?", ps, 3);
}

int UserMustChangePwd(const char* account) {
    if (!account || !account[0]) return 0;
    const char* ps[1] = { account };
    return DbInt("SELECT COALESCE(must_change_pwd,0) FROM users WHERE account=?", ps, 1) ? 1 : 0;
}

/* 恒定时间字符串比较（先比较长度，仍遍历最大长度） */
static int CtStrEq(const char* a, const char* b) {
    if (!a) a = "";
    if (!b) b = "";
    size_t la = strlen(a), lb = strlen(b);
    size_t n = la > lb ? la : lb;
    unsigned int diff = (unsigned int)(la ^ lb);
    for (size_t i = 0; i < n; i++) {
        unsigned char ca = i < la ? (unsigned char)a[i] : 0;
        unsigned char cb = i < lb ? (unsigned char)b[i] : 0;
        diff |= (unsigned int)(ca ^ cb);
    }
    return diff == 0;
}

int SyncTokenCheck(const char* hdr_token, int loopback) {
    char token[256] = {0};
    int ready = 0;
    (void)loopback; /* 回环不再免令牌：除 /ping 外所有接口一律要求有效 X-Sync-Token */
    DbLock();
    if (g_db) {
        char* v = DbScalar("SELECT v FROM app_settings WHERE k='sync_token'", NULL, 0);
        if (v) {
            _snprintf(token, sizeof(token), "%s", v);
            free(v);
        }
        ready = 1;
    }
    DbUnlock();
    if (!ready) return 0;
    token[sizeof(token) - 1] = 0;
    if (!token[0]) return 0;                   /* 未配置令牌：拒绝（异常状态，不放行） */
    if (!hdr_token || !hdr_token[0]) return 0;
    return CtStrEq(token, hdr_token) ? 1 : 0;
}

int Audit(const char* actor, const char* action, const char* resource, const char* id, const char* detail) {
    char at[32]; NowStr(at, sizeof(at));
    int ok = 1, own = 0;
    DbLock();
    if (!g_db) { DbUnlock(); return 0; }
    /* 调用方已在事务中时直接加入当前事务，绝不自行 BEGIN/ROLLBACK 破坏调用方事务 */
    own = (sqlite3_get_autocommit(g_db) != 0);
    if (own) ok = (S.exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) == SQLITE_OK);
    char* prev = NULL;
    if (ok) {
        prev = DbScalar("SELECT hash FROM audit_events ORDER BY seq DESC LIMIT 1", NULL, 0);
        if (!prev || !prev[0]) { free(prev); prev = _strdup("GENESIS"); }
    }
    if (ok) {
        /* 同一事务内读取上一条 hash 与下一 seq，使用实际写入的 seq 计算 hash */
        int seq = DbInt("SELECT COALESCE(MAX(seq),0)+1 FROM audit_events", NULL, 0);
        char canon[4096];
        _snprintf(canon, sizeof(canon), "%s|%d|%s|%s|%s|%s|%s|%s", prev, seq, actor ? actor : "", action ? action : "",
                  resource ? resource : "", id ? id : "", at, detail ? detail : "");
        canon[sizeof(canon) - 1] = 0;
        char hash[65]; Sha256Hex(canon, hash);
        char seqs[32]; _snprintf(seqs, sizeof(seqs), "%d", seq);
        const char* ps[9] = { seqs, actor ? actor : "", action ? action : "", resource ? resource : "",
                              id ? id : "", at, prev, hash, detail ? detail : "" };
        ok = DbRun("INSERT INTO audit_events(seq,actor,action,resource,resource_id,at,prev_hash,hash,detail) VALUES(?,?,?,?,?,?,?,?,?)", ps, 9);
    }
    if (own) {
        if (ok) ok = (S.exec(g_db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK);
        if (!ok) S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
    }
    free(prev);
    DbUnlock();
    return ok;
}

int AuditVerify(char* out, int cap) {
    DbLock();
    sqlite3_stmt* st = NULL;
    if (!g_db || S.prepare_v2(g_db, "SELECT seq,actor,action,resource,resource_id,at,prev_hash,hash,detail FROM audit_events ORDER BY seq", -1, &st, NULL) != SQLITE_OK) {
        DbUnlock();
        _snprintf(out, cap, "哈希链读取失败");
        return 0;
    }
    char prev[65] = "GENESIS"; int count = 0; int ok = 1; int broken = 0;
    while (S.step(st) == SQLITE_ROW) {
        int seq = S.column_int(st, 0);
        const char* actor = (const char*)S.column_text(st, 1);
        const char* action = (const char*)S.column_text(st, 2);
        const char* res = (const char*)S.column_text(st, 3);
        const char* rid = (const char*)S.column_text(st, 4);
        const char* at = (const char*)S.column_text(st, 5);
        const char* ph = (const char*)S.column_text(st, 6);
        const char* h = (const char*)S.column_text(st, 7);
        const char* detail = (const char*)S.column_text(st, 8);
        char canon[4096];
        _snprintf(canon, sizeof(canon), "%s|%d|%s|%s|%s|%s|%s|%s", prev, seq, actor ? actor : "", action ? action : "", res ? res : "", rid ? rid : "", at ? at : "", detail ? detail : "");
        canon[sizeof(canon) - 1] = 0;
        char calc[65]; Sha256Hex(canon, calc);
        if (!ph || !h || _stricmp(ph, prev) != 0 || _stricmp(h, calc) != 0) { ok = 0; broken = seq; break; }
        _snprintf(prev, sizeof(prev), "%s", h ? h : "");
        count++;
    }
    S.finalize(st);
    DbUnlock();
    _snprintf(out, cap, ok ? "哈希链完整（%d 条）" : "哈希链断裂于 seq %d", ok ? count : broken);
    return ok;
}

/* ---- 审计哈希链修复（历史断档：按现有 seq 升序重新串联 prev_hash/hash） ---- */
typedef struct {
    int seq;
    char* actor;
    char* action;
    char* resource;
    char* rid;
    char* at;
    char* prev;
    char* hash;
    char* detail;
} AuditRepairRow;

static char* AuditRepairDup(const char* s) { return _strdup(s ? s : ""); }

static void AuditRepairRowsFree(AuditRepairRow* rows, int n) {
    int i;
    if (!rows) return;
    for (i = 0; i < n; i++) {
        free(rows[i].actor); free(rows[i].action); free(rows[i].resource);
        free(rows[i].rid); free(rows[i].at); free(rows[i].prev);
        free(rows[i].hash); free(rows[i].detail);
    }
    free(rows);
}

static char* AuditRepairReportJson(int ok, int beforeOk, const char* beforeMsg,
                                   int afterOk, const char* afterMsg,
                                   int checked, int updated, int gaps,
                                   const char* repairedAt, const char* repairId,
                                   const char* message) {
    cJSON* o = cJSON_CreateObject();
    cJSON* b;
    cJSON* a;
    char* s;
    if (!o) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    cJSON_AddBoolToObject(o, "ok", ok ? 1 : 0);
    b = cJSON_CreateObject();
    cJSON_AddBoolToObject(b, "verify_ok", beforeOk ? 1 : 0);
    cJSON_AddStringToObject(b, "message", beforeMsg ? beforeMsg : "");
    cJSON_AddItemToObject(o, "before", b);
    a = cJSON_CreateObject();
    cJSON_AddBoolToObject(a, "verify_ok", afterOk ? 1 : 0);
    cJSON_AddStringToObject(a, "message", afterMsg ? afterMsg : "");
    cJSON_AddItemToObject(o, "after", a);
    cJSON_AddNumberToObject(o, "updated_rows", updated);
    cJSON_AddNumberToObject(o, "checked_rows", checked);
    cJSON_AddNumberToObject(o, "gaps", gaps);
    cJSON_AddStringToObject(o, "repaired_at", repairedAt ? repairedAt : "");
    if (repairId && repairId[0]) cJSON_AddStringToObject(o, "repair_id", repairId);
    if (message && message[0]) cJSON_AddStringToObject(o, "message", message);
    s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s ? s : _strdup("{\"ok\":false,\"message\":\"序列化失败\"}");
}

/* 在 DbLock + BEGIN IMMEDIATE 事务内按 seq 升序重算 audit_events 的 prev_hash/hash，
 * 使用与 Audit()/AuditVerify() 完全相同的 canonical 格式与 4096 截断规则；
 * 仅当 prev_hash/hash 与原值不同才 UPDATE；缺失的 seq 不重排（保留原 seq）；
 * 修复记录写入独立表 audit_repairs（不向 audit_events 追加，保持条数不变）以确保原子性；
 * 任何失败整体 ROLLBACK。返回 1 成功且 after 校验通过。 */
int AuditRepairChain(char** report_json) {
    char beforeMsg[512] = "", afterMsg[512] = "";
    int beforeOk = 0, afterOk = 0, checked = 0, updated = 0, gaps = 0;
    int fail = 0;
    char errMsg[384] = "";
    char repairedAt[32] = "", repairId[64] = "";
    AuditRepairRow* rows = NULL;
    int nrows = 0, cap = 0, i;
    if (report_json) *report_json = NULL;
    DbLock();
    if (!g_db) {
        DbUnlock();
        if (report_json)
            *report_json = AuditRepairReportJson(0, 0, "", 0, "", 0, 0, 0, "", "", "数据库未打开");
        return 0;
    }
    S.exec(g_db,
        "CREATE TABLE IF NOT EXISTS audit_repairs(id TEXT PRIMARY KEY, repaired_at TEXT, actor TEXT, "
        "checked INTEGER, changed INTEGER, before_message TEXT, after_message TEXT, detail TEXT)",
        NULL, NULL, NULL);
    /* 修复前校验（持锁内，反映真实断档点） */
    beforeOk = AuditVerify(beforeMsg, (int)sizeof(beforeMsg));

    if (S.exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
        fail = 1;
        _snprintf(errMsg, sizeof(errMsg), "无法开始事务：%s",
                  (S.errmsg && g_db) ? S.errmsg(g_db) : "database busy");
        errMsg[sizeof(errMsg) - 1] = 0;
    }
    if (!fail) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT seq,actor,action,resource,resource_id,at,prev_hash,hash,detail "
                "FROM audit_events ORDER BY seq", -1, &st, NULL) != SQLITE_OK) {
            fail = 1;
            _snprintf(errMsg, sizeof(errMsg), "读取审计链失败：%s",
                      S.errmsg ? S.errmsg(g_db) : "prepare failed");
            errMsg[sizeof(errMsg) - 1] = 0;
        } else {
            while (S.step(st) == SQLITE_ROW) {
                if (nrows >= cap) {
                    int nc = cap ? cap * 2 : 256;
                    AuditRepairRow* nr = (AuditRepairRow*)realloc(rows, (size_t)nc * sizeof(AuditRepairRow));
                    if (!nr) {
                        fail = 1;
                        _snprintf(errMsg, sizeof(errMsg), "内存不足（读取审计记录）");
                        errMsg[sizeof(errMsg) - 1] = 0;
                        break;
                    }
                    rows = nr;
                    cap = nc;
                }
                memset(&rows[nrows], 0, sizeof(AuditRepairRow));
                rows[nrows].seq = S.column_int(st, 0);
                rows[nrows].actor = AuditRepairDup((const char*)S.column_text(st, 1));
                rows[nrows].action = AuditRepairDup((const char*)S.column_text(st, 2));
                rows[nrows].resource = AuditRepairDup((const char*)S.column_text(st, 3));
                rows[nrows].rid = AuditRepairDup((const char*)S.column_text(st, 4));
                rows[nrows].at = AuditRepairDup((const char*)S.column_text(st, 5));
                rows[nrows].prev = AuditRepairDup((const char*)S.column_text(st, 6));
                rows[nrows].hash = AuditRepairDup((const char*)S.column_text(st, 7));
                rows[nrows].detail = AuditRepairDup((const char*)S.column_text(st, 8));
                nrows++;
            }
            S.finalize(st);
        }
    }
    checked = nrows;

    if (!fail) {
        char prev[65];
        int lastSeq = -1;
        strcpy(prev, "GENESIS");
        for (i = 0; i < nrows; i++) {
            char canon[4096];
            char newHash[65];
            if (lastSeq >= 0 && rows[i].seq > lastSeq + 1) gaps += rows[i].seq - lastSeq - 1;
            lastSeq = rows[i].seq;
            _snprintf(canon, sizeof(canon), "%s|%d|%s|%s|%s|%s|%s|%s",
                      prev, rows[i].seq, rows[i].actor, rows[i].action, rows[i].resource,
                      rows[i].rid, rows[i].at, rows[i].detail);
            canon[sizeof(canon) - 1] = 0;
            Sha256Hex(canon, newHash);
            if (strcmp(rows[i].prev, prev) != 0 || strcmp(rows[i].hash, newHash) != 0) {
                char seqs[32];
                const char* ps[3];
                _snprintf(seqs, sizeof(seqs), "%d", rows[i].seq);
                seqs[sizeof(seqs) - 1] = 0;
                ps[0] = prev;
                ps[1] = newHash;
                ps[2] = seqs;
                if (!DbRun("UPDATE audit_events SET prev_hash=?,hash=? WHERE seq=?", ps, 3)) {
                    fail = 1;
                    _snprintf(errMsg, sizeof(errMsg), "更新 seq %d 失败", rows[i].seq);
                    errMsg[sizeof(errMsg) - 1] = 0;
                    break;
                }
                updated++;
            }
            _snprintf(prev, sizeof(prev), "%s", newHash);
            prev[sizeof(prev) - 1] = 0;
        }
    }

    if (!fail) {
        /* 事务内校验修复结果；不通过则回滚 */
        afterOk = AuditVerify(afterMsg, (int)sizeof(afterMsg));
        if (!afterOk) {
            fail = 1;
            _snprintf(errMsg, sizeof(errMsg), "修复后校验仍未通过：%s", afterMsg);
            errMsg[sizeof(errMsg) - 1] = 0;
        }
    }
    if (!fail) {
        char checkedS[32], changedS[32], detail[256];
        const char* ps[8];
        NowStr(repairedAt, sizeof(repairedAt));
        NewId("ar", repairId, sizeof(repairId));
        _snprintf(checkedS, sizeof(checkedS), "%d", checked);
        _snprintf(changedS, sizeof(changedS), "%d", updated);
        _snprintf(detail, sizeof(detail), "gaps=%d before_ok=%d after_ok=%d before=%s",
                  gaps, beforeOk, afterOk, beforeMsg);
        checkedS[sizeof(checkedS) - 1] = 0;
        changedS[sizeof(changedS) - 1] = 0;
        detail[sizeof(detail) - 1] = 0;
        ps[0] = repairId; ps[1] = repairedAt; ps[2] = "system";
        ps[3] = checkedS; ps[4] = changedS; ps[5] = beforeMsg; ps[6] = afterMsg; ps[7] = detail;
        if (!DbRun("INSERT INTO audit_repairs(id,repaired_at,actor,checked,changed,"
                   "before_message,after_message,detail) VALUES(?,?,?,?,?,?,?,?)", ps, 8)) {
            fail = 1;
            _snprintf(errMsg, sizeof(errMsg), "写入修复记录失败：%s",
                      S.errmsg ? S.errmsg(g_db) : "insert failed");
            errMsg[sizeof(errMsg) - 1] = 0;
        }
    }
    if (!fail && S.exec(g_db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
        fail = 1;
        _snprintf(errMsg, sizeof(errMsg), "事务提交失败：%s",
                  S.errmsg ? S.errmsg(g_db) : "commit failed");
        errMsg[sizeof(errMsg) - 1] = 0;
    }
    if (fail) {
        S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
        updated = 0;
        afterOk = 0;
        afterMsg[0] = 0;
        repairedAt[0] = 0;
        repairId[0] = 0;
    } else {
        /* 提交后再次校验作为权威 after 结果 */
        afterOk = AuditVerify(afterMsg, (int)sizeof(afterMsg));
    }
    AuditRepairRowsFree(rows, nrows);
    DbUnlock();
    if (report_json)
        *report_json = AuditRepairReportJson((!fail && afterOk) ? 1 : 0, beforeOk, beforeMsg,
                                             afterOk, afterMsg, checked, updated, gaps,
                                             repairedAt, repairId,
                                             fail ? (errMsg[0] ? errMsg : "修复失败") : "");
    return (!fail && afterOk) ? 1 : 0;
}

char* ProtectHex(const char* plain) {
    DATA_BLOB in, out;
    char* hex;
    if (!plain) return NULL;
    in.pbData = (BYTE*)plain; in.cbData = (DWORD)strlen(plain);
    out.pbData = NULL; out.cbData = 0;
    if (!CryptProtectData(&in, L"XizhaoPII", NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &out)) return NULL;
    hex = (char*)malloc((size_t)out.cbData * 2 + 1);
    if (!hex) { if (out.pbData) { SecureZeroMemory(out.pbData, out.cbData); LocalFree(out.pbData); } return NULL; }
    Hex(out.pbData, (int)out.cbData, hex);
    if (out.pbData) { SecureZeroMemory(out.pbData, out.cbData); LocalFree(out.pbData); }
    return hex;
}
/* 严格解析 DPAPI 十六进制密文：仅接受偶数长度且全部为十六进制字符的输入；
 * 解密失败、空输入、非法字符一律返回 NULL（不再回退为空串）。 */
char* UnprotectHex(const char* hex) {
    size_t slen, n, i;
    BYTE* buf;
    DATA_BLOB in, out;
    char* s;
    if (!hex || !hex[0]) return NULL;
    slen = strlen(hex);
    if ((slen & 1) != 0) return NULL;
    for (i = 0; i < slen; i++) {
        char c = hex[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return NULL;
    }
    n = slen / 2;
    if (n == 0 || n > 64 * 1024) return NULL;
    buf = (BYTE*)malloc(n);
    if (!buf) return NULL;
    for (i = 0; i < n; i++) {
        unsigned hi = (unsigned)(hex[i * 2] >= '0' && hex[i * 2] <= '9' ? hex[i * 2] - '0' :
                                 (hex[i * 2] | 32) - 'a' + 10);
        unsigned lo = (unsigned)(hex[i * 2 + 1] >= '0' && hex[i * 2 + 1] <= '9' ? hex[i * 2 + 1] - '0' :
                                 (hex[i * 2 + 1] | 32) - 'a' + 10);
        buf[i] = (BYTE)((hi << 4) | lo);
    }
    in.pbData = buf; in.cbData = (DWORD)n;
    out.pbData = NULL; out.cbData = 0;
    if (!CryptUnprotectData(&in, NULL, NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        SecureZeroMemory(buf, n); free(buf);
        return NULL;
    }
    s = (char*)malloc((size_t)out.cbData + 1);
    if (!s) {
        if (out.pbData) { SecureZeroMemory(out.pbData, out.cbData); LocalFree(out.pbData); }
        SecureZeroMemory(buf, n); free(buf);
        return NULL;
    }
    if (out.cbData) memcpy(s, out.pbData, out.cbData);
    s[out.cbData] = 0;
    if (out.pbData) { SecureZeroMemory(out.pbData, out.cbData); LocalFree(out.pbData); }
    SecureZeroMemory(buf, n); free(buf);
    return s;
}

/* ---- Agent 行动账本检查点记录（供 agents.c 与 system_api.c 共用；db.c 被安全测试独立链接） ---- */

static void DbJCopy(char* d, int cap, const char* s) {
    if (!d || cap <= 0) return;
    _snprintf(d, (size_t)cap, "%s", s ? s : "");
    d[cap - 1] = 0;
}

static const char* DbJStr(cJSON* o, const char* key) {
    cJSON* it;
    if (!o) return "";
    it = cJSON_GetObjectItemCaseSensitive(o, key);
    return (it && cJSON_IsString(it) && it->valuestring) ? it->valuestring : "";
}

void SystemCheckpointEnsureTables(void) {
    if (!g_db) return;
    DbRun("CREATE TABLE IF NOT EXISTS agent_checkpoints("
          "id TEXT PRIMARY KEY, run_id TEXT, step_key TEXT, scope TEXT, "
          "target_table TEXT, target_id TEXT, before_json TEXT, undo_spec TEXT, created_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_agent_checkpoints_run ON agent_checkpoints(run_id)", NULL, 0);
}

typedef struct {
    const char* tool;      /* snake 名 */
    const char* action;    /* dotted 名（ToolToAction 直接透传时） */
    const char* table;
    const char* cols[3];
    int ncols;
} SysCkptTool;

static const SysCkptTool g_ckptTools[] = {
    { "case_transition", "case.transition", "cases", { "status", NULL, NULL }, 1 },
    { "evidence_transition", "evidence.transition", "evidence", { "status", NULL, NULL }, 1 },
    { "document_transition", "document.transition", "documents", { "status", "seal_hash", NULL }, 2 },
    { "property_transition", "property.transition", "properties", { "status", NULL, NULL }, 1 },
    { "complete_deadline", "deadline.done", "deadlines", { "status", "due_at", NULL }, 2 },
    { "extend_deadline", "deadline.extend", "deadlines", { "status", "due_at", NULL }, 2 }
};

static const SysCkptTool* SysFindCkptTool(const char* tool) {
    if (!tool) return NULL;
    for (int i = 0; i < (int)(sizeof(g_ckptTools) / sizeof(g_ckptTools[0])); i++) {
        if ((g_ckptTools[i].tool && strcmp(tool, g_ckptTools[i].tool) == 0) ||
            (g_ckptTools[i].action && strcmp(tool, g_ckptTools[i].action) == 0))
            return &g_ckptTools[i];
    }
    return NULL;
}

static const char* SysGuessTable(const char* tool) {
    if (!tool) return "";
    if (!strcmp(tool, "create_case") || !strcmp(tool, "case_transition") || !strcmp(tool, "generate_dossier") ||
        !strcmp(tool, "case.create") || !strcmp(tool, "case.transition") || !strcmp(tool, "case.dossier")) return "cases";
    if (!strcmp(tool, "create_person") || !strcmp(tool, "link_person") ||
        !strcmp(tool, "person.create") || !strcmp(tool, "person.link")) return "persons";
    if (!strcmp(tool, "create_evidence") || !strcmp(tool, "evidence_transition") ||
        !strcmp(tool, "evidence.create") || !strcmp(tool, "evidence.transition")) return "evidence";
    if (!strcmp(tool, "create_measure") || !strcmp(tool, "measure.create")) return "measures";
    if (!strcmp(tool, "complete_deadline") || !strcmp(tool, "extend_deadline") ||
        !strcmp(tool, "deadline.done") || !strcmp(tool, "deadline.extend")) return "deadlines";
    if (!strcmp(tool, "create_property") || !strcmp(tool, "property_transition") ||
        !strcmp(tool, "property.create") || !strcmp(tool, "property.transition")) return "properties";
    if (!strcmp(tool, "draft_document") || !strcmp(tool, "document_transition") ||
        !strcmp(tool, "document.draft") || !strcmp(tool, "document.transition")) return "documents";
    if (!strcmp(tool, "create_meeting") || !strcmp(tool, "add_utterance") || !strcmp(tool, "generate_minutes") ||
        !strcmp(tool, "analyze_interrogation") || !strcmp(tool, "meeting.create") ||
        !strcmp(tool, "meeting.addUtterance") || !strcmp(tool, "meeting.minutes") ||
        !strcmp(tool, "interrogation.analyze")) return "meetings";
    if (!strcmp(tool, "update_scene_model") || !strcmp(tool, "scene.model.update")) return "scene_annotations";
    return "";
}

static int SysColString(cJSON* before, const char* col, char* out, int cap) {
    cJSON* it = before ? cJSON_GetObjectItemCaseSensitive(before, col) : NULL;
    if (!it) return 0;
    if (cJSON_IsString(it) && it->valuestring) { DbJCopy(out, cap, it->valuestring); return 1; }
    if (cJSON_IsNull(it)) { out[0] = 0; return 1; }
    if (cJSON_IsNumber(it)) { _snprintf(out, (size_t)cap, "%.15g", it->valuedouble); out[cap - 1] = 0; return 1; }
    if (cJSON_IsBool(it)) { DbJCopy(out, cap, cJSON_IsTrue(it) ? "1" : "0"); return 1; }
    return 0;
}

char* SystemCheckpointForProposal(const char* proposal_id, const char* case_id,
                                  const char* tool, const char* args_json) {
    cJSON* args = NULL;
    cJSON* undo = NULL;
    cJSON* before = NULL;
    char cid[96], at[32];
    char targetTable[64] = "", targetId[256] = "", beforeStr[1024] = "{}", undoStr[1024] = "{}";
    const SysCkptTool* def = NULL;
    int supported = 0;
    char reason[128] = "";
    if (!g_db || !proposal_id || !proposal_id[0]) return NULL;
    NewId("ckpt", cid, sizeof(cid));
    NowStr(at, sizeof(at));
    args = (args_json && args_json[0]) ? cJSON_Parse(args_json) : cJSON_CreateObject();
    if (!args || !cJSON_IsObject(args)) {
        if (args) cJSON_Delete(args);
        args = cJSON_CreateObject();
    }
    {
        const char* idv = args ? DbJStr(args, "id") : "";
        if (!idv[0] && args) idv = DbJStr(args, "case_id");
        if (!idv[0] && args) idv = DbJStr(args, "person_id");
        if (!idv[0] && args) idv = DbJStr(args, "meeting_id");
        DbJCopy(targetId, (int)sizeof(targetId), idv);
    }
    def = SysFindCkptTool(tool);
    if (def) {
        DbJCopy(targetTable, (int)sizeof(targetTable), def->table);
        supported = 1;
    } else {
        DbJCopy(targetTable, (int)sizeof(targetTable), SysGuessTable(tool));
        DbJCopy(reason, (int)sizeof(reason), "该操作类型不支持自动回滚（仅记录操作前状态用于审计）");
    }
    DbLock();
    if (!g_db) { DbUnlock(); if (args) cJSON_Delete(args); return NULL; }
    SystemCheckpointEnsureTables();
    if (def && supported) {
        if (!targetId[0]) {
            supported = 0;
            DbJCopy(reason, (int)sizeof(reason), "缺少目标记录 id，无法自动回滚");
            before = cJSON_CreateObject();
        } else {
            char sql[256];
            sqlite3_stmt* st = NULL;
            sqlite3_stmt* q = NULL;
            char sqlsel[256];
            if (def->ncols == 1)
                _snprintf(sqlsel, sizeof(sqlsel), "SELECT COALESCE(%s,'') FROM %s WHERE id=? LIMIT 1", def->cols[0], def->table);
            else if (def->ncols == 2)
                _snprintf(sqlsel, sizeof(sqlsel), "SELECT COALESCE(%s,''),COALESCE(%s,'') FROM %s WHERE id=? LIMIT 1", def->cols[0], def->cols[1], def->table);
            else
                _snprintf(sqlsel, sizeof(sqlsel), "SELECT COALESCE(%s,''),COALESCE(%s,''),COALESCE(%s,'') FROM %s WHERE id=? LIMIT 1", def->cols[0], def->cols[1], def->cols[2], def->table);
            sqlsel[sizeof(sqlsel) - 1] = 0;
            before = cJSON_CreateObject();
            if (S.prepare_v2(g_db, sqlsel, -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, targetId, -1, SQLITE_TRANSIENT);
                if (S.step(st) == SQLITE_ROW) {
                    for (int i = 0; i < def->ncols; i++) {
                        const char* v = (const char*)S.column_text(st, i);
                        cJSON_AddStringToObject(before, def->cols[i], v ? v : "");
                    }
                } else {
                    supported = 0;
                    DbJCopy(reason, (int)sizeof(reason), "执行前目标记录不存在，无法自动回滚");
                }
                S.finalize(st);
            } else {
                supported = 0;
                DbJCopy(reason, (int)sizeof(reason), "读取目标记录快照失败");
            }
            (void)sql; (void)q;
        }
    }
    if (!before) before = cJSON_CreateObject();
    undo = cJSON_CreateObject();
    cJSON_AddBoolToObject(undo, "supported", supported ? 1 : 0);
    cJSON_AddStringToObject(undo, "tool", tool ? tool : "");
    if (supported) {
        cJSON* colsArr = cJSON_CreateArray();
        cJSON_AddStringToObject(undo, "kind", "restore_columns");
        cJSON_AddStringToObject(undo, "table", targetTable);
        cJSON_AddStringToObject(undo, "id", targetId);
        for (int i = 0; i < def->ncols; i++) cJSON_AddItemToArray(colsArr, cJSON_CreateString(def->cols[i]));
        cJSON_AddItemToObject(undo, "columns", colsArr);
    } else {
        cJSON_AddStringToObject(undo, "reason", reason[0] ? reason : "不支持自动回滚");
        if (targetTable[0]) cJSON_AddStringToObject(undo, "table", targetTable);
        if (targetId[0]) cJSON_AddStringToObject(undo, "id", targetId);
    }
    {
        char* bj = cJSON_PrintUnformatted(before);
        char* uj = cJSON_PrintUnformatted(undo);
        if (bj) { DbJCopy(beforeStr, (int)sizeof(beforeStr), bj); free(bj); }
        if (uj) { DbJCopy(undoStr, (int)sizeof(undoStr), uj); free(uj); }
    }
    {
        const char* ps[9] = { cid, proposal_id, tool ? tool : "", case_id ? case_id : "",
                              targetTable, targetId, beforeStr, undoStr, at };
        int ok = DbRun("INSERT INTO agent_checkpoints(id,run_id,step_key,scope,target_table,target_id,before_json,undo_spec,created_at) "
                       "VALUES(?,?,?,?,?,?,?,?,?)", ps, 9);
        if (!ok) {
            DbUnlock();
            cJSON_Delete(before);
            cJSON_Delete(undo);
            cJSON_Delete(args);
            return NULL;
        }
    }
    DbUnlock();
    cJSON_Delete(before);
    cJSON_Delete(undo);
    cJSON_Delete(args);
    return _strdup(cid);
}


