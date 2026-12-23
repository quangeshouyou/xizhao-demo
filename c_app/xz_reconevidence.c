/* xz_reconevidence.c - 犀照「重建结果自动登记为证据并写入哈希链审计」模块（C99 / 双端同源）
 *
 * 流程：
 *   1) 校验请求：case_id / title / type 必填；file_path 或 sha256 至少一个；
 *      校验 case 存在（支持案件 id 或案号）；sha256 须为 64 位十六进制。
 *   2) 哈希：给了 sha256 则校验后直接使用（hash_source=provided）；
 *      否则读取本机 file_path（只读，64KB 分块流式）计算标准 SHA-256（hash_source=file），
 *      并记录 size_bytes（0 < size <= 512MB；拒绝 UNC/网络路径、空文件、超限文件）。
 *   3) 去重：同 case_id 已存在同 hash（忽略大小写）的 evidence 时，不重复插入、不重复审计，
 *      返回已有记录（dedup=true, audited=false）。
 *   4) 插入：按 evidence 实际列绑定插入（id 由 NewId 生成并查重，code=REC-<hash前8> 冲突加后缀，
 *      status=DISCOVERED，type=请求规范代码，description 合并 title/描述/文件名/model_id）。
 *   5) 审计：调用 db.c 的 Audit(actor, "RECON_EVIDENCE_REGISTER", "evidence", evidence_id, detail)
 *      写入 audit_events 哈希链；审计失败时 audited=false 并附 warning（证据插入不回滚）。
 *
 * 只依赖 db.h（DbLock/DbRun/DbRunEx/NewId/NowStr/Audit/g_db/S）与 cJSON；
 * 不修改任何已有表结构；不读取网络；不写文件；不伪造哈希。
 * 兼容：C99 / OHOS clang（不出现多字节字符常量）。 */
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdint.h>
#include <time.h>
#include "db.h"
#include "cJSON.h"
#include "xz_reconevidence.h"

#ifndef ERROR_INVALID_NAME
#define ERROR_INVALID_NAME 123
#endif

/* ================= 常量 ================= */

#define RC_TOOL_NAME      "recon_register"
#define RC_MAX_FILE_SIZE  (512ULL * 1024ULL * 1024ULL)   /* 512MB 上限 */
#define RC_READ_BUF_SIZE  (64 * 1024)
#define RC_EVID_COLS      "id,case_id,code,type,status,source,hash,description,collected_at"
#define RC_DEFAULT_SOURCE "照片3DGS重建"
#define RC_DEFAULT_STATUS "DISCOVERED"
#define RC_DEFAULT_ACTOR  "api"
#define RC_AUDIT_ACTION   "RECON_EVIDENCE_REGISTER"

/* ================= 基础字符串工具 ================= */

static char* RcPrint(cJSON* o) {
    char* s;
    if (!o) return _strdup("{\"ok\":false,\"tool\":\"recon_register\",\"code\":\"DB_ERROR\",\"message\":\"内存不足\"}");
    s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s ? s : _strdup("{\"ok\":false,\"tool\":\"recon_register\",\"code\":\"DB_ERROR\",\"message\":\"结果序列化失败\"}");
}

/* 失败：写 err 并返回 ok:false JSON（绝不返回 NULL）；code 为约定错误码 */
static char* RcFail(const char* code, const char* msg, char* err, int err_cap) {
    cJSON* o;
    const char* m = (msg && msg[0]) ? msg : "操作失败";
    const char* c = (code && code[0]) ? code : "BAD_REQUEST";
    if (err && err_cap > 0) {
        _snprintf(err, (size_t)err_cap, "%s", m);
        err[err_cap - 1] = 0;
    }
    o = cJSON_CreateObject();
    if (!o) return _strdup("{\"ok\":false,\"tool\":\"recon_register\",\"code\":\"DB_ERROR\",\"message\":\"内存不足\"}");
    cJSON_AddBoolToObject(o, "ok", 0);
    cJSON_AddStringToObject(o, "tool", RC_TOOL_NAME);
    cJSON_AddStringToObject(o, "code", c);
    cJSON_AddStringToObject(o, "message", m);
    return RcPrint(o);
}

static int RcIsSpace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/* 按 UTF-8 字符边界截断到 maxBytes 字节（不切坏多字节汉字） */
static void RcClipUtf8(char* dst, int cap, const char* src, int maxBytes) {
    size_t slen, n, maxb;
    if (!dst || cap <= 0) return;
    dst[0] = 0;
    if (!src) return;
    slen = strlen(src);
    maxb = (size_t)(maxBytes > 0 ? maxBytes : 0);
    n = slen < maxb ? slen : maxb;
    if (n >= (size_t)cap) n = (size_t)cap - 1;
    if (n < slen) {
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    if (n > 0) memcpy(dst, src, n);
    dst[n] = 0;
}

/* 去首尾空白 + 按 UTF-8 边界截断到 maxBytes 字节 */
static void RcTrimClip(char* dst, int cap, const char* src, int maxBytes) {
    size_t i = 0, j, slen, maxb, n;
    if (!dst || cap <= 0) return;
    dst[0] = 0;
    if (!src) return;
    while (src[i] && RcIsSpace(src[i])) i++;
    j = strlen(src);
    while (j > i && RcIsSpace(src[j - 1])) j--;
    slen = j - i;
    maxb = (size_t)(maxBytes > 0 ? maxBytes : 0);
    n = slen < maxb ? slen : maxb;
    if (n >= (size_t)cap) n = (size_t)cap - 1;
    if (n < slen) {
        while (n > 0 && ((unsigned char)src[i + n] & 0xC0) == 0x80) n--;
    }
    if (n > 0) memcpy(dst, src + i, n);
    dst[n] = 0;
}

/* 读取 JSON 字段（字符串/数字/布尔）为文本，再做去空白 + UTF-8 截断 */
static void RcJTextTrim(cJSON* root, const char* key, char* out, int cap, int maxBytes) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(root, key);
    char num[64];
    const char* s = NULL;
    if (out && cap > 0) out[0] = 0;
    if (!v || !out || cap <= 0) return;
    if (cJSON_IsString(v) && v->valuestring) s = v->valuestring;
    else if (cJSON_IsNumber(v)) { _snprintf(num, sizeof(num), "%.10g", v->valuedouble); num[sizeof(num) - 1] = 0; s = num; }
    else if (cJSON_IsBool(v)) s = cJSON_IsTrue(v) ? "true" : "false";
    if (s) RcTrimClip(out, cap, s, maxBytes);
}

/* 当前 UTC ISO 时间：YYYY-MM-DDTHH:MM:SSZ */
static void RcNowIsoUtc(char* out, int cap) {
    time_t t = time(NULL);
    struct tm tmv;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (gmtime_s(&tmv, &t) == 0) strftime(out, (size_t)cap, "%Y-%m-%dT%H:%M:%SZ", &tmv);
    out[cap - 1] = 0;
}

/* 取路径的 basename（同时识别 / 与 \） */
static void RcBasename(const char* path, char* out, int cap) {
    const char* p;
    const char* base;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!path) return;
    base = path;
    for (p = path; *p; p++) {
        if (*p == '\\' || *p == '/') base = p + 1;
    }
    RcClipUtf8(out, cap, base, cap - 1);
}

/* ================= 内置标准 SHA-256（自包含，兼容 OHOS clang） ================= */

typedef struct RcSha256 {
    uint32_t state[8];
    unsigned long long bitlen;
    unsigned char data[64];
    size_t datalen;
} RcSha256;

static const uint32_t RC_SHA256_K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static uint32_t RcRotr(uint32_t x, int n) {
    return (x >> n) | (x << (32 - n));
}

static void RcShaTransform(RcSha256* c, const unsigned char* p) {
    uint32_t m[64];
    uint32_t a, b, cc, d, e, f, g, h, t1, t2;
    int i;
    for (i = 0; i < 16; i++) {
        m[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
               ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
    }
    for (i = 16; i < 64; i++) {
        uint32_t s0 = RcRotr(m[i - 15], 7) ^ RcRotr(m[i - 15], 18) ^ (m[i - 15] >> 3);
        uint32_t s1 = RcRotr(m[i - 2], 17) ^ RcRotr(m[i - 2], 19) ^ (m[i - 2] >> 10);
        m[i] = m[i - 16] + s0 + m[i - 7] + s1;
    }
    a = c->state[0]; b = c->state[1]; cc = c->state[2]; d = c->state[3];
    e = c->state[4]; f = c->state[5]; g = c->state[6]; h = c->state[7];
    for (i = 0; i < 64; i++) {
        uint32_t S1 = RcRotr(e, 6) ^ RcRotr(e, 11) ^ RcRotr(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t S0, maj;
        t1 = h + S1 + ch + RC_SHA256_K[i] + m[i];
        S0 = RcRotr(a, 2) ^ RcRotr(a, 13) ^ RcRotr(a, 22);
        maj = (a & b) ^ (a & cc) ^ (b & cc);
        t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->state[0] += a; c->state[1] += b; c->state[2] += cc; c->state[3] += d;
    c->state[4] += e; c->state[5] += f; c->state[6] += g; c->state[7] += h;
}

static void RcShaInit(RcSha256* c) {
    c->datalen = 0;
    c->bitlen = 0;
    c->state[0] = 0x6a09e667u; c->state[1] = 0xbb67ae85u; c->state[2] = 0x3c6ef372u; c->state[3] = 0xa54ff53au;
    c->state[4] = 0x510e527fu; c->state[5] = 0x9b05688cu; c->state[6] = 0x1f83d9abu; c->state[7] = 0x5be0cd19u;
}

static void RcShaUpdate(RcSha256* c, const unsigned char* data, size_t len) {
    size_t i;
    for (i = 0; i < len; i++) {
        c->data[c->datalen++] = data[i];
        if (c->datalen == 64) {
            RcShaTransform(c, c->data);
            c->bitlen += 512ULL;
            c->datalen = 0;
        }
    }
}

static void RcShaFinal(RcSha256* c, unsigned char out[32]) {
    size_t i = c->datalen;
    unsigned long long bits = c->bitlen + (unsigned long long)c->datalen * 8ULL;
    c->data[i++] = 0x80;
    if (i > 56) {
        while (i < 64) c->data[i++] = 0;
        RcShaTransform(c, c->data);
        i = 0;
    }
    while (i < 56) c->data[i++] = 0;
    for (i = 0; i < 8; i++) c->data[56 + i] = (unsigned char)((bits >> (56 - i * 8)) & 0xffULL);
    RcShaTransform(c, c->data);
    for (i = 0; i < 4; i++) {
        out[i] = (unsigned char)((c->state[0] >> (24 - i * 8)) & 0xffu);
        out[4 + i] = (unsigned char)((c->state[1] >> (24 - i * 8)) & 0xffu);
        out[8 + i] = (unsigned char)((c->state[2] >> (24 - i * 8)) & 0xffu);
        out[12 + i] = (unsigned char)((c->state[3] >> (24 - i * 8)) & 0xffu);
        out[16 + i] = (unsigned char)((c->state[4] >> (24 - i * 8)) & 0xffu);
        out[20 + i] = (unsigned char)((c->state[5] >> (24 - i * 8)) & 0xffu);
        out[24 + i] = (unsigned char)((c->state[6] >> (24 - i * 8)) & 0xffu);
        out[28 + i] = (unsigned char)((c->state[7] >> (24 - i * 8)) & 0xffu);
    }
}

static void RcHexLower(const unsigned char* in, size_t n, char* out) {
    static const char* h = "0123456789abcdef";
    size_t i;
    for (i = 0; i < n; i++) {
        out[i * 2] = h[in[i] >> 4];
        out[i * 2 + 1] = h[in[i] & 15];
    }
    out[n * 2] = 0;
}

/* ================= 文件 SHA-256（本机只读，64KB 分块流式计算） ================= */

/* 返回 0 成功；非 0 失败并填 code_out/msg_out */
static int RcHashFile(const char* path_utf8, char out[65], long long* size_out,
                      const char** code_out, char* msg_out, int msg_cap) {
    wchar_t* wpath = NULL;
    DWORD attr;
    HANDLE h;
    LARGE_INTEGER li;
    RcSha256 ctx;
    unsigned char buf[RC_READ_BUF_SIZE];
    unsigned char digest[32];
    DWORD rd = 0;

    if (code_out) *code_out = "HASH_FAILED";
    if (msg_out && msg_cap > 0) msg_out[0] = 0;
    if (size_out) *size_out = 0;
    if (out) out[0] = 0;

    if (!path_utf8 || !path_utf8[0]) {
        if (code_out) *code_out = "BAD_REQUEST";
        _snprintf(msg_out, (size_t)msg_cap, "%s", "file_path 不能为空");
        return -1;
    }
    /* 不读网络：拒绝 UNC 路径（\\server\share 或 //server/share） */
    if ((path_utf8[0] == '\\' && path_utf8[1] == '\\') ||
        (path_utf8[0] == '/' && path_utf8[1] == '/')) {
        if (code_out) *code_out = "BAD_REQUEST";
        _snprintf(msg_out, (size_t)msg_cap, "%s", "不支持网络/UNC 路径，仅接受本机文件路径");
        return -1;
    }

    wpath = (wchar_t*)U82W_Alloc(path_utf8);
    if (!wpath) {
        if (code_out) *code_out = "HASH_FAILED";
        _snprintf(msg_out, (size_t)msg_cap, "%s", "路径内存分配失败");
        return -1;
    }

    attr = GetFileAttributesW(wpath);
    if (attr == INVALID_FILE_ATTRIBUTES) {
        if (code_out) *code_out = "FILE_NOT_FOUND";
        _snprintf(msg_out, (size_t)msg_cap, "%s", "文件不存在或路径不可访问");
        free(wpath);
        return -1;
    }
    if (attr & FILE_ATTRIBUTE_DIRECTORY) {
        if (code_out) *code_out = "FILE_NOT_FOUND";
        _snprintf(msg_out, (size_t)msg_cap, "%s", "路径是目录而非文件");
        free(wpath);
        return -1;
    }

    h = CreateFileW(wpath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    free(wpath);
    wpath = NULL;
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND || e == ERROR_INVALID_NAME) {
            if (code_out) *code_out = "FILE_NOT_FOUND";
            _snprintf(msg_out, (size_t)msg_cap, "%s", "文件不存在或路径不可访问");
        } else {
            if (code_out) *code_out = "HASH_FAILED";
            _snprintf(msg_out, (size_t)msg_cap, "%s", "文件无法读取（权限或占用）");
        }
        return -1;
    }

    if (!GetFileSizeEx(h, &li)) {
        CloseHandle(h);
        if (code_out) *code_out = "HASH_FAILED";
        _snprintf(msg_out, (size_t)msg_cap, "%s", "无法获取文件大小");
        return -1;
    }
    if (li.QuadPart <= 0) {
        CloseHandle(h);
        if (code_out) *code_out = "BAD_REQUEST";
        _snprintf(msg_out, (size_t)msg_cap, "%s", "文件为空（0 字节），无法计算哈希");
        return -1;
    }
    if ((unsigned long long)li.QuadPart > RC_MAX_FILE_SIZE) {
        CloseHandle(h);
        if (code_out) *code_out = "BAD_REQUEST";
        _snprintf(msg_out, (size_t)msg_cap, "%s", "文件超过 512MB 上限，拒绝登记");
        return -1;
    }
    if (size_out) *size_out = (long long)li.QuadPart;

    RcShaInit(&ctx);
    for (;;) {
        if (!ReadFile(h, buf, (DWORD)sizeof(buf), &rd, NULL)) {
            CloseHandle(h);
            if (code_out) *code_out = "HASH_FAILED";
            _snprintf(msg_out, (size_t)msg_cap, "%s", "文件读取失败，无法计算哈希");
            return -1;
        }
        if (rd == 0) break;
        RcShaUpdate(&ctx, buf, (size_t)rd);
    }
    CloseHandle(h);
    RcShaFinal(&ctx, digest);
    RcHexLower(digest, 32, out);
    return 0;
}

/* 校验 64 位十六进制 sha256；合法返回 1，并把小写结果写入 out（至少 65 字节） */
static int RcNormalizeSha256(const char* in, char out[65]) {
    size_t i;
    if (out) out[0] = 0;
    if (!in || strlen(in) != 64) return 0;
    for (i = 0; i < 64; i++) {
        unsigned char c = (unsigned char)in[i];
        if (!isxdigit(c)) return 0;
    }
    for (i = 0; i < 64; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c >= 'A' && c <= 'F') c = (unsigned char)(c - 'A' + 'a');
        out[i] = (char)c;
    }
    out[64] = 0;
    return 1;
}

/* ================= 数据库辅助 ================= */

static const char* RcCol(sqlite3_stmt* st, int i) {
    const unsigned char* t = S.column_text(st, i);
    return t ? (const char*)t : "";
}

static cJSON* RcEvidenceFromStmt(sqlite3_stmt* st) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddStringToObject(o, "id", RcCol(st, 0));
    cJSON_AddStringToObject(o, "code", RcCol(st, 2));
    cJSON_AddStringToObject(o, "case_id", RcCol(st, 1));
    cJSON_AddStringToObject(o, "type", RcCol(st, 3));
    cJSON_AddStringToObject(o, "status", RcCol(st, 4));
    cJSON_AddStringToObject(o, "source", RcCol(st, 5));
    cJSON_AddStringToObject(o, "hash", RcCol(st, 6));
    cJSON_AddStringToObject(o, "description", RcCol(st, 7));
    cJSON_AddStringToObject(o, "collected_at", RcCol(st, 8));
    return o;
}

/* 查已存在同 case + 同 hash 的 evidence；返回 cJSON 对象或 NULL */
static cJSON* RcFindByHash(const char* case_id, const char* hash) {
    cJSON* out = NULL;
    sqlite3_stmt* st = NULL;
    if (!g_db || !case_id || !hash) return NULL;
    DbLock();
    if (S.prepare_v2(g_db,
            "SELECT " RC_EVID_COLS " FROM evidence "
            "WHERE case_id=? AND lower(hash)=lower(?) ORDER BY collected_at ASC LIMIT 1",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, case_id, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, hash, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) out = RcEvidenceFromStmt(st);
        S.finalize(st);
    }
    DbUnlock();
    return out;
}

/* 案件 id 解析：支持案件 id 或案号；返回 malloc 的实际 cases.id，未找到返回 NULL */
static char* RcResolveCaseId(const char* in) {
    char* out = NULL;
    sqlite3_stmt* st = NULL;
    if (!g_db || !in || !in[0]) return NULL;
    DbLock();
    if (S.prepare_v2(g_db, "SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, in, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, in, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            const unsigned char* t = S.column_text(st, 0);
            out = _strdup(t ? (const char*)t : "");
        }
        S.finalize(st);
    }
    DbUnlock();
    if (out && out[0]) return out;
    free(out);
    return NULL;
}

static int RcIdExists(const char* id) {
    int exists = 0;
    sqlite3_stmt* st = NULL;
    if (!g_db || !id) return 0;
    DbLock();
    if (S.prepare_v2(g_db, "SELECT 1 FROM evidence WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) exists = 1;
        S.finalize(st);
    }
    DbUnlock();
    return exists;
}

static int RcCodeExists(const char* code) {
    int exists = 0;
    sqlite3_stmt* st = NULL;
    if (!g_db || !code) return 0;
    DbLock();
    if (S.prepare_v2(g_db, "SELECT 1 FROM evidence WHERE code=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, code, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) exists = 1;
        S.finalize(st);
    }
    DbUnlock();
    return exists;
}

/* 类型校验/归一化：3dgs|pointcloud|mesh|photo_recon|video_recon（大小写不敏感） */
static int RcNormalizeType(const char* in, char* out, int cap) {
    char low[48];
    size_t i, n;
    if (out && cap > 0) out[0] = 0;
    if (!in || !in[0]) return 0;
    n = strlen(in);
    if (n >= sizeof(low)) return 0;
    for (i = 0; i < n; i++) low[i] = (char)tolower((unsigned char)in[i]);
    low[n] = 0;
    if (!strcmp(low, "3dgs") || !strcmp(low, "pointcloud") || !strcmp(low, "mesh") ||
        !strcmp(low, "photo_recon") || !strcmp(low, "video_recon")) {
        _snprintf(out, (size_t)cap, "%s", low);
        out[cap - 1] = 0;
        return 1;
    }
    return 0;
}

/* 生成唯一证据 id（ev_<时间>_<随机>） */
static void RcMakeUniqueId(char* out, int cap) {
    int attempt;
    for (attempt = 0; attempt < 6; attempt++) {
        NewId("ev", out, cap);
        if (!RcIdExists(out)) return;
    }
}

/* 生成唯一证据编码：REC-<hash前8>，冲突时追加 -2..-9 或随机后缀 */
static void RcMakeUniqueCode(const char* hash, char* out, int cap) {
    char base[48];
    char cand[64];
    int n;
    _snprintf(base, sizeof(base), "REC-%.8s", hash ? hash : "00000000");
    base[sizeof(base) - 1] = 0;
    _snprintf(cand, sizeof(cand), "%s", base);
    cand[sizeof(cand) - 1] = 0;
    if (!RcCodeExists(cand)) {
        _snprintf(out, (size_t)cap, "%s", cand);
        out[cap - 1] = 0;
        return;
    }
    for (n = 2; n <= 9; n++) {
        _snprintf(cand, sizeof(cand), "%s-%d", base, n);
        cand[sizeof(cand) - 1] = 0;
        if (!RcCodeExists(cand)) {
            _snprintf(out, (size_t)cap, "%s", cand);
            out[cap - 1] = 0;
            return;
        }
    }
    for (n = 0; n < 6; n++) {
        char rnd[17];
        RandomHex(4, rnd, (int)sizeof(rnd));
        _snprintf(cand, sizeof(cand), "%s-%s", base, rnd);
        cand[sizeof(cand) - 1] = 0;
        if (!RcCodeExists(cand)) {
            _snprintf(out, (size_t)cap, "%s", cand);
            out[cap - 1] = 0;
            return;
        }
    }
    _snprintf(out, (size_t)cap, "%s", cand);
    out[cap - 1] = 0;
}

/* 取审计操作人：actor / user，默认 api */
static void RcActor(cJSON* root, char* out, int cap) {
    cJSON* v;
    if (!out || cap <= 0) return;
    _snprintf(out, (size_t)cap, "%s", RC_DEFAULT_ACTOR);
    out[cap - 1] = 0;
    v = cJSON_GetObjectItemCaseSensitive(root, "actor");
    if (!v || !cJSON_IsString(v) || !v->valuestring || !v->valuestring[0])
        v = cJSON_GetObjectItemCaseSensitive(root, "user");
    if (v && cJSON_IsString(v) && v->valuestring && v->valuestring[0]) {
        char tmp[96];
        RcTrimClip(tmp, (int)sizeof(tmp), v->valuestring, 64);
        if (tmp[0]) {
            _snprintf(out, (size_t)cap, "%s", tmp);
            out[cap - 1] = 0;
        }
    }
}

/* ================= 入口 ================= */

char* XzReconEvidence(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* out = NULL;
    cJSON* ev_obj = NULL;
    char msg[512] = "";
    char case_in[160] = "";
    char title[384] = "";
    char file_path[1024] = "";
    char type_in[48] = "";
    char type_norm[48] = "";
    char source[160] = "";
    char desc_in[1200] = "";
    char collected_in[64] = "";
    char model_id[160] = "";
    char sha_in[128] = "";
    char sha_norm[65] = "";
    char hash[65] = "";
    char actor[96] = "";
    char basename[256] = "";
    char desc_buf[2048] = "";
    char detail[1024] = "";
    char ev_id[96] = "";
    char ev_code[64] = "";
    char collected_at[64] = "";
    char hash_pre[17] = "";
    char title_short[160] = "";
    char *case_id = NULL;
    char *code_err = NULL;
    long long size_bytes = -1;
    int has_sha = 0;
    int hash_source_provided = 0;
    int audited = 0;
    int changes = 0;
    int n;
    const char* ps[9];
    size_t pos;

    if (err && err_cap > 0) err[0] = 0;

    if (!g_db) return RcFail("DB_UNAVAILABLE", "数据库未就绪", err, err_cap);
    if (!req_json || !req_json[0]) return RcFail("BAD_REQUEST", "请求为空", err, err_cap);

    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return RcFail("BAD_REQUEST", "请求 JSON 解析失败或不是对象", err, err_cap);
    }

    /* ---------- 1. 基本字段校验 ---------- */
    RcJTextTrim(root, "case_id", case_in, (int)sizeof(case_in), 128);
    if (!case_in[0]) {
        cJSON_Delete(root);
        return RcFail("BAD_REQUEST", "case_id 不能为空", err, err_cap);
    }

    RcJTextTrim(root, "title", title, (int)sizeof(title), 256);
    if (!title[0]) {
        cJSON_Delete(root);
        return RcFail("BAD_REQUEST", "title（证据标题）不能为空", err, err_cap);
    }

    RcJTextTrim(root, "type", type_in, (int)sizeof(type_in), 40);
    if (!type_in[0]) {
        cJSON_Delete(root);
        return RcFail("BAD_REQUEST", "type 不能为空（允许：3dgs|pointcloud|mesh|photo_recon|video_recon）", err, err_cap);
    }
    if (!RcNormalizeType(type_in, type_norm, (int)sizeof(type_norm))) {
        cJSON_Delete(root);
        return RcFail("BAD_REQUEST", "非法 type（允许：3dgs|pointcloud|mesh|photo_recon|video_recon）", err, err_cap);
    }

    RcJTextTrim(root, "file_path", file_path, (int)sizeof(file_path), 1000);
    RcJTextTrim(root, "sha256", sha_in, (int)sizeof(sha_in), 120);
    RcJTextTrim(root, "source", source, (int)sizeof(source), 128);
    RcJTextTrim(root, "description", desc_in, (int)sizeof(desc_in), 1024);
    RcJTextTrim(root, "collected_at", collected_in, (int)sizeof(collected_in), 48);
    RcJTextTrim(root, "model_id", model_id, (int)sizeof(model_id), 128);
    RcActor(root, actor, (int)sizeof(actor));

    /* sha256 与 file_path 至少一个；sha256 优先 */
    if (sha_in[0]) {
        if (!RcNormalizeSha256(sha_in, sha_norm)) {
            cJSON_Delete(root);
            return RcFail("BAD_REQUEST", "sha256 格式非法（需 64 位十六进制）", err, err_cap);
        }
        has_sha = 1;
    }
    if (!has_sha && !file_path[0]) {
        cJSON_Delete(root);
        return RcFail("NO_INPUT", "缺少 file_path 或 sha256（至少提供其一）", err, err_cap);
    }

    /* ---------- 2. 案件存在性校验 ---------- */
    case_id = RcResolveCaseId(case_in);
    if (!case_id) {
        cJSON_Delete(root);
        return RcFail("CASE_NOT_FOUND", "案件不存在（case_id 未匹配到任何案件）", err, err_cap);
    }

    /* ---------- 3. 哈希 ---------- */
    if (has_sha) {
        _snprintf(hash, sizeof(hash), "%s", sha_norm);
        hash_source_provided = 1;
    } else {
        if (RcHashFile(file_path, hash, &size_bytes, &code_err, msg, (int)sizeof(msg)) != 0) {
            const char* c = code_err ? code_err : "HASH_FAILED";
            char emsg[512];
            _snprintf(emsg, sizeof(emsg), "%s", msg[0] ? msg : "文件哈希计算失败");
            emsg[sizeof(emsg) - 1] = 0;
            free(case_id);
            cJSON_Delete(root);
            return RcFail(c, emsg, err, err_cap);
        }
        hash_source_provided = 0;
    }
    hash[64] = 0;

    /* ---------- 4. 去重（同 case + 同 hash） ---------- */
    ev_obj = RcFindByHash(case_id, hash);
    if (ev_obj) {
        if (size_bytes >= 0) cJSON_AddNumberToObject(ev_obj, "size_bytes", (double)size_bytes);
        else cJSON_AddNullToObject(ev_obj, "size_bytes");
        out = cJSON_CreateObject();
        if (!out) { cJSON_Delete(ev_obj); free(case_id); cJSON_Delete(root); return RcFail("DB_ERROR", "内存不足", err, err_cap); }
        cJSON_AddBoolToObject(out, "ok", 1);
        cJSON_AddStringToObject(out, "tool", RC_TOOL_NAME);
        cJSON_AddBoolToObject(out, "dedup", 1);
        cJSON_AddItemToObject(out, "evidence", ev_obj);
        cJSON_AddStringToObject(out, "hash_source", hash_source_provided ? "provided" : "file");
        cJSON_AddBoolToObject(out, "audited", 0);
        cJSON_AddBoolToObject(out, "requires_human_review", 1);
        cJSON_AddStringToObject(out, "message", "同哈希证据已登记，未重复写入");
        free(case_id);
        cJSON_Delete(root);
        return RcPrint(out);
    }

    /* ---------- 5. 组装证据字段并插入 ---------- */
    if (!source[0]) _snprintf(source, sizeof(source), "%s", RC_DEFAULT_SOURCE);
    source[sizeof(source) - 1] = 0;

    RcBasename(file_path, basename, (int)sizeof(basename));

    /* description：title | 描述 | file=basename | model_id=...（表无 title 列，标题并入描述） */
    pos = 0;
    desc_buf[0] = 0;
    n = _snprintf(desc_buf + pos, sizeof(desc_buf) - pos, "%s", title);
    if (n > 0) pos += (size_t)n;
    if (pos >= sizeof(desc_buf) - 1) pos = sizeof(desc_buf) - 2;
    if (desc_in[0]) {
        n = _snprintf(desc_buf + pos, sizeof(desc_buf) - pos, " | %s", desc_in);
        if (n > 0) { pos += (size_t)n; if (pos >= sizeof(desc_buf) - 1) pos = sizeof(desc_buf) - 2; }
    }
    if (basename[0]) {
        n = _snprintf(desc_buf + pos, sizeof(desc_buf) - pos, " | file=%s", basename);
        if (n > 0) { pos += (size_t)n; if (pos >= sizeof(desc_buf) - 1) pos = sizeof(desc_buf) - 2; }
    }
    if (model_id[0]) {
        n = _snprintf(desc_buf + pos, sizeof(desc_buf) - pos, " | model_id=%s", model_id);
        if (n > 0) { pos += (size_t)n; if (pos >= sizeof(desc_buf) - 1) pos = sizeof(desc_buf) - 2; }
    }
    desc_buf[sizeof(desc_buf) - 1] = 0;
    /* 按 UTF-8 边界裁剪到 1800 字节以内，避免切坏汉字 */
    {
        char clipped[2048];
        RcClipUtf8(clipped, (int)sizeof(clipped), desc_buf, 1800);
        _snprintf(desc_buf, sizeof(desc_buf), "%s", clipped);
        desc_buf[sizeof(desc_buf) - 1] = 0;
    }

    if (collected_in[0]) _snprintf(collected_at, sizeof(collected_at), "%s", collected_in);
    else RcNowIsoUtc(collected_at, (int)sizeof(collected_at));
    collected_at[sizeof(collected_at) - 1] = 0;

    RcMakeUniqueId(ev_id, (int)sizeof(ev_id));
    RcMakeUniqueCode(hash, ev_code, (int)sizeof(ev_code));

    ps[0] = ev_id;
    ps[1] = case_id;
    ps[2] = ev_code;
    ps[3] = type_norm;
    ps[4] = RC_DEFAULT_STATUS;
    ps[5] = source;
    ps[6] = hash;
    ps[7] = desc_buf;
    ps[8] = collected_at;
    if (!DbRunEx("INSERT INTO evidence(id,case_id,code,type,status,source,hash,description,collected_at)"
                 " VALUES(?,?,?,?,?,?,?,?,?)", ps, 9, &changes) || changes <= 0) {
        free(case_id);
        cJSON_Delete(root);
        return RcFail("DB_ERROR", "证据写入数据库失败", err, err_cap);
    }

    /* ---------- 6. 审计哈希链 ---------- */
    _snprintf(hash_pre, sizeof(hash_pre), "%.16s", hash);
    hash_pre[sizeof(hash_pre) - 1] = 0;
    RcClipUtf8(title_short, (int)sizeof(title_short), title, 120);
    {
        char szbuf[32];
        if (size_bytes >= 0) _snprintf(szbuf, sizeof(szbuf), "%lld", size_bytes);
        else _snprintf(szbuf, sizeof(szbuf), "%s", "unknown");
        szbuf[sizeof(szbuf) - 1] = 0;
        char detail_clip[1024];
        _snprintf(detail, sizeof(detail),
                  "case=%s evidence=%s code=%s hash=%s size=%s source=%s title=%s",
                  case_id, ev_id, ev_code, hash_pre, szbuf, source, title_short);
        detail[sizeof(detail) - 1] = 0;
        RcClipUtf8(detail_clip, (int)sizeof(detail_clip), detail, 900);
        _snprintf(detail, sizeof(detail), "%s", detail_clip);
        detail[sizeof(detail) - 1] = 0;
    }
    audited = Audit(actor, RC_AUDIT_ACTION, "evidence", ev_id, detail) ? 1 : 0;

    /* ---------- 7. 组装响应 ---------- */
    out = cJSON_CreateObject();
    ev_obj = cJSON_CreateObject();
    if (!out || !ev_obj) {
        if (ev_obj) cJSON_Delete(ev_obj);
        if (out) cJSON_Delete(out);
        free(case_id);
        cJSON_Delete(root);
        return RcFail("DB_ERROR", "内存不足", err, err_cap);
    }
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "tool", RC_TOOL_NAME);
    cJSON_AddBoolToObject(out, "dedup", 0);
    cJSON_AddStringToObject(ev_obj, "id", ev_id);
    cJSON_AddStringToObject(ev_obj, "code", ev_code);
    cJSON_AddStringToObject(ev_obj, "case_id", case_id);
    cJSON_AddStringToObject(ev_obj, "type", type_norm);
    cJSON_AddStringToObject(ev_obj, "status", RC_DEFAULT_STATUS);
    cJSON_AddStringToObject(ev_obj, "source", source);
    cJSON_AddStringToObject(ev_obj, "hash", hash);
    cJSON_AddStringToObject(ev_obj, "description", desc_buf);
    cJSON_AddStringToObject(ev_obj, "collected_at", collected_at);
    if (size_bytes >= 0) cJSON_AddNumberToObject(ev_obj, "size_bytes", (double)size_bytes);
    else cJSON_AddNullToObject(ev_obj, "size_bytes");
    cJSON_AddItemToObject(out, "evidence", ev_obj);
    ev_obj = NULL;
    cJSON_AddStringToObject(out, "hash_source", hash_source_provided ? "provided" : "file");
    cJSON_AddBoolToObject(out, "audited", audited ? 1 : 0);
    cJSON_AddBoolToObject(out, "requires_human_review", 1);
    if (audited) {
        cJSON_AddStringToObject(out, "message", "重建结果已登记为证据并写入审计哈希链");
    } else {
        cJSON_AddStringToObject(out, "warning", "证据已写入数据库，但审计哈希链追加失败（audited=false）");
        cJSON_AddStringToObject(out, "message", "重建结果已登记为证据，但审计哈希链写入失败，请人工核查审计表");
    }

    free(case_id);
    cJSON_Delete(root);
    return RcPrint(out);
}
