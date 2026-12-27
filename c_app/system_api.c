#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <time.h>

#include "system_api.h"
#include "db.h"
#include "linkage.h"
#include "ai.h"
#include "path_guard.h"

#define SYS_APP_VERSION "1.0-c"

/* ================================================================== */
/* 基础小工具                                                          */
/* ================================================================== */

static void SysCopy(char* d, int cap, const char* s) {
    if (!d || cap <= 0) return;
    _snprintf(d, (size_t)cap, "%s", s ? s : "");
    d[cap - 1] = 0;
}

static const char* SysJStr(cJSON* o, const char* key) {
    cJSON* it;
    if (!o) return "";
    it = cJSON_GetObjectItemCaseSensitive(o, key);
    return (it && cJSON_IsString(it) && it->valuestring) ? it->valuestring : "";
}

static char* SysJsonDup(cJSON* o) {
    char* s = o ? cJSON_PrintUnformatted(o) : NULL;
    return s ? s : _strdup("{\"ok\":false,\"message\":\"序列化失败\"}");
}

static char* SysFail(int* http, int status, const char* code, const char* message) {
    cJSON* o = cJSON_CreateObject();
    char* s;
    if (http) *http = status;
    if (!o) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    cJSON_AddBoolToObject(o, "ok", 0);
    if (code && code[0]) cJSON_AddStringToObject(o, "code", code);
    cJSON_AddStringToObject(o, "message", message && message[0] ? message : "请求失败");
    s = SysJsonDup(o);
    cJSON_Delete(o);
    return s;
}

static void SysExeDirW(wchar_t* out, int cap) {
    if (!out || cap <= 0) return;
    out[0] = 0;
    GetModuleFileNameW(NULL, out, (DWORD)cap);
    out[cap - 1] = 0;
    {
        wchar_t* s = wcsrchr(out, L'\\');
        if (s) *s = 0;
    }
}

static void SysExportsDirW(wchar_t* out, int cap) {
    _snwprintf(out, (size_t)cap, L"%s\\exports", g_dataDir);
    out[cap - 1] = 0;
    CreateDirectoryW(out, NULL);
}

static int SysFileExistsW(const wchar_t* p) {
    if (!p || !p[0]) return 0;
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static ULONGLONG SysFileSizeW(const wchar_t* p) {
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!p || !GetFileAttributesExW(p, GetFileExInfoStandard, &fad)) return 0;
    return ((ULONGLONG)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
}

static void SysNowCompact(char* out, int cap) {
    time_t t = time(NULL);
    struct tm tmv;
    localtime_s(&tmv, &t);
    strftime(out, (size_t)cap, "%Y%m%d_%H%M%S", &tmv);
}

static int SysIsAbsPathW(const wchar_t* p) {
    if (!p || !p[0]) return 0;
    if (p[0] == L'\\' || p[0] == L'/') return 1;
    if (((p[0] >= L'A' && p[0] <= L'Z') || (p[0] >= L'a' && p[0] <= L'z')) && p[1] == L':') return 1;
    return 0;
}

static int SysHasDbExtW(const wchar_t* p) {
    size_t n = p ? wcslen(p) : 0;
    if (n < 3) return 0;
    return _wcsicmp(p + n - 3, L".db") == 0;
}

static int SysSha256FileW(const wchar_t* pathW, char out[65]) {
    HANDLE f = INVALID_HANDLE_VALUE;
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE h = NULL;
    unsigned char buf[65536];
    UCHAR hash[64];
    DWORD n = 0;
    int ok = 0;
    if (out) out[0] = 0;
    if (!pathW || !pathW[0]) return 0;
    f = CreateFileW(pathW, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) == 0) {
        if (BCryptCreateHash(alg, &h, NULL, 0, NULL, 0, 0) == 0) {
            while (ReadFile(f, buf, sizeof(buf), &n, NULL) && n > 0) {
                BCryptHashData(h, buf, n, 0);
            }
            if (BCryptFinishHash(h, hash, 32, 0) == 0) {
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
    }
    CloseHandle(f);
    return ok;
}

static int SysTableExists(const char* table) {
    const char* ps[1];
    if (!table || !table[0]) return 0;
    ps[0] = table;
    return DbInt("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name=?", ps, 1) > 0;
}

static int SysTableExistsLocked(const char* table) {
    sqlite3_stmt* st = NULL;
    int found = 0;
    if (!g_db || !table) return 0;
    if (S.prepare_v2(g_db, "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name=?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, table, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) found = S.column_int(st, 0) > 0;
        S.finalize(st);
    }
    return found;
}

static int SysCountTable(const char* table) {
    char sql[128];
    if (!table || !table[0] || !SysTableExists(table)) return 0;
    _snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM %s", table);
    sql[sizeof(sql) - 1] = 0;
    return DbInt(sql, NULL, 0);
}

static int SysLoadTableColsLocked(const char* table, char cols[][64], int maxCols) {
    sqlite3_stmt* st = NULL;
    char sql[160];
    int n = 0;
    if (!g_db || !table) return 0;
    _snprintf(sql, sizeof(sql), "PRAGMA table_info(%s)", table);
    sql[sizeof(sql) - 1] = 0;
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) return 0;
    while (S.step(st) == SQLITE_ROW && n < maxCols) {
        const char* nm = (const char*)S.column_text(st, 1);
        if (nm && nm[0]) {
            _snprintf(cols[n], 64, "%s", nm);
            cols[n][63] = 0;
            n++;
        }
    }
    S.finalize(st);
    return n;
}

static int SysHasCol(char cols[][64], int n, const char* name) {
    for (int i = 0; i < n; i++) if (_stricmp(cols[i], name) == 0) return 1;
    return 0;
}

static const char* SysPickCol(char cols[][64], int n, const char* const* cands, int nc) {
    for (int c = 0; c < nc; c++) {
        for (int i = 0; i < n; i++) {
            if (_stricmp(cols[i], cands[c]) == 0) return cols[i];
        }
    }
    return NULL;
}


static int SysColString(cJSON* before, const char* col, char* out, int cap) {
    cJSON* it = before ? cJSON_GetObjectItemCaseSensitive(before, col) : NULL;
    if (!it) return 0;
    if (cJSON_IsString(it) && it->valuestring) { SysCopy(out, cap, it->valuestring); return 1; }
    if (cJSON_IsNull(it)) { out[0] = 0; return 1; }
    if (cJSON_IsNumber(it)) { _snprintf(out, (size_t)cap, "%.15g", it->valuedouble); out[cap - 1] = 0; return 1; }
    if (cJSON_IsBool(it)) { SysCopy(out, cap, cJSON_IsTrue(it) ? "1" : "0"); return 1; }
    return 0;
}

static int SysLooksHexEncrypted(const char* s) {
    size_t n = s ? strlen(s) : 0;
    if (n < 32 || (n & 1)) return 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return 0;
    }
    return 1;
}

/* 校验某个 .db 文件：integrity_check == ok 且包含必要表 */
static int SysCheckDbFileW(const wchar_t* pathW, const char* const* required, int nreq,
                           char* detail, int dcap) {
    char* u8 = NULL;
    sqlite3* db = NULL;
    int ok = 0;
    if (detail && dcap > 0) detail[0] = 0;
    if (!pathW || !pathW[0]) {
        if (detail && dcap > 0) SysCopy(detail, dcap, "路径为空");
        return 0;
    }
    u8 = W2U8_Alloc(pathW);
    if (!u8) {
        if (detail && dcap > 0) SysCopy(detail, dcap, "内存不足");
        return 0;
    }
    if (S.open_v2(u8, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK || !db) {
        if (detail && dcap > 0) SysCopy(detail, dcap, "无法打开备份数据库文件");
        if (db) S.close(db);
        free(u8);
        return 0;
    }
    free(u8);
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(db, "PRAGMA integrity_check", -1, &st, NULL) != SQLITE_OK) {
            if (detail && dcap > 0) SysCopy(detail, dcap, "完整性检查无法执行");
        } else {
            const char* msg = "ok";
            if (S.step(st) == SQLITE_ROW) {
                const char* t = (const char*)S.column_text(st, 0);
                if (t && t[0]) msg = t;
            } else {
                msg = "完整性检查无结果";
            }
            if (_stricmp(msg, "ok") == 0) ok = 1;
            else if (detail && dcap > 0) SysCopy(detail, dcap, msg);
            S.finalize(st);
        }
    }
    if (ok) {
        for (int i = 0; i < nreq; i++) {
            sqlite3_stmt* st = NULL;
            int found = 0;
            if (S.prepare_v2(db, "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name=?", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, required[i], -1, SQLITE_TRANSIENT);
                if (S.step(st) == SQLITE_ROW) found = S.column_int(st, 0) > 0;
                S.finalize(st);
            }
            if (!found) {
                ok = 0;
                if (detail && dcap > 0) {
                    _snprintf(detail, (size_t)dcap, "缺少必要表：%s", required[i]);
                    detail[dcap - 1] = 0;
                }
                break;
            }
        }
    }
    S.close(db);
    if (ok && detail && dcap > 0) SysCopy(detail, dcap, "ok");
    return ok;
}

/* 解析 data\exports 下的 .db 路径；autoPrefix 非空且请求未给出路径时自动生成 */
static int SysResolveExportPath(cJSON* req, const char* key, const char* autoPrefix,
                               int mustExist, wchar_t* out, int cap,
                               char* err, int ecap) {
    wchar_t exportsW[MAX_PATH * 2];
    const char* p = req ? SysJStr(req, key) : "";
    if (err && ecap > 0) err[0] = 0;
    if (!out || cap <= 0) return 0;
    out[0] = 0;
    SysExportsDirW(exportsW, (int)(sizeof(exportsW) / sizeof(wchar_t)));
    if (!p[0]) {
        if (!autoPrefix || !autoPrefix[0]) {
            if (err && ecap > 0) SysCopy(err, ecap, "缺少路径参数");
            return 0;
        }
        for (int tryN = 0; tryN < 8; tryN++) {
            char ts[32], rnd[9] = "";
            SysNowCompact(ts, sizeof(ts));
            if (tryN > 0) RandomHex(2, rnd, sizeof(rnd));
            if (tryN == 0)
                _snwprintf(out, (size_t)cap, L"%s\\%hs_%hs.db", exportsW, autoPrefix, ts);
            else
                _snwprintf(out, (size_t)cap, L"%s\\%hs_%hs_%hs.db", exportsW, autoPrefix, ts, rnd);
            out[cap - 1] = 0;
            if (GetFileAttributesW(out) == INVALID_FILE_ATTRIBUTES) return 1;
        }
        if (err && ecap > 0) SysCopy(err, ecap, "无法生成唯一备份文件名");
        return 0;
    }
    if (strstr(p, "..")) {
        if (err && ecap > 0) SysCopy(err, ecap, "路径不得包含 ..");
        return 0;
    }
    {
        wchar_t raw[2048], joined[2400];
        if (MultiByteToWideChar(CP_UTF8, 0, p, -1, raw, 2048) <= 0) {
            if (err && ecap > 0) SysCopy(err, ecap, "路径编码无效");
            return 0;
        }
        if (SysIsAbsPathW(raw)) {
            _snwprintf(joined, 2400, L"%s", raw);
        } else {
            _snwprintf(joined, 2400, L"%s\\%s", exportsW, raw);
        }
        joined[2399] = 0;
        if (!SysHasDbExtW(joined)) {
            if (err && ecap > 0) SysCopy(err, ecap, "目标文件必须为 .db");
            return 0;
        }
        if (!PgSafeWithinW(exportsW, joined, mustExist, out, cap)) {
            if (err && ecap > 0) SysCopy(err, ecap, "路径必须位于 data\\exports 目录内且不得越界");
            return 0;
        }
        if (mustExist && !SysFileExistsW(out)) {
            if (err && ecap > 0) SysCopy(err, ecap, "备份文件不存在");
            return 0;
        }
        if (!SysHasDbExtW(out)) {
            if (err && ecap > 0) SysCopy(err, ecap, "目标文件必须为 .db");
            return 0;
        }
        return 1;
    }
}

/* ================================================================== */
/* 一、串并案 / 时空 / 资金分析接入                                     */
/* ================================================================== */

typedef struct {
    char** pid;
    char** cid;
    int n;
    int cap;
} SysCPList;

static void SysCPFree(SysCPList* l) {
    if (!l) return;
    for (int i = 0; i < l->n; i++) { free(l->pid[i]); free(l->cid[i]); }
    free(l->pid);
    free(l->cid);
    l->pid = NULL; l->cid = NULL; l->n = 0; l->cap = 0;
}

static int SysCPAdd(SysCPList* l, const char* pid, const char* cid) {
    if (l->n >= l->cap) {
        int nc = l->cap ? l->cap * 2 : 32;
        char** np = (char**)realloc(l->pid, (size_t)nc * sizeof(char*));
        char** ncids = (char**)realloc(l->cid, (size_t)nc * sizeof(char*));
        if (!np || !ncids) { if (np) l->pid = np; if (ncids) l->cid = ncids; return 0; }
        l->pid = np; l->cid = ncids; l->cap = nc;
    }
    l->pid[l->n] = _strdup(pid ? pid : "");
    l->cid[l->n] = _strdup(cid ? cid : "");
    if (!l->pid[l->n] || !l->cid[l->n]) return 0;
    l->n++;
    return 1;
}

static int SysStrInList(char** list, int n, const char* s) {
    if (!s) return 0;
    for (int i = 0; i < n; i++) if (list[i] && strcmp(list[i], s) == 0) return 1;
    return 0;
}

static void SysAddNote(cJSON* notes, const char* text) {
    if (notes) cJSON_AddItemToArray(notes, cJSON_CreateString(text ? text : ""));
}

static cJSON* SysLinkageBuildInput(cJSON* req, cJSON* notes) {
    cJSON* root = cJSON_CreateObject();
    cJSON* casesArr = NULL, *personsArr = NULL, *vehiclesArr = NULL;
    cJSON* eventsArr = NULL, *txnsArr = NULL, *commsArr = NULL;
    char** filterIds = NULL;
    int filterN = 0, filterCap = 0, filterActive = 0;
    char** selectedIds = NULL;
    int selectedN = 0, selectedCap = 0;

    if (!root) return NULL;
    casesArr = cJSON_CreateArray();
    personsArr = cJSON_CreateArray();
    vehiclesArr = cJSON_CreateArray();
    eventsArr = cJSON_CreateArray();
    txnsArr = cJSON_CreateArray();
    commsArr = cJSON_CreateArray();
    if (!casesArr || !personsArr || !vehiclesArr || !eventsArr || !txnsArr || !commsArr) {
        cJSON_Delete(root);
        return NULL;
    }
    cJSON_AddItemToObject(root, "cases", casesArr);
    cJSON_AddItemToObject(root, "persons", personsArr);
    cJSON_AddItemToObject(root, "vehicles", vehiclesArr);
    cJSON_AddItemToObject(root, "events", eventsArr);
    cJSON_AddItemToObject(root, "transactions", txnsArr);
    cJSON_AddItemToObject(root, "communications", commsArr);

    DbLock();
    if (!g_db) { DbUnlock(); cJSON_Delete(root); return NULL; }

    /* 解析 case_ids 过滤（支持 id 或 case_no，解析为真实 case id） */
    if (req) {
        cJSON* arr = cJSON_GetObjectItemCaseSensitive(req, "case_ids");
        const char* single = SysJStr(req, "case_id");
        if (single[0]) {
            filterActive = 1;
            if (filterN >= filterCap) {
                int nc = filterCap ? filterCap * 2 : 16;
                char** np = (char**)realloc(filterIds, (size_t)nc * sizeof(char*));
                if (np) { filterIds = np; filterCap = nc; }
            }
            if (filterN < filterCap) {
                sqlite3_stmt* st = NULL;
                if (S.prepare_v2(g_db, "SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                    S.bind_text(st, 1, single, -1, SQLITE_TRANSIENT);
                    S.bind_text(st, 2, single, -1, SQLITE_TRANSIENT);
                    if (S.step(st) == SQLITE_ROW) {
                        const char* id = (const char*)S.column_text(st, 0);
                        if (id && id[0] && !SysStrInList(filterIds, filterN, id))
                            filterIds[filterN++] = _strdup(id);
                    }
                    S.finalize(st);
                }
            }
        }
        if (arr && cJSON_IsArray(arr)) {
            int sz = cJSON_GetArraySize(arr);
            if (sz > 0) filterActive = 1;
            for (int i = 0; i < sz; i++) {
                cJSON* it = cJSON_GetArrayItem(arr, i);
                const char* v = (it && cJSON_IsString(it) && it->valuestring) ? it->valuestring : "";
                sqlite3_stmt* st = NULL;
                if (!v[0]) continue;
                if (S.prepare_v2(g_db, "SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                    S.bind_text(st, 1, v, -1, SQLITE_TRANSIENT);
                    S.bind_text(st, 2, v, -1, SQLITE_TRANSIENT);
                    if (S.step(st) == SQLITE_ROW) {
                        const char* id = (const char*)S.column_text(st, 0);
                        if (id && id[0] && !SysStrInList(filterIds, filterN, id)) {
                            if (filterN >= filterCap) {
                                int nc = filterCap ? filterCap * 2 : 16;
                                char** np = (char**)realloc(filterIds, (size_t)nc * sizeof(char*));
                                if (np) { filterIds = np; filterCap = nc; }
                            }
                            if (filterN < filterCap) filterIds[filterN++] = _strdup(id);
                        }
                    }
                    S.finalize(st);
                }
            }
        }
    }

    /* cases */
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(case_no,''),COALESCE(title,''),COALESCE(type,''),COALESCE(status,''),"
                "COALESCE(occurred_at,''),COALESCE(summary,'') FROM cases ORDER BY COALESCE(created_at,''), rowid",
                -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW) {
                const char* id = (const char*)S.column_text(st, 0);
                if (!id || !id[0]) continue;
                if (filterActive && !SysStrInList(filterIds, filterN, id)) continue;
                cJSON* o = cJSON_CreateObject();
                if (!o) continue;
                cJSON_AddStringToObject(o, "id", id);
                cJSON_AddStringToObject(o, "case_no", (const char*)S.column_text(st, 1));
                cJSON_AddStringToObject(o, "title", (const char*)S.column_text(st, 2));
                cJSON_AddStringToObject(o, "type", (const char*)S.column_text(st, 3));
                cJSON_AddStringToObject(o, "status", (const char*)S.column_text(st, 4));
                cJSON_AddStringToObject(o, "occurred_at", (const char*)S.column_text(st, 5));
                cJSON_AddStringToObject(o, "summary", (const char*)S.column_text(st, 6));
                cJSON_AddItemToArray(casesArr, o);
                if (selectedN >= selectedCap) {
                    int nc = selectedCap ? selectedCap * 2 : 16;
                    char** np = (char**)realloc(selectedIds, (size_t)nc * sizeof(char*));
                    if (np) { selectedIds = np; selectedCap = nc; }
                }
                if (selectedN < selectedCap) selectedIds[selectedN++] = _strdup(id);
            }
            S.finalize(st);
        }
    }

    /* 先读取 case_persons 关联（限定 selectedIds） */
    {
        SysCPList cps;
        memset(&cps, 0, sizeof(cps));
        if (SysTableExistsLocked("case_persons")) {
            sqlite3_stmt* st = NULL;
            if (S.prepare_v2(g_db, "SELECT COALESCE(person_id,''),COALESCE(case_id,'') FROM case_persons", -1, &st, NULL) == SQLITE_OK) {
                while (S.step(st) == SQLITE_ROW) {
                    const char* pid = (const char*)S.column_text(st, 0);
                    const char* cid = (const char*)S.column_text(st, 1);
                    if (!pid || !pid[0] || !cid || !cid[0]) continue;
                    if (!SysStrInList(selectedIds, selectedN, cid)) continue;
                    SysCPAdd(&cps, pid, cid);
                }
                S.finalize(st);
            }
        }

        /* persons：检查实际列，缺少的字段留空并写 notes */
        {
            char cols[64][64];
            int nc = SysLoadTableColsLocked("persons", cols, 64);
            if (nc > 0) {
                int hasIdNo = SysHasCol(cols, nc, "id_no");
                int hasPhone = SysHasCol(cols, nc, "phone");
                int hasWechat = SysHasCol(cols, nc, "wechat");
                int hasBank = SysHasCol(cols, nc, "bank_account");
                int hasAddr = SysHasCol(cols, nc, "address");
                char sql[1024];
                sqlite3_stmt* st = NULL;
                if (!hasIdNo || !hasPhone || !hasWechat || !hasBank || !hasAddr) {
                    char miss[256] = "";
                    const char* names[5] = { "id_no", "phone", "wechat", "bank_account", "address" };
                    int have[5] = { hasIdNo, hasPhone, hasWechat, hasBank, hasAddr };
                    for (int i = 0; i < 5; i++) {
                        if (!have[i]) {
                            if (miss[0]) strncat(miss, "/", sizeof(miss) - strlen(miss) - 1);
                            strncat(miss, names[i], sizeof(miss) - strlen(miss) - 1);
                        }
                    }
                    char note[320];
                    _snprintf(note, sizeof(note), "persons 表缺少列：%s；相应字段留空（不编造）", miss);
                    note[sizeof(note) - 1] = 0;
                    SysAddNote(notes, note);
                }
                _snprintf(sql, sizeof(sql),
                    "SELECT id,COALESCE(name,''),%s,%s,%s,%s,%s FROM persons ORDER BY COALESCE(created_at,''), rowid",
                    hasIdNo ? "COALESCE(id_no,'')" : "''",
                    hasPhone ? "COALESCE(phone,'')" : "''",
                    hasWechat ? "COALESCE(wechat,'')" : "''",
                    hasBank ? "COALESCE(bank_account,'')" : "''",
                    hasAddr ? "COALESCE(address,'')" : "''");
                sql[sizeof(sql) - 1] = 0;
                if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
                    while (S.step(st) == SQLITE_ROW) {
                        const char* id = (const char*)S.column_text(st, 0);
                        const char* name = (const char*)S.column_text(st, 1);
                        const char* idno = (const char*)S.column_text(st, 2);
                        const char* phone = (const char*)S.column_text(st, 3);
                        const char* wechat = (const char*)S.column_text(st, 4);
                        const char* bank = (const char*)S.column_text(st, 5);
                        const char* addr = (const char*)S.column_text(st, 6);
                        char plain[512] = "";
                        int hasCase = 0;
                        if (!id || !id[0]) continue;
                        for (int k = 0; k < cps.n; k++) {
                            if (strcmp(cps.pid[k], id) == 0) { hasCase = 1; break; }
                        }
                        if (filterActive && !hasCase) continue;
                        if (idno && idno[0]) {
                            if (SysLooksHexEncrypted(idno)) {
                                char* dec = UnprotectHex(idno);
                                if (dec) { SysCopy(plain, (int)sizeof(plain), dec); free(dec); }
                            } else {
                                SysCopy(plain, (int)sizeof(plain), idno);
                            }
                        }
                        {
                            cJSON* o = cJSON_CreateObject();
                            cJSON* cids = cJSON_CreateArray();
                            if (!o) continue;
                            cJSON_AddStringToObject(o, "id", id);
                            cJSON_AddStringToObject(o, "name", name ? name : "");
                            cJSON_AddStringToObject(o, "id_no", plain);
                            cJSON_AddStringToObject(o, "phone", phone ? phone : "");
                            cJSON_AddStringToObject(o, "wechat", wechat ? wechat : "");
                            cJSON_AddStringToObject(o, "bank_account", bank ? bank : "");
                            cJSON_AddStringToObject(o, "address", addr ? addr : "");
                            for (int k = 0; k < cps.n; k++) {
                                if (strcmp(cps.pid[k], id) == 0) {
                                    int dup = 0;
                                    for (int m = 0; m < cJSON_GetArraySize(cids); m++) {
                                        cJSON* ex = cJSON_GetArrayItem(cids, m);
                                        if (ex && cJSON_IsString(ex) && ex->valuestring && strcmp(ex->valuestring, cps.cid[k]) == 0) { dup = 1; break; }
                                    }
                                    if (!dup) cJSON_AddItemToArray(cids, cJSON_CreateString(cps.cid[k]));
                                }
                            }
                            cJSON_AddItemToObject(o, "case_ids", cids);
                            cJSON_AddItemToArray(personsArr, o);
                        }
                    }
                    S.finalize(st);
                }
            }
        }
        SysCPFree(&cps);
    }

    /* vehicles：表不存在则输出空数组并说明 */
    if (!SysTableExistsLocked("vehicles")) {
        SysAddNote(notes, "vehicles 表不存在，vehicles 输出为空数组");
    } else {
        char cols[64][64];
        int nc = SysLoadTableColsLocked("vehicles", cols, 64);
        static const char* plateCands[] = { "plate", "plate_no", "plate_num" };
        static const char* vinCands[] = { "vin" };
        static const char* colorCands[] = { "color" };
        static const char* ownerCands[] = { "owner_person_id", "owner_id" };
        const char* plateCol = SysPickCol(cols, nc, plateCands, 3);
        const char* vinCol = SysPickCol(cols, nc, vinCands, 1);
        const char* colorCol = SysPickCol(cols, nc, colorCands, 1);
        const char* ownerCol = SysPickCol(cols, nc, ownerCands, 2);
        int hasCaseCol = SysHasCol(cols, nc, "case_id");
        char sql[768];
        sqlite3_stmt* st = NULL;
        _snprintf(sql, sizeof(sql),
            "SELECT id,%s,%s,%s,%s,%s FROM vehicles ORDER BY rowid",
            plateCol ? plateCol : "''", vinCol ? vinCol : "''",
            colorCol ? colorCol : "''", ownerCol ? ownerCol : "''",
            hasCaseCol ? "COALESCE(case_id,'')" : "''");
        sql[sizeof(sql) - 1] = 0;
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW) {
                const char* id = (const char*)S.column_text(st, 0);
                const char* plate = (const char*)S.column_text(st, 1);
                const char* vin = (const char*)S.column_text(st, 2);
                const char* color = (const char*)S.column_text(st, 3);
                const char* owner = (const char*)S.column_text(st, 4);
                const char* cid = (const char*)S.column_text(st, 5);
                if (!id || !id[0]) continue;
                if (filterActive && cid && cid[0] && !SysStrInList(selectedIds, selectedN, cid)) continue;
                {
                    cJSON* o = cJSON_CreateObject();
                    cJSON* cids = cJSON_CreateArray();
                    if (!o) continue;
                    cJSON_AddStringToObject(o, "id", id);
                    cJSON_AddStringToObject(o, "plate", plate ? plate : "");
                    cJSON_AddStringToObject(o, "vin", vin ? vin : "");
                    cJSON_AddStringToObject(o, "color", color ? color : "");
                    cJSON_AddStringToObject(o, "owner_person_id", owner ? owner : "");
                    if (cid && cid[0] && SysStrInList(selectedIds, selectedN, cid))
                        cJSON_AddItemToArray(cids, cJSON_CreateString(cid));
                    cJSON_AddItemToObject(o, "case_ids", cids);
                    cJSON_AddItemToArray(vehiclesArr, o);
                }
            }
            S.finalize(st);
        }
    }

    /* events：来自 case_events（真实时间线记录） */
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT seq,COALESCE(case_id,''),COALESCE(kind,''),COALESCE(detail,''),COALESCE(at,'') "
                "FROM case_events ORDER BY seq", -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW) {
                long long seq = S.column_int64(st, 0);
                const char* cid = (const char*)S.column_text(st, 1);
                const char* kind = (const char*)S.column_text(st, 2);
                const char* detail = (const char*)S.column_text(st, 3);
                const char* at = (const char*)S.column_text(st, 4);
                if (!cid || !cid[0]) continue;
                if (filterActive && !SysStrInList(selectedIds, selectedN, cid)) continue;
                if (!SysStrInList(selectedIds, selectedN, cid)) continue;
                cJSON* o = cJSON_CreateObject();
                char idbuf[64];
                if (!o) continue;
                _snprintf(idbuf, sizeof(idbuf), "ce_%lld", seq);
                idbuf[sizeof(idbuf) - 1] = 0;
                cJSON_AddStringToObject(o, "id", idbuf);
                cJSON_AddStringToObject(o, "case_id", cid);
                cJSON_AddNumberToObject(o, "seq", (double)seq);
                cJSON_AddStringToObject(o, "kind", kind ? kind : "");
                cJSON_AddStringToObject(o, "detail", detail ? detail : "");
                cJSON_AddStringToObject(o, "at", at ? at : "");
                cJSON_AddStringToObject(o, "location", "");
                cJSON_AddItemToObject(o, "persons", cJSON_CreateArray());
                cJSON_AddItemToObject(o, "vehicles", cJSON_CreateArray());
                cJSON_AddItemToArray(eventsArr, o);
            }
            S.finalize(st);
        }
    }

    /* transactions：来自 finance_transactions */
    if (!SysTableExistsLocked("finance_transactions")) {
        SysAddNote(notes, "finance_transactions 表不存在，transactions 输出为空数组");
    } else {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT COALESCE(id,''),COALESCE(case_id,''),COALESCE(account_from,''),COALESCE(account_to,''),"
                "COALESCE(amount,'0'),COALESCE(at,''),COALESCE(source,'') FROM finance_transactions ORDER BY rowid",
                -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW) {
                const char* id = (const char*)S.column_text(st, 0);
                const char* cid = (const char*)S.column_text(st, 1);
                const char* from = (const char*)S.column_text(st, 2);
                const char* to = (const char*)S.column_text(st, 3);
                const char* amount = (const char*)S.column_text(st, 4);
                const char* at = (const char*)S.column_text(st, 5);
                const char* src = (const char*)S.column_text(st, 6);
                if (filterActive && cid && cid[0] && !SysStrInList(selectedIds, selectedN, cid)) continue;
                if (cid && cid[0] && !SysStrInList(selectedIds, selectedN, cid)) continue;
                {
                    cJSON* o = cJSON_CreateObject();
                    if (!o) continue;
                    cJSON_AddStringToObject(o, "id", id && id[0] ? id : "");
                    cJSON_AddStringToObject(o, "case_id", cid ? cid : "");
                    cJSON_AddStringToObject(o, "from", from ? from : "");
                    cJSON_AddStringToObject(o, "to", to ? to : "");
                    cJSON_AddNumberToObject(o, "amount", amount ? atof(amount) : 0.0);
                    cJSON_AddStringToObject(o, "at", at ? at : "");
                    cJSON_AddStringToObject(o, "source", src ? src : "");
                    cJSON_AddItemToArray(txnsArr, o);
                }
            }
            S.finalize(st);
        }
    }

    /* communications：表不存在则空数组并说明 */
    if (!SysTableExistsLocked("communications")) {
        SysAddNote(notes, "communications 表不存在，communications 输出为空数组");
    } else {
        char cols[64][64];
        int nc = SysLoadTableColsLocked("communications", cols, 64);
        static const char* fromCands[] = { "from", "from_party", "from_phone", "sender", "caller", "src" };
        static const char* toCands[] = { "to", "to_party", "to_phone", "receiver", "callee", "dst" };
        static const char* typeCands[] = { "type", "kind", "channel" };
        static const char* atCands[] = { "at", "ts", "time", "created_at" };
        static const char* sumCands[] = { "summary", "content", "note" };
        const char* fromCol = SysPickCol(cols, nc, fromCands, 6);
        const char* toCol = SysPickCol(cols, nc, toCands, 6);
        const char* typeCol = SysPickCol(cols, nc, typeCands, 3);
        const char* atCol = SysPickCol(cols, nc, atCands, 4);
        const char* sumCol = SysPickCol(cols, nc, sumCands, 3);
        int hasCaseCol = SysHasCol(cols, nc, "case_id");
        char sql[768];
        sqlite3_stmt* st = NULL;
        _snprintf(sql, sizeof(sql),
            "SELECT id,%s,%s,%s,%s,%s,%s FROM communications ORDER BY rowid",
            hasCaseCol ? "COALESCE(case_id,'')" : "''",
            fromCol ? fromCol : "''", toCol ? toCol : "''",
            typeCol ? typeCol : "''", atCol ? atCol : "''",
            sumCol ? sumCol : "''");
        sql[sizeof(sql) - 1] = 0;
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW) {
                const char* id = (const char*)S.column_text(st, 0);
                const char* cid = (const char*)S.column_text(st, 1);
                const char* from = (const char*)S.column_text(st, 2);
                const char* to = (const char*)S.column_text(st, 3);
                const char* type = (const char*)S.column_text(st, 4);
                const char* at = (const char*)S.column_text(st, 5);
                const char* sum = (const char*)S.column_text(st, 6);
                if (!id || !id[0]) continue;
                if (filterActive && cid && cid[0] && !SysStrInList(selectedIds, selectedN, cid)) continue;
                if (cid && cid[0] && !SysStrInList(selectedIds, selectedN, cid)) continue;
                {
                    cJSON* o = cJSON_CreateObject();
                    if (!o) continue;
                    cJSON_AddStringToObject(o, "id", id);
                    cJSON_AddStringToObject(o, "case_id", cid ? cid : "");
                    cJSON_AddStringToObject(o, "from", from ? from : "");
                    cJSON_AddStringToObject(o, "to", to ? to : "");
                    cJSON_AddStringToObject(o, "type", type ? type : "");
                    cJSON_AddStringToObject(o, "at", at ? at : "");
                    cJSON_AddStringToObject(o, "summary", sum ? sum : "");
                    cJSON_AddItemToArray(commsArr, o);
                }
            }
            S.finalize(st);
        }
    }

    /* config 原样透传 */
    if (req) {
        cJSON* cfg = cJSON_GetObjectItemCaseSensitive(req, "config");
        if (cfg && cJSON_IsObject(cfg)) {
            cJSON* dup = cJSON_Duplicate(cfg, 1);
            if (dup) cJSON_AddItemToObject(root, "config", dup);
        }
    }

    DbUnlock();
    for (int i = 0; i < filterN; i++) free(filterIds[i]);
    free(filterIds);
    for (int i = 0; i < selectedN; i++) free(selectedIds[i]);
    free(selectedIds);
    return root;
}

static cJSON* SysInputCounts(cJSON* root) {
    cJSON* counts = cJSON_CreateObject();
    const char* keys[] = { "cases", "persons", "vehicles", "events", "transactions", "communications" };
    if (!counts) return NULL;
    for (int i = 0; i < 6; i++) {
        cJSON* a = root ? cJSON_GetObjectItemCaseSensitive(root, keys[i]) : NULL;
        cJSON_AddNumberToObject(counts, keys[i], (a && cJSON_IsArray(a)) ? cJSON_GetArraySize(a) : 0);
    }
    return counts;
}

static int SysJNum(cJSON* o, const char* k) {
    cJSON* it = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    return it ? (int)it->valuedouble : 0;
}

char* SystemLinkageAnalyzeJson(cJSON* req, int* http_status) {
    cJSON* notes = cJSON_CreateArray();
    cJSON* root = NULL;
    cJSON* counts = NULL;
    char* input = NULL;
    char* res = NULL;
    char* lerr = NULL;
    cJSON* rj = NULL;
    char* out = NULL;
    if (http_status) *http_status = 200;
    if (!notes) return SysFail(http_status, 500, "E_OOM", "内存不足");
    root = SysLinkageBuildInput(req, notes);
    if (!root) {
        cJSON_Delete(notes);
        return SysFail(http_status, 500, "E_DB", "数据库未就绪或组装输入失败");
    }
    counts = SysInputCounts(root);
    input = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!input) {
        cJSON_Delete(notes);
        if (counts) cJSON_Delete(counts);
        return SysFail(http_status, 500, "E_OOM", "序列化分析输入失败");
    }
    res = LinkageAnalyze(input, &lerr);
    free(input);
    if (!res) {
        char msg[320];
        _snprintf(msg, sizeof(msg), "%s", lerr && lerr[0] ? lerr : "串并案分析失败");
        msg[sizeof(msg) - 1] = 0;
        if (lerr) LinkageFree(lerr);
        cJSON_Delete(notes);
        if (counts) cJSON_Delete(counts);
        return SysFail(http_status, 500, "E_LINKAGE_FAILED", msg);
    }
    rj = cJSON_Parse(res);
    LinkageFree(res);
    if (!rj) {
        cJSON_Delete(notes);
        if (counts) cJSON_Delete(counts);
        return SysFail(http_status, 500, "E_LINKAGE_PARSE", "分析结果解析失败");
    }
    cJSON_AddItemToObject(rj, "notes", notes);
    if (counts) cJSON_AddItemToObject(rj, "input_counts", counts); else cJSON_AddItemToObject(rj, "input_counts", cJSON_CreateObject());
    {
        cJSON* st = cJSON_GetObjectItemCaseSensitive(rj, "stats");
        cJSON* cc = cJSON_GetObjectItemCaseSensitive(rj, "case_count");
        char detail[256];
        _snprintf(detail, sizeof(detail),
                  "cases=%d cross_case_links=%d clusters=%d trajectories=%d conflicts=%d finance_signals=%d comm_signals=%d",
                  cc ? (int)cc->valuedouble : 0,
                  SysJNum(st, "cross_case_links"), SysJNum(st, "clusters"),
                  SysJNum(st, "trajectories"), SysJNum(st, "conflicts"),
                  SysJNum(st, "finance_signals"), SysJNum(st, "comm_signals"));
        detail[sizeof(detail) - 1] = 0;
        Audit("system", "LINKAGE_ANALYZE", "linkage", "", detail);
    }
    out = SysJsonDup(rj);
    cJSON_Delete(rj);
    return out;
}

char* SystemLinkageSummaryJson(cJSON* req, int* http_status) {
    cJSON* notes = cJSON_CreateArray();
    cJSON* root = NULL;
    cJSON* counts = NULL;
    char* input = NULL;
    char* summary = NULL;
    char* res = NULL;
    char* lerr = NULL;
    cJSON* stats = NULL;
    cJSON* out = NULL;
    char* text = NULL;
    if (http_status) *http_status = 200;
    if (!notes) return SysFail(http_status, 500, "E_OOM", "内存不足");
    root = SysLinkageBuildInput(req, notes);
    if (!root) {
        cJSON_Delete(notes);
        return SysFail(http_status, 500, "E_DB", "数据库未就绪或组装输入失败");
    }
    counts = SysInputCounts(root);
    input = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!input) {
        cJSON_Delete(notes);
        if (counts) cJSON_Delete(counts);
        return SysFail(http_status, 500, "E_OOM", "序列化分析输入失败");
    }
    summary = LinkageSummaryText(input, &lerr);
    if (!summary) {
        char msg[320];
        _snprintf(msg, sizeof(msg), "%s", lerr && lerr[0] ? lerr : "生成分析简报失败");
        msg[sizeof(msg) - 1] = 0;
        if (lerr) LinkageFree(lerr);
        free(input);
        cJSON_Delete(notes);
        if (counts) cJSON_Delete(counts);
        return SysFail(http_status, 500, "E_LINKAGE_FAILED", msg);
    }
    res = LinkageAnalyze(input, &lerr);
    free(input);
    if (res) {
        cJSON* rj = cJSON_Parse(res);
        if (rj) {
            cJSON* s = cJSON_GetObjectItemCaseSensitive(rj, "stats");
            if (s) {
                stats = cJSON_Duplicate(s, 1);
            }
            cJSON_Delete(rj);
        }
        LinkageFree(res);
    }
    if (lerr) { LinkageFree(lerr); lerr = NULL; }
    out = cJSON_CreateObject();
    if (!out) {
        LinkageFree(summary);
        cJSON_Delete(notes);
        if (counts) cJSON_Delete(counts);
        if (stats) cJSON_Delete(stats);
        return SysFail(http_status, 500, "E_OOM", "内存不足");
    }
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "summary", summary);
    if (stats) cJSON_AddItemToObject(out, "stats", stats); else cJSON_AddNullToObject(out, "stats");
    cJSON_AddItemToObject(out, "notes", notes);
    cJSON_AddItemToObject(out, "input_counts", counts ? counts : cJSON_CreateObject());
    Audit("system", "LINKAGE_SUMMARY", "linkage", "summary", "");
    text = SysJsonDup(out);
    cJSON_Delete(out);
    LinkageFree(summary);
    return text;
}

/* ================================================================== */
/* 二、系统信息 / 自诊断                                                */
/* ================================================================== */

char* SystemInfoJson(void) {
    cJSON* o = cJSON_CreateObject();
    cJSON* counts = cJSON_CreateObject();
    cJSON* services = cJSON_CreateObject();
    char* dataU8 = NULL;
    char* out = NULL;
    wchar_t dbPathW[MAX_PATH * 2];
    ULARGE_INTEGER freeAvail;
    double freeMb = 0.0;
    if (!o) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    dataU8 = W2U8_Alloc(g_dataDir);
    _snwprintf(dbPathW, (size_t)(MAX_PATH * 2), L"%s\\xizhao.db", g_dataDir);
    dbPathW[MAX_PATH * 2 - 1] = 0;
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddStringToObject(o, "app_version", SYS_APP_VERSION);
    {
        char* dbU8 = W2U8_Alloc(dbPathW);
        cJSON_AddStringToObject(o, "db_path", dbU8 ? dbU8 : "");
        free(dbU8);
    }
    cJSON_AddNumberToObject(o, "db_size", (double)SysFileSizeW(dbPathW));
    cJSON_AddNumberToObject(o, "db_version", DbVersion());
    cJSON_AddStringToObject(o, "data_dir", dataU8 ? dataU8 : "");
    cJSON_AddNumberToObject(counts, "cases", SysCountTable("cases"));
    cJSON_AddNumberToObject(counts, "evidence", SysCountTable("evidence"));
    cJSON_AddNumberToObject(counts, "persons", SysCountTable("persons"));
    cJSON_AddNumberToObject(counts, "documents", SysCountTable("documents"));
    cJSON_AddNumberToObject(counts, "meetings", SysCountTable("meetings"));
    cJSON_AddNumberToObject(counts, "ingested_files", SysCountTable("ingested_files"));
    cJSON_AddNumberToObject(counts, "captures", SysCountTable("mobile_captures"));
    cJSON_AddNumberToObject(counts, "agent_tasks", SysCountTable("agent_tasks"));
    cJSON_AddItemToObject(o, "counts", counts);
    cJSON_AddNumberToObject(services, "sync", 8765);
    cJSON_AddNumberToObject(services, "agent", 8766);
    cJSON_AddNumberToObject(services, "ingest", 8767);
    cJSON_AddNumberToObject(services, "voice", 8768);
    cJSON_AddItemToObject(o, "services", services);
    if (GetDiskFreeSpaceExW(g_dataDir[0] ? g_dataDir : L".", &freeAvail, NULL, NULL))
        freeMb = (double)freeAvail.QuadPart / (1024.0 * 1024.0);
    cJSON_AddNumberToObject(o, "disk_free_mb", (double)((long long)(freeMb + 0.5)));
    out = SysJsonDup(o);
    cJSON_Delete(o);
    free(dataU8);
    return out;
}

static void SysAddCheck(cJSON* checks, const char* name, const char* status, const char* detail) {
    cJSON* c = cJSON_CreateObject();
    if (!c) return;
    cJSON_AddStringToObject(c, "name", name ? name : "");
    cJSON_AddStringToObject(c, "status", status ? status : "warn");
    cJSON_AddStringToObject(c, "detail", detail ? detail : "");
    cJSON_AddItemToArray(checks, c);
}

static int SysCountFilesW(const wchar_t* dirW, const wchar_t* pattern, int recursive);
static int SysCountDirEntriesW(const wchar_t* dirW) {
    wchar_t pat[MAX_PATH * 2];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    int n = 0;
    if (!dirW || !dirW[0]) return -1;
    _snwprintf(pat, (size_t)(MAX_PATH * 2), L"%s\\*", dirW);
    pat[MAX_PATH * 2 - 1] = 0;
    h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return -1;
    do {
        if (wcscmp(fd.cFileName, L".") != 0 && wcscmp(fd.cFileName, L"..") != 0) n++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return n;
}

static int SysCountFilesW(const wchar_t* dirW, const wchar_t* pattern, int recursive) {
    wchar_t pat[MAX_PATH * 2];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    int n = 0;
    (void)recursive;
    if (!dirW || !dirW[0]) return -1;
    _snwprintf(pat, (size_t)(MAX_PATH * 2), L"%s\\%s", dirW, pattern);
    pat[MAX_PATH * 2 - 1] = 0;
    h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) n++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return n;
}

static int SysToolFoundW(const wchar_t* exeDir, const wchar_t* name) {
    wchar_t cand[MAX_PATH * 2];
    wchar_t found[MAX_PATH];
    _snwprintf(cand, (size_t)(MAX_PATH * 2), L"%s\\tools\\%s", exeDir, name);
    cand[MAX_PATH * 2 - 1] = 0;
    if (SysFileExistsW(cand)) return 1;
    if (SearchPathW(NULL, name, NULL, MAX_PATH, found, NULL) > 0) return 1;
    return 0;
}

char* SystemHealthJson(void) {
    cJSON* o = cJSON_CreateObject();
    cJSON* checks = cJSON_CreateArray();
    cJSON* summary = cJSON_CreateObject();
    char* out = NULL;
    int nOk = 0, nWarn = 0, nFail = 0;
    wchar_t exeDir[MAX_PATH];
    if (!o) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    SysExeDirW(exeDir, MAX_PATH);

    /* 1. 数据库连通性 */
    {
        char* qc = DbScalar("PRAGMA quick_check", NULL, 0);
        if (!qc) {
            SysAddCheck(checks, "database", "fail", "数据库未打开或 quick_check 无法执行");
            nFail++;
        } else if (strcmp(qc, "ok") == 0) {
            SysAddCheck(checks, "database", "ok", "PRAGMA quick_check = ok");
            nOk++;
        } else {
            char d[300];
            _snprintf(d, sizeof(d), "quick_check: %.240s", qc);
            d[sizeof(d) - 1] = 0;
            SysAddCheck(checks, "database", "fail", d);
            nFail++;
        }
        free(qc);
    }

    /* 2. 审计哈希链 */
    {
        char av[512] = "";
        int aok = AuditVerify(av, (int)sizeof(av));
        SysAddCheck(checks, "audit_chain", aok ? "ok" : "fail", av[0] ? av : (aok ? "哈希链完整" : "哈希链校验失败"));
        if (aok) nOk++; else nFail++;
    }

    /* 3. 队列/失败任务计数 */
    {
        int qFailed = 0, qPending = 0;
        char d[300];
        if (SysTableExists("agent_tasks")) {
            qFailed = DbInt("SELECT COUNT(*) FROM agent_tasks WHERE status='FAILED'", NULL, 0);
            qPending = DbInt("SELECT COUNT(*) FROM agent_tasks WHERE status IN ('QUEUED','RUNNING','PENDING','queued','running')", NULL, 0);
        }
        _snprintf(d, sizeof(d), "failed=%d pending_or_running=%d", qFailed, qPending);
        d[sizeof(d) - 1] = 0;
        if (qFailed > 0) { SysAddCheck(checks, "agent_queue", "warn", d); nWarn++; }
        else { SysAddCheck(checks, "agent_queue", "ok", d); nOk++; }
    }
    {
        /* ingest_queue：只对"待处理/重试失败"告警。E_BAD_INPUT 等输入校验终态失败
         * （例如历史一次非法 ZIP 上传）属于已终结的无效输入，不会重试也不阻塞队列，
         * 单列 ignored_terminal 计数便于排查，避免健康检查永久 warn。 */
        int iFailed = 0, iPending = 0, iTerminal = 0;
        char d[300];
        if (SysTableExists("ingested_files")) {
            iPending += DbInt("SELECT COUNT(*) FROM ingested_files WHERE status IN ('pending','processing','queued')", NULL, 0);
            iFailed += DbInt("SELECT COUNT(*) FROM ingested_files WHERE status IN ('failed','error') "
                             "AND COALESCE(error,'') NOT LIKE 'E_BAD_INPUT%'", NULL, 0);
            iTerminal += DbInt("SELECT COUNT(*) FROM ingested_files WHERE status IN ('failed','error') "
                               "AND COALESCE(error,'') LIKE 'E_BAD_INPUT%'", NULL, 0);
        }
        if (SysTableExists("ingestion_plugins_jobs")) {
            iPending += DbInt("SELECT COUNT(*) FROM ingestion_plugins_jobs WHERE status IN ('pending','processing','queued','running')", NULL, 0);
            iFailed += DbInt("SELECT COUNT(*) FROM ingestion_plugins_jobs WHERE status IN ('failed','error') "
                             "AND COALESCE(error_code,'')<>'E_BAD_INPUT' "
                             "AND COALESCE(error,'') NOT LIKE 'E_BAD_INPUT%'", NULL, 0);
            iTerminal += DbInt("SELECT COUNT(*) FROM ingestion_plugins_jobs WHERE status IN ('failed','error') "
                               "AND (COALESCE(error_code,'')='E_BAD_INPUT' OR COALESCE(error,'') LIKE 'E_BAD_INPUT%')", NULL, 0);
        }
        _snprintf(d, sizeof(d), "failed=%d pending=%d ignored_terminal=%d", iFailed, iPending, iTerminal);
        d[sizeof(d) - 1] = 0;
        if (iFailed > 0 || iPending > 0) { SysAddCheck(checks, "ingest_queue", "warn", d); nWarn++; }
        else { SysAddCheck(checks, "ingest_queue", "ok", d); nOk++; }
    }

    /* 4. 插件目录 / 脚本数 */
#ifdef XIZHAO_OHOS
    {
        /* 鸿蒙端无 Python/plugins 脚本目录：5 个取证解析插件为原生内置实现（XzForensicsRunPlugin） */
        int np = DbInt("SELECT COUNT(*) FROM parser_plugins", NULL, 0);
        char d[300];
        _snprintf(d, sizeof(d), "plugins=%d(native) scripts_py=0", np);
        d[sizeof(d) - 1] = 0;
        if (np <= 0) { SysAddCheck(checks, "plugins_scripts", "warn", d); nWarn++; }
        else { SysAddCheck(checks, "plugins_scripts", "ok", d); nOk++; }
    }
    /* 5. OCR 脚本与工具：鸿蒙端为原生 C 实现（xz_ocr/xz_pdf），无外部 python/pdftotext/tesseract 依赖 */
    SysAddCheck(checks, "ocr_scripts", "ok", "ocr_pages.py=鸿蒙原生内置 ocr_engines.py=鸿蒙原生内置");
    nOk++;
    SysAddCheck(checks, "ocr_tools", "ok", "pdftotext=鸿蒙原生PDF解析 tesseract=鸿蒙原生OCR");
    nOk++;
#else
    {
        wchar_t pluginsW[MAX_PATH * 2], scriptsW[MAX_PATH * 2];
        int np, ns;
        char d[300];
        _snwprintf(pluginsW, (size_t)(MAX_PATH * 2), L"%s\\plugins", exeDir);
        pluginsW[MAX_PATH * 2 - 1] = 0;
        _snwprintf(scriptsW, (size_t)(MAX_PATH * 2), L"%s\\scripts", exeDir);
        scriptsW[MAX_PATH * 2 - 1] = 0;
        np = SysCountDirEntriesW(pluginsW);
        ns = SysCountFilesW(scriptsW, L"*.py", 0);
        _snprintf(d, sizeof(d), "plugins=%d scripts_py=%d", np < 0 ? 0 : np, ns < 0 ? 0 : ns);
        d[sizeof(d) - 1] = 0;
        if (np <= 0 || ns <= 0) { SysAddCheck(checks, "plugins_scripts", "warn", d); nWarn++; }
        else { SysAddCheck(checks, "plugins_scripts", "ok", d); nOk++; }
    }

    /* 5. OCR 脚本与工具 */
    {
        wchar_t p1[MAX_PATH * 2], p2[MAX_PATH * 2];
        int e1, e2;
        char d[300];
        _snwprintf(p1, (size_t)(MAX_PATH * 2), L"%s\\scripts\\ocr_pages.py", exeDir);
        p1[MAX_PATH * 2 - 1] = 0;
        _snwprintf(p2, (size_t)(MAX_PATH * 2), L"%s\\scripts\\ocr_engines.py", exeDir);
        p2[MAX_PATH * 2 - 1] = 0;
        e1 = SysFileExistsW(p1);
        e2 = SysFileExistsW(p2);
        _snprintf(d, sizeof(d), "ocr_pages.py=%s ocr_engines.py=%s", e1 ? "存在" : "缺失", e2 ? "存在" : "缺失");
        d[sizeof(d) - 1] = 0;
        if (e1 && e2) { SysAddCheck(checks, "ocr_scripts", "ok", d); nOk++; }
        else { SysAddCheck(checks, "ocr_scripts", "warn", d); nWarn++; }
    }
    {
        int pt = SysToolFoundW(exeDir, L"pdftotext.exe");
        int tt = SysToolFoundW(exeDir, L"tesseract.exe");
        char d[300];
        _snprintf(d, sizeof(d), "pdftotext=%s tesseract=%s", pt ? "found" : "missing", tt ? "found" : "missing");
        d[sizeof(d) - 1] = 0;
        if (pt) { SysAddCheck(checks, "ocr_tools", "ok", d); nOk++; }
        else { SysAddCheck(checks, "ocr_tools", "warn", d); nWarn++; }
    }
#endif

    /* 6. LLM 配置（不泄露密钥） */
    {
        int has = AiHasDeepSeek();
        SysAddCheck(checks, "llm_config", has ? "ok" : "warn",
                    has ? "DeepSeek 已配置" : "DeepSeek 未配置（聊天/语义解析将降级或不可用）");
        if (has) nOk++; else nWarn++;
    }

    /* 7. 存储空间 */
    {
        ULARGE_INTEGER freeAvail;
        double freeMb = 0.0;
        char d[200];
        if (GetDiskFreeSpaceExW(g_dataDir[0] ? g_dataDir : L".", &freeAvail, NULL, NULL))
            freeMb = (double)freeAvail.QuadPart / (1024.0 * 1024.0);
        _snprintf(d, sizeof(d), "disk_free_mb=%lld", (long long)(freeMb + 0.5));
        d[sizeof(d) - 1] = 0;
        if (freeMb > 100.0) { SysAddCheck(checks, "storage", "ok", d); nOk++; }
        else { SysAddCheck(checks, "storage", "warn", d); nWarn++; }
    }

    {
        const char* overall = nFail > 0 ? "fail" : (nWarn > 0 ? "warn" : "ok");
        char txt[128];
        _snprintf(txt, sizeof(txt), "检查 %d 项：ok=%d warn=%d fail=%d", nOk + nWarn + nFail, nOk, nWarn, nFail);
        txt[sizeof(txt) - 1] = 0;
        cJSON_AddBoolToObject(o, "ok", nFail == 0 ? 1 : 0);
        cJSON_AddItemToObject(o, "checks", checks);
        cJSON_AddNumberToObject(summary, "total", nOk + nWarn + nFail);
        cJSON_AddNumberToObject(summary, "ok", nOk);
        cJSON_AddNumberToObject(summary, "warn", nWarn);
        cJSON_AddNumberToObject(summary, "fail", nFail);
        cJSON_AddStringToObject(summary, "overall", overall);
        cJSON_AddStringToObject(summary, "message", txt);
        cJSON_AddStringToObject(o, "overall", overall);
        cJSON_AddItemToObject(o, "summary", summary);
    }
    out = SysJsonDup(o);
    cJSON_Delete(o);
    return out;
}

/* ================================================================== */
/* 三、数据库备份 / 恢复 / 备份列表                                      */
/* ================================================================== */

char* SystemBackupJson(cJSON* req, int* http_status) {
    wchar_t pathW[MAX_PATH * 2];
    char err[320] = "";
    char berr[256] = "";
    char detail[320] = "";
    char sha[65] = "";
    char* pathU8 = NULL;
    char* out = NULL;
    ULONGLONG size = 0;
    static const char* required[] = { "cases", "users", "app_settings", "audit_events" };
    if (http_status) *http_status = 200;
    {
        const char* explicitPath = req ? SysJStr(req, "out_path") : "";
        if (!explicitPath[0] && req) explicitPath = SysJStr(req, "path");
        if (explicitPath[0]) {
            /* 直接构造最小请求对象传入路径解析 */
            cJSON* r2 = cJSON_CreateObject();
            if (!r2) return SysFail(http_status, 500, "E_OOM", "内存不足");
            cJSON_AddStringToObject(r2, "out_path", explicitPath);
            if (!SysResolveExportPath(r2, "out_path", NULL, 0, pathW, (int)(sizeof(pathW) / sizeof(wchar_t)), err, (int)sizeof(err))) {
                cJSON_Delete(r2);
                return SysFail(http_status, 400, "E_BAD_PATH", err[0] ? err : "备份路径不合法");
            }
            cJSON_Delete(r2);
        } else {
            if (!SysResolveExportPath(NULL, "out_path", "backup", 0, pathW, (int)(sizeof(pathW) / sizeof(wchar_t)), err, (int)sizeof(err)))
                return SysFail(http_status, 500, "E_BAD_PATH", err[0] ? err : "无法生成备份路径");
        }
    }
    if (!DbBackupTo(pathW, berr, (int)sizeof(berr)))
        return SysFail(http_status, 500, "E_BACKUP_FAILED", berr[0] ? berr : "数据库备份失败");
    if (!SysCheckDbFileW(pathW, required, 4, detail, (int)sizeof(detail))) {
        char msg[400];
        _snprintf(msg, sizeof(msg), "备份完整性校验失败：%s", detail[0] ? detail : "unknown");
        msg[sizeof(msg) - 1] = 0;
        DeleteFileW(pathW);
        return SysFail(http_status, 500, "E_BACKUP_INTEGRITY", msg);
    }
    size = SysFileSizeW(pathW);
    if (!SysSha256FileW(pathW, sha))
        return SysFail(http_status, 500, "E_HASH_FAILED", "计算备份文件 SHA256 失败");
    pathU8 = W2U8_Alloc(pathW);
    {
        const wchar_t* fn = wcsrchr(pathW, L'\\');
        char* fnU8 = W2U8_Alloc(fn ? fn + 1 : pathW);
        char adetail[320];
        cJSON* o = cJSON_CreateObject();
        if (!o) { free(pathU8); free(fnU8); return SysFail(http_status, 500, "E_OOM", "内存不足"); }
        _snprintf(adetail, sizeof(adetail), "size=%llu sha256=%s integrity=ok", (unsigned long long)size, sha);
        adetail[sizeof(adetail) - 1] = 0;
        Audit("system", "SYSTEM_BACKUP", "db_backup", pathU8 ? pathU8 : "", adetail);
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "path", pathU8 ? pathU8 : "");
        cJSON_AddStringToObject(o, "filename", fnU8 ? fnU8 : "");
        cJSON_AddNumberToObject(o, "size", (double)size);
        cJSON_AddStringToObject(o, "sha256", sha);
        cJSON_AddStringToObject(o, "integrity", "ok");
        cJSON_AddStringToObject(o, "message", "数据库备份完成");
        out = SysJsonDup(o);
        cJSON_Delete(o);
        free(fnU8);
    }
    free(pathU8);
    return out;
}

char* SystemBackupsJson(void) {
    cJSON* o = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    wchar_t exportsW[MAX_PATH * 2], pat[MAX_PATH * 2];
    char* dirU8 = NULL;
    WIN32_FIND_DATAW fd;
    HANDLE h;
    int count = 0;
    char* out = NULL;
    if (!o) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    SysExportsDirW(exportsW, (int)(sizeof(exportsW) / sizeof(wchar_t)));
    _snwprintf(pat, (size_t)(MAX_PATH * 2), L"%s\\*.db", exportsW);
    pat[MAX_PATH * 2 - 1] = 0;
    h = FindFirstFileW(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            const wchar_t* nm = fd.cFileName;
            const char* kind = NULL;
            if (_wcsnicmp(nm, L"backup_", 7) == 0) kind = "backup";
            else if (_wcsnicmp(nm, L"pre_restore_", 12) == 0) kind = "pre_restore";
            else if (_wcsnicmp(nm, L"pre_migrate_", 12) == 0) kind = "pre_migrate";
            if (!kind) continue;
            if (count >= 500) break;
            {
                wchar_t fullW[MAX_PATH * 2];
                char* nmU8 = W2U8_Alloc(nm);
                char* fullU8;
                FILETIME lft;
                SYSTEMTIME st;
                char mt[40] = "";
                cJSON* it = cJSON_CreateObject();
                _snwprintf(fullW, (size_t)(MAX_PATH * 2), L"%s\\%s", exportsW, nm);
                fullW[MAX_PATH * 2 - 1] = 0;
                fullU8 = W2U8_Alloc(fullW);
                if (FileTimeToLocalFileTime(&fd.ftLastWriteTime, &lft) && FileTimeToSystemTime(&lft, &st)) {
                    _snprintf(mt, sizeof(mt), "%04d-%02d-%02d %02d:%02d:%02d",
                              st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
                    mt[sizeof(mt) - 1] = 0;
                }
                if (it) {
                    cJSON_AddStringToObject(it, "name", nmU8 ? nmU8 : "");
                    cJSON_AddStringToObject(it, "path", fullU8 ? fullU8 : "");
                    cJSON_AddNumberToObject(it, "size", (double)(((ULONGLONG)fd.nFileSizeHigh << 32) | fd.nFileSizeLow));
                    cJSON_AddStringToObject(it, "mtime", mt);
                    cJSON_AddStringToObject(it, "kind", kind);
                    cJSON_AddItemToArray(arr, it);
                    count++;
                }
                free(nmU8);
                free(fullU8);
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    dirU8 = W2U8_Alloc(exportsW);
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddStringToObject(o, "dir", dirU8 ? dirU8 : "");
    cJSON_AddItemToObject(o, "backups", arr);
    cJSON_AddNumberToObject(o, "count", count);
    out = SysJsonDup(o);
    cJSON_Delete(o);
    free(dirU8);
    return out;
}

char* SystemAuditRepairJson(cJSON* req, int* http_status) {
    cJSON* cj;
    char* rep = NULL;
    cJSON* rj = NULL;
    char* out = NULL;
    int ok;
    if (http_status) *http_status = 400;
    cj = req ? cJSON_GetObjectItemCaseSensitive(req, "confirm") : NULL;
    if (!cj || !cJSON_IsTrue(cj))
        return SysFail(http_status, 400, "E_CONFIRM_REQUIRED", "审计链修复必须显式确认（confirm:true）");
    ok = AuditRepairChain(&rep);
    if (!rep) return SysFail(http_status, 500, "E_OOM", "内存不足");
    rj = cJSON_Parse(rep);
    free(rep);
    if (!rj) return SysFail(http_status, 500, "E_REPAIR_FAILED", "审计链修复结果解析失败");
    out = SysJsonDup(rj);
    cJSON_Delete(rj);
    if (http_status) *http_status = ok ? 200 : 500;
    return out;
}

char* SystemRestoreJson(cJSON* req, int* http_status) {
    wchar_t backupW[MAX_PATH * 2], preW[MAX_PATH * 2], targetW[MAX_PATH * 2], walW[MAX_PATH * 2], shmW[MAX_PATH * 2];
    char err[320] = "";
    char detail[320] = "";
    char berr[256] = "";
    char* backupU8 = NULL;
    char* preU8 = NULL;
    static const char* required[] = { "cases", "users", "app_settings", "audit_events" };
    cJSON* cj;
    if (http_status) *http_status = 400;
    if (!req) return SysFail(http_status, 400, "E_CONFIRM_REQUIRED", "恢复操作必须显式确认（confirm:true）");
    cj = cJSON_GetObjectItemCaseSensitive(req, "confirm");
    if (!cj || !cJSON_IsTrue(cj))
        return SysFail(http_status, 400, "E_CONFIRM_REQUIRED", "恢复操作必须显式确认（confirm:true）");
    {
        const char* p = SysJStr(req, "path");
        if (!p[0]) return SysFail(http_status, 400, "E_PATH_REQUIRED", "缺少备份文件路径 path");
        if (!SysResolveExportPath(req, "path", NULL, 1, backupW, (int)(sizeof(backupW) / sizeof(wchar_t)), err, (int)sizeof(err)))
            return SysFail(http_status, 400, "E_BAD_PATH", err[0] ? err : "备份文件路径不合法");
    }
    if (!SysCheckDbFileW(backupW, required, 4, detail, (int)sizeof(detail))) {
        char msg[400];
        _snprintf(msg, sizeof(msg), "备份文件校验失败：%s", detail[0] ? detail : "unknown");
        msg[sizeof(msg) - 1] = 0;
        return SysFail(http_status, 400, "E_BACKUP_INVALID", msg);
    }
    if (!SysResolveExportPath(NULL, "path", "pre_restore", 0, preW, (int)(sizeof(preW) / sizeof(wchar_t)), err, (int)sizeof(err)))
        return SysFail(http_status, 500, "E_BAD_PATH", err[0] ? err : "无法生成恢复前备份路径");
    backupU8 = W2U8_Alloc(backupW);
    preU8 = W2U8_Alloc(preW);
    if (!backupU8 || !preU8) {
        free(backupU8); free(preU8);
        return SysFail(http_status, 500, "E_OOM", "内存不足");
    }

    /* 旧库先写恢复开始审计 */
    {
        char ad[320];
        _snprintf(ad, sizeof(ad), "pre_backup=%s", preU8);
        ad[sizeof(ad) - 1] = 0;
        Audit("system", "SYSTEM_RESTORE_START", "db_restore", backupU8, ad);
    }

    DbLock();
    if (!DbBackupTo(preW, berr, (int)sizeof(berr))) {
        DbUnlock();
        free(backupU8); free(preU8);
        {
            char msg[400];
            _snprintf(msg, sizeof(msg), "恢复前备份当前数据库失败：%s", berr[0] ? berr : "unknown");
            msg[sizeof(msg) - 1] = 0;
            return SysFail(http_status, 500, "E_PRE_BACKUP_FAILED", msg);
        }
    }
    _snwprintf(targetW, (size_t)(MAX_PATH * 2), L"%s\\xizhao.db", g_dataDir);
    targetW[MAX_PATH * 2 - 1] = 0;
    _snwprintf(walW, (size_t)(MAX_PATH * 2), L"%s-wal", targetW);
    walW[MAX_PATH * 2 - 1] = 0;
    _snwprintf(shmW, (size_t)(MAX_PATH * 2), L"%s-shm", targetW);
    shmW[MAX_PATH * 2 - 1] = 0;

    DbClose();
    DeleteFileW(walW);
    DeleteFileW(shmW);
    if (!CopyFileW(backupW, targetW, FALSE)) {
        DWORD e = GetLastError();
        int reopened = DbOpen();
        DbUnlock();
        free(backupU8); free(preU8);
        {
            char msg[300];
            _snprintf(msg, sizeof(msg), "替换数据库文件失败（错误码 %lu）%s", (unsigned long)e, reopened ? "" : "；且旧库重新打开失败");
            msg[sizeof(msg) - 1] = 0;
            return SysFail(http_status, 500, "E_COPY_FAILED", msg);
        }
    }
    if (!DbOpen() || !g_db) {
        /* 回滚到恢复前备份 */
        int rbOk;
        DbClose();
        DeleteFileW(walW);
        DeleteFileW(shmW);
        CopyFileW(preW, targetW, FALSE);
        rbOk = DbOpen();
        DbUnlock();
        free(backupU8); free(preU8);
        {
            char msg[400];
            _snprintf(msg, sizeof(msg), "恢复后重新打开数据库失败，%s", rbOk ? "已回滚到恢复前备份" : "且回滚重新打开失败");
            msg[sizeof(msg) - 1] = 0;
            return SysFail(http_status, 500, "E_REOPEN_FAILED", msg);
        }
    }
    /* 重新打开后再次快速校验 */
    {
        char* qc = DbScalar("PRAGMA quick_check", NULL, 0);
        int qcOk = (qc && strcmp(qc, "ok") == 0);
        free(qc);
        if (!qcOk) {
            int rbOk;
            DbClose();
            DeleteFileW(walW);
            DeleteFileW(shmW);
            CopyFileW(preW, targetW, FALSE);
            rbOk = DbOpen();
            DbUnlock();
            free(backupU8); free(preU8);
            {
                char msg[400];
                _snprintf(msg, sizeof(msg), "恢复后数据库完整性校验失败，%s", rbOk ? "已回滚到恢复前备份" : "且回滚重新打开失败");
                msg[sizeof(msg) - 1] = 0;
                return SysFail(http_status, 500, "E_POST_CHECK_FAILED", msg);
            }
        }
    }
    {
        char ad[320];
        _snprintf(ad, sizeof(ad), "pre_backup=%s quick_check=ok", preU8);
        ad[sizeof(ad) - 1] = 0;
        Audit("system", "SYSTEM_RESTORE_DONE", "db_restore", backupU8, ad);
    }
    DbUnlock();

    {
        cJSON* o = cJSON_CreateObject();
        char* out;
        if (!o) { free(backupU8); free(preU8); return SysFail(http_status, 500, "E_OOM", "内存不足"); }
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "restored_from", backupU8);
        cJSON_AddStringToObject(o, "pre_backup", preU8);
        cJSON_AddStringToObject(o, "quick_check", "ok");
        cJSON_AddStringToObject(o, "message", "数据库已从备份恢复");
        out = SysJsonDup(o);
        cJSON_Delete(o);
        free(backupU8); free(preU8);
        if (http_status) *http_status = 200;
        return out;
    }
}

/* ================================================================== */
/* 四、Agent 行动账本（agent_checkpoints）与回滚                         */
/* ================================================================== */

char* SystemAgentCheckpointsJson(const char* run_id, int limit) {
    cJSON* o = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    sqlite3_stmt* st = NULL;
    char* out = NULL;
    if (!o) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    if (limit <= 0) limit = 100;
    if (limit > 500) limit = 500;
    DbLock();
    SystemCheckpointEnsureTables();
    if (g_db && S.prepare_v2(g_db,
            "SELECT id,COALESCE(run_id,''),COALESCE(step_key,''),COALESCE(scope,''),COALESCE(target_table,''),"
            "COALESCE(target_id,''),COALESCE(before_json,'{}'),COALESCE(undo_spec,'{}'),COALESCE(created_at,'') "
            "FROM agent_checkpoints WHERE (?1='' OR run_id=?1) ORDER BY created_at DESC, rowid DESC LIMIT ?2",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, run_id ? run_id : "", -1, SQLITE_TRANSIENT);
        S.bind_int64(st, 2, limit);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* it = cJSON_CreateObject();
            const char* undoStr;
            int rollbackable = 0, rolledBack = 0, supported = 0;
            if (!it) continue;
            cJSON_AddStringToObject(it, "id", (const char*)S.column_text(st, 0));
            cJSON_AddStringToObject(it, "run_id", (const char*)S.column_text(st, 1));
            cJSON_AddStringToObject(it, "step_key", (const char*)S.column_text(st, 2));
            cJSON_AddStringToObject(it, "scope", (const char*)S.column_text(st, 3));
            cJSON_AddStringToObject(it, "target_table", (const char*)S.column_text(st, 4));
            cJSON_AddStringToObject(it, "target_id", (const char*)S.column_text(st, 5));
            cJSON_AddStringToObject(it, "before_json", (const char*)S.column_text(st, 6));
            undoStr = (const char*)S.column_text(st, 7);
            cJSON_AddStringToObject(it, "undo_spec", undoStr ? undoStr : "{}");
            cJSON_AddStringToObject(it, "created_at", (const char*)S.column_text(st, 8));
            {
                cJSON* uj = undoStr ? cJSON_Parse(undoStr) : NULL;
                if (uj) {
                    cJSON* sp = cJSON_GetObjectItemCaseSensitive(uj, "supported");
                    if (sp && cJSON_IsTrue(sp)) supported = 1;
                    if (cJSON_GetObjectItemCaseSensitive(uj, "rolled_back_at")) rolledBack = 1;
                    cJSON_Delete(uj);
                }
            }
            rollbackable = supported && !rolledBack;
            cJSON_AddBoolToObject(it, "supported", supported ? 1 : 0);
            cJSON_AddBoolToObject(it, "rollbackable", rollbackable ? 1 : 0);
            cJSON_AddBoolToObject(it, "rolled_back", rolledBack ? 1 : 0);
            cJSON_AddItemToArray(arr, it);
        }
        S.finalize(st);
    }
    DbUnlock();
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddItemToObject(o, "checkpoints", arr);
    cJSON_AddNumberToObject(o, "count", cJSON_GetArraySize(arr));
    out = SysJsonDup(o);
    cJSON_Delete(o);
    return out;
}

static int SysRollbackTableAllowed(const char* t) {
    return t && (!strcmp(t, "cases") || !strcmp(t, "evidence") || !strcmp(t, "documents") ||
                 !strcmp(t, "properties") || !strcmp(t, "deadlines"));
}

static int SysRollbackColAllowed(const char* c) {
    return c && (!strcmp(c, "status") || !strcmp(c, "seal_hash") || !strcmp(c, "due_at"));
}

char* SystemAgentRollbackJson(cJSON* req, int* http_status) {
    const char* cid = "";
    cJSON* cj = req ? cJSON_GetObjectItemCaseSensitive(req, "confirm") : NULL;
    char* out = NULL;
    if (http_status) *http_status = 400;
    if (!cj || !cJSON_IsTrue(cj))
        return SysFail(http_status, 400, "E_CONFIRM_REQUIRED", "回滚操作必须显式确认（confirm:true）");
    cid = req ? SysJStr(req, "checkpoint_id") : "";
    if (!cid[0] && req) cid = SysJStr(req, "id");
    if (!cid[0]) return SysFail(http_status, 400, "E_CHECKPOINT_REQUIRED", "缺少 checkpoint_id");
    {
        char* tool = NULL, *undoStr = NULL, *beforeStr = NULL, *runId = NULL;
        int found = 0;
        cJSON* undo = NULL;
        cJSON* before = NULL;
        cJSON* colsArr = NULL;
        DbLock();
        SystemCheckpointEnsureTables();
        if (g_db) {
            sqlite3_stmt* st = NULL;
            if (S.prepare_v2(g_db,
                    "SELECT COALESCE(step_key,''),COALESCE(target_table,''),COALESCE(target_id,''),"
                    "COALESCE(before_json,'{}'),COALESCE(undo_spec,'{}'),COALESCE(run_id,'') "
                    "FROM agent_checkpoints WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                if (S.step(st) == SQLITE_ROW) {
                    found = 1;
                    tool = _strdup((const char*)S.column_text(st, 0));
                    undoStr = _strdup((const char*)S.column_text(st, 4));
                    beforeStr = _strdup((const char*)S.column_text(st, 3));
                    runId = _strdup((const char*)S.column_text(st, 5));
                }
                S.finalize(st);
            }
        }
        if (!found) {
            DbUnlock();
            free(tool); free(undoStr); free(beforeStr); free(runId);
            return SysFail(http_status, 404, "E_CHECKPOINT_NOT_FOUND", "检查点不存在");
        }
        undo = cJSON_Parse(undoStr ? undoStr : "{}");
        before = cJSON_Parse(beforeStr ? beforeStr : "{}");
        {
            cJSON* sup = undo ? cJSON_GetObjectItemCaseSensitive(undo, "supported") : NULL;
            cJSON* rb = undo ? cJSON_GetObjectItemCaseSensitive(undo, "rolled_back_at") : NULL;
            if (rb && cJSON_IsString(rb) && rb->valuestring && rb->valuestring[0]) {
                DbUnlock();
                cJSON_Delete(undo); cJSON_Delete(before);
                free(tool); free(undoStr); free(beforeStr); free(runId);
                return SysFail(http_status, 409, "E_ALREADY_ROLLED_BACK", "该检查点已回滚，不能重复回滚");
            }
            if (!sup || !cJSON_IsTrue(sup)) {
                const char* reason = undo ? SysJStr(undo, "reason") : "";
                char msg[300];
                _snprintf(msg, sizeof(msg), "该操作类型不支持自动回滚%s%s", reason[0] ? "：" : "", reason);
                msg[sizeof(msg) - 1] = 0;
                DbUnlock();
                cJSON_Delete(undo); cJSON_Delete(before);
                free(tool); free(undoStr); free(beforeStr); free(runId);
                return SysFail(http_status, 400, "E_ROLLBACK_UNSUPPORTED", msg);
            }
        }
        {
            const char* table = undo ? SysJStr(undo, "table") : "";
            const char* id = undo ? SysJStr(undo, "id") : "";
            const char* actor = req ? SysJStr(req, "actor") : "";
            char vals[3][512];
            const char* cols[3];
            int ncols = 0;
            int ok = 0;
            if (!SysRollbackTableAllowed(table) || !id[0]) {
                DbUnlock();
                cJSON_Delete(undo); cJSON_Delete(before);
                free(tool); free(undoStr); free(beforeStr); free(runId);
                return SysFail(http_status, 400, "E_BAD_CHECKPOINT", "检查点目标不合法");
            }
            colsArr = cJSON_GetObjectItemCaseSensitive(undo, "columns");
            if (!colsArr || !cJSON_IsArray(colsArr) || cJSON_GetArraySize(colsArr) <= 0 || cJSON_GetArraySize(colsArr) > 3) {
                DbUnlock();
                cJSON_Delete(undo); cJSON_Delete(before);
                free(tool); free(undoStr); free(beforeStr); free(runId);
                return SysFail(http_status, 400, "E_BAD_CHECKPOINT", "检查点缺少可恢复字段");
            }
            for (int i = 0; i < cJSON_GetArraySize(colsArr) && ncols < 3; i++) {
                cJSON* ci = cJSON_GetArrayItem(colsArr, i);
                const char* cn = (ci && cJSON_IsString(ci) && ci->valuestring) ? ci->valuestring : "";
                if (!SysRollbackColAllowed(cn)) {
                    DbUnlock();
                    cJSON_Delete(undo); cJSON_Delete(before);
                    free(tool); free(undoStr); free(beforeStr); free(runId);
                    return SysFail(http_status, 400, "E_BAD_CHECKPOINT", "检查点包含不允许恢复的字段");
                }
                if (!SysColString(before, cn, vals[ncols], (int)sizeof(vals[ncols]))) {
                    DbUnlock();
                    cJSON_Delete(undo); cJSON_Delete(before);
                    free(tool); free(undoStr); free(beforeStr); free(runId);
                    return SysFail(http_status, 400, "E_BAD_CHECKPOINT", "检查点缺少恢复字段原值");
                }
                cols[ncols++] = cn;
            }
            if (!actor[0]) actor = "system";
            if (S.exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
                DbUnlock();
                cJSON_Delete(undo); cJSON_Delete(before);
                free(tool); free(undoStr); free(beforeStr); free(runId);
                return SysFail(http_status, 500, "E_DB_BUSY", "数据库忙，请稍后重试");
            }
            {
                char sql[256];
                sqlite3_stmt* st = NULL;
                int stepRc, ch;
                int pos = _snprintf(sql, sizeof(sql), "UPDATE %s SET ", table);
                for (int i = 0; i < ncols; i++) {
                    pos += _snprintf(sql + pos, sizeof(sql) - (size_t)pos, "%s%s=?", i ? "," : "", cols[i]);
                }
                _snprintf(sql + pos, sizeof(sql) - (size_t)pos, " WHERE id=?");
                sql[sizeof(sql) - 1] = 0;
                if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) {
                    S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
                    DbUnlock();
                    cJSON_Delete(undo); cJSON_Delete(before);
                    free(tool); free(undoStr); free(beforeStr); free(runId);
                    return SysFail(http_status, 500, "E_ROLLBACK_FAILED", "构造回滚更新失败");
                }
                for (int i = 0; i < ncols; i++) S.bind_text(st, i + 1, vals[i], -1, SQLITE_TRANSIENT);
                S.bind_text(st, ncols + 1, id, -1, SQLITE_TRANSIENT);
                stepRc = S.step(st);
                ch = (S.changes ? S.changes(g_db) : 0);
                S.finalize(st);
                if (stepRc != SQLITE_DONE || ch <= 0) {
                    S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
                    DbUnlock();
                    cJSON_Delete(undo); cJSON_Delete(before);
                    free(tool); free(undoStr); free(beforeStr); free(runId);
                    return SysFail(http_status, 409, "E_TARGET_NOT_FOUND", "目标记录不存在或状态未变化，回滚未执行");
                }
            }
            {
                char at[32];
                char* newSpec = NULL;
                NowStr(at, sizeof(at));
                cJSON_AddStringToObject(undo, "rolled_back_at", at);
                cJSON_AddStringToObject(undo, "rolled_back_by", actor);
                newSpec = cJSON_PrintUnformatted(undo);
                if (newSpec) {
                    const char* ps[2] = { newSpec, cid };
                    DbRun("UPDATE agent_checkpoints SET undo_spec=? WHERE id=?", ps, 2);
                    free(newSpec);
                }
            }
            if (S.exec(g_db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
                S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
                DbUnlock();
                cJSON_Delete(undo); cJSON_Delete(before);
                free(tool); free(undoStr); free(beforeStr); free(runId);
                return SysFail(http_status, 500, "E_ROLLBACK_FAILED", "回滚提交失败");
            }
            ok = 1;
            {
                char detail[512];
                char colList[128] = "";
                for (int i = 0; i < ncols; i++) {
                    if (i) strncat(colList, ",", sizeof(colList) - strlen(colList) - 1);
                    strncat(colList, cols[i], sizeof(colList) - strlen(colList) - 1);
                }
                _snprintf(detail, sizeof(detail), "tool=%s table=%s id=%s columns=%s", tool ? tool : "", table, id, colList);
                detail[sizeof(detail) - 1] = 0;
                Audit(actor, "AGENT_ROLLBACK", "agent_checkpoint", cid, detail);
            }
            if (ok) {
                cJSON* o = cJSON_CreateObject();
                if (!o) {
                    DbUnlock();
                    cJSON_Delete(undo); cJSON_Delete(before);
                    free(tool); free(undoStr); free(beforeStr); free(runId);
                    return SysFail(http_status, 500, "E_OOM", "内存不足");
                }
                cJSON_AddBoolToObject(o, "ok", 1);
                cJSON_AddStringToObject(o, "checkpoint_id", cid);
                cJSON_AddStringToObject(o, "run_id", runId ? runId : "");
                cJSON_AddStringToObject(o, "tool", tool ? tool : "");
                cJSON_AddStringToObject(o, "target_table", table);
                cJSON_AddStringToObject(o, "target_id", id);
                {
                    cJSON* rcols = cJSON_CreateArray();
                    for (int i = 0; i < ncols; i++) cJSON_AddItemToArray(rcols, cJSON_CreateString(cols[i]));
                    cJSON_AddItemToObject(o, "restored_columns", rcols);
                }
                cJSON_AddStringToObject(o, "message", "已回滚到操作前状态");
                out = SysJsonDup(o);
                cJSON_Delete(o);
                if (http_status) *http_status = 200;
            }
            DbUnlock();
        }
        cJSON_Delete(undo);
        cJSON_Delete(before);
        free(tool);
        free(undoStr);
        free(beforeStr);
        free(runId);
        return out ? out : SysFail(http_status, 500, "E_ROLLBACK_FAILED", "回滚失败");
    }
}
