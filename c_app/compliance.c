/* compliance.c - 犀照「证据合规链」核心库实现
 * 自包含 C 实现，Windows 平台（依赖 bcrypt 随机数；可选 WinHTTP）。
 */
#define _CRT_SECURE_NO_WARNINGS
#include "compliance.h"
#include "cJSON.h"
#include <windows.h>
#include <wincrypt.h>
#include <bcrypt.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <time.h>
#ifdef COMPLIANCE_ENABLE_TSA_HTTP
#include <winhttp.h>
#endif

#ifndef STATUS_SUCCESS
#define STATUS_SUCCESS ((NTSTATUS)0)
#endif

/* ================================================================== */
/* 基础工具                                                            */
/* ================================================================== */

typedef struct {
    unsigned char* p;
    size_t len;
    size_t cap;
    int oom;
} Buf;

static void BufInit(Buf* b) { b->p = NULL; b->len = 0; b->cap = 0; b->oom = 0; }
static void BufFree(Buf* b) { free(b->p); b->p = NULL; b->len = 0; b->cap = 0; b->oom = 0; }

static int BufReserve(Buf* b, size_t extra) {
    size_t need, nc;
    unsigned char* np;
    if (b->oom) return 0;
    need = b->len + extra + 1;
    if (need <= b->cap && b->p) return 1;
    nc = b->cap ? b->cap * 2 : 256;
    while (nc < need) nc *= 2;
    np = (unsigned char*)realloc(b->p, nc);
    if (!np) { b->oom = 1; return 0; }
    b->p = np;
    b->cap = nc;
    return 1;
}

static void BufAppend(Buf* b, const void* data, size_t len) {
    if (!BufReserve(b, len)) return;
    if (len) memcpy(b->p + b->len, data, len);
    b->len += len;
    b->p[b->len] = 0;
}

static void BufAppendStr(Buf* b, const char* s) { BufAppend(b, s, strlen(s)); }
static void BufPutc(Buf* b, char c) { BufAppend(b, &c, 1); }

static void BufPrintf(Buf* b, const char* fmt, ...) {
    char tmp[1024];
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) { b->oom = 1; return; }
    if ((size_t)n < sizeof(tmp)) { BufAppend(b, tmp, (size_t)n); return; }
    {
        char* big = (char*)malloc((size_t)n + 1);
        if (!big) { b->oom = 1; return; }
        va_start(ap, fmt);
        vsnprintf(big, (size_t)n + 1, fmt, ap);
        va_end(ap);
        BufAppend(b, big, (size_t)n);
        free(big);
    }
}

static void BufU16LE(Buf* b, unsigned v) {
    unsigned char t[2];
    t[0] = (unsigned char)(v & 255);
    t[1] = (unsigned char)((v >> 8) & 255);
    BufAppend(b, t, 2);
}
static void BufU32LE(Buf* b, uint32_t v) {
    unsigned char t[4];
    t[0] = (unsigned char)(v & 255);
    t[1] = (unsigned char)((v >> 8) & 255);
    t[2] = (unsigned char)((v >> 16) & 255);
    t[3] = (unsigned char)((v >> 24) & 255);
    BufAppend(b, t, 4);
}
static void BufU32BE(Buf* b, uint32_t v) {
    unsigned char t[4];
    t[0] = (unsigned char)((v >> 24) & 255);
    t[1] = (unsigned char)((v >> 16) & 255);
    t[2] = (unsigned char)((v >> 8) & 255);
    t[3] = (unsigned char)(v & 255);
    BufAppend(b, t, 4);
}

static char* DupStr(const char* s) {
    size_t n;
    char* p;
    if (!s) s = "";
    n = strlen(s) + 1;
    p = (char*)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static char* DupBytes(const void* s, size_t n) {
    char* p = (char*)malloc(n + 1);
    if (!p) return NULL;
    if (n) memcpy(p, s, n);
    p[n] = 0;
    return p;
}

static void SetErr(char** err, const char* fmt, ...) {
    char buf[768];
    va_list ap;
    if (!err) return;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    *err = DupStr(buf);
}

void ComplianceFree(void* p) { free(p); }

static int HexVal(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void HexEncodeLower(const unsigned char* in, size_t n, char* out) {
    static const char* h = "0123456789abcdef";
    size_t i;
    for (i = 0; i < n; i++) {
        out[i * 2] = h[in[i] >> 4];
        out[i * 2 + 1] = h[in[i] & 15];
    }
    out[n * 2] = 0;
}

/* 解码十六进制字符串；成功返回 0，非法返回 -1 */
static int HexDecode(const char* hex, unsigned char* out, size_t outCap, size_t* outLen) {
    size_t n, i;
    if (!hex) return -1;
    n = strlen(hex);
    if (n % 2 != 0) return -1;
    if (n / 2 > outCap) return -1;
    for (i = 0; i < n / 2; i++) {
        int hi = HexVal((unsigned char)hex[i * 2]);
        int lo = HexVal((unsigned char)hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return -1;
        out[i] = (unsigned char)((hi << 4) | lo);
    }
    if (outLen) *outLen = n / 2;
    return 0;
}

/* 规范化 64 位十六进制为小写；成功返回 0 */
static int NormalizeSha256Hex(const char* in, char out[65]) {
    int i;
    if (!in) return -1;
    if (strlen(in) != 64) return -1;
    for (i = 0; i < 64; i++) {
        int v = HexVal((unsigned char)in[i]);
        if (v < 0) return -1;
        out[i] = "0123456789abcdef"[v];
    }
    out[64] = 0;
    return 0;
}

/* UTF-8 解码：不读取超过 NUL 的字节 */
static const char* Utf8Next(const char* s, uint32_t* cpOut) {
    const unsigned char* p = (const unsigned char*)s;
    unsigned c = p[0];
    uint32_t cp;
    int n;
    if (c < 0x80) { cp = c; n = 1; }
    else if ((c & 0xE0) == 0xC0 && p[1] && (p[1] & 0xC0) == 0x80) {
        cp = (uint32_t)(((c & 0x1F) << 6) | (p[1] & 0x3F)); n = 2;
        if (cp < 0x80) cp = 0xFFFD;
    } else if ((c & 0xF0) == 0xE0 && p[1] && (p[1] & 0xC0) == 0x80 && p[2] && (p[2] & 0xC0) == 0x80) {
        cp = (uint32_t)(((c & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F)); n = 3;
        if (cp < 0x800) cp = 0xFFFD;
    } else if ((c & 0xF8) == 0xF0 && p[1] && (p[1] & 0xC0) == 0x80 && p[2] && (p[2] & 0xC0) == 0x80 && p[3] && (p[3] & 0xC0) == 0x80) {
        cp = (uint32_t)(((c & 0x07) << 18) | ((p[1] & 0x3F) << 12) | ((p[2] & 0x3F) << 6) | (p[3] & 0x3F)); n = 4;
        if (cp < 0x10000 || cp > 0x10FFFF) cp = 0xFFFD;
    } else { cp = 0xFFFD; n = 1; }
    *cpOut = cp;
    return s + n;
}

static int IsWideCp(uint32_t cp) {
    if (cp < 0x80) return 0;
    if (cp >= 0x2E80) return 1;
    if (cp >= 0x2000) return 1; /* 中文标点/全角符号大致按全角计算 */
    return 0;
}

static void XmlEscapeTo(Buf* b, const char* s) {
    const unsigned char* p = (const unsigned char*)(s ? s : "");
    while (*p) {
        unsigned c = *p;
        if (c == '&') BufAppendStr(b, "&amp;");
        else if (c == '<') BufAppendStr(b, "&lt;");
        else if (c == '>') BufAppendStr(b, "&gt;");
        else if (c == '"') BufAppendStr(b, "&quot;");
        else if (c == '\'') BufAppendStr(b, "&apos;");
        else if (c < 0x20 && c != '\t' && c != '\n' && c != '\r') BufPrintf(b, "&#x%02X;", c);
        else BufPutc(b, (char)c);
        p++;
    }
}

/* 路径统一按 UTF-8 处理，内部转换为 UTF-16 调用 Win32 Wide API（与主程序一致） */
static wchar_t* Utf8ToWideAlloc(const char* s) {
    int n;
    wchar_t* w;
    if (!s) return NULL;
    n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n <= 0) return NULL;
    w = (wchar_t*)malloc((size_t)n * sizeof(wchar_t));
    if (!w) return NULL;
    if (MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n) <= 0) { free(w); return NULL; }
    return w;
}

static char* WideToUtf8Alloc(const wchar_t* w) {
    int n;
    char* s;
    if (!w) return NULL;
    n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (n <= 0) return NULL;
    s = (char*)malloc((size_t)n);
    if (!s) return NULL;
    if (WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL) <= 0) { free(s); return NULL; }
    return s;
}

static HANDLE OpenReadFileUtf8(const char* path) {
    wchar_t* w;
    HANDLE h;
    if (!path) return INVALID_HANDLE_VALUE;
    w = Utf8ToWideAlloc(path);
    if (!w) return INVALID_HANDLE_VALUE;
    h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    free(w);
    return h;
}

static int CreateFileWriteUtf8(const char* path, HANDLE* out) {
    wchar_t* w = Utf8ToWideAlloc(path);
    if (!w) { *out = INVALID_HANDLE_VALUE; return -1; }
    *out = CreateFileW(w, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    free(w);
    return *out == INVALID_HANDLE_VALUE ? -1 : 0;
}

static int DeleteFileUtf8(const char* path) {
    wchar_t* w = Utf8ToWideAlloc(path);
    BOOL ok;
    if (!w) return -1;
    ok = DeleteFileW(w);
    free(w);
    return ok ? 0 : -1;
}

static int MoveFileReplaceUtf8(const char* src, const char* dst) {
    wchar_t* ws = Utf8ToWideAlloc(src);
    wchar_t* wd = Utf8ToWideAlloc(dst);
    BOOL ok;
    if (!ws || !wd) { free(ws); free(wd); return -1; }
    ok = MoveFileExW(ws, wd, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    free(ws);
    free(wd);
    return ok ? 0 : -1;
}

static int GetFullPathUtf8(const char* path, char* out, size_t cap) {
    wchar_t* w = Utf8ToWideAlloc(path);
    wchar_t buf[2048];
    wchar_t* full;
    char* u;
    DWORD n;
    if (!w) return 0;
    n = GetFullPathNameW(w, (DWORD)(sizeof(buf) / sizeof(buf[0])), buf, &full);
    free(w);
    if (n == 0 || n >= sizeof(buf) / sizeof(buf[0])) return 0;
    u = WideToUtf8Alloc(buf);
    if (!u) return 0;
    snprintf(out, cap, "%s", u);
    free(u);
    return 1;
}

/* 目录/文件辅助 */
static void EnsureDirTree(const char* dir) {
    wchar_t* w;
    size_t len, i;
    if (!dir || !*dir) return;
    w = Utf8ToWideAlloc(dir);
    if (!w) return;
    len = wcslen(w);
    for (i = 1; i < len; i++) {
        if (w[i] == L'/' || w[i] == L'\\') {
            wchar_t sv;
            if (i > 0 && w[i - 1] == L':') continue;
            sv = w[i];
            w[i] = 0;
            if (w[0]) CreateDirectoryW(w, NULL);
            w[i] = sv;
        }
    }
    CreateDirectoryW(w, NULL);
    free(w);
}

static void EnsureParentDirs(const char* filePath) {
    char tmp[2048];
    char* p;
    snprintf(tmp, sizeof(tmp), "%s", filePath ? filePath : "");
    p = strrchr(tmp, '\\');
    {
        char* q = strrchr(tmp, '/');
        if (q && (!p || q > p)) p = q;
    }
    if (p && p != tmp) {
        *p = 0;
        EnsureDirTree(tmp);
    }
}

/* 导出文件专用：CREATE_NEW + OPEN_REPARSE_POINT，避免覆盖已存在的符号链接/junction 目标 */
static int CreateFileWriteNewUtf8(const char* path, HANDLE* out) {
    wchar_t* w = Utf8ToWideAlloc(path);
    if (!w) { *out = INVALID_HANDLE_VALUE; return -1; }
    *out = CreateFileW(w, GENERIC_WRITE, 0, NULL, CREATE_NEW,
                       FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    free(w);
    return *out == INVALID_HANDLE_VALUE ? -1 : 0;
}

static int WriteFileAllNew(const char* path, const void* data, size_t len) {
    HANDLE h;
    const unsigned char* p = (const unsigned char*)data;
    size_t left = len;
    if (!path) return -1;
    if (CreateFileWriteNewUtf8(path, &h) != 0) return -1;
    while (left > 0) {
        DWORD chunk = left > 0x40000000u ? 0x40000000u : (DWORD)left;
        DWORD wrote = 0;
        if (!WriteFile(h, p, chunk, &wrote, NULL) || wrote == 0) { CloseHandle(h); return -1; }
        p += wrote;
        left -= wrote;
    }
    CloseHandle(h);
    return 0;
}

static int WriteFileAll(const char* path, const void* data, size_t len) {
    HANDLE h;
    const unsigned char* p = (const unsigned char*)data;
    size_t left = len;
    if (!path) return -1;
    EnsureParentDirs(path);
    if (CreateFileWriteUtf8(path, &h) != 0) return -1;
    while (left > 0) {
        DWORD chunk = left > 0x40000000u ? 0x40000000u : (DWORD)left;
        DWORD wrote = 0;
        if (!WriteFile(h, p, chunk, &wrote, NULL) || wrote == 0) { CloseHandle(h); return -1; }
        p += wrote;
        left -= wrote;
    }
    CloseHandle(h);
    return 0;
}

/* 成功返回 0；读出内容追加 NUL，*out 由调用方 free */
static int ReadFileAlloc(const char* path, unsigned char** out, size_t* outLen) {
    HANDLE h;
    LARGE_INTEGER sz;
    unsigned char* buf;
    size_t total, got;
    *out = NULL;
    if (outLen) *outLen = 0;
    if (!path) return -1;
    h = OpenReadFileUtf8(path);
    if (h == INVALID_HANDLE_VALUE) return -1;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 || sz.QuadPart > (LONGLONG)0x40000000) { CloseHandle(h); return -1; }
    total = (size_t)sz.QuadPart;
    buf = (unsigned char*)malloc(total + 1);
    if (!buf) { CloseHandle(h); return -1; }
    got = 0;
    while (got < total) {
        DWORD chunk = (total - got) > 0x40000000u ? 0x40000000u : (DWORD)(total - got);
        DWORD rd = 0;
        if (!ReadFile(h, buf + got, chunk, &rd, NULL)) { free(buf); CloseHandle(h); return -1; }
        if (rd == 0) break;
        got += rd;
    }
    CloseHandle(h);
    if (got != total) { free(buf); return -1; }
    buf[total] = 0;
    *out = buf;
    if (outLen) *outLen = total;
    return 0;
}

typedef struct {
    uint64_t size;
    int64_t mtime;
} FileInfo;

static int GetFileInfo(const char* path, FileInfo* fi) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    uint64_t ft;
    wchar_t* w;
    BOOL ok;
    if (!path) return 0;
    w = Utf8ToWideAlloc(path);
    if (!w) return 0;
    ok = GetFileAttributesExW(w, GetFileExInfoStandard, &d);
    free(w);
    if (!ok || (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return 0;
    fi->size = ((uint64_t)d.nFileSizeHigh << 32) | d.nFileSizeLow;
    ft = ((uint64_t)d.ftLastWriteTime.dwHighDateTime << 32) | d.ftLastWriteTime.dwLowDateTime;
    fi->mtime = (int64_t)(ft / 10000000ULL) - 11644473600LL;
    return 1;
}

static int FileExistsRegular(const char* path) {
    wchar_t* w;
    DWORD a;
    if (!path) return 0;
    w = Utf8ToWideAlloc(path);
    if (!w) return 0;
    a = GetFileAttributesW(w);
    free(w);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static int DirectoryExistsUtf8(const char* path) {
    wchar_t* w;
    DWORD a;
    if (!path) return 0;
    w = Utf8ToWideAlloc(path);
    if (!w) return 0;
    a = GetFileAttributesW(w);
    free(w);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

static void SystemTimeToTm(const SYSTEMTIME* st, struct tm* tm) {
    memset(tm, 0, sizeof(*tm));
    tm->tm_year = st->wYear - 1900;
    tm->tm_mon = st->wMonth - 1;
    tm->tm_mday = st->wDay;
    tm->tm_hour = st->wHour;
    tm->tm_min = st->wMinute;
    tm->tm_sec = st->wSecond;
}

static void UtcNowTm(struct tm* tm) {
    SYSTEMTIME st;
    GetSystemTime(&st);
    SystemTimeToTm(&st, tm);
}

static void BeijingNowTm(struct tm* tm) {
    SYSTEMTIME st;
    FILETIME ft;
    ULARGE_INTEGER u;
    GetSystemTime(&st);
    SystemTimeToFileTime(&st, &ft);
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    u.QuadPart += (ULONGLONG)8 * 3600ULL * 10000000ULL;
    ft.dwLowDateTime = u.LowPart;
    ft.dwHighDateTime = u.HighPart;
    FileTimeToSystemTime(&ft, &st);
    SystemTimeToTm(&st, tm);
}

static void UtcNowIso(char* out, size_t cap) {
    struct tm t;
    UtcNowTm(&t);
    snprintf(out, cap, "%04d-%02d-%02dT%02d:%02d:%02dZ", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
}

static void BeijingNowIso(char* out, size_t cap) {
    struct tm t;
    BeijingNowTm(&t);
    snprintf(out, cap, "%04d-%02d-%02dT%02d:%02d:%02d+08:00", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
}

static void BeijingNowDisplay(char* out, size_t cap) {
    struct tm t;
    BeijingNowTm(&t);
    snprintf(out, cap, "%04d-%02d-%02d %02d:%02d:%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
}

/* ================================================================== */
/* SHA-256                                                             */
/* ================================================================== */

typedef struct {
    uint32_t h[8];
    uint64_t total;
    unsigned char buf[64];
    size_t buflen;
} Sha256Ctx;

static const uint32_t SHA256_K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static uint32_t Rotr32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
static uint32_t Rotl32(uint32_t x, int n) { n &= 31; return n ? ((x << n) | (x >> (32 - n))) : x; }

static uint32_t Be32(const unsigned char* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static uint16_t Be16(const unsigned char* p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static void Sha256Init(Sha256Ctx* c) {
    c->h[0] = 0x6a09e667u; c->h[1] = 0xbb67ae85u; c->h[2] = 0x3c6ef372u; c->h[3] = 0xa54ff53au;
    c->h[4] = 0x510e527fu; c->h[5] = 0x9b05688cu; c->h[6] = 0x1f83d9abu; c->h[7] = 0x5be0cd19u;
    c->total = 0;
    c->buflen = 0;
}

static void Sha256Block(Sha256Ctx* c, const unsigned char* p) {
    uint32_t w[64];
    uint32_t a, b, cc, d, e, f, g, h;
    int i;
    for (i = 0; i < 16; i++) w[i] = Be32(p + i * 4);
    for (i = 16; i < 64; i++) {
        uint32_t s0 = Rotr32(w[i - 15], 7) ^ Rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = Rotr32(w[i - 2], 17) ^ Rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = c->h[0]; b = c->h[1]; cc = c->h[2]; d = c->h[3];
    e = c->h[4]; f = c->h[5]; g = c->h[6]; h = c->h[7];
    for (i = 0; i < 64; i++) {
        uint32_t S1 = Rotr32(e, 6) ^ Rotr32(e, 11) ^ Rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + SHA256_K[i] + w[i];
        uint32_t S0 = Rotr32(a, 2) ^ Rotr32(a, 13) ^ Rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

static void Sha256Update(Sha256Ctx* c, const void* data, size_t len) {
    const unsigned char* p = (const unsigned char*)data;
    c->total += len;
    if (c->buflen) {
        size_t need = 64 - c->buflen;
        if (need > len) need = len;
        memcpy(c->buf + c->buflen, p, need);
        c->buflen += need;
        p += need;
        len -= need;
        if (c->buflen == 64) { Sha256Block(c, c->buf); c->buflen = 0; }
    }
    while (len >= 64) { Sha256Block(c, p); p += 64; len -= 64; }
    if (len) { memcpy(c->buf, p, len); c->buflen = len; }
}

static void Sha256Final(Sha256Ctx* c, unsigned char out[32]) {
    uint64_t bits = c->total * 8;
    unsigned char pad[72];
    size_t padlen;
    int i;
    padlen = (c->buflen < 56) ? (56 - c->buflen) : (120 - c->buflen);
    memset(pad, 0, sizeof(pad));
    pad[0] = 0x80;
    for (i = 0; i < 8; i++) pad[padlen + i] = (unsigned char)((bits >> (56 - i * 8)) & 255);
    Sha256Update(c, pad, padlen + 8);
    for (i = 0; i < 8; i++) {
        out[i * 4] = (unsigned char)(c->h[i] >> 24);
        out[i * 4 + 1] = (unsigned char)(c->h[i] >> 16);
        out[i * 4 + 2] = (unsigned char)(c->h[i] >> 8);
        out[i * 4 + 3] = (unsigned char)(c->h[i]);
    }
}

void ComplianceSha256Buffer(const void* data, size_t len, char out[65]) {
    Sha256Ctx c;
    unsigned char h[32];
    if (!out) return;
    Sha256Init(&c);
    if (data && len) Sha256Update(&c, data, len);
    Sha256Final(&c, h);
    HexEncodeLower(h, 32, out);
}

static int FileSha256HexInternal(const char* path, char out[65]) {
    HANDLE h;
    unsigned char buf[65536];
    DWORD rd = 0;
    Sha256Ctx c;
    unsigned char digest[32];
    if (!path) return -1;
    h = OpenReadFileUtf8(path);
    if (h == INVALID_HANDLE_VALUE) return -1;
    Sha256Init(&c);
    for (;;) {
        if (!ReadFile(h, buf, sizeof(buf), &rd, NULL)) { CloseHandle(h); return -1; }
        if (rd == 0) break;
        Sha256Update(&c, buf, rd);
    }
    CloseHandle(h);
    Sha256Final(&c, digest);
    HexEncodeLower(digest, 32, out);
    return 0;
}

int FileSha256Hex(const char* path, char out[65]) {
    if (!out) return -1;
    out[0] = 0;
    return FileSha256HexInternal(path, out);
}

/* HMAC-SHA256 */
static void HmacSha256(const unsigned char* key, size_t keyLen, const unsigned char* msg, size_t msgLen, unsigned char out[32]) {
    unsigned char k[64];
    unsigned char ipad[64], opad[64];
    unsigned char inner[32];
    Sha256Ctx c;
    size_t i;
    memset(k, 0, sizeof(k));
    if (keyLen > 64) {
        Sha256Ctx kc;
        Sha256Init(&kc);
        Sha256Update(&kc, key, keyLen);
        Sha256Final(&kc, k);
    } else if (keyLen) memcpy(k, key, keyLen);
    for (i = 0; i < 64; i++) { ipad[i] = (unsigned char)(k[i] ^ 0x36); opad[i] = (unsigned char)(k[i] ^ 0x5c); }
    Sha256Init(&c);
    Sha256Update(&c, ipad, 64);
    Sha256Update(&c, msg, msgLen);
    Sha256Final(&c, inner);
    Sha256Init(&c);
    Sha256Update(&c, opad, 64);
    Sha256Update(&c, inner, 32);
    Sha256Final(&c, out);
}

/* ================================================================== */
/* SM3 (GB/T 32905-2016)                                               */
/* ================================================================== */

typedef struct {
    uint32_t v[8];
    uint64_t total;
    unsigned char buf[64];
    size_t buflen;
} Sm3Ctx;

static void Sm3Init(Sm3Ctx* c) {
    c->v[0] = 0x7380166fu; c->v[1] = 0x4914b2b9u; c->v[2] = 0x172442d7u; c->v[3] = 0xda8a0600u;
    c->v[4] = 0xa96f30bcu; c->v[5] = 0x163138aau; c->v[6] = 0xe38dee4du; c->v[7] = 0xb0fb0e4eu;
    c->total = 0;
    c->buflen = 0;
}

static uint32_t Sm3P0(uint32_t x) { return x ^ Rotl32(x, 9) ^ Rotl32(x, 17); }
static uint32_t Sm3P1(uint32_t x) { return x ^ Rotl32(x, 15) ^ Rotl32(x, 23); }

static void Sm3Block(Sm3Ctx* c, const unsigned char* p) {
    uint32_t w[68];
    uint32_t w1[64];
    uint32_t a, b, cc, d, e, f, g, h;
    int j;
    for (j = 0; j < 16; j++) w[j] = Be32(p + j * 4);
    for (j = 16; j < 68; j++) {
        uint32_t x = w[j - 16] ^ w[j - 9] ^ Rotl32(w[j - 3], 15);
        w[j] = Sm3P1(x) ^ Rotl32(w[j - 13], 7) ^ w[j - 6];
    }
    for (j = 0; j < 64; j++) w1[j] = w[j] ^ w[j + 4];
    a = c->v[0]; b = c->v[1]; cc = c->v[2]; d = c->v[3];
    e = c->v[4]; f = c->v[5]; g = c->v[6]; h = c->v[7];
    for (j = 0; j < 64; j++) {
        uint32_t tj = (j < 16) ? 0x79cc4519u : 0x7a879d8au;
        uint32_t ss1 = Rotl32(Rotl32(a, 12) + e + Rotl32(tj, j), 7);
        uint32_t ss2 = ss1 ^ Rotl32(a, 12);
        uint32_t ff = (j < 16) ? (a ^ b ^ cc) : ((a & b) | (a & cc) | (b & cc));
        uint32_t gg = (j < 16) ? (e ^ f ^ g) : ((e & f) | ((~e) & g));
        uint32_t tt1 = ff + d + ss2 + w1[j];
        uint32_t tt2 = gg + h + ss1 + w[j];
        d = cc;
        cc = Rotl32(b, 9);
        b = a;
        a = tt1;
        h = g;
        g = Rotl32(f, 19);
        f = e;
        e = Sm3P0(tt2);
    }
    c->v[0] ^= a; c->v[1] ^= b; c->v[2] ^= cc; c->v[3] ^= d;
    c->v[4] ^= e; c->v[5] ^= f; c->v[6] ^= g; c->v[7] ^= h;
}

static void Sm3Update(Sm3Ctx* c, const void* data, size_t len) {
    const unsigned char* p = (const unsigned char*)data;
    c->total += len;
    if (c->buflen) {
        size_t need = 64 - c->buflen;
        if (need > len) need = len;
        memcpy(c->buf + c->buflen, p, need);
        c->buflen += need;
        p += need;
        len -= need;
        if (c->buflen == 64) { Sm3Block(c, c->buf); c->buflen = 0; }
    }
    while (len >= 64) { Sm3Block(c, p); p += 64; len -= 64; }
    if (len) { memcpy(c->buf, p, len); c->buflen = len; }
}

static void Sm3Final(Sm3Ctx* c, unsigned char out[32]) {
    uint64_t bits = c->total * 8;
    unsigned char pad[72];
    size_t padlen;
    int i;
    padlen = (c->buflen < 56) ? (56 - c->buflen) : (120 - c->buflen);
    memset(pad, 0, sizeof(pad));
    pad[0] = 0x80;
    for (i = 0; i < 8; i++) pad[padlen + i] = (unsigned char)((bits >> (56 - i * 8)) & 255);
    Sm3Update(c, pad, padlen + 8);
    for (i = 0; i < 8; i++) {
        out[i * 4] = (unsigned char)(c->v[i] >> 24);
        out[i * 4 + 1] = (unsigned char)(c->v[i] >> 16);
        out[i * 4 + 2] = (unsigned char)(c->v[i] >> 8);
        out[i * 4 + 3] = (unsigned char)(c->v[i]);
    }
}

void Sm3Hex(const unsigned char* data, size_t len, char out[65]) {
    Sm3Ctx c;
    unsigned char h[32];
    if (!out) return;
    Sm3Init(&c);
    if (data && len) Sm3Update(&c, data, len);
    Sm3Final(&c, h);
    HexEncodeLower(h, 32, out);
}

void ComplianceSm3Buffer(const void* data, size_t len, char out[65]) {
    Sm3Hex((const unsigned char*)data, len, out);
}

int FileSm3Hex(const char* path, char out[65]) {
    HANDLE h;
    unsigned char buf[65536];
    DWORD rd = 0;
    Sm3Ctx c;
    unsigned char digest[32];
    if (!out) return -1;
    out[0] = 0;
    if (!path) return -1;
    h = OpenReadFileUtf8(path);
    if (h == INVALID_HANDLE_VALUE) return -1;
    Sm3Init(&c);
    for (;;) {
        if (!ReadFile(h, buf, sizeof(buf), &rd, NULL)) { CloseHandle(h); return -1; }
        if (rd == 0) break;
        Sm3Update(&c, buf, rd);
    }
    CloseHandle(h);
    Sm3Final(&c, digest);
    HexEncodeLower(digest, 32, out);
    return 0;
}

/* 单次流式读取同时计算 SHA-256 与 SM3 */
static int FileDigests(const char* path, char shaHex[65], char sm3Hex[65]) {
    HANDLE h;
    unsigned char buf[65536];
    DWORD rd = 0;
    Sha256Ctx sc;
    Sm3Ctx mc;
    unsigned char sh[32], mh[32];
    if (!path) return -1;
    h = OpenReadFileUtf8(path);
    if (h == INVALID_HANDLE_VALUE) return -1;
    Sha256Init(&sc);
    Sm3Init(&mc);
    for (;;) {
        if (!ReadFile(h, buf, sizeof(buf), &rd, NULL)) { CloseHandle(h); return -1; }
        if (rd == 0) break;
        Sha256Update(&sc, buf, rd);
        Sm3Update(&mc, buf, rd);
    }
    CloseHandle(h);
    Sha256Final(&sc, sh);
    Sm3Final(&mc, mh);
    if (shaHex) HexEncodeLower(sh, 32, shaHex);
    if (sm3Hex) HexEncodeLower(mh, 32, sm3Hex);
    return 0;
}

/* ================================================================== */
/* 2. 证据哈希清单 Manifest                                            */
/* ================================================================== */

static void ManifestCanonicalLine(Buf* b, const char* sha, const char* sm3, uint64_t size, const char* path) {
    BufPrintf(b, "%s|%s|%llu|%s\n", sha, sm3, (unsigned long long)size, path);
}

int HashManifestBuild(const char* const* paths, int n, char** json_out) {
    cJSON* root = NULL;
    cJSON* arr = NULL;
    Buf canon;
    int rc = -1;
    int i;
    char gen[40], totalSha[65], totalSm3[65];
    if (json_out) *json_out = NULL;
    if (!json_out || n < 0 || (n > 0 && !paths)) return -1;
    BufInit(&canon);
    root = cJSON_CreateObject();
    arr = cJSON_CreateArray();
    if (!root || !arr) goto done;
    for (i = 0; i < n; i++) {
        const char* path = paths[i];
        FileInfo fi;
        char sha[65], sm3[65];
        cJSON* it;
        if (!path || !GetFileInfo(path, &fi)) goto done;
        if (FileDigests(path, sha, sm3) != 0) goto done;
        it = cJSON_CreateObject();
        if (!it) goto done;
        cJSON_AddStringToObject(it, "path", path);
        cJSON_AddNumberToObject(it, "size", (double)fi.size);
        cJSON_AddNumberToObject(it, "mtime", (double)fi.mtime);
        cJSON_AddStringToObject(it, "sha256", sha);
        cJSON_AddStringToObject(it, "sm3", sm3);
        cJSON_AddItemToArray(arr, it);
        ManifestCanonicalLine(&canon, sha, sm3, fi.size, path);
    }
    ComplianceSha256Buffer(canon.len ? (const void*)canon.p : (const void*)"", canon.len, totalSha);
    Sm3Hex(canon.len ? canon.p : (const unsigned char*)"", canon.len, totalSm3);
    UtcNowIso(gen, sizeof(gen));
    cJSON_AddNumberToObject(root, "version", 1);
    cJSON_AddStringToObject(root, "generated_at", gen);
    cJSON_AddNumberToObject(root, "count", n);
    cJSON_AddStringToObject(root, "canonical_rule", "sha256|sm3|size|path\\n");
    cJSON_AddItemToObject(root, "files", arr);
    arr = NULL;
    cJSON_AddStringToObject(root, "total_sha256", totalSha);
    cJSON_AddStringToObject(root, "total_sm3", totalSm3);
    {
        char* js = cJSON_Print(root);
        if (!js) goto done;
        *json_out = js;
    }
    rc = 0;
done:
    if (arr) cJSON_Delete(arr);
    if (root) cJSON_Delete(root);
    BufFree(&canon);
    return rc;
}

static const char* JsonStr(const cJSON* obj, const char* key) {
    const cJSON* it = cJSON_GetObjectItemCaseSensitive(obj, key);
    return (it && cJSON_IsString(it) && it->valuestring) ? it->valuestring : "";
}

static double JsonNum(const cJSON* obj, const char* key, double dflt) {
    const cJSON* it = cJSON_GetObjectItemCaseSensitive(obj, key);
    return (it && cJSON_IsNumber(it)) ? it->valuedouble : dflt;
}

int HashManifestVerify(const char* manifest_json, const char* const* paths, int n, char** report_out) {
    cJSON* root = NULL;
    cJSON* files = NULL;
    cJSON* rep = NULL;
    cJSON* missing = NULL, *changed = NULL, *extra = NULL, *touched = NULL;
    Buf canon;
    int rc = HASH_MANIFEST_ERROR;
    int ok = 1, checked = 0, okCount = 0, missingCount = 0, changedCount = 0, extraCount = 0;
    int manifestTotalOk = 1;
    int i;
    char summary[256];
    if (report_out) *report_out = NULL;
    BufInit(&canon);
    if (!manifest_json || !report_out) goto done;
    root = cJSON_Parse(manifest_json);
    if (!root || !cJSON_IsObject(root)) goto parse_error;
    files = cJSON_GetObjectItemCaseSensitive(root, "files");
    if (!files || !cJSON_IsArray(files)) goto parse_error;
    rep = cJSON_CreateObject();
    missing = cJSON_CreateArray();
    changed = cJSON_CreateArray();
    extra = cJSON_CreateArray();
    touched = cJSON_CreateArray();
    if (!rep || !missing || !changed || !extra || !touched) goto done;

    for (i = 0; i < cJSON_GetArraySize(files); i++) {
        cJSON* it = cJSON_GetArrayItem(files, i);
        const char* path = JsonStr(it, "path");
        const char* expSha = JsonStr(it, "sha256");
        const char* expSm3 = JsonStr(it, "sm3");
        double expSizeD = JsonNum(it, "size", -1);
        double expMtimeD = JsonNum(it, "mtime", 0);
        uint64_t expSize = expSizeD >= 0 ? (uint64_t)expSizeD : 0;
        FileInfo fi;
        char sha[65], sm3[65];
        if (!*path) continue;
        ManifestCanonicalLine(&canon, expSha, expSm3, expSize, path);
        checked++;
        if (!GetFileInfo(path, &fi)) {
            ok = 0;
            missingCount++;
            cJSON_AddItemToArray(missing, cJSON_CreateString(path));
            continue;
        }
        if (FileDigests(path, sha, sm3) != 0) {
            ok = 0;
            changedCount++;
            {
                cJSON* c = cJSON_CreateObject();
                cJSON_AddStringToObject(c, "path", path);
                cJSON_AddStringToObject(c, "reason", "read_failed");
                cJSON_AddItemToArray(changed, c);
            }
            continue;
        }
        if (fi.size != expSize || _stricmp(sha, expSha) != 0 || _stricmp(sm3, expSm3) != 0) {
            cJSON* c = cJSON_CreateObject();
            ok = 0;
            changedCount++;
            cJSON_AddStringToObject(c, "path", path);
            cJSON_AddStringToObject(c, "reason", fi.size != expSize ? "size_mismatch" : (_stricmp(sha, expSha) != 0 ? "sha256_mismatch" : "sm3_mismatch"));
            cJSON_AddStringToObject(c, "expected_sha256", expSha);
            cJSON_AddStringToObject(c, "actual_sha256", sha);
            cJSON_AddStringToObject(c, "expected_sm3", expSm3);
            cJSON_AddStringToObject(c, "actual_sm3", sm3);
            cJSON_AddNumberToObject(c, "expected_size", (double)expSize);
            cJSON_AddNumberToObject(c, "actual_size", (double)fi.size);
            cJSON_AddItemToArray(changed, c);
        } else {
            okCount++;
            if ((double)fi.mtime != expMtimeD) cJSON_AddItemToArray(touched, cJSON_CreateString(path));
        }
    }

    /* 清单自身总哈希校验 */
    {
        char calcSha[65], calcSm3[65];
        const char* expTotalSha = JsonStr(root, "total_sha256");
        const char* expTotalSm3 = JsonStr(root, "total_sm3");
        ComplianceSha256Buffer(canon.len ? (const void*)canon.p : (const void*)"", canon.len, calcSha);
        Sm3Hex(canon.len ? canon.p : (const unsigned char*)"", canon.len, calcSm3);
        if (_stricmp(calcSha, expTotalSha) != 0 || _stricmp(calcSm3, expTotalSm3) != 0) {
            manifestTotalOk = 0;
            ok = 0;
        }
    }

    /* 清单外路径 */
    if (paths) {
        for (i = 0; i < n; i++) {
            const char* p = paths[i];
            int found = 0, j;
            if (!p) continue;
            for (j = 0; j < cJSON_GetArraySize(files); j++) {
                const char* mp = JsonStr(cJSON_GetArrayItem(files, j), "path");
                if (strcmp(mp, p) == 0) { found = 1; break; }
            }
            if (!found) {
                ok = 0;
                extraCount++;
                cJSON_AddItemToArray(extra, cJSON_CreateString(p));
            }
        }
    }

    if (ok) snprintf(summary, sizeof(summary), "校验通过：%d 个文件全部一致（SHA-256/SM3 与清单总哈希均匹配）", checked);
    else snprintf(summary, sizeof(summary), "校验失败：%d 个文件中缺失 %d 个、变更 %d 个、清单外 %d 个%s", checked, missingCount, changedCount, extraCount, manifestTotalOk ? "" : "、清单总哈希被篡改");

    cJSON_AddBoolToObject(rep, "ok", ok);
    cJSON_AddNumberToObject(rep, "checked", checked);
    cJSON_AddNumberToObject(rep, "ok_count", okCount);
    cJSON_AddNumberToObject(rep, "missing_count", missingCount);
    cJSON_AddNumberToObject(rep, "changed_count", changedCount);
    cJSON_AddNumberToObject(rep, "extra_count", extraCount);
    cJSON_AddBoolToObject(rep, "manifest_total_ok", manifestTotalOk);
    cJSON_AddItemToObject(rep, "missing", missing); missing = NULL;
    cJSON_AddItemToObject(rep, "changed", changed); changed = NULL;
    cJSON_AddItemToObject(rep, "touched", touched); touched = NULL;
    cJSON_AddItemToObject(rep, "extra", extra); extra = NULL;
    cJSON_AddStringToObject(rep, "summary", summary);
    {
        char* js = cJSON_Print(rep);
        if (!js) goto done;
        *report_out = js;
    }
    rc = ok ? HASH_MANIFEST_OK : HASH_MANIFEST_MISMATCH;
    goto done;

parse_error:
    {
        cJSON* er = cJSON_CreateObject();
        cJSON_AddBoolToObject(er, "ok", 0);
        cJSON_AddStringToObject(er, "summary", "清单 JSON 解析失败");
        if (er) {
            char* js = cJSON_Print(er);
            if (js) *report_out = js;
            cJSON_Delete(er);
        }
    }
    rc = HASH_MANIFEST_ERROR;

done:
    if (missing) cJSON_Delete(missing);
    if (changed) cJSON_Delete(changed);
    if (extra) cJSON_Delete(extra);
    if (touched) cJSON_Delete(touched);
    if (rep) cJSON_Delete(rep);
    if (root) cJSON_Delete(root);
    BufFree(&canon);
    return rc;
}

/* ================================================================== */
/* 3. 审计哈希链                                                       */
/* ================================================================== */

void AuditChainComputeHash(int seq, const char* actor, const char* action, const char* resource,
                           const char* resource_id, const char* at, const char* detail,
                           const char* prev_hash, char out[65]) {
    Buf b;
    const char* prev = (prev_hash && *prev_hash) ? prev_hash : "GENESIS";
    if (!out) return;
    BufInit(&b);
    BufPrintf(&b, "%s|%d|%s|%s|%s|%s|%s|%s", prev, seq,
              actor ? actor : "", action ? action : "", resource ? resource : "",
              resource_id ? resource_id : "", at ? at : "", detail ? detail : "");
    ComplianceSha256Buffer(b.len ? (const void*)b.p : (const void*)"", b.len, out);
    BufFree(&b);
}

static void AuditResultInit(AuditChainVerifyResult* res) {
    if (!res) return;
    memset(res, 0, sizeof(*res));
    res->broken_index = -1;
    res->broken_seq = -1;
}

static int AuditVerifyShared(AuditRowCallback cb, void* ctx, const AuditChainRow* rows, int n, AuditChainVerifyResult* res) {
    char prev[65];
    int lastSeq = -1;
    int checked = 0;
    int index = 0;
    AuditChainVerifyResult local;
    if (!res) res = &local;
    AuditResultInit(res);
    if (rows) cb = NULL;
    if (!rows && !cb) { snprintf(res->message, sizeof(res->message), "参数无效"); return -1; }
    if (rows && n < 0) { snprintf(res->message, sizeof(res->message), "参数无效"); return -1; }
    snprintf(prev, sizeof(prev), "GENESIS");
    for (;;) {
        AuditChainRow row;
        const char* ph;
        const char* h;
        char calc[65];
        if (rows) {
            if (index >= n) break;
            row = rows[index];
        } else {
            int r;
            memset(&row, 0, sizeof(row));
            r = cb(ctx, index, &row);
            if (r == 0) break;
            if (r < 0) { snprintf(res->message, sizeof(res->message), "读取第 %d 行失败", index); return -1; }
        }
        ph = row.prev_hash ? row.prev_hash : "";
        h = row.hash ? row.hash : "";
        AuditChainComputeHash(row.seq, row.actor, row.action, row.resource, row.resource_id, row.at, row.detail, prev, calc);
        if (row.seq <= lastSeq) {
            res->broken_index = index;
            res->broken_seq = row.seq;
            memcpy(res->expected_hash, calc, sizeof(calc));
            snprintf(res->message, sizeof(res->message), "哈希链断裂于 seq %d: seq 未严格递增", row.seq);
            goto broken;
        }
        if (_stricmp(ph, prev) != 0) {
            res->broken_index = index;
            res->broken_seq = row.seq;
            memcpy(res->expected_hash, calc, sizeof(calc));
            snprintf(res->message, sizeof(res->message), "哈希链断裂于 seq %d: prev_hash 与上一条哈希不一致", row.seq);
            goto broken;
        }
        if (!*h || _stricmp(h, calc) != 0) {
            res->broken_index = index;
            res->broken_seq = row.seq;
            memcpy(res->expected_hash, calc, sizeof(calc));
            snprintf(res->message, sizeof(res->message), "哈希链断裂于 seq %d: 记录内容与 hash 不一致", row.seq);
            goto broken;
        }
        memcpy(prev, calc, sizeof(prev));
        lastSeq = row.seq;
        checked++;
        index++;
    }
    res->ok = 1;
    res->checked = checked;
    res->broken_index = -1;
    res->broken_seq = -1;
    snprintf(res->message, sizeof(res->message), "哈希链完整（%d 条）", checked);
    return 0;

broken:
    res->ok = 0;
    res->checked = checked;
    return 1;
}

int AuditChainVerifyRows(const AuditChainRow* rows, int n, AuditChainVerifyResult* res) {
    return AuditVerifyShared(NULL, NULL, rows, n, res);
}

int AuditChainVerifyCallback(AuditRowCallback cb, void* ctx, AuditChainVerifyResult* res) {
    if (!cb) return AuditVerifyShared(NULL, NULL, NULL, 0, res);
    return AuditVerifyShared(cb, ctx, NULL, 0, res);
}

static cJSON* AuditRowToJson(const AuditChainRow* r) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddNumberToObject(o, "seq", r->seq);
    cJSON_AddStringToObject(o, "actor", r->actor ? r->actor : "");
    cJSON_AddStringToObject(o, "action", r->action ? r->action : "");
    cJSON_AddStringToObject(o, "resource", r->resource ? r->resource : "");
    cJSON_AddStringToObject(o, "resource_id", r->resource_id ? r->resource_id : "");
    cJSON_AddStringToObject(o, "at", r->at ? r->at : "");
    cJSON_AddStringToObject(o, "prev_hash", r->prev_hash ? r->prev_hash : "");
    cJSON_AddStringToObject(o, "hash", r->hash ? r->hash : "");
    cJSON_AddStringToObject(o, "detail", r->detail ? r->detail : "");
    return o;
}

int AuditChainRowsToJson(const AuditChainRow* rows, int n, char** json_out) {
    cJSON* arr;
    int i;
    char* js;
    if (json_out) *json_out = NULL;
    if (!json_out || n < 0 || (n > 0 && !rows)) return -1;
    arr = cJSON_CreateArray();
    if (!arr) return -1;
    for (i = 0; i < n; i++) {
        cJSON* o = AuditRowToJson(&rows[i]);
        if (!o) { cJSON_Delete(arr); return -1; }
        cJSON_AddItemToArray(arr, o);
    }
    js = cJSON_Print(arr);
    cJSON_Delete(arr);
    if (!js) return -1;
    *json_out = js;
    return 0;
}

void AuditChainRowListFree(AuditChainRowList* list) {
    if (!list) return;
    free(list->rows);
    free(list->storage);
    list->rows = NULL;
    list->storage = NULL;
    list->count = 0;
}

int AuditChainRowsFromJson(const char* json, AuditChainRowList* out) {
    cJSON* root = NULL;
    cJSON* arr = NULL;
    int n, i;
    size_t total = 1;
    char* p;
    static const char* fields[] = { "actor", "action", "resource", "resource_id", "at", "prev_hash", "hash", "detail" };
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    if (!json) return -1;
    root = cJSON_Parse(json);
    if (!root) return -1;
    if (cJSON_IsArray(root)) arr = root;
    else if (cJSON_IsObject(root)) {
        arr = cJSON_GetObjectItemCaseSensitive(root, "rows");
        if (!arr || !cJSON_IsArray(arr)) { cJSON_Delete(root); return -1; }
    } else { cJSON_Delete(root); return -1; }
    n = cJSON_GetArraySize(arr);
    for (i = 0; i < n; i++) {
        cJSON* it = cJSON_GetArrayItem(arr, i);
        int f;
        if (!it || !cJSON_IsObject(it)) { cJSON_Delete(root); return -1; }
        for (f = 0; f < 8; f++) total += strlen(JsonStr(it, fields[f])) + 1;
    }
    out->rows = (AuditChainRow*)calloc((size_t)(n > 0 ? n : 1), sizeof(AuditChainRow));
    out->storage = (char*)malloc(total);
    if (!out->rows || !out->storage) { AuditChainRowListFree(out); cJSON_Delete(root); return -1; }
    p = out->storage;
    for (i = 0; i < n; i++) {
        cJSON* it = cJSON_GetArrayItem(arr, i);
        AuditChainRow* r = &out->rows[i];
        const char** dst[8];
        int f;
        r->seq = (int)JsonNum(it, "seq", i + 1);
        dst[0] = &r->actor; dst[1] = &r->action; dst[2] = &r->resource; dst[3] = &r->resource_id;
        dst[4] = &r->at; dst[5] = &r->prev_hash; dst[6] = &r->hash; dst[7] = &r->detail;
        for (f = 0; f < 8; f++) {
            const char* v = JsonStr(it, fields[f]);
            size_t len = strlen(v) + 1;
            memcpy(p, v, len);
            *dst[f] = p;
            p += len;
        }
    }
    out->count = n;
    cJSON_Delete(root);
    return 0;
}

int AuditChainVerifyJson(const char* json, AuditChainVerifyResult* res) {
    AuditChainRowList list;
    int rc;
    if (res) AuditResultInit(res);
    if (AuditChainRowsFromJson(json, &list) != 0) {
        if (res) {
            res->ok = 0;
            res->checked = 0;
            res->broken_index = -1;
            res->broken_seq = -1;
            snprintf(res->message, sizeof(res->message), "审计 JSON 解析失败");
        }
        return 1;
    }
    rc = AuditChainVerifyRows(list.rows, list.count, res);
    AuditChainRowListFree(&list);
    return rc;
}

/* ================================================================== */
/* 4. 可信时间戳（本地链 + RFC3161 DER）                               */
/* ================================================================== */

#define TS_KEY_ID "local-chain-v1"
#define TS_KEY_MAGIC "XZTSKEY1"
#define TS_KEY_MAGIC_LEN 8
#define TS_KEY_HDR_LEN 16

static void TsChainPath(char* out, size_t cap) {
    const char* env = getenv("XIZHAO_TSA_CHAIN");
    if (env && *env) { snprintf(out, cap, "%s", env); return; }
    {
        wchar_t exeW[1024];
        DWORD gl = GetModuleFileNameW(NULL, exeW, (DWORD)(sizeof(exeW) / sizeof(exeW[0])));
        if (gl > 0 && gl < (DWORD)(sizeof(exeW) / sizeof(exeW[0]))) {
            char* exeU = WideToUtf8Alloc(exeW);
            if (exeU) {
                char* slash = strrchr(exeU, '\\');
                char* slash2 = strrchr(exeU, '/');
                if (slash2 && (!slash || slash2 > slash)) slash = slash2;
                if (slash) {
                    *slash = 0;
                    snprintf(out, cap, "%s\\data\\tsa_chain.json", exeU);
                    free(exeU);
                    return;
                }
                free(exeU);
            }
        }
    }
    /* 无 exe 上下文 / GetModuleFileNameW 失败时回退（兼容旧行为） */
    snprintf(out, cap, "data/tsa_chain.json");
}

/* 独立密钥文件固定为链文件同目录下的 tsa_chain.key */
static void TsKeyPathFor(const char* chainPath, char* out, size_t cap) {
    const char* p;
    const char* last = NULL;
    if (!chainPath) chainPath = "";
    for (p = chainPath; *p; p++) if (*p == '\\' || *p == '/') last = p;
    if (last) {
        size_t n = (size_t)(last - chainPath);
        char sep = *last;
        if (n >= cap) n = cap - 1;
        memcpy(out, chainPath, n);
        out[n] = 0;
        if (n > 0 && (out[n - 1] == '\\' || out[n - 1] == '/'))
            snprintf(out + n, cap - n, "tsa_chain.key");
        else
            snprintf(out + n, cap - n, "%ctsa_chain.key", sep);
    } else {
        snprintf(out, cap, "tsa_chain.key");
    }
}

static int GenerateRandomBytes(unsigned char* out, size_t len) {
    return BCryptGenRandom(NULL, out, (ULONG)len, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == STATUS_SUCCESS ? 0 : -1;
}

/* ---- DPAPI（CryptProtectData / CryptUnprotectData，当前用户作用域） ---- */
static int TsDpapiProtect(const unsigned char* in, size_t inLen, unsigned char** out, size_t* outLen) {
    DATA_BLOB din, dout;
    if (out) *out = NULL;
    if (outLen) *outLen = 0;
    if (!in || inLen == 0 || !out || !outLen) return -1;
    din.pbData = (BYTE*)in;
    din.cbData = (DWORD)inLen;
    dout.pbData = NULL;
    dout.cbData = 0;
    if (!CryptProtectData(&din, L"XizhaoLocalTSAChainKey", NULL, NULL, NULL,
                          CRYPTPROTECT_UI_FORBIDDEN, &dout)) return -1;
    *out = (unsigned char*)malloc(dout.cbData ? dout.cbData : 1);
    if (!*out) { LocalFree(dout.pbData); return -1; }
    if (dout.cbData) memcpy(*out, dout.pbData, dout.cbData);
    *outLen = dout.cbData;
    if (dout.pbData) { SecureZeroMemory(dout.pbData, dout.cbData); LocalFree(dout.pbData); }
    return 0;
}

static int TsDpapiUnprotect(const unsigned char* in, size_t inLen, unsigned char** out, size_t* outLen) {
    DATA_BLOB din, dout;
    if (out) *out = NULL;
    if (outLen) *outLen = 0;
    if (!in || inLen == 0 || !out || !outLen) return -1;
    din.pbData = (BYTE*)in;
    din.cbData = (DWORD)inLen;
    dout.pbData = NULL;
    dout.cbData = 0;
    if (!CryptUnprotectData(&din, NULL, NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &dout)) return -1;
    *out = (unsigned char*)malloc(dout.cbData ? dout.cbData : 1);
    if (!*out) { if (dout.pbData) LocalFree(dout.pbData); return -1; }
    if (dout.cbData) memcpy(*out, dout.pbData, dout.cbData);
    *outLen = dout.cbData;
    if (dout.pbData) { SecureZeroMemory(dout.pbData, dout.cbData); LocalFree(dout.pbData); }
    return 0;
}

/* 保存 32 字节 HMAC 密钥到独立密钥文件（DPAPI 加密，原子替换） */
static int TsSaveKeyFile(const char* keyPath, const unsigned char key[32], char* err, size_t errCap) {
    unsigned char* enc = NULL;
    size_t encLen = 0;
    unsigned char* buf = NULL;
    size_t total = 0;
    char tmpPath[1200];
    int rc = -1;
    if (!keyPath || !*keyPath) { if (err) snprintf(err, errCap, "时间戳链密钥路径为空"); return -1; }
    if (TsDpapiProtect(key, 32, &enc, &encLen) != 0) {
        if (err) snprintf(err, errCap, "DPAPI CryptProtectData 加密时间戳链密钥失败");
        return -1;
    }
    total = TS_KEY_HDR_LEN + encLen;
    buf = (unsigned char*)malloc(total);
    if (!buf) { if (err) snprintf(err, errCap, "内存不足，无法保存时间戳链密钥"); goto done; }
    memset(buf, 0, TS_KEY_HDR_LEN);
    memcpy(buf, TS_KEY_MAGIC, TS_KEY_MAGIC_LEN);
    buf[8] = 1; /* 格式版本 */
    buf[9] = 1; /* 1 = DPAPI 加密负载 */
    buf[12] = (unsigned char)(encLen & 0xFF);
    buf[13] = (unsigned char)((encLen >> 8) & 0xFF);
    buf[14] = (unsigned char)((encLen >> 16) & 0xFF);
    buf[15] = (unsigned char)((encLen >> 24) & 0xFF);
    memcpy(buf + TS_KEY_HDR_LEN, enc, encLen);
    snprintf(tmpPath, sizeof(tmpPath), "%s.tmp", keyPath);
    if (WriteFileAll(tmpPath, buf, total) != 0 || MoveFileReplaceUtf8(tmpPath, keyPath) != 0) {
        DeleteFileUtf8(tmpPath);
        if (err) snprintf(err, errCap, "写入时间戳链密钥文件失败：%s", keyPath);
        goto done;
    }
    rc = 0;
done:
    if (buf) { SecureZeroMemory(buf, total); free(buf); }
    if (enc) { SecureZeroMemory(enc, encLen); free(enc); }
    return rc;
}

/* 明文密钥兼容开关：默认拒绝；仅 XIZHAO_ALLOW_PLAIN_TSKEY=1 时允许读取并立即迁移为 DPAPI。 */
static int TsPlainKeyAllowed(void) {
    char v[32] = {0};
    DWORD n = GetEnvironmentVariableA("XIZHAO_ALLOW_PLAIN_TSKEY", v, (DWORD)sizeof(v));
    return (n > 0 && v[0] == '1' && (v[1] == 0 || v[1] == ' ' || v[1] == 9)) ? 1 : 0;
}

/* 读取独立密钥文件。返回 0 成功；-1 文件不存在；-2 密钥非法/解密失败。
 * 生产仅接受 DPAPI 加密格式；明文旧格式默认拒绝，需显式设置环境变量并立即迁移重写。 */
static int TsLoadKeyFile(const char* keyPath, unsigned char key[32], char source[32], char* err, size_t errCap) {
    unsigned char* raw = NULL;
    size_t len = 0;
    if (source) source[0] = 0;
    if (ReadFileAlloc(keyPath, &raw, &len) != 0) {
        if (err) snprintf(err, errCap, "时间戳链密钥文件缺失：%s", keyPath ? keyPath : "");
        return -1;
    }
    if (len >= TS_KEY_HDR_LEN && memcmp(raw, TS_KEY_MAGIC, TS_KEY_MAGIC_LEN) == 0) {
        unsigned ver = raw[8];
        unsigned prot = raw[9];
        uint32_t plen = (uint32_t)raw[12] | ((uint32_t)raw[13] << 8) |
                        ((uint32_t)raw[14] << 16) | ((uint32_t)raw[15] << 24);
        if (ver != 1 || len != TS_KEY_HDR_LEN + (size_t)plen) {
            if (err) snprintf(err, errCap, "时间戳链密钥文件头非法：%s", keyPath);
            goto bad;
        }
        if (prot == 1) {
            unsigned char* dec = NULL;
            size_t decLen = 0;
            int dpapiOk = (TsDpapiUnprotect(raw + TS_KEY_HDR_LEN, plen, &dec, &decLen) == 0);
            if (dpapiOk && decLen == 32) {
                memcpy(key, dec, 32);
                if (dec) { SecureZeroMemory(dec, decLen); free(dec); }
                if (source) snprintf(source, 32, "keyfile-dpapi");
                goto ok;
            }
            if (dec) { SecureZeroMemory(dec, decLen); free(dec); }
            /* 明文降级负载默认拒绝；仅显式兼容开关下读取并立即迁移为 DPAPI 后重写 */
            if (plen == 64 && TsPlainKeyAllowed()) {
                size_t kl = 0;
                if (HexDecode((const char*)(raw + TS_KEY_HDR_LEN), key, 32, &kl) == 0 && kl == 32) {
                    char werr[160] = {0};
                    if (TsSaveKeyFile(keyPath, key, werr, sizeof(werr)) != 0) {
                        if (err) snprintf(err, errCap, "时间戳链明文密钥迁移 DPAPI 失败：%s", werr[0] ? werr : keyPath);
                        goto bad;
                    }
                    if (source) snprintf(source, 32, "keyfile-plaintext");
                    goto ok;
                }
            }
            if (err) snprintf(err, errCap, "时间戳链密钥 DPAPI 解密失败：%s", keyPath);
            goto bad;
        }
        if (prot == 0) {
            if (!TsPlainKeyAllowed()) {
                if (err) snprintf(err, errCap, "时间戳链密钥为未加密明文，默认拒绝（如确需兼容旧数据请设置 XIZHAO_ALLOW_PLAIN_TSKEY=1 以迁移为 DPAPI）：%s", keyPath);
                goto bad;
            }
            if (plen == 64) {
                size_t kl = 0;
                if (HexDecode((const char*)(raw + TS_KEY_HDR_LEN), key, 32, &kl) == 0 && kl == 32) {
                    char werr[160] = {0};
                    if (TsSaveKeyFile(keyPath, key, werr, sizeof(werr)) != 0) {
                        if (err) snprintf(err, errCap, "时间戳链明文密钥迁移 DPAPI 失败：%s", werr[0] ? werr : keyPath);
                        goto bad;
                    }
                    if (source) snprintf(source, 32, "keyfile-plaintext");
                    goto ok;
                }
            }
            if (err) snprintf(err, errCap, "时间戳链密钥文件明文负载非法：%s", keyPath);
            goto bad;
        }
        if (err) snprintf(err, errCap, "时间戳链密钥保护类型未知(%u)：%s", prot, keyPath);
        goto bad;
    }
    /* 兼容旧式未加密密钥文件：纯文本 64 位十六进制（允许首尾空白/换行） */
    {
        char hex[65];
        size_t i, n = 0;
        for (i = 0; i < len; i++) {
            unsigned char c = raw[i];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
            if (n >= 64) { n = 65; break; }
            hex[n++] = (char)c;
        }
        if (n == 64) {
            size_t kl = 0;
            hex[64] = 0;
            if (HexDecode(hex, key, 32, &kl) == 0 && kl == 32) {
                if (!TsPlainKeyAllowed()) {
                    if (err) snprintf(err, errCap, "时间戳链密钥为未加密明文，默认拒绝（如确需兼容旧数据请设置 XIZHAO_ALLOW_PLAIN_TSKEY=1 以迁移为 DPAPI）：%s", keyPath);
                    goto bad;
                }
                {
                    char werr[160] = {0};
                    if (TsSaveKeyFile(keyPath, key, werr, sizeof(werr)) != 0) {
                        if (err) snprintf(err, errCap, "时间戳链明文密钥迁移 DPAPI 失败：%s", werr[0] ? werr : keyPath);
                        goto bad;
                    }
                }
                if (source) snprintf(source, 32, "keyfile-plaintext");
                goto ok;
            }
        }
        if (err) snprintf(err, errCap, "时间戳链密钥文件格式非法：%s", keyPath);
        goto bad;
    }
ok:
    if (raw) { SecureZeroMemory(raw, len); free(raw); }
    return 0;
bad:
    if (raw) { SecureZeroMemory(raw, len); free(raw); }
    return -2;
}

/* 原子写入链 JSON */
static int TsWriteChainFile(const char* chainPath, cJSON* root, char* err, size_t errCap) {
    char tmpPath[1200];
    char* js = cJSON_Print(root);
    if (!js) { if (err) snprintf(err, errCap, "时间戳链序列化失败"); return -1; }
    snprintf(tmpPath, sizeof(tmpPath), "%s.tmp", chainPath);
    if (WriteFileAll(tmpPath, js, strlen(js)) != 0 || MoveFileReplaceUtf8(tmpPath, chainPath) != 0) {
        DeleteFileUtf8(tmpPath);
        free(js);
        if (err) snprintf(err, errCap, "写入时间戳链文件失败：%s", chainPath);
        return -1;
    }
    free(js);
    return 0;
}

/* 去掉旧格式链文件中的内嵌 key 字段并补全 key_id（保留 records 等其余字段） */
static void TsStripEmbeddedKey(cJSON* root) {
    if (!root) return;
    if (cJSON_GetObjectItemCaseSensitive(root, "key") != NULL)
        cJSON_DeleteItemFromObjectCaseSensitive(root, "key");
    if (cJSON_GetObjectItemCaseSensitive(root, "key_id") == NULL)
        cJSON_AddStringToObject(root, "key_id", TS_KEY_ID);
}

/* 解析链的 HMAC 密钥（独立密钥文件；旧格式链内嵌 key 自动迁移）。
 * chainPath: 链文件路径；root: 已解析链对象（可 NULL）；chainExists: 链文件是否存在。
 * 成功返回 0，输出 key(32B)/source；失败返回 -1 并填 err。
 * source 可能值：keyfile-dpapi / keyfile-plaintext / chain-migrated / missing / error */
static int TsResolveKey(const char* chainPath, cJSON* root, int chainExists,
                        unsigned char key[32], char source[32], char* err, size_t errCap, int* migrated) {
    char keyPath[1200];
    unsigned char embKey[32];
    size_t embLen = 0;
    int hasEmb = 0;
    int lr;
    if (migrated) *migrated = 0;
    if (source) source[0] = 0;
    if (err && errCap) err[0] = 0;
    TsKeyPathFor(chainPath, keyPath, sizeof(keyPath));
    if (root) {
        cJSON* k = cJSON_GetObjectItemCaseSensitive(root, "key");
        if (k && cJSON_IsString(k) && k->valuestring && *k->valuestring) {
            if (strlen(k->valuestring) == 64 &&
                HexDecode(k->valuestring, embKey, sizeof(embKey), &embLen) == 0 && embLen == 32) {
                hasEmb = 1;
            } else {
                if (err) snprintf(err, errCap, "时间戳链内嵌密钥非法");
                if (source) snprintf(source, 32, "error");
                return -1;
            }
        }
    }
    lr = TsLoadKeyFile(keyPath, key, source, err, errCap);
    if (lr == 0) {
        if (hasEmb && root && memcmp(embKey, key, 32) == 0) {
            /* 独立密钥与链内嵌一致：清理链文件中的 key 字段（迁移收尾） */
            TsStripEmbeddedKey(root);
            if (TsWriteChainFile(chainPath, root, err, errCap) != 0) return -1;
        }
        return 0;
    }
    if (lr == -1) { /* 密钥文件不存在 */
        if (hasEmb) {
            /* 迁移旧格式：key 迁移到独立密钥文件，重写链文件去掉 key（保留 records） */
            char werr[256] = "";
            memcpy(key, embKey, 32);
            if (TsSaveKeyFile(keyPath, key, werr, sizeof(werr)) != 0) {
                if (err) snprintf(err, errCap, "迁移时间戳链密钥失败：%s", werr);
                if (source) snprintf(source, 32, "error");
                return -1;
            }
            if (root) {
                TsStripEmbeddedKey(root);
                if (TsWriteChainFile(chainPath, root, werr, sizeof(werr)) != 0) {
                    if (err) snprintf(err, errCap, "迁移时间戳链文件失败：%s", werr);
                    if (source) snprintf(source, 32, "error");
                    return -1;
                }
            }
            if (source) snprintf(source, 32, "chain-migrated");
            if (migrated) *migrated = 1;
            return 0;
        }
        if (!chainExists) {
            /* 全新链：生成随机密钥并保存 */
            if (GenerateRandomBytes(key, 32) != 0) {
                if (err) snprintf(err, errCap, "生成时间戳链密钥失败");
                if (source) snprintf(source, 32, "error");
                return -1;
            }
            if (TsSaveKeyFile(keyPath, key, err, errCap) != 0) {
                if (source) snprintf(source, 32, "error");
                return -1;
            }
            if (source) snprintf(source, 32, "keyfile-dpapi");
            return 0;
        }
        if (err) snprintf(err, errCap, "时间戳链密钥文件缺失，拒绝使用或更换新密钥（链文件：%s，期望密钥文件：%s）",
                          chainPath, keyPath);
        if (source) snprintf(source, 32, "missing");
        return -1;
    }
    /* lr == -2：密钥非法/解密失败 */
    if (source && !source[0]) snprintf(source, 32, "error");
    if (err && !err[0]) snprintf(err, errCap, "时间戳链密钥不可用：%s", keyPath);
    return -1;
}

static void TsRecordCanonical(Buf* b, const char* prev, int seq, const char* hash, const char* utc, const char* beijing, const char* tsa) {
    BufPrintf(b, "%s|%d|%s|%s|%s|%s", prev ? prev : "", seq, hash ? hash : "", utc ? utc : "", beijing ? beijing : "", tsa ? tsa : "");
}

/* 校验已解析的链对象（使用独立密钥文件中的 HMAC key）；成功返回 1，失败返回 0 并填 msg */
static int TsVerifyChainObject(cJSON* root, const unsigned char* key, size_t keyLen,
                               char outLast[65], int* outCount, char* msg, size_t msgCap, int* brokenSeq) {
    cJSON* recs;
    char prev[65];
    int i, n;
    if (outLast) outLast[0] = 0;
    if (brokenSeq) *brokenSeq = -1;
    if (!key || keyLen < 16) { snprintf(msg, msgCap, "时间戳链密钥非法"); return 0; }
    if (!root || !cJSON_IsObject(root)) { snprintf(msg, msgCap, "时间戳链格式非法"); return 0; }
    recs = cJSON_GetObjectItemCaseSensitive(root, "records");
    if (!recs || !cJSON_IsArray(recs)) { snprintf(msg, msgCap, "时间戳链缺少 records 数组"); return 0; }
    snprintf(prev, sizeof(prev), "GENESIS");
    n = cJSON_GetArraySize(recs);
    for (i = 0; i < n; i++) {
        cJSON* r = cJSON_GetArrayItem(recs, i);
        const char* ph = JsonStr(r, "prev_hash");
        const char* hash = JsonStr(r, "hash");
        const char* utc = JsonStr(r, "utc");
        const char* bj = JsonStr(r, "beijing");
        const char* tsa = JsonStr(r, "tsa");
        const char* recHash = JsonStr(r, "record_hash");
        const char* mac = JsonStr(r, "mac");
        int seq = (int)JsonNum(r, "seq", -1);
        Buf canon;
        char calcHash[65], calcMac[65];
        unsigned char macBytes[32];
        if (!r || !cJSON_IsObject(r)) { snprintf(msg, msgCap, "时间戳记录 %d 格式非法", i + 1); if (brokenSeq) *brokenSeq = -1; return 0; }
        if (seq != i + 1) { snprintf(msg, msgCap, "时间戳序号不连续：期望 %d，实际 %d", i + 1, seq); if (brokenSeq) *brokenSeq = seq; return 0; }
        if (_stricmp(ph, prev) != 0) { snprintf(msg, msgCap, "时间戳链断裂于 seq %d：prev_hash 不匹配", seq); if (brokenSeq) *brokenSeq = seq; return 0; }
        BufInit(&canon);
        TsRecordCanonical(&canon, ph, seq, hash, utc, bj, tsa);
        ComplianceSha256Buffer(canon.len ? (const void*)canon.p : (const void*)"", canon.len, calcHash);
        HmacSha256(key, keyLen, canon.len ? canon.p : (const unsigned char*)"", canon.len, macBytes);
        HexEncodeLower(macBytes, 32, calcMac);
        BufFree(&canon);
        if (!*recHash || _stricmp(recHash, calcHash) != 0) { snprintf(msg, msgCap, "时间戳链被篡改：seq %d record_hash 不匹配", seq); if (brokenSeq) *brokenSeq = seq; return 0; }
        if (!*mac || _stricmp(mac, calcMac) != 0) { snprintf(msg, msgCap, "时间戳链被篡改：seq %d HMAC 签名不匹配", seq); if (brokenSeq) *brokenSeq = seq; return 0; }
        memcpy(prev, calcHash, sizeof(prev));
    }
    if (outLast) memcpy(outLast, prev, 65);
    if (outCount) *outCount = n;
    snprintf(msg, msgCap, "时间戳链完整（%d 条）", n);
    return 1;
}

int TimeStampVerifyChain(const char* chainPath, char** report_out) {
    char defPath[1024];
    const char* path;
    unsigned char* raw = NULL;
    size_t rawLen = 0;
    cJSON* root = NULL;
    cJSON* rep = NULL;
    int ok = 0, checked = 0, brokenSeq = -1;
    int rc = -1;
    char last[65] = "", msg[256] = "", keySource[32] = "";
    unsigned char key[32];
    char keyErr[512] = "";
    char* js = NULL;
    memset(key, 0, sizeof(key));
    if (report_out) *report_out = NULL;
    if (chainPath && *chainPath) path = chainPath;
    else { TsChainPath(defPath, sizeof(defPath)); path = defPath; }
    rep = cJSON_CreateObject();
    if (!rep) return -1;
    if (ReadFileAlloc(path, &raw, &rawLen) != 0) {
        snprintf(msg, sizeof(msg), "无法读取时间戳链文件");
        cJSON_AddBoolToObject(rep, "ok", 0);
        cJSON_AddStringToObject(rep, "message", msg);
        cJSON_AddStringToObject(rep, "last_record_hash", "");
        cJSON_AddNumberToObject(rep, "checked", 0);
        cJSON_AddNumberToObject(rep, "broken_seq", -1);
        cJSON_AddStringToObject(rep, "key_source", "not_available");
        rc = -1;
        goto finish;
    }
    root = cJSON_Parse((const char*)raw);
    if (!root) {
        snprintf(msg, sizeof(msg), "时间戳链 JSON 解析失败");
        cJSON_AddBoolToObject(rep, "ok", 0);
        cJSON_AddStringToObject(rep, "message", msg);
        cJSON_AddStringToObject(rep, "last_record_hash", "");
        cJSON_AddNumberToObject(rep, "checked", 0);
        cJSON_AddNumberToObject(rep, "broken_seq", -1);
        cJSON_AddStringToObject(rep, "key_source", "not_checked");
        rc = -1;
        goto finish;
    }
    {
        cJSON* recs = cJSON_GetObjectItemCaseSensitive(root, "records");
        if (!recs || !cJSON_IsArray(recs)) {
            snprintf(msg, sizeof(msg), "时间戳链缺少 records 数组");
            cJSON_AddBoolToObject(rep, "ok", 0);
            cJSON_AddStringToObject(rep, "message", msg);
            cJSON_AddStringToObject(rep, "last_record_hash", "");
            cJSON_AddNumberToObject(rep, "checked", 0);
            cJSON_AddNumberToObject(rep, "broken_seq", -1);
            cJSON_AddStringToObject(rep, "key_source", "not_checked");
            rc = -1;
            goto finish;
        }
    }
    if (TsResolveKey(path, root, 1, key, keySource, keyErr, sizeof(keyErr), NULL) != 0) {
        snprintf(msg, sizeof(msg), "%s", keyErr[0] ? keyErr : "时间戳链密钥不可用");
        cJSON_AddBoolToObject(rep, "ok", 0);
        cJSON_AddNumberToObject(rep, "checked", 0);
        cJSON_AddNumberToObject(rep, "broken_seq", -1);
        cJSON_AddStringToObject(rep, "last_record_hash", "");
        cJSON_AddStringToObject(rep, "key_source", keySource[0] ? keySource : "error");
        cJSON_AddStringToObject(rep, "message", msg);
        rc = -1;
        goto finish;
    }
    ok = TsVerifyChainObject(root, key, 32, last, &checked, msg, sizeof(msg), &brokenSeq);
    cJSON_AddBoolToObject(rep, "ok", ok);
    cJSON_AddNumberToObject(rep, "checked", checked);
    cJSON_AddNumberToObject(rep, "broken_seq", brokenSeq);
    cJSON_AddStringToObject(rep, "last_record_hash", last);
    cJSON_AddStringToObject(rep, "key_source", keySource);
    cJSON_AddStringToObject(rep, "message", msg);
    rc = ok ? 0 : 1;

finish:
    js = cJSON_Print(rep);
    if (report_out) *report_out = js; else free(js);
    SecureZeroMemory(key, sizeof(key));
    if (root) cJSON_Delete(root);
    if (rep) cJSON_Delete(rep);
    free(raw);
    return rc;
}

static CRITICAL_SECTION g_ts_cs;
static INIT_ONCE g_ts_once = INIT_ONCE_STATIC_INIT;
static char g_ts_last_err[512] = "";
static char g_ts_last_err_out[512] = "";

static BOOL CALLBACK TsInitCs(PINIT_ONCE once, PVOID param, PVOID* ctx);

static void TsSetLastError(const char* msg) {
    snprintf(g_ts_last_err, sizeof(g_ts_last_err), "%s", msg ? msg : "");
}

const char* TimeStampLastError(void) {
    InitOnceExecuteOnce(&g_ts_once, TsInitCs, NULL, NULL);
    EnterCriticalSection(&g_ts_cs);
    snprintf(g_ts_last_err_out, sizeof(g_ts_last_err_out), "%s", g_ts_last_err);
    LeaveCriticalSection(&g_ts_cs);
    return g_ts_last_err_out;
}

static BOOL CALLBACK TsInitCs(PINIT_ONCE once, PVOID param, PVOID* ctx) {
    (void)once; (void)param; (void)ctx;
    InitializeCriticalSection(&g_ts_cs);
    return TRUE;
}

int TimeStampRequest(const char* hashHex, char** response_out) {
    char normHash[65];
    char path[1024];
    unsigned char* raw = NULL;
    size_t rawLen = 0;
    cJSON* root = NULL;
    cJSON* recs = NULL;
    int ok;
    char lastHash[65] = "";
    int count = 0;
    char msg[256] = "";
    int brokenSeq = -1;
    unsigned char key[32];
    char keySource[32] = "";
    char keyErr[512] = "";
    cJSON* rec = NULL;
    cJSON* sig = NULL;
    char utc[40], bj[40];
    char canonHash[65], macHex[65];
    unsigned char mac[32];
    Buf canon;
    char* out = NULL;
    int rc = -1;
    char werr[256] = "";

    if (response_out) *response_out = NULL;
    if (!response_out) return -1;
    memset(key, 0, sizeof(key));
    if (NormalizeSha256Hex(hashHex, normHash) != 0) return -1;
    InitOnceExecuteOnce(&g_ts_once, TsInitCs, NULL, NULL);
    EnterCriticalSection(&g_ts_cs);
    TsSetLastError("");

    TsChainPath(path, sizeof(path));
    BufInit(&canon);
    if (ReadFileAlloc(path, &raw, &rawLen) == 0) {
        root = cJSON_Parse((const char*)raw);
        free(raw);
        raw = NULL;
        if (!root) { TsSetLastError("时间戳链 JSON 解析失败"); goto done; }
        recs = cJSON_GetObjectItemCaseSensitive(root, "records");
        if (!recs || !cJSON_IsArray(recs)) { TsSetLastError("时间戳链缺少 records 数组"); goto done; }
        recs = NULL; /* 归 root 所有，避免重复释放 */
        /* 解析独立密钥（旧格式内嵌 key 在此迁移到 tsa_chain.key 并重写链文件）；
         * 若链存在但密钥文件缺失且无内嵌 key -> 拒绝追加，绝不静默换新密钥 */
        if (TsResolveKey(path, root, 1, key, keySource, keyErr, sizeof(keyErr), NULL) != 0) {
            TsSetLastError(keyErr[0] ? keyErr : "时间戳链密钥不可用");
            goto done;
        }
        ok = TsVerifyChainObject(root, key, 32, lastHash, &count, msg, sizeof(msg), &brokenSeq);
        if (!ok) { TsSetLastError(msg[0] ? msg : "时间戳链校验失败"); goto done; }
    } else {
        root = cJSON_CreateObject();
        recs = cJSON_CreateArray();
        if (!root || !recs) { TsSetLastError("内存不足，无法创建时间戳链"); goto done; }
        /* 全新链：复用已有独立密钥或生成新密钥（DPAPI 加密保存） */
        if (TsResolveKey(path, NULL, 0, key, keySource, keyErr, sizeof(keyErr), NULL) != 0) {
            TsSetLastError(keyErr[0] ? keyErr : "无法准备时间戳链密钥");
            goto done;
        }
        cJSON_AddNumberToObject(root, "version", 1);
        cJSON_AddStringToObject(root, "key_id", TS_KEY_ID);
        cJSON_AddItemToObject(root, "records", recs);
        recs = NULL;
        lastHash[0] = 0;
        count = 0;
    }

    {
        int seq = count + 1;
        const char* prev = count > 0 ? lastHash : "GENESIS";
        UtcNowIso(utc, sizeof(utc));
        BeijingNowIso(bj, sizeof(bj));
        BufAppend(&canon, "", 0);
        TsRecordCanonical(&canon, prev, seq, normHash, utc, bj, "XizhaoLocalTSA");
        ComplianceSha256Buffer(canon.len ? (const void*)canon.p : (const void*)"", canon.len, canonHash);
        HmacSha256(key, 32, canon.len ? canon.p : (const unsigned char*)"", canon.len, mac);
        HexEncodeLower(mac, 32, macHex);

        rec = cJSON_CreateObject();
        sig = cJSON_CreateObject();
        if (!rec || !sig) { TsSetLastError("内存不足，无法创建时间戳记录"); goto done; }
        cJSON_AddStringToObject(rec, "type", "LOCAL_CHAINED_TIMESTAMP");
        cJSON_AddNumberToObject(rec, "seq", seq);
        cJSON_AddStringToObject(rec, "hash", normHash);
        cJSON_AddStringToObject(rec, "utc", utc);
        cJSON_AddStringToObject(rec, "beijing", bj);
        cJSON_AddStringToObject(rec, "tsa", "XizhaoLocalTSA");
        cJSON_AddStringToObject(rec, "prev_hash", prev);
        cJSON_AddStringToObject(rec, "record_hash", canonHash);
        cJSON_AddStringToObject(rec, "mac", macHex);
        cJSON_AddStringToObject(sig, "alg", "HMAC-SHA256");
        cJSON_AddStringToObject(sig, "key_id", TS_KEY_ID);
        cJSON_AddStringToObject(sig, "value", macHex);
        cJSON_AddItemToObject(rec, "signature", sig);
        sig = NULL;

        {
            cJSON* existingRecs = cJSON_GetObjectItemCaseSensitive(root, "records");
            if (!existingRecs || !cJSON_IsArray(existingRecs)) { TsSetLastError("时间戳链缺少 records 数组"); goto done; }
            cJSON_AddItemToArray(existingRecs, rec);
        }
        rec = NULL;

        if (TsWriteChainFile(path, root, werr, sizeof(werr)) != 0) {
            TsSetLastError(werr[0] ? werr : "写入时间戳链文件失败");
            goto done;
        }

        /* 响应：新增记录 + 链状态 */
        {
            cJSON* resp = cJSON_CreateObject();
            cJSON* newRec = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(root, "records"), seq - 1);
            if (!resp || !newRec) { if (resp) cJSON_Delete(resp); TsSetLastError("内存不足，无法生成时间戳响应"); goto done; }
            cJSON_AddStringToObject(resp, "status", "OK");
            cJSON_AddStringToObject(resp, "type", "LOCAL_CHAINED_TIMESTAMP");
            cJSON_AddNumberToObject(resp, "seq", seq);
            cJSON_AddStringToObject(resp, "hash", normHash);
            cJSON_AddStringToObject(resp, "utc", JsonStr(newRec, "utc"));
            cJSON_AddStringToObject(resp, "beijing", JsonStr(newRec, "beijing"));
            cJSON_AddStringToObject(resp, "tsa", JsonStr(newRec, "tsa"));
            cJSON_AddStringToObject(resp, "prev_hash", JsonStr(newRec, "prev_hash"));
            cJSON_AddStringToObject(resp, "record_hash", JsonStr(newRec, "record_hash"));
            cJSON_AddStringToObject(resp, "mac", JsonStr(newRec, "mac"));
            {
                cJSON* s2 = cJSON_GetObjectItemCaseSensitive(newRec, "signature");
                cJSON_AddItemToObject(resp, "signature", cJSON_Duplicate(s2, 1));
            }
            cJSON_AddNumberToObject(resp, "chain_length", seq);
            out = cJSON_Print(resp);
            cJSON_Delete(resp);
            if (!out) { TsSetLastError("内存不足，无法序列化时间戳响应"); goto done; }
            *response_out = out;
            rc = 0;
        }
    }
    goto done;

done:
    if (rc != 0 && g_ts_last_err[0] == 0) TsSetLastError("时间戳链追加失败");
    SecureZeroMemory(key, sizeof(key));
    if (rec) cJSON_Delete(rec);
    if (sig) cJSON_Delete(sig);
    BufFree(&canon);
    if (root) cJSON_Delete(root);
    if (recs) cJSON_Delete(recs);
    free(raw);
    LeaveCriticalSection(&g_ts_cs);
    return rc;
}

/* ---- RFC 3161 TimeStampReq (DER) ---- */

static void DerAppendLength(Buf* b, size_t len) {
    if (len < 0x80) {
        BufPutc(b, (char)len);
    } else if (len <= 0xFF) {
        BufPutc(b, (char)0x81);
        BufPutc(b, (char)len);
    } else if (len <= 0xFFFF) {
        BufPutc(b, (char)0x82);
        BufPutc(b, (char)(len >> 8));
        BufPutc(b, (char)(len & 0xFF));
    } else {
        BufPutc(b, (char)0x83);
        BufPutc(b, (char)(len >> 16));
        BufPutc(b, (char)(len >> 8));
        BufPutc(b, (char)(len & 0xFF));
    }
}

static void DerAppendTlv(Buf* b, unsigned char tag, const unsigned char* val, size_t len) {
    BufPutc(b, (char)tag);
    DerAppendLength(b, len);
    if (len) BufAppend(b, val, len);
}

int TsrRequestBuild(const char* hashHex, unsigned char** der_out, int* der_len) {
    unsigned char digest[32];
    unsigned char nonce[8];
    unsigned char algIdBody[15];
    Buf algId, imprintBody, imprint, reqBody, req;
    static const unsigned char sha256Oid[11] = { 0x06, 0x09, 0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x01 };
    if (der_out) *der_out = NULL;
    if (der_len) *der_len = 0;
    if (!der_out || !der_len) return -1;
    if (HexDecode(hashHex, digest, sizeof(digest), NULL) != 0 || strlen(hashHex) != 64) return -1;
    if (GenerateRandomBytes(nonce, sizeof(nonce)) != 0) return -1;
    nonce[0] &= 0x7F;
    if (nonce[0] == 0) nonce[0] = 0x01;

    BufInit(&algId); BufInit(&imprintBody); BufInit(&imprint); BufInit(&reqBody); BufInit(&req);
    /* AlgorithmIdentifier { sha256, NULL } */
    memcpy(algIdBody, sha256Oid, sizeof(sha256Oid));
    algIdBody[11] = 0x05;
    algIdBody[12] = 0x00;
    algIdBody[13] = 0; /* unreachable padding, body is 13 bytes */
    DerAppendTlv(&algId, 0x30, algIdBody, 13);
    /* MessageImprint */
    BufAppend(&imprintBody, algId.p, algId.len);
    DerAppendTlv(&imprintBody, 0x04, digest, 32);
    DerAppendTlv(&imprint, 0x30, imprintBody.p, imprintBody.len);
    /* TimeStampReq body: version INTEGER 1, messageImprint, nonce INTEGER, certReq BOOLEAN TRUE */
    {
        unsigned char v1[1] = { 1 };
        DerAppendTlv(&reqBody, 0x02, v1, 1);
        BufAppend(&reqBody, imprint.p, imprint.len);
        DerAppendTlv(&reqBody, 0x02, nonce, 8);
        {
            unsigned char t = 0xFF;
            DerAppendTlv(&reqBody, 0x01, &t, 1);
        }
    }
    DerAppendTlv(&req, 0x30, reqBody.p, reqBody.len);
    if (req.oom) goto fail;
    *der_out = (unsigned char*)malloc(req.len);
    if (!*der_out) goto fail;
    memcpy(*der_out, req.p, req.len);
    *der_len = (int)req.len;
    BufFree(&algId); BufFree(&imprintBody); BufFree(&imprint); BufFree(&reqBody); BufFree(&req);
    return 0;
fail:
    BufFree(&algId); BufFree(&imprintBody); BufFree(&imprint); BufFree(&reqBody); BufFree(&req);
    return -1;
}

typedef struct {
    unsigned char tag;
    const unsigned char* raw;
    size_t rawLen;
    const unsigned char* val;
    size_t valLen;
} DerTlv;

static int DerReadTlv(const unsigned char* p, size_t len, size_t* pos, DerTlv* out) {
    size_t i = *pos;
    unsigned char tag;
    size_t l, hdr;
    if (i >= len) return -1;
    tag = p[i++];
    if (i >= len) return -1;
    if ((p[i] & 0x80) == 0) {
        l = p[i++];
    } else {
        int n = p[i++] & 0x7F;
        int k;
        if (n == 0 || n > 4 || i + (size_t)n > len) return -1;
        l = 0;
        for (k = 0; k < n; k++) l = (l << 8) | p[i++];
    }
    hdr = i;
    if (l > len - i) return -1;
    out->tag = tag;
    out->raw = p + *pos;
    out->val = p + hdr;
    out->valLen = l;
    out->rawLen = (hdr - *pos) + l;
    *pos = hdr + l;
    return 0;
}

int TsrResponseParse(const unsigned char* der, int len, int* status, char** token_hex_out) {
    DerTlv outer, statusInfo, st, token;
    size_t pos = 0, ipos = 0;
    int stVal = -1;
    if (token_hex_out) *token_hex_out = NULL;
    if (status) *status = -1;
    if (!der || len <= 0) return -1;
    if (DerReadTlv(der, (size_t)len, &pos, &outer) != 0 || outer.tag != 0x30) return -1;
    if (pos != (size_t)len) return -1;
    if (DerReadTlv(outer.val, outer.valLen, &ipos, &statusInfo) != 0 || statusInfo.tag != 0x30) return -1;
    {
        size_t spos = 0;
        unsigned k;
        if (DerReadTlv(statusInfo.val, statusInfo.valLen, &spos, &st) != 0 || st.tag != 0x02 || st.valLen == 0 || st.valLen > 4) return -1;
        stVal = 0;
        for (k = 0; k < st.valLen; k++) stVal = (stVal << 8) | st.val[k];
    }
    if (status) *status = stVal;
    if (ipos < outer.valLen) {
        size_t tpos = ipos;
        if (DerReadTlv(outer.val, outer.valLen, &tpos, &token) != 0 || token.tag != 0x30) return -1;
        if (tpos != outer.valLen) return -1;
        if (token_hex_out) {
            char* hx = (char*)malloc(token.rawLen * 2 + 1);
            if (!hx) return -1;
            HexEncodeLower(token.raw, token.rawLen, hx);
            *token_hex_out = hx;
        }
    }
    return 0;
}

#ifdef COMPLIANCE_ENABLE_TSA_HTTP
int TsaHttpRequest(const char* tsaUrl, const unsigned char* req_der, int req_len,
                   unsigned char** resp_der, int* resp_len) {
    wchar_t wurl[2048];
    URL_COMPONENTS uc;
    HINTERNET hSession = NULL, hConnect = NULL, hRequest = NULL;
    Buf out;
    int rc = -1;
    if (resp_der) *resp_der = NULL;
    if (resp_len) *resp_len = 0;
    if (!resp_der || !resp_len || !tsaUrl || !req_der || req_len <= 0) return -1;
    BufInit(&out);
    if (!MultiByteToWideChar(CP_UTF8, 0, tsaUrl, -1, wurl, (int)(sizeof(wurl) / sizeof(wurl[0])))) return -1;
    memset(&uc, 0, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    uc.dwHostNameLength = (DWORD)-1;
    uc.dwUrlPathLength = (DWORD)-1;
    uc.dwExtraInfoLength = (DWORD)-1;
    if (!WinHttpCrackUrl(wurl, 0, 0, &uc)) return -1;
    hSession = WinHttpOpen(L"XizhaoCompliance/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) goto done;
    hConnect = WinHttpConnect(hSession, uc.lpszHostName, uc.nPort, 0);
    if (!hConnect) goto done;
    hRequest = WinHttpOpenRequest(hConnect, L"POST", uc.lpszUrlPath, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                  (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0);
    if (!hRequest) goto done;
    if (!WinHttpSendRequest(hRequest, L"Content-Type: application/timestamp-query\r\nAccept: application/timestamp-reply\r\n",
                            (DWORD)-1L, (LPVOID)req_der, (DWORD)req_len, (DWORD)req_len, 0)) goto done;
    if (!WinHttpReceiveResponse(hRequest, NULL)) goto done;
    {
        DWORD statusCode = 0, sz = sizeof(statusCode);
        if (!WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &sz, WINHTTP_NO_HEADER_INDEX)) goto done;
        if (statusCode != 200) goto done;
    }
    for (;;) {
        DWORD avail = 0, got = 0;
        if (!WinHttpQueryDataAvailable(hRequest, &avail)) goto done;
        if (avail == 0) break;
        if (!BufReserve(&out, avail)) goto done;
        if (!WinHttpReadData(hRequest, out.p + out.len, avail, &got)) goto done;
        if (got == 0) break;
        out.len += got;
    }
    if (out.len == 0) goto done;
    *resp_der = (unsigned char*)malloc(out.len);
    if (!*resp_der) goto done;
    memcpy(*resp_der, out.p, out.len);
    *resp_len = (int)out.len;
    rc = 0;
done:
    if (hRequest) WinHttpCloseHandle(hRequest);
    if (hConnect) WinHttpCloseHandle(hConnect);
    if (hSession) WinHttpCloseHandle(hSession);
    BufFree(&out);
    return rc;
}
#endif

/* ================================================================== */
/* 5. OFD (GB/T 33190) 导出：自实现 stored ZIP + CRC32                 */
/* ================================================================== */

static uint32_t Crc32Update(uint32_t crc, const unsigned char* data, size_t len) {
    static uint32_t table[256];
    static int inited = 0;
    size_t i;
    if (!inited) {
        uint32_t n;
        for (n = 0; n < 256; n++) {
            uint32_t c = n;
            int k;
            for (k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[n] = c;
        }
        inited = 1;
    }
    for (i = 0; i < len; i++) crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return crc;
}

static uint32_t Crc32Calc(const unsigned char* data, size_t len) {
    return Crc32Update(0xFFFFFFFFu, data, len) ^ 0xFFFFFFFFu;
}

typedef struct {
    const char* name;
    const unsigned char* data;
    size_t len;
} ZipItem;

/* 自实现 ZIP（stored，无压缩）。成功返回 0，失败 -1 */
static int ZipBuildStored(const ZipItem* items, int n, Buf* out) {
    size_t* offsets;
    int i;
    size_t cdStart, cdSize;
    uint16_t dosTime, dosDate;
    SYSTEMTIME st;
    if (!out) return -1;
    offsets = (size_t*)calloc((size_t)(n > 0 ? n : 1), sizeof(size_t));
    if (!offsets) return -1;
    GetLocalTime(&st);
    if (st.wYear < 1980) st.wYear = 1980;
    dosTime = (uint16_t)((st.wHour << 11) | (st.wMinute << 5) | (st.wSecond >> 1));
    dosDate = (uint16_t)(((st.wYear - 1980) << 9) | (st.wMonth << 5) | st.wDay);

    for (i = 0; i < n; i++) {
        size_t nameLen = strlen(items[i].name);
        uint32_t crc;
        if (nameLen > 0xFFFF || items[i].len > 0xFFFFFFFEu) goto fail;
        crc = Crc32Calc(items[i].data, items[i].len);
        offsets[i] = out->len;
        BufU32LE(out, 0x04034b50u);
        BufU16LE(out, 20);              /* version needed */
        BufU16LE(out, 0x0800);          /* UTF-8 */
        BufU16LE(out, 0);               /* stored */
        BufU16LE(out, dosTime);
        BufU16LE(out, dosDate);
        BufU32LE(out, crc);
        BufU32LE(out, (uint32_t)items[i].len);
        BufU32LE(out, (uint32_t)items[i].len);
        BufU16LE(out, (unsigned)nameLen);
        BufU16LE(out, 0);
        BufAppend(out, items[i].name, nameLen);
        BufAppend(out, items[i].data, items[i].len);
    }
    cdStart = out->len;
    for (i = 0; i < n; i++) {
        size_t nameLen = strlen(items[i].name);
        uint32_t crc = Crc32Calc(items[i].data, items[i].len);
        BufU32LE(out, 0x02014b50u);
        BufU16LE(out, 20);              /* version made by */
        BufU16LE(out, 20);              /* version needed */
        BufU16LE(out, 0x0800);
        BufU16LE(out, 0);
        BufU16LE(out, dosTime);
        BufU16LE(out, dosDate);
        BufU32LE(out, crc);
        BufU32LE(out, (uint32_t)items[i].len);
        BufU32LE(out, (uint32_t)items[i].len);
        BufU16LE(out, (unsigned)nameLen);
        BufU16LE(out, 0);               /* extra */
        BufU16LE(out, 0);               /* comment */
        BufU16LE(out, 0);               /* disk */
        BufU16LE(out, 0);               /* internal attrs */
        BufU32LE(out, 0);               /* external attrs */
        BufU32LE(out, (uint32_t)offsets[i]);
        BufAppend(out, items[i].name, nameLen);
    }
    cdSize = out->len - cdStart;
    BufU32LE(out, 0x06054b50u);
    BufU16LE(out, 0);
    BufU16LE(out, 0);
    BufU16LE(out, (unsigned)n);
    BufU16LE(out, (unsigned)n);
    BufU32LE(out, (uint32_t)cdSize);
    BufU32LE(out, (uint32_t)cdStart);
    BufU16LE(out, 0);
    free(offsets);
    return out->oom ? -1 : 0;
fail:
    free(offsets);
    return -1;
}

/* ---- 字符串行向量（OFD 折行与 PDF 折行共用） ---- */
typedef struct {
    char** v;
    int n;
    int cap;
} StrVec;

static void StrVecInit(StrVec* v) { v->v = NULL; v->n = 0; v->cap = 0; }

static int StrVecPushOwned(StrVec* v, char* s) {
    if (v->n >= v->cap) {
        int nc = v->cap ? v->cap * 2 : 16;
        char** nv = (char**)realloc(v->v, (size_t)nc * sizeof(char*));
        if (!nv) { free(s); return 0; }
        v->v = nv;
        v->cap = nc;
    }
    v->v[v->n++] = s;
    return 1;
}

static int StrVecPushDup(StrVec* v, const char* s) {
    char* d = DupStr(s);
    if (!d) return 0;
    return StrVecPushOwned(v, d);
}

static void StrVecFree(StrVec* v) {
    int i;
    for (i = 0; i < v->n; i++) free(v->v[i]);
    free(v->v);
    v->v = NULL;
    v->n = 0;
    v->cap = 0;
}

/* 按视觉宽度折行：全角/宽字符 1.0，ASCII 0.5；fontMm 为字号(mm)，maxWidthMm 为行宽(mm) */
static int WrapLinesUtf8(const char* text, double fontMm, double maxWidthMm, StrVec* out) {
    Buf line;
    double units = 0.0;
    double maxUnits = maxWidthMm / fontMm;
    const char* p = text ? text : "";
    int any = 0;
    BufInit(&line);
    while (*p) {
        uint32_t cp;
        const char* next;
        double w;
        if (*p == '\r') { p++; continue; }
        if (*p == '\n') {
            if (!StrVecPushDup(out, line.p ? (char*)line.p : "")) goto fail;
            line.len = 0;
            if (line.p) line.p[0] = 0;
            units = 0.0;
            any = 1;
            p++;
            continue;
        }
        next = Utf8Next(p, &cp);
        w = (cp == '\t') ? 1.0 : (IsWideCp(cp) ? 1.0 : 0.5);
        if (units + w > maxUnits + 1e-9 && line.len > 0) {
            if (!StrVecPushDup(out, (char*)line.p)) goto fail;
            line.len = 0;
            if (line.p) line.p[0] = 0;
            units = 0.0;
        }
        if (cp == '\t') BufPutc(&line, ' ');
        else BufAppend(&line, p, (size_t)(next - p));
        units += w;
        any = 1;
        p = next;
        if (line.oom) goto fail;
    }
    if (line.len > 0 || !any) {
        if (!StrVecPushDup(out, line.p ? (char*)line.p : "")) goto fail;
    }
    BufFree(&line);
    return 0;
fail:
    BufFree(&line);
    return -1;
}

static int PngDimensions(const unsigned char* p, int len, uint32_t* w, uint32_t* h) {
    static const unsigned char sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
    if (!p || len < 24 || memcmp(p, sig, 8) != 0 || memcmp(p + 12, "IHDR", 4) != 0) return 0;
    *w = Be32(p + 16);
    *h = Be32(p + 20);
    return *w > 0 && *h > 0;
}

static void OfdStartPage(Buf* page) {
    BufAppendStr(page, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<ofd:Page xmlns:ofd=\"http://www.ofdspec.org/2016\">\n"
        "<ofd:Area><ofd:PhysicalBox>0 0 210 297</ofd:PhysicalBox></ofd:Area>\n"
        "<ofd:Content><ofd:Layer ID=\"1\">\n");
}

static void OfdEndPage(Buf* page) {
    BufAppendStr(page, "</ofd:Layer></ofd:Content>\n</ofd:Page>\n");
}

static void OfdAppendTextObject(Buf* page, int id, double x, double y, double w, double h,
                                double size, double baseline, const char* text) {
    BufPrintf(page, "<ofd:TextObject ID=\"%d\" Boundary=\"%.2f %.2f %.2f %.2f\" Font=\"2\" Size=\"%.2f\" Fill=\"true\"><ofd:TextCode X=\"0\" Y=\"%.2f\">",
              id, x, y, w, h, size, baseline);
    XmlEscapeTo(page, text);
    BufAppendStr(page, "</ofd:TextCode></ofd:TextObject>\n");
}

int OfdExport(const char* outPath, const char* title, const char* bodyText,
              const unsigned char* imgPng, int imgLen, char** err) {
    const double PAGE_H = 297.0;
    const double MARGIN = 20.0, CONTENT_W = 170.0;
    const double TITLE_SIZE = 7.0, TITLE_H = 9.2, TITLE_STEP = 9.5;
    const double BODY_SIZE = 4.2, BODY_H = 5.4, BODY_STEP = 6.2;
    StrVec titleLines, bodyLines, pages, pageNames;
    Buf page, ofdXml, docXml, pubRes, docRes, zip, docIdSrc;
    Buf pageNameBuf;
    int haveImg = 0;
    uint32_t imgW = 0, imgH = 0;
    int objId = 10, pageCount = 0, i, rc = -1;
    double curY = 22.0, imgMinY = 0.0, imgMmW = 0.0, imgMmH = 0.0;
    char docId[65], utcIso[40], utcDisp[40];
    ZipItem* items = NULL;
    int itemCount = 0, itemIdx = 0;

    if (err) *err = NULL;
    if (!outPath || !*outPath) { SetErr(err, "输出路径为空"); return -1; }
    if (!title) title = "";
    if (!bodyText) bodyText = "";

    StrVecInit(&titleLines); StrVecInit(&bodyLines); StrVecInit(&pages); StrVecInit(&pageNames);
    BufInit(&page); BufInit(&ofdXml); BufInit(&docXml); BufInit(&pubRes); BufInit(&docRes); BufInit(&zip);
    BufInit(&pageNameBuf); BufInit(&docIdSrc);

    if (imgPng && imgLen > 0) {
        if (!PngDimensions(imgPng, imgLen, &imgW, &imgH)) {
            SetErr(err, "嵌入图片不是有效的 PNG（需包含 IHDR）");
            goto done;
        }
        haveImg = 1;
    }

    UtcNowIso(utcIso, sizeof(utcIso));
    {
        struct tm bt;
        BeijingNowTm(&bt);
        snprintf(utcDisp, sizeof(utcDisp), "%04d-%02d-%02d %02d:%02d:%02d", bt.tm_year + 1900, bt.tm_mon + 1, bt.tm_mday, bt.tm_hour, bt.tm_min, bt.tm_sec);
    }

    if (WrapLinesUtf8(title, TITLE_SIZE, CONTENT_W, &titleLines) != 0) { SetErr(err, "内存不足"); goto done; }
    if (WrapLinesUtf8(bodyText, BODY_SIZE, CONTENT_W, &bodyLines) != 0) { SetErr(err, "内存不足"); goto done; }

    /* ---- 页面内容 ---- */
    OfdStartPage(&page);
    pageCount = 1;
    curY = 22.0;
    for (i = 0; i < titleLines.n; i++) {
        if (curY + TITLE_H > PAGE_H - MARGIN && page.len > 0 && curY > 22.5) {
            OfdEndPage(&page);
            if (!StrVecPushOwned(&pages, (char*)page.p)) { page.p = NULL; goto oom; }
            page.p = NULL; page.len = 0; page.cap = 0; page.oom = 0;
            OfdStartPage(&page);
            pageCount++;
            curY = MARGIN;
        }
        OfdAppendTextObject(&page, objId++, MARGIN, curY, CONTENT_W, TITLE_H, TITLE_SIZE, 6.0, titleLines.v[i]);
        curY += TITLE_STEP;
    }
    curY += 3.0;

    if (haveImg) {
        double maxW = 70.0, maxH = 75.0;
        double scale = maxW / (double)imgW;
        if ((double)imgH * scale > maxH) scale = maxH / (double)imgH;
        imgMmW = (double)imgW * scale;
        imgMmH = (double)imgH * scale;
        if (curY + imgMmH > PAGE_H - MARGIN) {
            OfdEndPage(&page);
            if (!StrVecPushOwned(&pages, (char*)page.p)) { page.p = NULL; goto oom; }
            page.p = NULL; page.len = 0; page.cap = 0; page.oom = 0;
            OfdStartPage(&page);
            pageCount++;
            curY = MARGIN;
        }
        imgMinY = curY;
        BufPrintf(&page, "<ofd:ImageObject ID=\"%d\" ResourceID=\"3\" Boundary=\"%.2f %.2f %.2f %.2f\" CTM=\"%.2f 0 0 %.2f %.2f %.2f\"/>\n",
                  objId++, MARGIN, curY, imgMmW, imgMmH, imgMmW, imgMmH, MARGIN, curY);
        curY += imgMmH + 6.0;
    }

    for (i = 0; i < bodyLines.n; i++) {
        if (curY + BODY_H > PAGE_H - MARGIN) {
            OfdEndPage(&page);
            if (!StrVecPushOwned(&pages, (char*)page.p)) { page.p = NULL; goto oom; }
            page.p = NULL; page.len = 0; page.cap = 0; page.oom = 0;
            OfdStartPage(&page);
            pageCount++;
            curY = MARGIN;
        }
        OfdAppendTextObject(&page, objId++, MARGIN, curY, CONTENT_W, BODY_H, BODY_SIZE, 3.9, bodyLines.v[i]);
        curY += BODY_STEP;
    }
    OfdEndPage(&page);
    if (page.oom) goto oom;
    if (!StrVecPushOwned(&pages, (char*)page.p)) { page.p = NULL; goto oom; }
    page.p = NULL; page.len = 0; page.cap = 0; page.oom = 0;
    pageCount = pages.n;

    /* ---- OFD.xml ---- */
    BufAppend(&docIdSrc, title, strlen(title));
    BufAppendStr(&docIdSrc, utcIso);
    ComplianceSha256Buffer(docIdSrc.len ? (const void*)docIdSrc.p : (const void*)"", docIdSrc.len, docId);
    docId[32] = 0;
    BufAppendStr(&ofdXml, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<ofd:OFD xmlns:ofd=\"http://www.ofdspec.org/2016\" Version=\"1.0\" DocType=\"OFD\">\n"
        "<ofd:DocBody>\n<ofd:DocInfo><ofd:DocID>");
    BufAppendStr(&ofdXml, docId);
    BufAppendStr(&ofdXml, "</ofd:DocID><ofd:Title>");
    XmlEscapeTo(&ofdXml, title);
    BufAppendStr(&ofdXml, "</ofd:Title><ofd:Author>犀照</ofd:Author><ofd:Creator>Xizhao Compliance</ofd:Creator><ofd:CreationDate>");
    BufAppendStr(&ofdXml, utcDisp);
    BufAppendStr(&ofdXml, "</ofd:CreationDate></ofd:DocInfo>\n<ofd:DocRoot>Doc_0/Document.xml</ofd:DocRoot>\n</ofd:DocBody>\n</ofd:OFD>\n");

    /* ---- Doc_0/Document.xml ---- */
    {
        int maxObjId = objId - 1;
        int maxPageId = 99 + pageCount;
        int maxId = maxObjId > maxPageId ? maxObjId : maxPageId;
        if (pageCount > 998) { SetErr(err, "页数超出限制"); goto done; }
        BufAppendStr(&docXml, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<ofd:Document xmlns:ofd=\"http://www.ofdspec.org/2016\">\n<ofd:CommonData>\n");
        BufPrintf(&docXml, "<ofd:MaxUnitID>%d</ofd:MaxUnitID>\n", maxId + 1);
        BufAppendStr(&docXml, "<ofd:PageArea><ofd:PhysicalBox>0 0 210 297</ofd:PhysicalBox></ofd:PageArea>\n"
            "<ofd:PublicRes>PublicRes.xml</ofd:PublicRes>\n");
        if (haveImg) BufAppendStr(&docXml, "<ofd:DocumentRes>DocumentRes.xml</ofd:DocumentRes>\n");
        BufAppendStr(&docXml, "</ofd:CommonData>\n<ofd:Pages>\n");
        for (i = 0; i < pageCount; i++) {
            BufPrintf(&docXml, "<ofd:Page ID=\"%d\" BaseLoc=\"Pages/Page_%d/Content.xml\"/>\n", 100 + i, i);
        }
        BufAppendStr(&docXml, "</ofd:Pages>\n</ofd:Document>\n");
    }

    /* ---- PublicRes.xml / DocumentRes.xml ---- */
    BufAppendStr(&pubRes, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<ofd:PublicRes xmlns:ofd=\"http://www.ofdspec.org/2016\" BaseLoc=\"Res\">\n"
        "<ofd:Fonts><ofd:Font ID=\"2\" FontName=\"宋体\" FamilyName=\"宋体\" Serif=\"true\" FixWidth=\"false\"/></ofd:Fonts>\n"
        "</ofd:PublicRes>\n");
    if (haveImg) {
        BufAppendStr(&docRes, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<ofd:DocumentRes xmlns:ofd=\"http://www.ofdspec.org/2016\" BaseLoc=\"Res\">\n"
            "<ofd:MultiMedias><ofd:MultiMedia ID=\"3\" Type=\"Image\" Format=\"PNG\" MediaFile=\"Image_0.png\"/></ofd:MultiMedias>\n"
            "</ofd:DocumentRes>\n");
    } else {
        BufAppendStr(&docRes, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<ofd:DocumentRes xmlns:ofd=\"http://www.ofdspec.org/2016\" BaseLoc=\"Res\">\n"
            "<ofd:MultiMedias/>\n</ofd:DocumentRes>\n");
    }

    if (ofdXml.oom || docXml.oom || pubRes.oom || docRes.oom || pageNameBuf.oom) goto oom;

    /* ---- 打包 ZIP ---- */
    itemCount = 3 + pageCount + (haveImg ? 2 : 0);
    items = (ZipItem*)calloc((size_t)itemCount, sizeof(ZipItem));
    if (!items) goto oom;
    items[itemIdx].name = "OFD.xml"; items[itemIdx].data = ofdXml.p; items[itemIdx].len = ofdXml.len; itemIdx++;
    items[itemIdx].name = "Doc_0/Document.xml"; items[itemIdx].data = docXml.p; items[itemIdx].len = docXml.len; itemIdx++;
    items[itemIdx].name = "Doc_0/PublicRes.xml"; items[itemIdx].data = pubRes.p; items[itemIdx].len = pubRes.len; itemIdx++;
    for (i = 0; i < pageCount; i++) {
        char nm[80];
        snprintf(nm, sizeof(nm), "Doc_0/Pages/Page_%d/Content.xml", i);
        if (!StrVecPushDup(&pageNames, nm)) goto oom;
        items[itemIdx].name = pageNames.v[i];
        items[itemIdx].data = (const unsigned char*)pages.v[i];
        items[itemIdx].len = strlen(pages.v[i]);
        itemIdx++;
    }
    if (haveImg) {
        items[itemIdx].name = "Doc_0/DocumentRes.xml"; items[itemIdx].data = docRes.p; items[itemIdx].len = docRes.len; itemIdx++;
        items[itemIdx].name = "Doc_0/Res/Image_0.png"; items[itemIdx].data = imgPng; items[itemIdx].len = (size_t)imgLen; itemIdx++;
    }
    if (ZipBuildStored(items, itemIdx, &zip) != 0) { SetErr(err, "ZIP 构造失败"); goto done; }
    if (WriteFileAllNew(outPath, zip.p, zip.len) != 0) { SetErr(err, "写入 OFD 文件失败（目标已存在或不可写）：%s", outPath); goto done; }
    rc = 0;
    goto done;

oom:
    SetErr(err, "内存不足");
done:
    free(items);
    StrVecFree(&titleLines); StrVecFree(&bodyLines); StrVecFree(&pages); StrVecFree(&pageNames);
    BufFree(&page); BufFree(&ofdXml); BufFree(&docXml); BufFree(&pubRes); BufFree(&docRes); BufFree(&zip);
    BufFree(&pageNameBuf); BufFree(&docIdSrc);
    return rc;
}

/* ================================================================== */
/* 6. PDF/A-1b 风格中文 PDF 导出                                       */
/* ================================================================== */

typedef struct {
    unsigned char* data;
    size_t len;
    const unsigned char* head;
    const unsigned char* hhea;
    const unsigned char* hmtx;
    const unsigned char* maxp;
    const unsigned char* cmap;
    const unsigned char* cmapSub;
    size_t headLen, hheaLen, hmtxLen, maxpLen, cmapLen, cmapSubLen;
    int cmapFormat;
    uint32_t upem;
    uint32_t numGlyphs;
    uint32_t numHMetrics;
    int16_t xMin, yMin, xMax, yMax;
    int16_t ascent, descent;
    char psName[64];
} PdfFont;

typedef struct {
    uint32_t cp;
    uint16_t gid;
} UsedPair;

typedef struct {
    UsedPair* v;
    int n;
    int cap;
} UsedTable;

static void UsedFree(UsedTable* u) { free(u->v); u->v = NULL; u->n = 0; u->cap = 0; }

/* TTC 首字体提取为标准独立 TTF（重排表、修正 head.checkSumAdjustment） */
static int ExtractFirstTtcFont(const unsigned char* file, size_t len, unsigned char** outTtf, size_t* outLen) {
    uint32_t numFonts, base, numTables, i;
    size_t dirSize, total;
    unsigned char* ttf;
    size_t pos;
    if (!file || len < 16 || memcmp(file, "ttcf", 4) != 0) return 0;
    numFonts = Be32(file + 8);
    if (numFonts == 0) return 0;
    base = Be32(file + 12);
    if ((size_t)base + 12 > len) return 0;
    numTables = Be16(file + base + 4);
    if (numTables == 0 || numTables > 512) return 0;
    dirSize = 12 + (size_t)numTables * 16;
    if ((size_t)base + dirSize > len) return 0;
    total = dirSize;
    for (i = 0; i < numTables; i++) {
        const unsigned char* rec = file + base + 12 + i * 16;
        uint32_t off = Be32(rec + 8), l = Be32(rec + 12);
        if ((size_t)off + l > len) return 0;
        total += ((size_t)l + 3) & ~(size_t)3;
    }
    ttf = (unsigned char*)calloc(1, total);
    if (!ttf) return 0;
    memcpy(ttf, file + base, 12);
    pos = dirSize;
    for (i = 0; i < numTables; i++) {
        const unsigned char* rec = file + base + 12 + i * 16;
        uint32_t off = Be32(rec + 8), l = Be32(rec + 12);
        unsigned char* dst = ttf + 12 + i * 16;
        memcpy(dst, rec, 4);
        memcpy(dst + 4, rec + 4, 4);
        {
            unsigned char tmp[4];
            tmp[0] = (unsigned char)(pos >> 24); tmp[1] = (unsigned char)(pos >> 16);
            tmp[2] = (unsigned char)(pos >> 8); tmp[3] = (unsigned char)pos;
            memcpy(dst + 8, tmp, 4);
        }
        memcpy(dst + 12, rec + 12, 4);
        if (l) memcpy(ttf + pos, file + off, l);
        pos += ((size_t)l + 3) & ~(size_t)3;
    }
    /* 修正 head.checkSumAdjustment，并更新 head 表记录校验和 */
    for (i = 0; i < numTables; i++) {
        unsigned char* dst = ttf + 12 + i * 16;
        if (memcmp(dst, "head", 4) == 0) {
            uint32_t headOff = Be32(dst + 8);
            uint32_t headLen = Be32(dst + 12);
            if ((size_t)headOff + 12 <= total) {
                uint64_t sum = 0;
                uint32_t adj, headSum = 0;
                size_t p;
                memset(ttf + headOff + 8, 0, 4);
                for (p = 0; p + 4 <= total; p += 4) sum += Be32(ttf + p);
                adj = (uint32_t)(0xB1B0AFBAu - (uint32_t)sum);
                ttf[headOff + 8] = (unsigned char)(adj >> 24);
                ttf[headOff + 9] = (unsigned char)(adj >> 16);
                ttf[headOff + 10] = (unsigned char)(adj >> 8);
                ttf[headOff + 11] = (unsigned char)(adj);
                for (p = 0; p + 4 <= (size_t)headLen; p += 4) headSum += Be32(ttf + headOff + p);
                dst[4] = (unsigned char)(headSum >> 24);
                dst[5] = (unsigned char)(headSum >> 16);
                dst[6] = (unsigned char)(headSum >> 8);
                dst[7] = (unsigned char)(headSum);
            }
            break;
        }
    }
    *outTtf = ttf;
    *outLen = total;
    return 1;
}

static const unsigned char* SfntFindTable(const unsigned char* data, size_t len, const char* tag, size_t* outLen, const unsigned char** outRec) {
    uint32_t n, i;
    if (len < 12) return NULL;
    n = Be16(data + 4);
    if (12 + (size_t)n * 16 > len) return NULL;
    for (i = 0; i < n; i++) {
        const unsigned char* rec = data + 12 + i * 16;
        if (memcmp(rec, tag, 4) == 0) {
            uint32_t off = Be32(rec + 8), l = Be32(rec + 12);
            if ((size_t)off + l > len) return NULL;
            if (outLen) *outLen = l;
            if (outRec) *outRec = rec;
            return data + off;
        }
    }
    return NULL;
}

static int PdfCmapValid(const unsigned char* cmap, size_t clen, uint32_t off, int fmt) {
    if ((size_t)off + 4 > clen) return 0;
    if (fmt == 12) {
        uint32_t nGroups;
        if ((size_t)off + 16 > clen) return 0;
        nGroups = Be32(cmap + off + 12);
        if (nGroups > 200000u) return 0;
        return (size_t)off + 16 + (size_t)nGroups * 12 <= clen;
    }
    if (fmt == 4) {
        size_t seg, need;
        if ((size_t)off + 14 > clen) return 0;
        seg = Be16(cmap + off + 6) / 2;
        if (seg == 0) return 0;
        need = (size_t)off + 16 + seg * 8;
        return need <= clen;
    }
    return 0;
}

static void PdfFontSelectCmap(PdfFont* f) {
    int n, i, best = -1;
    uint32_t bestOff = 0;
    int bestFmt = 0;
    size_t bestLen = 0;
    if (!f->cmap || f->cmapLen < 4) return;
    n = Be16(f->cmap + 2);
    if (4 + (size_t)n * 8 > f->cmapLen) return;
    for (i = 0; i < n; i++) {
        const unsigned char* rec = f->cmap + 4 + i * 8;
        uint16_t plat = Be16(rec), enc = Be16(rec + 2);
        uint32_t off = Be32(rec + 4);
        int fmt, score = -1;
        uint32_t subLen;
        if ((size_t)off + 4 > f->cmapLen) continue;
        fmt = Be16(f->cmap + off);
        if (!PdfCmapValid(f->cmap, f->cmapLen, off, fmt)) continue;
        if (fmt == 12) {
            if (plat == 3 && enc == 10) score = 50;
            else if (plat == 0) score = 40;
            else score = 20;
        } else if (fmt == 4) {
            if (plat == 3 && enc == 1) score = 45;
            else if (plat == 0) score = 35;
            else score = 10;
        } else continue;
        if (score > best) {
            best = score;
            bestOff = off;
            bestFmt = fmt;
            subLen = (fmt == 12) ? Be32(f->cmap + off + 4) : Be16(f->cmap + off + 2);
            if (subLen == 0 || (size_t)off + subLen > f->cmapLen) subLen = (uint32_t)(f->cmapLen - off);
            bestLen = subLen;
        }
    }
    if (best >= 0) {
        f->cmapSub = f->cmap + bestOff;
        f->cmapSubLen = bestLen;
        f->cmapFormat = bestFmt;
    }
}

static int PdfFontInit(PdfFont* f, unsigned char* data, size_t len, const char* psName) {
    size_t l = 0;
    memset(f, 0, sizeof(*f));
    f->data = data;
    f->len = len;
    snprintf(f->psName, sizeof(f->psName), "%s", psName ? psName : "EmbeddedCJK");
    if (!data || len < 12 || memcmp(data, "ttcf", 4) == 0) return 0;
    f->maxp = SfntFindTable(data, len, "maxp", &l, NULL); f->maxpLen = l;
    f->head = SfntFindTable(data, len, "head", &l, NULL); f->headLen = l;
    f->hhea = SfntFindTable(data, len, "hhea", &l, NULL); f->hheaLen = l;
    f->hmtx = SfntFindTable(data, len, "hmtx", &l, NULL); f->hmtxLen = l;
    f->cmap = SfntFindTable(data, len, "cmap", &l, NULL); f->cmapLen = l;
    if (!f->maxp || !f->head || !f->hhea || !f->hmtx || !f->cmap) return 0;
    if (f->maxpLen < 6 || f->headLen < 54 || f->hheaLen < 36 || f->cmapLen < 4) return 0;
    f->numGlyphs = Be16(f->maxp + 4);
    f->upem = Be16(f->head + 18);
    f->xMin = (int16_t)Be16(f->head + 36);
    f->yMin = (int16_t)Be16(f->head + 38);
    f->xMax = (int16_t)Be16(f->head + 40);
    f->yMax = (int16_t)Be16(f->head + 42);
    f->ascent = (int16_t)Be16(f->hhea + 4);
    f->descent = (int16_t)Be16(f->hhea + 6);
    f->numHMetrics = Be16(f->hhea + 34);
    if (f->numGlyphs == 0 || f->upem == 0 || f->numHMetrics == 0 || f->numHMetrics > f->numGlyphs) return 0;
    if (f->hmtxLen < (size_t)f->numHMetrics * 4) return 0;
    PdfFontSelectCmap(f);
    return f->cmapSub != NULL;
}

static int LoadFontFile(const char* path, unsigned char** outData, size_t* outLen, char outPs[64]) {
    unsigned char* raw = NULL;
    size_t rlen = 0, i;
    const char* base;
    char low[512];
    if (ReadFileAlloc(path, &raw, &rlen) != 0) return 0;
    if (rlen >= 4 && memcmp(raw, "ttcf", 4) == 0) {
        unsigned char* ttf = NULL;
        size_t tlen = 0;
        if (!ExtractFirstTtcFont(raw, rlen, &ttf, &tlen)) { free(raw); return 0; }
        free(raw);
        raw = ttf;
        rlen = tlen;
    }
    if (rlen < 12 || memcmp(raw, "ttcf", 4) == 0) { free(raw); return 0; }
    base = strrchr(path, '\\');
    {
        const char* q = strrchr(path, '/');
        if (q && (!base || q > base)) base = q;
    }
    base = base ? base + 1 : path;
    snprintf(low, sizeof(low), "%s", base);
    for (i = 0; low[i]; i++) low[i] = (char)tolower((unsigned char)low[i]);
    if (strstr(low, "simhei")) snprintf(outPs, 64, "SimHei");
    else if (strstr(low, "simsun")) snprintf(outPs, 64, "SimSun");
    else if (strstr(low, "fzshoujinshu")) snprintf(outPs, 64, "FZShouJinShu");
    else if (strstr(low, "msyh")) snprintf(outPs, 64, "MicrosoftYaHei");
    else snprintf(outPs, 64, "EmbeddedCJK");
    *outData = raw;
    *outLen = rlen;
    return 1;
}

static uint16_t PdfFontLookupGid(const PdfFont* f, uint32_t cp) {
    const unsigned char* sub = f->cmapSub;
    if (!sub) return 0;
    if (f->cmapFormat == 12) {
        uint32_t n = Be32(sub + 12);
        uint32_t lo = 0, hi = n;
        if (cp > 0x10FFFFu) return 0;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            const unsigned char* g = sub + 16 + (size_t)mid * 12;
            uint32_t s = Be32(g), e = Be32(g + 4), sg = Be32(g + 8);
            if (cp < s) hi = mid;
            else if (cp > e) lo = mid + 1;
            else {
                uint32_t gid = sg + (cp - s);
                return gid <= 0xFFFFu ? (uint16_t)gid : 0;
            }
        }
        return 0;
    }
    if (f->cmapFormat == 4) {
        uint32_t seg, i;
        const unsigned char* endArr, *startArr, *deltaArr, *roArr;
        if (cp > 0xFFFFu) return 0;
        seg = Be16(sub + 6) / 2;
        endArr = sub + 14;
        startArr = endArr + seg * 2 + 2;
        deltaArr = startArr + seg * 2;
        roArr = deltaArr + seg * 2;
        for (i = 0; i < seg; i++) {
            uint32_t end = Be16(endArr + i * 2);
            uint32_t start;
            if (cp > end) continue;
            start = Be16(startArr + i * 2);
            if (cp < start) return 0;
            {
                uint16_t ro = Be16(roArr + i * 2);
                int16_t delta = (int16_t)Be16(deltaArr + i * 2);
                if (ro == 0) return (uint16_t)((cp + delta) & 0xFFFF);
                {
                    const unsigned char* addr = roArr + i * 2 + ro + 2 * (cp - start);
                    uint16_t g;
                    if (addr + 2 > sub + f->cmapSubLen) return 0;
                    g = Be16(addr);
                    if (g == 0) return 0;
                    return (uint16_t)((g + delta) & 0xFFFF);
                }
            }
        }
    }
    return 0;
}

static uint32_t PdfFontAdvance(const PdfFont* f, uint16_t gid) {
    uint32_t idx = gid < f->numHMetrics ? gid : f->numHMetrics - 1;
    return Be16(f->hmtx + (size_t)idx * 4);
}

static uint16_t UsedAdd(PdfFont* f, UsedTable* u, uint32_t cp) {
    int i;
    uint16_t gid;
    for (i = 0; i < u->n; i++) if (u->v[i].cp == cp) return u->v[i].gid;
    gid = PdfFontLookupGid(f, cp <= 0xFFFFu ? cp : (uint32_t)'?');
    if (u->n >= u->cap) {
        int nc = u->cap ? u->cap * 2 : 128;
        UsedPair* nv = (UsedPair*)realloc(u->v, (size_t)nc * sizeof(UsedPair));
        if (!nv) return 0;
        u->v = nv;
        u->cap = nc;
    }
    u->v[u->n].cp = cp;
    u->v[u->n].gid = gid;
    u->n++;
    return gid;
}

static int PdfWrapLines(PdfFont* f, const char* text, double fontSize, double maxWidth, StrVec* out) {
    Buf line;
    double width = 0.0;
    const char* p = text ? text : "";
    int any = 0;
    BufInit(&line);
    while (*p) {
        uint32_t cp;
        const char* next;
        uint16_t gid;
        double cw;
        if (*p == '\r') { p++; continue; }
        if (*p == '\n') {
            if (!StrVecPushDup(out, line.p ? (char*)line.p : "")) goto fail;
            line.len = 0;
            if (line.p) line.p[0] = 0;
            width = 0.0;
            any = 1;
            p++;
            continue;
        }
        next = Utf8Next(p, &cp);
        gid = PdfFontLookupGid(f, (cp == '\t') ? (uint32_t)' ' : (cp <= 0xFFFFu ? cp : (uint32_t)'?'));
        cw = (double)PdfFontAdvance(f, gid) * fontSize / (double)f->upem;
        if (width + cw > maxWidth && line.len > 0) {
            if (!StrVecPushDup(out, (char*)line.p)) goto fail;
            line.len = 0;
            if (line.p) line.p[0] = 0;
            width = 0.0;
        }
        if (cp == '\t') BufPutc(&line, ' ');
        else BufAppend(&line, p, (size_t)(next - p));
        width += cw;
        any = 1;
        p = next;
        if (line.oom) goto fail;
    }
    if (line.len > 0 || !any) {
        if (!StrVecPushDup(out, line.p ? (char*)line.p : "")) goto fail;
    }
    BufFree(&line);
    return 0;
fail:
    BufFree(&line);
    return -1;
}

typedef struct {
    double size;
    double x;
    double y;
    char* text;
} PdfLine;

typedef struct {
    PdfLine* lines;
    int n;
    int cap;
} PdfPage;

static int PdfPageAdd(PdfPage* p, double size, double x, double y, const char* text) {
    if (p->n >= p->cap) {
        int nc = p->cap ? p->cap * 2 : 16;
        PdfLine* nl = (PdfLine*)realloc(p->lines, (size_t)nc * sizeof(PdfLine));
        if (!nl) return 0;
        p->lines = nl;
        p->cap = nc;
    }
    p->lines[p->n].text = DupStr(text);
    if (!p->lines[p->n].text) return 0;
    p->lines[p->n].size = size;
    p->lines[p->n].x = x;
    p->lines[p->n].y = y;
    p->n++;
    return 1;
}

static void PdfAppendUtf16Hex(Buf* b, uint32_t cp) {
    if (cp <= 0xFFFFu) {
        BufPrintf(b, "%04X", cp);
    } else {
        uint32_t v = cp - 0x10000u;
        BufPrintf(b, "%04X%04X", 0xD800u + (v >> 10), 0xDC00u + (v & 0x3FFu));
    }
}

static void PdfAppendPdfTextHex(Buf* b, const char* utf8) {
    const char* p = utf8 ? utf8 : "";
    while (*p) {
        uint32_t cp;
        p = Utf8Next(p, &cp);
        PdfAppendUtf16Hex(b, cp);
    }
}

/* 将一行文字按当前字体映射为 GID 十六进制串写入内容流，同时登记到 UsedTable */
static void PdfEmitTextLine(Buf* c, PdfFont* f, UsedTable* used, double size, double x, double y, const char* text) {
    const char* p = text ? text : "";
    BufPrintf(c, "/F1 %.2f Tf\n1 0 0 1 %.2f %.2f Tm\n<", size, x, y);
    while (*p) {
        uint32_t cp;
        uint16_t gid;
        p = Utf8Next(p, &cp);
        gid = UsedAdd(f, used, cp);
        BufPrintf(c, "%04X", (unsigned)gid);
    }
    BufAppendStr(c, "> Tj\n");
}

typedef struct {
    uint16_t gid;
    uint32_t cp;
} GidMapEntry;

static int GidMapCmp(const void* a, const void* b) {
    const GidMapEntry* x = (const GidMapEntry*)a;
    const GidMapEntry* y = (const GidMapEntry*)b;
    if (x->gid < y->gid) return -1;
    if (x->gid > y->gid) return 1;
    return 0;
}

/* 将 UsedTable 按 GID 去重排序，返回条数与 malloc 的数组 */
static GidMapEntry* BuildGidMap(const UsedTable* used, int* outN) {
    GidMapEntry* arr;
    int i, n = 0;
    arr = (GidMapEntry*)malloc((size_t)(used->n > 0 ? used->n : 1) * sizeof(GidMapEntry));
    if (!arr) { *outN = 0; return NULL; }
    for (i = 0; i < used->n; i++) {
        arr[n].gid = used->v[i].gid;
        arr[n].cp = used->v[i].cp;
        n++;
    }
    qsort(arr, (size_t)n, sizeof(GidMapEntry), GidMapCmp);
    {
        int w = 0;
        for (i = 0; i < n; i++) {
            if (w == 0 || arr[i].gid != arr[w - 1].gid) arr[w++] = arr[i];
        }
        n = w;
    }
    *outN = n;
    return arr;
}

static void PdfBuildToUnicode(const GidMapEntry* gm, int n, Buf* out) {
    int i = 0;
    BufAppendStr(out,
        "/CIDInit /ProcSet findresource begin\n"
        "12 dict begin\n"
        "begincmap\n"
        "/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def\n"
        "/CMapName /Adobe-Identity-UCS def\n"
        "/CMapType 2 def\n"
        "1 begincodespacerange\n<0000> <FFFF>\nendcodespacerange\n");
    while (i < n) {
        int cnt = n - i;
        int k;
        if (cnt > 100) cnt = 100;
        BufPrintf(out, "%d beginbfchar\n", cnt);
        for (k = 0; k < cnt; k++) {
            BufPrintf(out, "<%04X> <", (unsigned)gm[i + k].gid);
            PdfAppendUtf16Hex(out, gm[i + k].cp);
            BufAppendStr(out, ">\n");
        }
        BufAppendStr(out, "endbfchar\n");
        i += cnt;
    }
    BufAppendStr(out,
        "endcmap\n"
        "CMapName currentdict /CMap defineresource pop\n"
        "end\nend\n");
}

static void PdfBuildWidths(const PdfFont* f, const GidMapEntry* gm, int n, Buf* out) {
    int i;
    BufAppendStr(out, "[");
    for (i = 0; i < n; i++) {
        uint32_t adv = PdfFontAdvance(f, gm[i].gid);
        uint32_t w = (uint32_t)((uint64_t)adv * 1000u / f->upem);
        BufPrintf(out, " %u [%u]", (unsigned)gm[i].gid, w);
    }
    BufAppendStr(out, " ]");
}

/* ---- 最小 sRGB ICC 输出配置（matrix-shaper，D50，v2） ---- */
static void PutU32BEAt(unsigned char* p, uint32_t v) {
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)(v & 255);
}
static int32_t IccS15(double v) {
    return (int32_t)(v * 65536.0 + (v >= 0 ? 0.5 : -0.5));
}
static void IccAlign(Buf* b) { while (b->len % 4) BufPutc(b, 0); }
static void IccAppendXyzTag(Buf* td, const char* sig, double x, double y, double z) {
    BufAppend(td, sig, 4);
    BufU32BE(td, 0);
    BufU32BE(td, (uint32_t)IccS15(x));
    BufU32BE(td, (uint32_t)IccS15(y));
    BufU32BE(td, (uint32_t)IccS15(z));
}
static void IccAppendCurveTag(Buf* td) {
    BufAppend(td, "curv", 4);
    BufU32BE(td, 0);
    BufU32BE(td, 1);
    BufU32BE(td, 0x00000233u); /* gamma 2.199 */
}

static int BuildSrgbIcc(Buf* out) {
    typedef struct { unsigned char sig[4]; uint32_t off; uint32_t size; } TagRec;
    TagRec tags[9];
    Buf td;
    unsigned char hdr[128];
    uint32_t total;
    size_t i;
    int t;
    const char* names[9] = { "desc", "cprt", "wtpt", "rXYZ", "gXYZ", "bXYZ", "rTRC", "gTRC", "bTRC" };
    BufInit(&td);
    /* desc */
    tags[0].off = (uint32_t)td.len;
    BufAppend(&td, "desc", 4);
    BufU32BE(&td, 0);
    BufU32BE(&td, 5);
    BufAppend(&td, "sRGB", 5);
    BufU32BE(&td, 0);
    BufU32BE(&td, 0);
    BufPutc(&td, 0); BufPutc(&td, 0); /* scriptcode */
    BufPutc(&td, 0);                  /* mac desc count */
    for (t = 0; t < 67; t++) BufPutc(&td, 0);
    IccAlign(&td);
    tags[0].size = (uint32_t)(td.len - tags[0].off);
    /* cprt */
    tags[1].off = (uint32_t)td.len;
    BufAppend(&td, "text", 4);
    BufU32BE(&td, 0);
    BufAppend(&td, "Public Domain sRGB", 19);
    IccAlign(&td);
    tags[1].size = (uint32_t)(td.len - tags[1].off);

    tags[2].off = (uint32_t)td.len; IccAppendXyzTag(&td, "XYZ ", 0.9642, 1.0, 0.8249); tags[2].size = (uint32_t)(td.len - tags[2].off);
    tags[3].off = (uint32_t)td.len; IccAppendXyzTag(&td, "XYZ ", 0.4360747, 0.2225045, 0.0139322); tags[3].size = (uint32_t)(td.len - tags[3].off);
    tags[4].off = (uint32_t)td.len; IccAppendXyzTag(&td, "XYZ ", 0.3850649, 0.7168786, 0.0971045); tags[4].size = (uint32_t)(td.len - tags[4].off);
    tags[5].off = (uint32_t)td.len; IccAppendXyzTag(&td, "XYZ ", 0.1430804, 0.0606169, 0.7141733); tags[5].size = (uint32_t)(td.len - tags[5].off);
    tags[6].off = (uint32_t)td.len; IccAppendCurveTag(&td); tags[6].size = (uint32_t)(td.len - tags[6].off);
    tags[7].off = tags[6].off; tags[7].size = tags[6].size;
    tags[8].off = tags[6].off; tags[8].size = tags[6].size;
    for (t = 0; t < 9; t++) memcpy(tags[t].sig, names[t], 4);
    if (td.oom) { BufFree(&td); return -1; }

    /* 对 TRC 复用同一数据段（三个 tag 记录指向同一偏移/大小） */
    total = 128 + 4 + 9 * 12 + (uint32_t)td.len;
    memset(hdr, 0, sizeof(hdr));
    PutU32BEAt(hdr + 0, total);
    PutU32BEAt(hdr + 8, 0x02100000u);
    memcpy(hdr + 12, "mntr", 4);
    memcpy(hdr + 16, "RGB ", 4);
    memcpy(hdr + 20, "XYZ ", 4);
    {
        struct tm tmv;
        UtcNowTm(&tmv);
        hdr[24] = (unsigned char)((tmv.tm_year + 1900) >> 8); hdr[25] = (unsigned char)((tmv.tm_year + 1900) & 255);
        hdr[26] = (unsigned char)(tmv.tm_mon + 1); hdr[27] = 0;
        hdr[28] = (unsigned char)tmv.tm_mday; hdr[29] = 0;
        hdr[30] = (unsigned char)tmv.tm_hour; hdr[31] = 0;
        hdr[32] = (unsigned char)tmv.tm_min; hdr[33] = 0;
        hdr[34] = (unsigned char)tmv.tm_sec; hdr[35] = 0;
    }
    memcpy(hdr + 36, "acsp", 4);
    memcpy(hdr + 40, "MSFT", 4);
    PutU32BEAt(hdr + 64, 0);
    PutU32BEAt(hdr + 68, 0x0000F6D6u);
    PutU32BEAt(hdr + 72, 0x00010000u);
    PutU32BEAt(hdr + 76, 0x0000D32Du);
    BufAppend(out, hdr, 128);
    BufU32BE(out, 9);
    for (t = 0; t < 9; t++) {
        BufAppend(out, tags[t].sig, 4);
        BufU32BE(out, 128 + 4 + 9 * 12 + tags[t].off);
        BufU32BE(out, tags[t].size);
    }
    BufAppend(out, td.p, td.len);
    BufFree(&td);
    (void)i;
    return out->oom ? -1 : 0;
}

static void PdfBeginObj(Buf* pdf, size_t* offs, int num) {
    offs[num] = pdf->len;
    BufPrintf(pdf, "%d 0 obj\n", num);
}
static void PdfEndObj(Buf* pdf) { BufAppendStr(pdf, "endobj\n"); }
static void PdfStreamObj(Buf* pdf, size_t* offs, int num, const char* dictPrefix, const unsigned char* data, size_t len) {
    PdfBeginObj(pdf, offs, num);
    BufPrintf(pdf, "<< /Length %zu%s >>\nstream\n", len, dictPrefix ? dictPrefix : "");
    if (len) BufAppend(pdf, data, len);
    BufAppendStr(pdf, "\nendstream\n");
    PdfEndObj(pdf);
}

static int FindPdfFont(char* outPath, size_t cap, unsigned char** outData, size_t* outLen, char outPs[64]) {
    char cand[12][1024];
    int n = 0, i;
    const char* env = getenv("XIZHAO_PDF_FONT");
    DWORD gl;
    if (env && *env) snprintf(cand[n++], sizeof(cand[0]), "%s", env);
    snprintf(cand[n++], sizeof(cand[0]), "C:\\Windows\\Fonts\\simhei.ttf");
    {
        wchar_t exeW[1024];
        gl = GetModuleFileNameW(NULL, exeW, (DWORD)(sizeof(exeW) / sizeof(exeW[0])));
        if (gl > 0 && gl < sizeof(exeW) / sizeof(exeW[0])) {
            char* exeU = WideToUtf8Alloc(exeW);
            if (exeU) {
                char* slash = strrchr(exeU, '\\');
                if (slash) {
                    *slash = 0;
                    snprintf(cand[n++], sizeof(cand[0]), "%s\\FZShouJinShu.ttf", exeU);
                }
                free(exeU);
            }
        }
    }
#ifdef XIZHAO_OHOS
    /* 鸿蒙端无 C:\Windows\Fonts：优先程序目录随包的 FZShouJinShu.ttf（与桌面一致），
     * 再回退数据目录同名文件与鸿蒙系统自带 TrueType 字体（/system/fonts）。 */
    {
        extern wchar_t g_dataDir[MAX_PATH];
        char* du = WideToUtf8Alloc(g_dataDir);
        if (du && du[0]) {
            snprintf(cand[n++], sizeof(cand[0]), "%s/FZShouJinShu.ttf", du);
        }
        free(du);
    }
    snprintf(cand[n++], sizeof(cand[0]), "/system/fonts/FZShouJinShu.ttf");
    snprintf(cand[n++], sizeof(cand[0]), "/system/fonts/FZHeiT-SC-Regular.ttf");
    snprintf(cand[n++], sizeof(cand[0]), "/system/fonts/FZCSJW.ttf");
    snprintf(cand[n++], sizeof(cand[0]), "/system/fonts/FZLiS-SC.ttf");
    snprintf(cand[n++], sizeof(cand[0]), "/system/fonts/FZDengX-SC-Regular.ttf");
#else
    snprintf(cand[n++], sizeof(cand[0]), "C:\\Windows\\Fonts\\FZShouJinShu.ttf");
    snprintf(cand[n++], sizeof(cand[0]), "C:\\Windows\\Fonts\\simsun.ttc");
    snprintf(cand[n++], sizeof(cand[0]), "C:\\Windows\\Fonts\\msyh.ttc");
#endif
    for (i = 0; i < n; i++) {
        if (!FileExistsRegular(cand[i])) continue;
        if (LoadFontFile(cand[i], outData, outLen, outPs)) {
            snprintf(outPath, cap, "%s", cand[i]);
            return 1;
        }
    }
    return 0;
}

int PdfAExport(const char* outPath, const char* title, const char* bodyText, char** err) {
    const double PAGE_W = 595.28, PAGE_H = 841.89, MARGIN = 56.0, CONTENT_W = 483.28;
    const double TITLE_FS = 18.0, BODY_FS = 11.0, BODY_LH = 17.0, BODY_MIN_Y = 70.0, FOOTER_FS = 9.0;
    PdfFont font;
    unsigned char* fontData = NULL;
    size_t fontLen = 0;
    char fontPath[1024] = "", psName[64] = "";
    UsedTable used;
    StrVec titleLines, bodyLines;
    PdfPage* pages = NULL;
    int pageCount = 0, i, j;
    Buf* contents = NULL;
    GidMapEntry* gmap = NULL;
    int gmapN = 0;
    Buf xmp, icc, tounicode, widths, info, pdf;
    size_t* offs = NULL;
    int totalObjs, rc = -1;
    char utcIso[40], pdfDate[64], idSeed[128], idHex[65], idShort[33];
    int idSeedLen;
    struct tm bj;
    if (err) *err = NULL;
    if (!outPath || !*outPath) { SetErr(err, "输出路径为空"); return -1; }
    if (!title) title = "";
    if (!bodyText) bodyText = "";

    memset(&font, 0, sizeof(font));
    memset(&used, 0, sizeof(used));
    StrVecInit(&titleLines);
    StrVecInit(&bodyLines);
    BufInit(&xmp); BufInit(&icc); BufInit(&tounicode); BufInit(&widths); BufInit(&info); BufInit(&pdf);

    if (!FindPdfFont(fontPath, sizeof(fontPath), &fontData, &fontLen, psName)) {
        SetErr(err, "未找到可嵌入的 TrueType 字体（尝试了 simhei.ttf、FZShouJinShu.ttf、simsun.ttc、msyh.ttc；可用 XIZHAO_PDF_FONT 指定）");
        goto done;
    }
    if (!PdfFontInit(&font, fontData, fontLen, psName)) {
        SetErr(err, "字体解析失败（缺少 TrueType 必需表）：%s", fontPath);
        goto done;
    }

    UtcNowIso(utcIso, sizeof(utcIso));
    BeijingNowTm(&bj);
    snprintf(pdfDate, sizeof(pdfDate), "D:%04d%02d%02d%02d%02d%02d+08'00'", bj.tm_year + 1900, bj.tm_mon + 1, bj.tm_mday, bj.tm_hour, bj.tm_min, bj.tm_sec);

    /* ---- 折行与分页 ---- */
    if (*title) {
        if (PdfWrapLines(&font, title, TITLE_FS, CONTENT_W, &titleLines) != 0) { SetErr(err, "内存不足"); goto done; }
    }
    if (PdfWrapLines(&font, bodyText, BODY_FS, CONTENT_W, &bodyLines) != 0) { SetErr(err, "内存不足"); goto done; }
    pages = (PdfPage*)calloc((size_t)bodyLines.n + 2, sizeof(PdfPage));
    if (!pages) { SetErr(err, "内存不足"); goto done; }
    pageCount = 1;
    {
        double y = PAGE_H - MARGIN;
        double firstBaseline, nextY;
        int bi = 0, cur = 0;
        for (i = 0; i < titleLines.n; i++) {
            if (!PdfPageAdd(&pages[0], TITLE_FS, MARGIN, y - TITLE_FS, titleLines.v[i])) { SetErr(err, "内存不足"); goto done; }
            y -= 26.0;
        }
        if (titleLines.n) y -= 6.0;
        firstBaseline = y - BODY_FS;
        nextY = firstBaseline;
        while (bi < bodyLines.n) {
            if (nextY >= BODY_MIN_Y) {
                if (!PdfPageAdd(&pages[cur], BODY_FS, MARGIN, nextY, bodyLines.v[bi])) { SetErr(err, "内存不足"); goto done; }
                bi++;
                nextY -= BODY_LH;
            } else {
                cur++;
                if (cur >= pageCount) pageCount = cur + 1;
                nextY = PAGE_H - MARGIN - BODY_FS;
            }
        }
    }

    /* ---- 渲染各页内容流（同时登记所用字形） ---- */
    contents = (Buf*)calloc((size_t)pageCount, sizeof(Buf));
    if (!contents) { SetErr(err, "内存不足"); goto done; }
    for (i = 0; i < pageCount; i++) {
        BufInit(&contents[i]);
        BufAppendStr(&contents[i], "q\nBT\n");
        for (j = 0; j < pages[i].n; j++) {
            PdfLine* ln = &pages[i].lines[j];
            PdfEmitTextLine(&contents[i], &font, &used, ln->size, ln->x, ln->y, ln->text);
        }
        /* 页脚 */
        {
            char footer[96];
            const char* p;
            double fw = 0.0, fx;
            snprintf(footer, sizeof(footer), "第 %d 页 共 %d 页", i + 1, pageCount);
            p = footer;
            while (*p) {
                uint32_t cp;
                uint16_t gid;
                p = Utf8Next(p, &cp);
                gid = PdfFontLookupGid(&font, cp <= 0xFFFFu ? cp : (uint32_t)'?');
                fw += (double)PdfFontAdvance(&font, gid) * FOOTER_FS / (double)font.upem;
            }
            fx = (PAGE_W - fw) / 2.0;
            if (fx < MARGIN) fx = MARGIN;
            PdfEmitTextLine(&contents[i], &font, &used, FOOTER_FS, fx, 30.0, footer);
        }
        BufAppendStr(&contents[i], "ET\nQ\n");
        if (contents[i].oom) { SetErr(err, "内存不足"); goto done; }
    }

    gmap = BuildGidMap(&used, &gmapN);
    if (!gmap && used.n > 0) { SetErr(err, "内存不足"); goto done; }
    PdfBuildWidths(&font, gmap, gmapN, &widths);
    PdfBuildToUnicode(gmap, gmapN, &tounicode);
    if (BuildSrgbIcc(&icc) != 0) { SetErr(err, "ICC 构造失败"); goto done; }

    /* ---- XMP 元数据 ---- */
    BufAppendStr(&xmp,
        "<?xpacket begin=\"\xEF\xBB\xBF\" id=\"W5M0MpCehiHzreSzNTczkc9d\"?>\n"
        "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\">\n"
        " <rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">\n"
        "  <rdf:Description rdf:about=\"\" xmlns:pdfaid=\"http://www.aiim.org/pdfa/ns/id/\">\n"
        "   <pdfaid:part>1</pdfaid:part>\n"
        "   <pdfaid:conformance>B</pdfaid:conformance>\n"
        "  </rdf:Description>\n"
        "  <rdf:Description rdf:about=\"\" xmlns:dc=\"http://purl.org/dc/elements/1.1/\">\n"
        "   <dc:format>application/pdf</dc:format>\n"
        "   <dc:title><rdf:Alt><rdf:li xml:lang=\"x-default\">");
    XmlEscapeTo(&xmp, title);
    BufAppendStr(&xmp,
        "</rdf:li></rdf:Alt></dc:title>\n"
        "   <dc:creator><rdf:Seq><rdf:li>犀照</rdf:li></rdf:Seq></dc:creator>\n"
        "  </rdf:Description>\n"
        "  <rdf:Description rdf:about=\"\" xmlns:xmp=\"http://ns.adobe.com/xap/1.0/\">\n"
        "   <xmp:CreatorTool>Xizhao Compliance</xmp:CreatorTool>\n"
        "   <xmp:CreateDate>");
    BufAppendStr(&xmp, utcIso);
    BufAppendStr(&xmp, "</xmp:CreateDate>\n   <xmp:ModifyDate>");
    BufAppendStr(&xmp, utcIso);
    BufAppendStr(&xmp,
        "</xmp:ModifyDate>\n"
        "  </rdf:Description>\n"
        "  <rdf:Description rdf:about=\"\" xmlns:pdf=\"http://ns.adobe.com/pdf/1.3/\">\n"
        "   <pdf:Producer>Xizhao Compliance PDF/A Engine</pdf:Producer>\n"
        "  </rdf:Description>\n"
        " </rdf:RDF>\n</x:xmpmeta>\n<?xpacket end=\"w\"?>\n");

    /* ---- Info 字典 ---- */
    BufAppendStr(&info, "<< /Title <FEFF");
    PdfAppendPdfTextHex(&info, title);
    BufAppendStr(&info, "> /Author <FEFF");
    PdfAppendPdfTextHex(&info, "犀照");
    BufAppendStr(&info, "> /Subject <FEFF");
    PdfAppendPdfTextHex(&info, "证据合规链导出文档");
    BufPrintf(&info, "> /Creator (Xizhao Compliance) /Producer (Xizhao Compliance PDF\\057A Engine) /CreationDate (%s) /ModDate (%s) /Trapped /False >>", pdfDate, pdfDate);

    if (xmp.oom || info.oom || widths.oom || tounicode.oom || icc.oom) { SetErr(err, "内存不足"); goto done; }

    /* ---- 对象编号：1 Catalog, 2 Pages, 3 Info, 4 Metadata, 5 OutputIntent, 6 ICC,
     *      7 Type0, 8 CIDFont, 9 Descriptor, 10 FontFile2, 11 ToUnicode,
     *      页对象 12+2i，内容流 13+2i ---- */
    totalObjs = 11 + pageCount * 2;
    offs = (size_t*)calloc((size_t)totalObjs + 2, sizeof(size_t));
    if (!offs) { SetErr(err, "内存不足"); goto done; }
    BufAppend(&pdf, "%PDF-1.4\n", 9);
    {
        static const unsigned char binComment[6] = { '%', 0xE2, 0xE3, 0xCF, 0xD3, '\n' };
        BufAppend(&pdf, binComment, sizeof(binComment));
    }

    /* 1 Catalog */
    PdfBeginObj(&pdf, offs, 1);
    BufAppendStr(&pdf, "<< /Type /Catalog /Pages 2 0 R /Metadata 4 0 R /OutputIntents [5 0 R] >>\n");
    PdfEndObj(&pdf);

    /* 2 Pages */
    PdfBeginObj(&pdf, offs, 2);
    BufPrintf(&pdf, "<< /Type /Pages /Count %d /Kids [", pageCount);
    for (i = 0; i < pageCount; i++) BufPrintf(&pdf, "%d 0 R ", 12 + 2 * i);
    BufAppendStr(&pdf, "] >>\n");
    PdfEndObj(&pdf);

    /* 3 Info */
    PdfBeginObj(&pdf, offs, 3);
    BufAppend(&pdf, info.p, info.len);
    BufPutc(&pdf, '\n');
    PdfEndObj(&pdf);

    /* 4 Metadata (XMP) */
    PdfStreamObj(&pdf, offs, 4, " /Type /Metadata /Subtype /XML", xmp.p, xmp.len);

    /* 5 OutputIntent */
    PdfBeginObj(&pdf, offs, 5);
    BufAppendStr(&pdf, "<< /Type /OutputIntent /S /GTS_PDFA1 /OutputCondition (sRGB IEC61966-2.1) /OutputConditionIdentifier (sRGB IEC61966-2.1) /RegistryName (http://www.color.org) /Info (sRGB IEC61966-2.1) /DestOutputProfile 6 0 R >>\n");
    PdfEndObj(&pdf);

    /* 6 ICC */
    PdfStreamObj(&pdf, offs, 6, " /N 3", icc.p, icc.len);

    /* 7 Type0 Font */
    PdfBeginObj(&pdf, offs, 7);
    BufPrintf(&pdf, "<< /Type /Font /Subtype /Type0 /BaseFont /%s /Encoding /Identity-H /DescendantFonts [8 0 R] /ToUnicode 11 0 R >>\n", font.psName);
    PdfEndObj(&pdf);

    /* 8 CIDFont */
    PdfBeginObj(&pdf, offs, 8);
    BufPrintf(&pdf, "<< /Type /Font /Subtype /CIDFontType2 /BaseFont /%s /CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> /FontDescriptor 9 0 R /DW 1000 /W ", font.psName);
    BufAppend(&pdf, widths.p, widths.len);
    BufAppendStr(&pdf, " /CIDToGIDMap /Identity >>\n");
    PdfEndObj(&pdf);

    /* 9 FontDescriptor */
    {
        double k = 1000.0 / (double)font.upem;
        int xmin = (int)((double)font.xMin * k), ymin = (int)((double)font.yMin * k);
        int xmax = (int)((double)font.xMax * k), ymax = (int)((double)font.yMax * k);
        int asc = (int)((double)font.ascent * k), desc = (int)((double)font.descent * k);
        int cap = (int)(asc * 0.9);
        if (xmax <= xmin) { xmin = -200; ymin = -300; xmax = 1200; ymax = 1000; }
        if (asc <= 0) asc = 880;
        if (desc >= 0) desc = -120;
        if (cap <= 0) cap = asc;
        PdfBeginObj(&pdf, offs, 9);
        BufPrintf(&pdf, "<< /Type /FontDescriptor /FontName /%s /Flags 4 /FontBBox [%d %d %d %d] /ItalicAngle 0 /Ascent %d /Descent %d /CapHeight %d /StemV 80 /FontFile2 10 0 R >>\n",
                  font.psName, xmin, ymin, xmax, ymax, asc, desc, cap);
        PdfEndObj(&pdf);
    }

    /* 10 FontFile2 (整字体嵌入) */
    PdfBeginObj(&pdf, offs, 10);
    BufPrintf(&pdf, "<< /Length %zu /Length1 %zu >>\nstream\n", font.len, font.len);
    BufAppend(&pdf, font.data, font.len);
    BufAppendStr(&pdf, "\nendstream\n");
    PdfEndObj(&pdf);

    /* 11 ToUnicode */
    PdfStreamObj(&pdf, offs, 11, "", tounicode.p, tounicode.len);

    /* 页与内容流 */
    for (i = 0; i < pageCount; i++) {
        int pageObj = 12 + 2 * i;
        int contObj = 13 + 2 * i;
        PdfBeginObj(&pdf, offs, pageObj);
        BufPrintf(&pdf, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 %.2f %.2f] /Resources << /Font << /F1 7 0 R >> /ProcSet [/PDF /Text] >> /Contents %d 0 R >>\n",
                  PAGE_W, PAGE_H, contObj);
        PdfEndObj(&pdf);
        PdfStreamObj(&pdf, offs, contObj, "", contents[i].p ? contents[i].p : (const unsigned char*)"", contents[i].len);
    }

    /* 文件 ID */
    idSeedLen = snprintf(idSeed, sizeof(idSeed), "%s|%s|%llu", title, utcIso, (unsigned long long)strlen(bodyText));
    ComplianceSha256Buffer(idSeed, (size_t)idSeedLen, idHex);
    memcpy(idShort, idHex, 32);
    idShort[32] = 0;

    /* xref */
    {
        size_t xrefOff = pdf.len;
        BufAppendStr(&pdf, "xref\n");
        BufPrintf(&pdf, "0 %d\n", totalObjs + 1);
        BufAppendStr(&pdf, "0000000000 65535 f \n");
        for (i = 1; i <= totalObjs; i++) BufPrintf(&pdf, "%010llu 00000 n \n", (unsigned long long)offs[i]);
        BufPrintf(&pdf, "trailer\n<< /Size %d /Root 1 0 R /Info 3 0 R /ID [<%s> <%s>] >>\nstartxref\n%zu\n%%%%EOF\n", totalObjs + 1, idShort, idShort, xrefOff);
    }
    if (pdf.oom) { SetErr(err, "内存不足"); goto done; }
    if (WriteFileAllNew(outPath, pdf.p, pdf.len) != 0) { SetErr(err, "写入 PDF 文件失败（目标已存在或不可写）：%s", outPath); goto done; }
    rc = 0;

done:
    if (pages) {
        for (i = 0; i < pageCount; i++) {
            for (j = 0; j < pages[i].n; j++) free(pages[i].lines[j].text);
            free(pages[i].lines);
        }
        free(pages);
    }
    if (contents) {
        for (i = 0; i < pageCount; i++) BufFree(&contents[i]);
        free(contents);
    }
    free(gmap);
    free(offs);
    UsedFree(&used);
    StrVecFree(&titleLines);
    StrVecFree(&bodyLines);
    BufFree(&xmp); BufFree(&icc); BufFree(&tounicode); BufFree(&widths); BufFree(&info); BufFree(&pdf);
    free(fontData);
    return rc;
}

/* ================================================================== */
/* 7. 卷宗目录生成                                                      */
/* ================================================================== */

static void RelToWin(const char* rel, char* out, size_t cap) {
    size_t i = 0;
    if (!cap) return;
    while (rel && rel[i] && i + 1 < cap) {
        out[i] = (rel[i] == '/') ? '\\' : rel[i];
        i++;
    }
    out[i] = 0;
}

static int PathUnderDirW(const wchar_t* full, const wchar_t* dir) {
    size_t n;
    if (!full || !dir || !*dir) return 0;
    n = wcslen(dir);
    if (_wcsnicmp(full, dir, n) != 0) return 0;
    return full[n] == 0 || full[n] == L'\\' || full[n] == L'/';
}

static void ScanDirRec(const char* rootAbs, const char* rel, const char* outAbs, StrVec* files) {
    wchar_t* rootW = Utf8ToWideAlloc(rootAbs);
    wchar_t* outW = (outAbs && *outAbs) ? Utf8ToWideAlloc(outAbs) : NULL;
    wchar_t* relU = (rel && *rel) ? Utf8ToWideAlloc(rel) : NULL;
    wchar_t pattern[3000];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    int cnt;
    if (!rootW) { free(outW); free(relU); return; }
    if (relU) {
        size_t i;
        for (i = 0; relU[i]; i++) if (relU[i] == L'/') relU[i] = L'\\';
        cnt = _snwprintf(pattern, 3000, L"%ls\\%ls\\*", rootW, relU);
    } else {
        cnt = _snwprintf(pattern, 3000, L"%ls\\*", rootW);
    }
    if (cnt < 0 || cnt >= 3000) { free(rootW); free(outW); free(relU); return; }
    pattern[2999] = 0;
    h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) { free(rootW); free(outW); free(relU); return; }
    do {
        char* nameU;
        char childRel[2048];
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        nameU = WideToUtf8Alloc(fd.cFileName);
        if (!nameU) continue;
        if (rel && *rel) snprintf(childRel, sizeof(childRel), "%s/%s", rel, nameU);
        else snprintf(childRel, sizeof(childRel), "%s", nameU);
        free(nameU);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) ScanDirRec(rootAbs, childRel, outAbs, files);
        } else {
            int skip = 0;
            if (outW) {
                wchar_t fullW[3000], normW[3000];
                if (relU) _snwprintf(fullW, 3000, L"%ls\\%ls\\%ls", rootW, relU, fd.cFileName);
                else _snwprintf(fullW, 3000, L"%ls\\%ls", rootW, fd.cFileName);
                fullW[2999] = 0;
                if (GetFullPathNameW(fullW, 3000, normW, NULL) > 0 && PathUnderDirW(normW, outW)) skip = 1;
            }
            if (!skip) StrVecPushDup(files, childRel);
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    free(rootW);
    free(outW);
    free(relU);
}

static int StrPtrCmp(const void* a, const void* b) {
    const char* const* x = (const char* const*)a;
    const char* const* y = (const char* const*)b;
    return strcmp(*x, *y);
}

static void SanitizeFileName(const char* in, char* out, size_t cap) {
    size_t j = 0;
    const unsigned char* p = (const unsigned char*)(in ? in : "");
    while (*p && j + 1 < cap) {
        unsigned c = *p;
        if (c < 0x20 || c == '<' || c == '>' || c == ':' || c == '"' || c == '/' || c == '\\' || c == '|' || c == '?' || c == '*') c = '_';
        out[j++] = (char)c;
        p++;
    }
    out[j] = 0;
    if (j == 0) snprintf(out, cap, "file");
}

/* 复制文件并同步计算 SHA-256/SM3；成功返回 0 */
static int CopyAndHashFile(const char* src, const char* dst, uint64_t* sizeOut, char shaHex[65], char sm3Hex[65]) {
    HANDLE in = INVALID_HANDLE_VALUE, out = INVALID_HANDLE_VALUE;
    unsigned char buf[65536];
    DWORD rd = 0;
    uint64_t total = 0;
    Sha256Ctx sc;
    Sm3Ctx mc;
    unsigned char sh[32], mh[32];
    int ok = 0;
    FILETIME ftWrite;

    *sizeOut = 0;
    shaHex[0] = 0;
    sm3Hex[0] = 0;
    in = OpenReadFileUtf8(src);
    if (in == INVALID_HANDLE_VALUE) return -1;
    GetFileTime(in, NULL, NULL, &ftWrite);
    EnsureParentDirs(dst);
    if (CreateFileWriteUtf8(dst, &out) != 0) { CloseHandle(in); return -1; }
    Sha256Init(&sc);
    Sm3Init(&mc);
    for (;;) {
        DWORD off = 0;
        if (!ReadFile(in, buf, sizeof(buf), &rd, NULL)) goto done;
        if (rd == 0) break;
        while (off < rd) {
            DWORD wrote = 0;
            if (!WriteFile(out, buf + off, rd - off, &wrote, NULL) || wrote == 0) goto done;
            off += wrote;
        }
        Sha256Update(&sc, buf, rd);
        Sm3Update(&mc, buf, rd);
        total += rd;
    }
    SetFileTime(out, NULL, NULL, &ftWrite);
    Sha256Final(&sc, sh);
    Sm3Final(&mc, mh);
    HexEncodeLower(sh, 32, shaHex);
    HexEncodeLower(mh, 32, sm3Hex);
    *sizeOut = total;
    ok = 1;
done:
    CloseHandle(out);
    CloseHandle(in);
    return ok ? 0 : -1;
}

int CaseBundleGenerate(const char* caseDir, const char* outDir, char** manifest_out) {
    char rootAbs[2048], outAbs[2048];
    char outNorm[2048];
    size_t n;
    StrVec files;
    cJSON* root = NULL;
    cJSON* items = NULL;
    Buf canon, txt, coverBody;
    char utcIso[40], bjDisp[40];
    int i, rc = -1;
    char coverPath[2300];
    char* ofdErr = NULL;
    char* js = NULL;

    if (manifest_out) *manifest_out = NULL;
    if (!caseDir || !*caseDir || !outDir || !*outDir) return -1;
    if (!GetFullPathUtf8(caseDir, rootAbs, sizeof(rootAbs))) return -1;
    n = strlen(rootAbs);
    while (n > 3 && (rootAbs[n - 1] == '\\' || rootAbs[n - 1] == '/')) rootAbs[--n] = 0;
    if (!DirectoryExistsUtf8(rootAbs)) return -1;
    if (!GetFullPathUtf8(outDir, outAbs, sizeof(outAbs))) return -1;
    n = strlen(outAbs);
    while (n > 3 && (outAbs[n - 1] == '\\' || outAbs[n - 1] == '/')) outAbs[--n] = 0;
    EnsureDirTree(outAbs);
    snprintf(outNorm, sizeof(outNorm), "%s\\evidence", outAbs);
    EnsureDirTree(outNorm);

    StrVecInit(&files);
    BufInit(&canon); BufInit(&txt); BufInit(&coverBody);
    ScanDirRec(rootAbs, "", outAbs, &files);
    qsort(files.v, (size_t)files.n, sizeof(char*), StrPtrCmp);

    UtcNowIso(utcIso, sizeof(utcIso));
    BeijingNowDisplay(bjDisp, sizeof(bjDisp));

    BufPutc(&txt, (char)0xEF); BufPutc(&txt, (char)0xBB); BufPutc(&txt, (char)0xBF);
    BufAppendStr(&txt, "犀照卷宗证据校验清单\r\n");
    BufPrintf(&txt, "案件目录：%s\r\n", caseDir);
    BufPrintf(&txt, "输出目录：%s\r\n", outDir);
    BufPrintf(&txt, "生成时间（UTC）：%s\r\n", utcIso);
    BufPrintf(&txt, "生成时间（北京时间）：%s\r\n", bjDisp);
    BufPrintf(&txt, "证据文件数量：%d\r\n", files.n);
    BufAppendStr(&txt, "编号\t大小(字节)\tSHA-256\tSM3\t原相对路径\t副本路径\r\n");

    BufPrintf(&coverBody, "案件目录：%s\n输出目录：%s\n生成时间（北京时间）：%s\n证据文件数量：%d\n\n", caseDir, outDir, bjDisp, files.n);

    root = cJSON_CreateObject();
    items = cJSON_CreateArray();
    if (!root || !items) goto done;

    for (i = 0; i < files.n; i++) {
        const char* rel = files.v[i];
        const char* base = strrchr(rel, '/');
        char nameSan[512], destName[560], destRel[700], destFs[2300], srcFs[2300], wrel[2048];
        char sha[65], sm3[65];
        uint64_t size = 0;
        int64_t mtime = 0;
        FileInfo fi;
        cJSON* it;
        base = base ? base + 1 : rel;
        SanitizeFileName(base, nameSan, sizeof(nameSan));
        snprintf(destName, sizeof(destName), "%04d_%s", i + 1, nameSan);
        snprintf(destRel, sizeof(destRel), "evidence/%s", destName);
        snprintf(destFs, sizeof(destFs), "%s\\evidence\\%s", outAbs, destName);
        RelToWin(rel, wrel, sizeof(wrel));
        snprintf(srcFs, sizeof(srcFs), "%s\\%s", rootAbs, wrel);
        if (CopyAndHashFile(srcFs, destFs, &size, sha, sm3) != 0) goto done;
        if (GetFileInfo(srcFs, &fi)) mtime = fi.mtime;

        it = cJSON_CreateObject();
        if (!it) goto done;
        cJSON_AddNumberToObject(it, "no", i + 1);
        cJSON_AddStringToObject(it, "source", rel);
        cJSON_AddStringToObject(it, "dest", destRel);
        cJSON_AddNumberToObject(it, "size", (double)size);
        cJSON_AddNumberToObject(it, "mtime", (double)mtime);
        cJSON_AddStringToObject(it, "sha256", sha);
        cJSON_AddStringToObject(it, "sm3", sm3);
        cJSON_AddItemToArray(items, it);

        ManifestCanonicalLine(&canon, sha, sm3, size, rel);
        BufPrintf(&txt, "%d\t%llu\t%s\t%s\t%s\t%s\r\n", i + 1, (unsigned long long)size, sha, sm3, rel, destRel);
        BufPrintf(&coverBody, "编号 %04d\n原路径：%s\n副本：%s\n大小：%llu 字节\nSHA-256：%s\nSM3：%s\n\n",
                  i + 1, rel, destRel, (unsigned long long)size, sha, sm3);
        if (txt.oom || coverBody.oom || canon.oom) goto done;
    }

    {
        char totalSha[65], totalSm3[65];
        char manifestPath[2300];
        char txtPath[2300];
        ComplianceSha256Buffer(canon.len ? (const void*)canon.p : (const void*)"", canon.len, totalSha);
        Sm3Hex(canon.len ? canon.p : (const unsigned char*)"", canon.len, totalSm3);

        cJSON_AddNumberToObject(root, "version", 1);
        cJSON_AddStringToObject(root, "generated_at_utc", utcIso);
        cJSON_AddStringToObject(root, "generated_at_beijing", bjDisp);
        cJSON_AddStringToObject(root, "case_dir", caseDir);
        cJSON_AddStringToObject(root, "out_dir", outDir);
        cJSON_AddNumberToObject(root, "count", files.n);
        cJSON_AddStringToObject(root, "canonical_rule", "sha256|sm3|size|source\\n");
        cJSON_AddItemToObject(root, "items", items);
        items = NULL;
        cJSON_AddStringToObject(root, "total_sha256", totalSha);
        cJSON_AddStringToObject(root, "total_sm3", totalSm3);

        js = cJSON_Print(root);
        if (!js) goto done;
        snprintf(manifestPath, sizeof(manifestPath), "%s\\bundle_manifest.json", outAbs);
        if (WriteFileAll(manifestPath, js, strlen(js)) != 0) goto done;

        BufPrintf(&txt, "总哈希(SHA-256)：%s\r\n总哈希(SM3)：%s\r\n", totalSha, totalSm3);
        snprintf(txtPath, sizeof(txtPath), "%s\\checksums.txt", outAbs);
        if (WriteFileAll(txtPath, txt.p, txt.len) != 0) goto done;
    }

    snprintf(coverPath, sizeof(coverPath), "%s\\cover.ofd", outAbs);
    if (OfdExport(coverPath, "卷宗目录", coverBody.p ? (const char*)coverBody.p : "", NULL, 0, &ofdErr) != 0) goto done;

    if (manifest_out) {
        *manifest_out = js;
        js = NULL;
    }
    rc = 0;
    goto done;

done:
    free(ofdErr);
    free(js);
    if (items) cJSON_Delete(items);
    if (root) cJSON_Delete(root);
    BufFree(&canon); BufFree(&txt); BufFree(&coverBody);
    StrVecFree(&files);
    return rc;
}



