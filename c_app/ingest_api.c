#define _CRT_SECURE_NO_WARNINGS
/* winsock2.h 必须先于 windows.h；db.h 会引入 windows.h */
#include <winsock2.h>
#include <ws2tcpip.h>

#include "ingest_api.h"
#include "db.h"
#include "ai.h"
#include "vision_ai.h"
#include "agent_api.h"
#include "forensics.h"
#include "scans.h"
#include "origin_guard.h"
#include "path_guard.h"
#include "net_deadline.h"
#include "net_listen.h"
#include "cJSON.h"
#ifdef XIZHAO_OHOS
#include "xz_ingest.h"
#include "xz_scene.h"
#include <ifaddrs.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#endif

#include <windows.h>
#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <wchar.h>
#include <wctype.h>

/*
 * 犀照·闻简文件接收与智能入库服务
 *
 * 真实能力：
 *   - 请求体按 Content-Length 流式写入临时文件，同时用 BCrypt 分块计算 SHA-256；
 *   - 调用 scripts/ingest_parse.py 解析真实文件内容（office/pdf/图片/文本等）；
 *   - 图片在视觉服务已配置时真实调用 VisionAnalyze 并把结果并入文本；
 *   - 已配置 DeepSeek 时真实调用模型做分类，失败则退回扩展名/关键词规则；
 *   - 按分类结果自动关联 evidence/documents/persons/properties/meetings；
 *   - 任何解析/入库失败都如实记录，不伪造文本或成功。
 *
 * 线程模型：接收线程串行处理连接；所有 SQLite 访问用 g_db_lock 串行化。
 * Python 子进程与 AI 网络调用期间不持有任何锁。
 */

#define INGEST_DEFAULT_PORT       8767
#define INGEST_MAX_BODY           (200ULL * 1024ULL * 1024ULL)
#define INGEST_MAX_HEADER         (64 * 1024)
#define INGEST_RECV_TIMEOUT_MS    30000
#define INGEST_MAX_TEXT           (200 * 1024)
#define INGEST_MAX_VISION_BYTES   (16 * 1024 * 1024)
#define INGEST_PY_TIMEOUT_MS      180000
#define INGEST_PY_OUT_CAP         (8 * 1024 * 1024)

#ifndef SRV_MAX_CONN
#define SRV_MAX_CONN 32
#endif
static SOCKET          g_listen      = INVALID_SOCKET;
static SOCKET          g_clients[SRV_MAX_CONN];          /* 活动连接槽位，供 Stop 打断 */
static HANDLE          g_client_threads[SRV_MAX_CONN];
static int             g_active_conns = 0;
static HANDLE          g_thread      = NULL;
static DWORD           g_thread_id   = 0;
static volatile LONG   g_stop        = 0;
static volatile LONG   g_running     = 0;
static int             g_wsa_ready   = 0;
static int             g_locks_ready = 0;
static CRITICAL_SECTION g_sock_lock;
static CRITICAL_SECTION g_db_lock;

/* ---- 通用工具 ------------------------------------------------------------ */

static void CopyS(char* d, int cap, const char* s) {
    if (!d || cap <= 0) return;
    _snprintf(d, (size_t)cap, "%s", s ? s : "");
    d[cap - 1] = 0;
}

static void SetErr(char* err, int ecap, const char* fmt, ...) {
    if (!err || ecap <= 0) return;
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf(err, (size_t)ecap, fmt, ap);
    err[ecap - 1] = 0;
    va_end(ap);
}

static void AppendNote(char* note, int cap, const char* fmt, ...) {
    if (!note || cap <= 0) return;
    size_t used = strlen(note);
    if (used >= (size_t)cap - 1) return;
    if (used) {
        strncat(note, "；", (size_t)cap - used - 1);
        used = strlen(note);
    }
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf(note + used, (size_t)cap - used, fmt, ap);
    note[cap - 1] = 0;
    va_end(ap);
}

static const char* HttpReason(int status) {
    switch (status) {
    case 200: return "OK";
    case 201: return "Created";
    case 204: return "No Content";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 409: return "Conflict";
    case 411: return "Length Required";
    case 413: return "Payload Too Large";
    case 415: return "Unsupported Media Type";
    case 416: return "Range Not Satisfiable";
    case 429: return "Too Many Requests";
    case 431: return "Request Header Fields Too Large";
    case 504: return "Gateway Timeout";
    default:  return "Internal Server Error";
    }
}

static int SendAll(SOCKET s, const char* data, int len) {
    /* 响应阶段整体写超时 */
    ULONGLONG deadline = NdNow() + ND_SEND_TOTAL_MS;
    return NdSendAll(s, data, len, deadline);
}

/* 连接对端是否为本机回环地址 */
static int PeerIsLoopback(SOCKET cs) {
    struct sockaddr_storage ss;
    int slen = (int)sizeof(ss);
    if (getpeername(cs, (struct sockaddr*)&ss, &slen) != 0) return 0;
    if (ss.ss_family == AF_INET) {
        struct sockaddr_in* s4 = (struct sockaddr_in*)&ss;
        return ((ntohl(s4->sin_addr.s_addr) >> 24) & 0xFF) == 127;
    }
    if (ss.ss_family == AF_INET6) {
        struct sockaddr_in6* s6 = (struct sockaddr_in6*)&ss;
        if (IN6_IS_ADDR_LOOPBACK(&s6->sin6_addr)) return 1;
        if (IN6_IS_ADDR_V4MAPPED(&s6->sin6_addr)) {
            const unsigned char* b = (const unsigned char*)&s6->sin6_addr;
            return b[12] == 127;
        }
    }
    return 0;
}

static void SendHttp(SOCKET s, int status, const char* ctype, const char* body) {
    int blen = body ? (int)strlen(body) : 0;
    char hdr[1024];
    int hn = _snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %d\r\n"
        "Access-Control-Allow-Origin: https://app.local\r\n"
        "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
        "Access-Control-Allow-Headers: Content-Type, X-Sync-Token, X-Device-Token\r\n"
        "Connection: close\r\n"
        "\r\n",
        status, HttpReason(status), ctype ? ctype : "text/plain; charset=utf-8", blen);
    if (hn < 0) hn = (int)sizeof(hdr) - 1;
    SendAll(s, hdr, hn);
    if (blen > 0) SendAll(s, body, blen);
}

static void ReplyMsg(SOCKET s, int status, const char* msg) {
    cJSON* o = cJSON_CreateObject();
    char* text = NULL;
    if (o) {
        cJSON_AddBoolToObject(o, "ok", 0);
        cJSON_AddStringToObject(o, "message", msg ? msg : "请求失败");
        text = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
    }
    SendHttp(s, status, "application/json; charset=utf-8",
             text ? text : "{\"ok\":false,\"message\":\"请求失败\"}");
    free(text);
}

static void SendJsonTake(SOCKET s, int status, cJSON* o) {
    char* text = o ? cJSON_PrintUnformatted(o) : NULL;
    if (o) cJSON_Delete(o);
    SendHttp(s, status, "application/json; charset=utf-8",
             text ? text : "{\"ok\":false,\"message\":\"内存不足\"}");
    free(text);
}

static const char* JStr(cJSON* obj, const char* key) {
    if (!obj) return "";
    cJSON* it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (it && cJSON_IsString(it) && it->valuestring) return it->valuestring;
    return "";
}

static void JCopy(char* out, int cap, cJSON* obj, const char* key) {
    CopyS(out, cap, JStr(obj, key));
}

/* ---- SHA-256 流式哈希（BCrypt） ----------------------------------------- */

typedef struct {
    BCRYPT_ALG_HANDLE  alg;
    BCRYPT_HASH_HANDLE hash;
    int                active;
} Sha256Ctx;

static int Sha256Begin(Sha256Ctx* c) {
    memset(c, 0, sizeof(*c));
    if (BCryptOpenAlgorithmProvider(&c->alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) != 0)
        return 0;
    if (BCryptCreateHash(c->alg, &c->hash, NULL, 0, NULL, 0, 0) != 0) {
        BCryptCloseAlgorithmProvider(c->alg, 0);
        return 0;
    }
    c->active = 1;
    return 1;
}

static int Sha256Feed(Sha256Ctx* c, const void* data, DWORD n) {
    if (!c->active || !n) return c->active;
    return BCryptHashData(c->hash, (PUCHAR)data, n, 0) == 0;
}

static int Sha256End(Sha256Ctx* c, char out[65]) {
    static const char* hx = "0123456789abcdef";
    UCHAR hash[32];
    int ok = 0;
    out[0] = 0;
    if (c->active && BCryptFinishHash(c->hash, hash, 32, 0) == 0) {
        for (int i = 0; i < 32; i++) {
            out[i * 2] = hx[hash[i] >> 4];
            out[i * 2 + 1] = hx[hash[i] & 15];
        }
        out[64] = 0;
        ok = 1;
    }
    if (c->active) {
        BCryptDestroyHash(c->hash);
        BCryptCloseAlgorithmProvider(c->alg, 0);
        c->active = 0;
    }
    return ok;
}

static void Sha256Abort(Sha256Ctx* c) {
    if (c->active) {
        BCryptDestroyHash(c->hash);
        BCryptCloseAlgorithmProvider(c->alg, 0);
        c->active = 0;
    }
}

/* ---- Base64 编码 --------------------------------------------------------- */

static char* B64Encode(const unsigned char* d, size_t n) {
    static const char* t =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t olen = ((n + 2) / 3) * 4;
    char* o = (char*)malloc(olen + 1);
    size_t i = 0, j = 0;
    if (!o) return NULL;
    while (i + 2 < n) {
        unsigned v = ((unsigned)d[i] << 16) | ((unsigned)d[i + 1] << 8) | d[i + 2];
        o[j++] = t[(v >> 18) & 63];
        o[j++] = t[(v >> 12) & 63];
        o[j++] = t[(v >> 6) & 63];
        o[j++] = t[v & 63];
        i += 3;
    }
    if (i < n) {
        unsigned v = (unsigned)d[i] << 16;
        if (i + 1 < n) v |= (unsigned)d[i + 1] << 8;
        o[j++] = t[(v >> 18) & 63];
        o[j++] = t[(v >> 12) & 63];
        o[j++] = (i + 1 < n) ? t[(v >> 6) & 63] : '=';
        o[j++] = '=';
    }
    o[j] = 0;
    return o;
}

/* ---- URL / 查询串 -------------------------------------------------------- */

static int HexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void UrlDecode(const char* s, int n, char* out, int cap) {
    int j = 0;
    if (!out || cap <= 0) return;
    for (int i = 0; i < n && j < cap - 1; i++) {
        char c = s[i];
        if (c == '%' && i + 2 < n) {
            int hi = HexVal(s[i + 1]), lo = HexVal(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out[j++] = (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        if (c == '+') c = ' ';
        out[j++] = c;
    }
    out[j] = 0;
}

static int QueryGet(const char* q, const char* key, char* out, int cap) {
    if (!out || cap <= 0) return 0;
    out[0] = 0;
    if (!q || !q[0]) return 0;
    int kl = (int)strlen(key);
    const char* p = q;
    while (*p) {
        const char* amp = strchr(p, '&');
        int segn = amp ? (int)(amp - p) : (int)strlen(p);
        const char* eq = (const char*)memchr(p, '=', (size_t)segn);
        int kn = eq ? (int)(eq - p) : segn;
        if (kn == kl && strncmp(p, key, (size_t)kl) == 0) {
            const char* v = eq ? eq + 1 : p + segn;
            int vn = eq ? (int)(p + segn - v) : 0;
            UrlDecode(v, vn, out, cap);
            return 1;
        }
        if (!amp) break;
        p = amp + 1;
    }
    return 0;
}

/* ---- HTTP 请求报文读取 --------------------------------------------------- */

typedef struct {
    SOCKET s;
    char*  buf;
    int    cap;
    int    len;
    int    pos;
    ULONGLONG acceptedAt;  /* 连接接入时间戳（总截止基准） */
    int    timed_out;
} Conn;

static int ConnInit(Conn* c, SOCKET s) {
    c->s = s;
    c->cap = 4096;
    c->len = 0;
    c->pos = 0;
    c->acceptedAt = NdNow();
    c->timed_out = 0;
    c->buf = (char*)malloc((size_t)c->cap + 1);
    if (c->buf) c->buf[0] = 0;
    return c->buf != NULL;
}

static void ConnFree(Conn* c) {
    free(c->buf);
    c->buf = NULL;
}

static int ConnGrow(Conn* c, int need) {
    if (need <= c->cap) return 1;
    int ncap = c->cap;
    while (ncap < need) {
        if (ncap > (1 << 30)) return 0;
        ncap *= 2;
    }
    char* nb = (char*)realloc(c->buf, (size_t)ncap + 1);
    if (!nb) return 0;
    c->buf = nb;
    c->cap = ncap;
    return 1;
}

static int FindHeaderEnd(const char* b, int n) {
    for (int i = 0; i + 3 < n; i++) {
        if (b[i] == '\r' && b[i + 1] == '\n' && b[i + 2] == '\r' && b[i + 3] == '\n')
            return i + 4;
    }
    return -1;
}

/* 读取请求头：总时长自 accept 起不超过 ND_HEADER_TOTAL_MS（8s） */
static int ReadHeaders(Conn* c, int* head_end) {
    ULONGLONG deadline = c->acceptedAt + ND_HEADER_TOTAL_MS;
    for (;;) {
        int e = FindHeaderEnd(c->buf, c->len);
        if (e > 0) {
            *head_end = e;
            c->pos = e;
            return 1;
        }
        if (c->len >= INGEST_MAX_HEADER) return -1;
        int want = c->len + 4096;
        if (want > INGEST_MAX_HEADER + 1) want = INGEST_MAX_HEADER + 1;
        if (!ConnGrow(c, want)) return 0;
        int n = NdRecv(c->s, c->buf + c->len, c->cap - c->len, deadline);
        if (n <= 0) {
            if (NdNow() >= deadline) c->timed_out = 1;
            return 0;
        }
        c->len += n;
    }
}

static int GetRequestLine(const char* buf, int head_end,
                          char* method, int mcap, char* path, int pcap) {
    int i = 0;
    while (i + 1 < head_end && !(buf[i] == '\r' && buf[i + 1] == '\n')) i++;
    if (i <= 0 || i >= 4096) return 0;
    char line[4096];
    memcpy(line, buf, (size_t)i);
    line[i] = 0;
    char m[16] = {0}, p[2048] = {0};
    if (sscanf(line, "%15s %2047s", m, p) != 2) return 0;
    CopyS(method, mcap, m);
    CopyS(path, pcap, p);
    return 1;
}

static int GetHeader(const char* head, int head_end, const char* name,
                     char* out, int cap) {
    if (!out || cap <= 0) return 0;
    out[0] = 0;
    int i = 0;
    while (i + 1 < head_end && !(head[i] == '\r' && head[i + 1] == '\n')) i++;
    i += 2;
    int nl = (int)strlen(name);
    while (i < head_end) {
        int e = i;
        while (e + 1 < head_end && !(head[e] == '\r' && head[e + 1] == '\n')) e++;
        if (e <= i) break;
        const char* colon = (const char*)memchr(head + i, ':', (size_t)(e - i));
        if (colon) {
            int kn = (int)(colon - (head + i));
            while (kn > 0 && (head[i + kn - 1] == ' ' || head[i + kn - 1] == '\t')) kn--;
            if (kn == nl && _strnicmp(head + i, name, (size_t)nl) == 0) {
                const char* v = colon + 1;
                const char* ve = head + e;
                while (v < ve && (*v == ' ' || *v == '\t')) v++;
                while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t')) ve--;
                int vn = (int)(ve - v);
                if (vn >= cap) vn = cap - 1;
                memcpy(out, v, (size_t)vn);
                out[vn] = 0;
                return 1;
            }
        }
        i = e + 2;
    }
    return 0;
}

/* ---- 文件名清洗 ---------------------------------------------------------- */

static int IsReservedBase(const char* s) {
    static const char* names[] = {
        "CON", "PRN", "AUX", "NUL",
        "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
        "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"
    };
    char b[16];
    int n = 0;
    for (int i = 0; s[i] && s[i] != '.' && n < (int)sizeof(b) - 1; i++) b[n++] = s[i];
    b[n] = 0;
    for (int i = 0; i < (int)(sizeof(names) / sizeof(names[0])); i++) {
        if (_stricmp(b, names[i]) == 0) return 1;
    }
    return 0;
}

/* 只保留基本字符与 UTF-8 多字节字符；去掉路径分隔与 ..，限制长度 */
static void SafeName(const char* in, char* out, int cap) {
    const char* base = in ? in : "";
    for (const char* p = base; *p; p++) {
        if (*p == '/' || *p == '\\') base = p + 1;
    }
    int j = 0;
    int prevDot = 0;
    for (int i = 0; base[i] && j < cap - 8; i++) {
        unsigned char c = (unsigned char)base[i];
        char w = (char)c;
        if (c < 0x20 || c == 0x7f) {
            w = '_';
        } else if (c < 0x80) {
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                (c >= '0' && c <= '9') || c == '-' || c == '_') {
                w = (char)c;
                prevDot = 0;
            } else if (c == '.') {
                if (i == 0 || prevDot) w = '_';
                else w = '.';
                prevDot = 1;
            } else {
                w = '_';
                prevDot = 0;
            }
        } else {
            /* UTF-8 多字节：保留，路径分隔已被截断，不存在 0x2f/0x5c 混淆 */
            w = (char)c;
            prevDot = 0;
        }
        out[j++] = w;
    }
    while (j > 0 && (out[j - 1] == ' ' || out[j - 1] == '.')) j--;
    /* 只删除末尾不完整的 UTF-8 序列 */
    {
        int k = j;
        while (k > 0 && ((unsigned char)out[k - 1] & 0xC0) == 0x80) k--;
        int cont = j - k;
        if (k > 0) {
            unsigned char lead = (unsigned char)out[k - 1];
            int need = lead >= 0xF0 ? 4 : (lead >= 0xE0 ? 3 : (lead >= 0xC0 ? 2 : 1));
            if (need != cont + 1) j = k - 1;
        } else {
            j = 0;
        }
    }
    out[j] = 0;
    if (j == 0 || strcmp(out, ".") == 0 || strcmp(out, "..") == 0) {
        CopyS(out, cap, "file");
        return;
    }
    if (IsReservedBase(out)) {
        char tmp[32];
        _snprintf(tmp, sizeof(tmp), "f_%s", out);
        CopyS(out, cap, tmp);
    }
}

/* UTF-8 安全截断 */
static void TruncateUtf8(char* s, size_t maxBytes) {
    size_t n = strlen(s);
    if (n <= maxBytes) return;
    size_t cut = maxBytes;
    while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) cut--;
    s[cut] = 0;
}

static void SanitizeText(char* s) {
    if (!s) return;
    char* w = s;
    for (char* p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == 0) continue;
        if (c < 0x20 && c != '\n' && c != '\r' && c != '\t') {
            *w++ = ' ';
        } else if (c >= 0x80) {
            *w++ = *p;
        } else {
            *w++ = *p;
        }
    }
    *w = 0;
}

/* ---- 文件系统工具 -------------------------------------------------------- */

static void EnsureDirW(const wchar_t* p) {
    if (!p || !p[0]) return;
    CreateDirectoryW(p, NULL);
}

static int WriteAll(HANDLE f, const char* p, DWORD n) {
    DWORD off = 0;
    while (off < n) {
        DWORD w = 0;
        if (!WriteFile(f, p + off, n - off, &w, NULL) || w == 0) return 0;
        off += w;
    }
    return 1;
}

static int ReadHeadW(const wchar_t* path, unsigned char* out, int cap) {
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD got = 0;
    if (f == INVALID_HANDLE_VALUE) return 0;
    int ok = ReadFile(f, out, (DWORD)cap, &got, NULL) ? (int)got : 0;
    CloseHandle(f);
    return ok;
}

static int ReadFileBytesW(const wchar_t* path, unsigned char** out, size_t* outn, size_t maxBytes) {
    *out = NULL;
    *outn = 0;
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(f, &sz) || sz.QuadPart <= 0 || (unsigned long long)sz.QuadPart > maxBytes) {
        CloseHandle(f);
        return 0;
    }
    size_t n = (size_t)sz.QuadPart;
    unsigned char* buf = (unsigned char*)malloc(n);
    if (!buf) { CloseHandle(f); return 0; }
    DWORD got = 0, total = 0;
    while (total < (DWORD)n) {
        if (!ReadFile(f, buf + total, (DWORD)n - total, &got, NULL) || got == 0) {
            free(buf);
            CloseHandle(f);
            return 0;
        }
        total += got;
    }
    CloseHandle(f);
    *out = buf;
    *outn = n;
    return 1;
}

/* ---- 表结构 -------------------------------------------------------------- */

static void EnsureIngestTables(void) {
    if (!g_db) return;
    DbRun("CREATE TABLE IF NOT EXISTS ingested_files("
          "id TEXT PRIMARY KEY, case_id TEXT, name TEXT, mime TEXT, size INTEGER, "
          "sha256 TEXT, path TEXT, kind TEXT, title TEXT, summary TEXT, "
          "extracted_text TEXT, meta_json TEXT, linked_module TEXT, linked_id TEXT, "
          "status TEXT, error TEXT, created_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_ingested_case ON ingested_files(case_id)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_ingested_sha ON ingested_files(sha256)", NULL, 0);
}

static char* Q1(const char* sql, const char* p) {
    const char* ps[1] = { p ? p : "" };
    return DbScalar(sql, ps, 1);
}

/* 解析案件：优先 query case_id（id/case_no），其次 case_hint（case_no/title） */
static char* ResolveCase(const char* qcase, const char* hint) {
    char* id = NULL;
    if (qcase && qcase[0]) {
        id = Q1("SELECT id FROM cases WHERE id=? LIMIT 1", qcase);
        if (id && id[0]) return id;
        free(id);
        id = Q1("SELECT id FROM cases WHERE case_no=? ORDER BY created_at DESC LIMIT 1", qcase);
        if (id && id[0]) return id;
        free(id);
    }
    if (hint && hint[0]) {
        id = Q1("SELECT id FROM cases WHERE case_no=? ORDER BY created_at DESC LIMIT 1", hint);
        if (id && id[0]) return id;
        free(id);
        id = Q1("SELECT id FROM cases WHERE title=? ORDER BY created_at DESC LIMIT 1", hint);
        if (id && id[0]) return id;
        free(id);
        char like[600];
        _snprintf(like, sizeof(like), "%%%s%%", hint);
        const char* ps[1] = { like };
        id = DbScalar("SELECT id FROM cases WHERE title LIKE ? ORDER BY created_at DESC LIMIT 1", ps, 1);
        if (id && id[0]) return id;
        free(id);
    }
    return NULL;
}

/* ---- 令牌 ---------------------------------------------------------------- */

/* 令牌校验：回环免令牌；非回环必须提供与 app_settings.sync_token 恒定时间相等的令牌 */
static int CheckToken(const char* hdr, int loopback) {
    return SyncTokenCheck(hdr, loopback) ? 1 : 0;
}

static int VisionConfigured(void) {
    char base[1024] = {0};
    char key[1024] = {0};
    DbLock();
    if (g_db) {
        AiGetSetting("vision_base", base, (int)sizeof(base));
        if (base[0]) AiGetSecret("vision_key", key, (int)sizeof(key));
    }
    DbUnlock();
    return base[0] && key[0];
}

/* ---- Python 解析器调用 --------------------------------------------------- */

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

static int ScriptPathW(wchar_t* out, int cap) {
    wchar_t exe[MAX_PATH] = {0};
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    wchar_t* slash = wcsrchr(exe, L'\\');
    if (slash) slash[1] = 0;
    _snwprintf(out, (size_t)cap, L"%sscripts\\ingest_parse.py", exe);
    out[cap - 1] = 0;
    if (GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES) return 1;
    {
        const wchar_t* fallback = L"E:\\yixiang\\c_app\\scripts\\ingest_parse.py";
        int n = 0;
        while (fallback[n] && n < cap - 1) { out[n] = fallback[n]; n++; }
        out[n] = 0;
    }
    return GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES ? 1 : 0;
}

static void AppendBytes(char** buf, size_t* len, size_t* cap, const char* data,
                        size_t n, size_t maxcap) {
    if (*len + n > maxcap) n = maxcap > *len ? maxcap - *len : 0;
    if (!n) return;
    if (*len + n + 1 > *cap) {
        size_t ncap = *cap ? *cap : 4096;
        while (ncap < *len + n + 1 && ncap < maxcap + 1) ncap *= 2;
        if (ncap < *len + n + 1) ncap = *len + n + 1;
        char* nb = (char*)realloc(*buf, ncap);
        if (!nb) return;
        *buf = nb;
        *cap = ncap;
    }
    memcpy(*buf + *len, data, n);
    *len += n;
    (*buf)[*len] = 0;
}

/* 运行 python <script> <file>，捕获 stdout JSON 与 stderr。
 * 成功启动返回 1；未找到 Python 返回 0。 */
static int RunPythonParser(const wchar_t* fileW, char** outJson, char** outErr) {
    wchar_t script[MAX_PATH * 2] = {0};
    wchar_t qScript[MAX_PATH * 4 + 16];
    wchar_t qFile[MAX_PATH * 4 + 16];
    *outJson = NULL;
    *outErr = NULL;
#ifdef XIZHAO_OHOS
    /* 鸿蒙端无 Python：直接调用原生 C 解析器（等价 scripts/ingest_parse.py） */
    {
        char* pathU8 = W2U8_Alloc(fileW);
        char* js;
        if (!pathU8) {
            *outErr = _strdup("路径编码失败");
            return 0;
        }
        js = XzIngestParseJson(pathU8);
        free(pathU8);
        if (!js) {
            *outErr = _strdup("原生文件解析失败");
            return 0;
        }
        *outJson = js;
        *outErr = _strdup("");
        return 1;
    }
#else
    if (!ScriptPathW(script, (int)(sizeof(script) / sizeof(script[0])))) {
        *outErr = _strdup("未找到 scripts/ingest_parse.py");
        return 0;
    }
    QuoteArgW(script, qScript, (int)(sizeof(qScript) / sizeof(qScript[0])));
    QuoteArgW(fileW, qFile, (int)(sizeof(qFile) / sizeof(qFile[0])));

    const wchar_t* exes[] = { L"python", L"python3" };
    int started = 0;
    PROCESS_INFORMATION pi;
    HANDLE outR = NULL, outW = NULL, errR = NULL, errW = NULL, nulIn = NULL;

    for (int e = 0; e < 2 && !started; e++) {
        wchar_t cmd[MAX_PATH * 8 + 64];
        _snwprintf(cmd, sizeof(cmd) / sizeof(cmd[0]), L"%s %s %s", exes[e], qScript, qFile);
        cmd[(sizeof(cmd) / sizeof(cmd[0])) - 1] = 0;

        SECURITY_ATTRIBUTES sa;
        memset(&sa, 0, sizeof(sa));
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        if (!CreatePipe(&outR, &outW, &sa, 0)) continue;
        if (!CreatePipe(&errR, &errW, &sa, 0)) {
            CloseHandle(outR); CloseHandle(outW);
            continue;
        }
        SetHandleInformation(outR, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(errR, HANDLE_FLAG_INHERIT, 0);
        nulIn = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            &sa, OPEN_EXISTING, 0, NULL);

        STARTUPINFOW si;
        memset(&si, 0, sizeof(si));
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        si.hStdOutput = outW;
        si.hStdError = errW;
        si.hStdInput = (nulIn != INVALID_HANDLE_VALUE) ? nulIn : NULL;

        memset(&pi, 0, sizeof(pi));
        BOOL ok = CreateProcessW(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW,
                                 NULL, NULL, &si, &pi);
        if (ok) started = 1;
        else {
            if (nulIn && nulIn != INVALID_HANDLE_VALUE) CloseHandle(nulIn);
            CloseHandle(outR); CloseHandle(outW); CloseHandle(errR); CloseHandle(errW);
            outR = outW = errR = errW = NULL;
            nulIn = NULL;
        }
    }

    if (!started) {
        *outErr = _strdup("未找到 python（PATH 中不可用）");
        return 0;
    }

    if (nulIn && nulIn != INVALID_HANDLE_VALUE) CloseHandle(nulIn);
    CloseHandle(outW);
    CloseHandle(errW);

    char* obuf = NULL;
    size_t olen = 0, ocap = 0;
    char* ebuf = NULL;
    size_t elen = 0, ecap = 0;
    DWORD start = GetTickCount();
    int timed_out = 0;

    for (;;) {
        HANDLE hs[2] = { outR, errR };
        for (int k = 0; k < 2; k++) {
            DWORD avail = 0;
            if (PeekNamedPipe(hs[k], NULL, 0, NULL, &avail, NULL) && avail > 0) {
                char tmp[8192];
                DWORD want = avail > (DWORD)sizeof(tmp) ? (DWORD)sizeof(tmp) : avail;
                DWORD got = 0;
                if (ReadFile(hs[k], tmp, want, &got, NULL) && got > 0) {
                    if (k == 0) AppendBytes(&obuf, &olen, &ocap, tmp, got, INGEST_PY_OUT_CAP);
                    else        AppendBytes(&ebuf, &elen, &ecap, tmp, got, 8192);
                }
            }
        }
        DWORD wr = WaitForSingleObject(pi.hProcess, 20);
        if (wr == WAIT_OBJECT_0) {
            /* 进程结束后把管道剩余数据读完 */
            for (;;) {
                int more = 0;
                for (int k = 0; k < 2; k++) {
                    DWORD avail = 0;
                    if (PeekNamedPipe(hs[k], NULL, 0, NULL, &avail, NULL) && avail > 0) {
                        char tmp[8192];
                        DWORD want = avail > (DWORD)sizeof(tmp) ? (DWORD)sizeof(tmp) : avail;
                        DWORD got = 0;
                        if (ReadFile(hs[k], tmp, want, &got, NULL) && got > 0) {
                            more = 1;
                            if (k == 0) AppendBytes(&obuf, &olen, &ocap, tmp, got, INGEST_PY_OUT_CAP);
                            else        AppendBytes(&ebuf, &elen, &ecap, tmp, got, 8192);
                        }
                    }
                }
                if (!more) break;
            }
            break;
        }
        if (GetTickCount() - start > INGEST_PY_TIMEOUT_MS) {
            timed_out = 1;
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 5000);
            break;
        }
    }

    CloseHandle(outR);
    CloseHandle(errR);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (timed_out) {
        free(obuf);
        free(ebuf);
        *outErr = _strdup("解析脚本执行超时");
        return 1;
    }
    if (!obuf) obuf = _strdup("");
    if (!ebuf) ebuf = _strdup("");
    *outJson = obuf;
    *outErr = ebuf;
    return 1;
#endif
}

/* ---- 解析结果与分类 ------------------------------------------------------ */

typedef struct {
    int   ok;
    char  kind[32];      /* 解析格式 kind: pdf/docx/... */
    char  mime[160];
    char* text;          /* malloc */
    char* meta;          /* malloc JSON 文本 */
    char  error[1024];
} ParseRes;

typedef struct {
    char  kind[32];      /* 分类 kind: 证据/文书/人员/财物/会议/案件资料/其他 */
    char  title[512];
    char  summary[2048];
    char  case_hint[256];
    char  target[32];    /* evidence/document/person/property/meeting/none */
    double confidence;
    cJSON* fields;       /* 可为 NULL */
    int   ai_used;
} ClassRes;

static int KindValid(const char* k) {
    static const char* kinds[] = {
        "pdf", "docx", "pptx", "xlsx", "image", "audio", "video",
        "html", "markdown", "text", "csv", "json", "archive", "model", "other"
    };
    for (int i = 0; i < (int)(sizeof(kinds) / sizeof(kinds[0])); i++)
        if (_stricmp(k, kinds[i]) == 0) return 1;
    return 0;
}

static int ClassKindValid(const char* k) {
    static const char* kinds[] = {
        "证据", "文书", "人员", "财物", "会议", "案件资料", "其他"
    };
    for (int i = 0; i < (int)(sizeof(kinds) / sizeof(kinds[0])); i++)
        if (strcmp(k, kinds[i]) == 0) return 1;
    return 0;
}

static int TargetValid(const char* t) {
    static const char* targets[] = {
        "evidence", "document", "person", "property", "meeting", "none"
    };
    for (int i = 0; i < (int)(sizeof(targets) / sizeof(targets[0])); i++)
        if (_stricmp(t, targets[i]) == 0) return 1;
    return 0;
}

static void ParseScriptOut(const char* json, ParseRes* pr) {
    memset(pr, 0, sizeof(*pr));
    CopyS(pr->kind, sizeof(pr->kind), "");
    CopyS(pr->mime, sizeof(pr->mime), "");
    pr->text = _strdup("");
    pr->meta = _strdup("{}");
    CopyS(pr->error, sizeof(pr->error), "");

    if (!json || !json[0]) {
        CopyS(pr->error, sizeof(pr->error), "解析脚本无输出");
        return;
    }
    const char* s = json;
    if (strlen(json) >= 3 &&
        (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF)
        s += 3;
    while (*s == ' ' || *s == '\r' || *s == '\n' || *s == '\t') s++;

    cJSON* j = cJSON_Parse(s);
    if (!j) {
        CopyS(pr->error, sizeof(pr->error), "解析脚本输出不是有效 JSON");
        return;
    }
    cJSON* ok = cJSON_GetObjectItemCaseSensitive(j, "ok");
    pr->ok = (ok && (cJSON_IsTrue(ok) || (cJSON_IsNumber(ok) && ok->valuedouble != 0))) ? 1 : 0;

    char kb[32];
    JCopy(kb, sizeof(kb), j, "kind");
    if (kb[0] && KindValid(kb)) CopyS(pr->kind, sizeof(pr->kind), kb);
    JCopy(pr->mime, sizeof(pr->mime), j, "mime");
    JCopy(pr->error, sizeof(pr->error), j, "error");

    cJSON* t = cJSON_GetObjectItemCaseSensitive(j, "text");
    if (t && cJSON_IsString(t) && t->valuestring) {
        size_t n = strlen(t->valuestring);
        char* nt = (char*)malloc(n + 1);
        if (nt) {
            memcpy(nt, t->valuestring, n + 1);
            free(pr->text);
            pr->text = nt;
        }
    }
    cJSON* m = cJSON_GetObjectItemCaseSensitive(j, "meta");
    if (m && cJSON_IsObject(m)) {
        char* ms = cJSON_PrintUnformatted(m);
        if (ms) {
            free(pr->meta);
            pr->meta = ms;
        }
    }
    cJSON_Delete(j);
}

/* 从文件名/魔数兜底识别格式 */
static void DetectKind(const char* safeName, const wchar_t* fileW,
                       char* kind, int kcap, char* mime, int mcap) {
    char ext[32] = {0};
    const char* dot = strrchr(safeName, '.');
    if (dot && dot[1]) {
        int n = 0;
        for (const char* p = dot + 1; *p && n < (int)sizeof(ext) - 1; p++) {
            char c = *p;
            if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
            ext[n++] = c;
        }
        ext[n] = 0;
    }

    const char* k = "other";
    const char* m = "application/octet-stream";
    if (!strcmp(ext, "pdf")) { k = "pdf"; m = "application/pdf"; }
    else if (!strcmp(ext, "docx")) { k = "docx"; m = "application/vnd.openxmlformats-officedocument.wordprocessingml.document"; }
    else if (!strcmp(ext, "pptx")) { k = "pptx"; m = "application/vnd.openxmlformats-officedocument.presentationml.presentation"; }
    else if (!strcmp(ext, "xlsx")) { k = "xlsx"; m = "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"; }
    else if (!strcmp(ext, "png")) { k = "image"; m = "image/png"; }
    else if (!strcmp(ext, "jpg") || !strcmp(ext, "jpeg")) { k = "image"; m = "image/jpeg"; }
    else if (!strcmp(ext, "gif")) { k = "image"; m = "image/gif"; }
    else if (!strcmp(ext, "bmp")) { k = "image"; m = "image/bmp"; }
    else if (!strcmp(ext, "webp")) { k = "image"; m = "image/webp"; }
    else if (!strcmp(ext, "tif") || !strcmp(ext, "tiff")) { k = "image"; m = "image/tiff"; }
    else if (!strcmp(ext, "mp3")) { k = "audio"; m = "audio/mpeg"; }
    else if (!strcmp(ext, "wav")) { k = "audio"; m = "audio/wav"; }
    else if (!strcmp(ext, "m4a")) { k = "audio"; m = "audio/mp4"; }
    else if (!strcmp(ext, "aac")) { k = "audio"; m = "audio/aac"; }
    else if (!strcmp(ext, "flac")) { k = "audio"; m = "audio/flac"; }
    else if (!strcmp(ext, "ogg")) { k = "audio"; m = "audio/ogg"; }
    else if (!strcmp(ext, "mp4")) { k = "video"; m = "video/mp4"; }
    else if (!strcmp(ext, "mov")) { k = "video"; m = "video/quicktime"; }
    else if (!strcmp(ext, "avi")) { k = "video"; m = "video/x-msvideo"; }
    else if (!strcmp(ext, "mkv")) { k = "video"; m = "video/x-matroska"; }
    else if (!strcmp(ext, "webm")) { k = "video"; m = "video/webm"; }
    else if (!strcmp(ext, "html") || !strcmp(ext, "htm")) { k = "html"; m = "text/html"; }
    else if (!strcmp(ext, "md") || !strcmp(ext, "markdown")) { k = "markdown"; m = "text/markdown"; }
    else if (!strcmp(ext, "csv")) { k = "csv"; m = "text/csv"; }
    else if (!strcmp(ext, "json")) { k = "json"; m = "application/json"; }
    else if (!strcmp(ext, "txt") || !strcmp(ext, "log")) { k = "text"; m = "text/plain"; }
    else if (!strcmp(ext, "zip") || !strcmp(ext, "rar") || !strcmp(ext, "7z") ||
             !strcmp(ext, "gz") || !strcmp(ext, "tar")) { k = "archive"; m = "application/zip"; }

    /* 魔数优先：纠正错误的扩展名 */
    unsigned char head[16] = {0};
    int hn = 0;
    if (fileW) hn = ReadHeadW(fileW, head, (int)sizeof(head));
    if (hn >= 4) {
        if (memcmp(head, "%PDF", 4) == 0) { k = "pdf"; m = "application/pdf"; }
        else if (head[0] == 0x89 && head[1] == 'P' && head[2] == 'N' && head[3] == 'G') { k = "image"; m = "image/png"; }
        else if (head[0] == 0xFF && head[1] == 0xD8 && head[2] == 0xFF) { k = "image"; m = "image/jpeg"; }
        else if (memcmp(head, "GIF8", 4) == 0) { k = "image"; m = "image/gif"; }
        else if (memcmp(head, "PK\x03\x04", 4) == 0 &&
                 strcmp(k, "docx") != 0 && strcmp(k, "pptx") != 0 && strcmp(k, "xlsx") != 0) {
            k = "archive"; m = "application/zip";
        } else if (hn >= 12 && memcmp(head, "RIFF", 4) == 0 && memcmp(head + 8, "WAVE", 4) == 0) {
            k = "audio"; m = "audio/wav";
        } else if (hn >= 12 && memcmp(head + 4, "ftyp", 4) == 0) {
            k = "video"; m = "video/mp4";
        } else if (memcmp(head, "ID3", 3) == 0) {
            k = "audio"; m = "audio/mpeg";
        }
    }
    CopyS(kind, kcap, k);
    CopyS(mime, mcap, m);
}

static int ContainsAny(const char* hay, const char* const* words, int n) {
    if (!hay || !hay[0]) return 0;
    for (int i = 0; i < n; i++) {
        if (words[i][0] && strstr(hay, words[i])) return 1;
    }
    return 0;
}

static void FilenameStem(const char* name, char* out, int cap) {
    CopyS(out, cap, name ? name : "");
    char* dot = strrchr(out, '.');
    if (dot && dot != out) *dot = 0;
    if (!out[0]) CopyS(out, cap, name ? name : "文件");
}

static void RuleClassify(const char* name, const char* parseKind, const char* mime,
                         const char* text, ClassRes* cr) {
    static const char* kMeet[] = { "会议", "纪要", "审讯", "询问", "讯问", "笔录", "庭审" };
    static const char* kPerson[] = { "身份证", "户籍", "人口", "嫌疑人", "证人", "被害人", "人员名单", "常住人口" };
    static const char* kProp[] = { "财物", "扣押", "查封", "冻结", "车辆", "房产", "银行卡", "账户", "资金", "资产", "涉案物品" };
    static const char* kDoc[] = { "起诉", "判决", "裁定", "立案", "通知书", "决定书", "意见书", "报告", "清单", "目录", "文书" };
    static const char* kEv[] = { "证据", "照片", "监控", "录像", "勘验", "检查", "物证", "提取", "现场" };

    char hay[32768 + 512];
    CopyS(hay, sizeof(hay), name ? name : "");
    if (text && text[0]) {
        size_t used = strlen(hay);
        size_t room = sizeof(hay) - used - 2;
        if (room > 0) {
            strncat(hay, "\n", sizeof(hay) - used - 1);
            used = strlen(hay);
            room = sizeof(hay) - used - 1;
            strncat(hay, text, room < 32768 ? room : 32768);
        }
    }

    const char* kind = "其他";
    const char* target = "none";
    double conf = 0.4;

    if (ContainsAny(hay, kMeet, (int)(sizeof(kMeet) / sizeof(kMeet[0])))) {
        kind = "会议"; target = "meeting"; conf = 0.55;
    } else if (ContainsAny(hay, kPerson, (int)(sizeof(kPerson) / sizeof(kPerson[0])))) {
        kind = "人员"; target = "person"; conf = 0.55;
    } else if (ContainsAny(hay, kProp, (int)(sizeof(kProp) / sizeof(kProp[0])))) {
        kind = "财物"; target = "property"; conf = 0.55;
    } else if (ContainsAny(hay, kDoc, (int)(sizeof(kDoc) / sizeof(kDoc[0])))) {
        kind = "文书"; target = "document"; conf = 0.55;
    } else if (!_stricmp(parseKind, "image") || !_stricmp(parseKind, "audio") ||
               !_stricmp(parseKind, "video")) {
        kind = "证据"; target = "evidence"; conf = 0.5;
    } else if (ContainsAny(hay, kEv, (int)(sizeof(kEv) / sizeof(kEv[0])))) {
        kind = "证据"; target = "evidence"; conf = 0.55;
    } else if (!_stricmp(parseKind, "pdf") || !_stricmp(parseKind, "docx") ||
               !_stricmp(parseKind, "pptx") || !_stricmp(parseKind, "xlsx") ||
               !_stricmp(parseKind, "html") || !_stricmp(parseKind, "markdown") ||
               !_stricmp(parseKind, "text") || !_stricmp(parseKind, "csv") ||
               !_stricmp(parseKind, "json") || !_stricmp(parseKind, "archive")) {
        kind = "案件资料"; target = "document"; conf = 0.45;
    }

    CopyS(cr->kind, sizeof(cr->kind), kind);
    CopyS(cr->target, sizeof(cr->target), target);
    cr->confidence = conf;
    cr->ai_used = 0;
    if (cr->fields) { cJSON_Delete(cr->fields); cr->fields = NULL; }
    FilenameStem(name ? name : "", cr->title, sizeof(cr->title));

    if (text && text[0]) {
        char sum[512];
        CopyS(sum, sizeof(sum), text);
        char* nl = strchr(sum, '\n');
        if (nl) *nl = ' ';
        char* w = sum;
        for (char* p = sum; *p; p++) {
            if (*p == '\r' || *p == '\n' || *p == '\t') { *w++ = ' '; }
            else *w++ = *p;
        }
        *w = 0;
        TruncateUtf8(sum, 400);
        CopyS(cr->summary, sizeof(cr->summary), sum);
    }
    if (!cr->summary[0]) {
        _snprintf(cr->summary, sizeof(cr->summary), "文件导入：%s", name ? name : "");
        cr->summary[sizeof(cr->summary) - 1] = 0;
    }
    CopyS(cr->case_hint, sizeof(cr->case_hint), "");
}

/* 从模型回复中提取 JSON 对象 */
static cJSON* ExtractJsonObject(const char* s) {
    if (!s) return NULL;
    const char* b = strchr(s, '{');
    const char* e = strrchr(s, '}');
    if (!b || !e || e <= b) return NULL;
    size_t n = (size_t)(e - b + 1);
    cJSON* j = cJSON_ParseWithLength(b, n);
    if (j) return j;
    return NULL;
}

static void ClassifyFile(const char* name, const char* mime, const char* parseKind,
                         const char* text, ClassRes* cr) {
    memset(cr, 0, sizeof(*cr));
    FilenameStem(name ? name : "", cr->title, sizeof(cr->title));

    if (!AiHasDeepSeek()) {
        RuleClassify(name, parseKind, mime, text, cr);
        return;
    }

    const char* sys =
        "你是刑侦文件归类助手。严格只输出一个 JSON 对象，不要代码块、解释或多余文字。"
        "字段：kind（必须是 证据、文书、人员、财物、会议、案件资料、其他 之一）、"
        "title（简洁标题，不超过60字）、summary（不超过120字摘要）、"
        "case_hint（文件名或内容中出现的案号或案件名，没有就空串）、"
        "fields（对象，仅写内容中确有的信息，可用键：name/姓名、id_no/身份证号、"
        "gender/性别、category/类别、value/价值、time/时间、location/地点）、"
        "target_module（evidence/document/person/property/meeting/none）、"
        "confidence（0到1的小数）。";

    size_t nameLen = strlen(name ? name : "");
    size_t mimeLen = strlen(mime ? mime : "");
    size_t textLen = text ? strlen(text) : 0;
    size_t alloc = nameLen + mimeLen + (textLen > 12000 ? 12000 : textLen) + 512;
    char* user = (char*)malloc(alloc);
    if (!user) {
        RuleClassify(name, parseKind, mime, text, cr);
        return;
    }
    size_t w = 0;
    int n = _snprintf(user, alloc, "文件名：%s\nMIME：%s\n", name ? name : "", mime ? mime : "");
    if (n > 0) w = (size_t)n < alloc - 1 ? (size_t)n : alloc - 1;
    n = _snprintf(user + w, alloc - w, "解析文本（截断12000字节）：\n");
    if (n > 0) w += (size_t)n;
    if (w >= alloc) w = alloc - 1;
    if (text && text[0]) {
        size_t tl = textLen > 12000 ? 12000 : textLen;
        /* 回退到字符起始边界：text[0..tl-1] 以完整 UTF-8 字符结束 */
        while (tl > 0 && ((unsigned char)text[tl] & 0xC0) == 0x80) tl--;
        if (w + tl >= alloc) tl = alloc - w - 1;
        memcpy(user + w, text, tl);
        w += tl;
    }
    user[w] = 0;

    char* out = (char*)malloc(65536);
    char err[512] = {0};
    int ok = out ? AiChatSimpleRole("extract", "", sys, user, out, 65536, err, sizeof(err)) : 0;
    free(user);

    cJSON* j = ok ? ExtractJsonObject(out) : NULL;
    free(out);

    if (!j) {
        RuleClassify(name, parseKind, mime, text, cr);
        return;
    }

    char kb[32], tb[32];
    JCopy(kb, sizeof(kb), j, "kind");
    JCopy(tb, sizeof(tb), j, "target_module");
    char tbuf[512], sbuf[2048], hbuf[256];
    JCopy(tbuf, sizeof(tbuf), j, "title");
    JCopy(sbuf, sizeof(sbuf), j, "summary");
    JCopy(hbuf, sizeof(hbuf), j, "case_hint");

    if (kb[0] && ClassKindValid(kb)) CopyS(cr->kind, sizeof(cr->kind), kb);
    if (tb[0] && TargetValid(tb) && _stricmp(tb, "none") != 0) CopyS(cr->target, sizeof(cr->target), tb);
    if (tbuf[0]) CopyS(cr->title, sizeof(cr->title), tbuf);
    if (sbuf[0]) CopyS(cr->summary, sizeof(cr->summary), sbuf);
    CopyS(cr->case_hint, sizeof(cr->case_hint), hbuf);

    cJSON* conf = cJSON_GetObjectItemCaseSensitive(j, "confidence");
    if (conf && cJSON_IsNumber(conf)) {
        cr->confidence = conf->valuedouble;
        if (cr->confidence < 0) cr->confidence = 0;
        if (cr->confidence > 1) cr->confidence = 1;
    }
    cJSON* fields = cJSON_GetObjectItemCaseSensitive(j, "fields");
    if (fields && cJSON_IsObject(fields)) cr->fields = cJSON_Duplicate(fields, 1);

    int usedAi = 1;
    if (!cr->kind[0]) {
        RuleClassify(name, parseKind, mime, text, cr);
        usedAi = 0;
    } else if (!cr->target[0]) {
        ClassRes rule;
        memset(&rule, 0, sizeof(rule));
        RuleClassify(name, parseKind, mime, text, &rule);
        CopyS(cr->target, sizeof(cr->target), rule.target);
        if (!cr->title[0]) CopyS(cr->title, sizeof(cr->title), rule.title);
        if (!cr->summary[0]) CopyS(cr->summary, sizeof(cr->summary), rule.summary);
    }
    if (!cr->title[0]) FilenameStem(name ? name : "", cr->title, sizeof(cr->title));
    if (!cr->summary[0]) {
        _snprintf(cr->summary, sizeof(cr->summary), "文件导入：%s", name ? name : "");
        cr->summary[sizeof(cr->summary) - 1] = 0;
    }
    cr->ai_used = usedAi;
    cJSON_Delete(j);
}

static void FieldToBuf(cJSON* fields, const char* k1, const char* k2, char* out, int cap) {
    out[0] = 0;
    if (!fields || !cJSON_IsObject(fields)) return;
    cJSON* it = cJSON_GetObjectItemCaseSensitive(fields, k1);
    if (!it && k2) it = cJSON_GetObjectItemCaseSensitive(fields, k2);
    if (!it) return;
    if (cJSON_IsString(it) && it->valuestring) {
        CopyS(out, cap, it->valuestring);
    } else if (cJSON_IsNumber(it) || cJSON_IsBool(it)) {
        char* s = cJSON_PrintUnformatted(it);
        if (s) { CopyS(out, cap, s); free(s); }
    }
}

/* ---- 自动关联 ------------------------------------------------------------ */

typedef struct {
    char module[32];
    char id[128];
    int  ok;
    char note[512];
} LinkRes;

static void BeginTx(void) {
    S.exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL);
}

static int CommitTx(void) {
    return S.exec(g_db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK;
}

static void RollbackTx(void) {
    S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
}

static int CaseEventLocked(const char* caseid, const char* detail, const char* at) {
    const char* pps[1] = { caseid };
    char* prev = DbScalar("SELECT hash FROM case_events WHERE case_id=? ORDER BY seq DESC LIMIT 1", pps, 1);
    if (!prev || !prev[0]) {
        free(prev);
        prev = _strdup("GENESIS");
    }
    char canon[1024], h[65];
    _snprintf(canon, sizeof(canon), "%s|%s|%s|%s|%s", prev ? prev : "GENESIS",
              caseid, "文件入库", detail, at);
    canon[sizeof(canon) - 1] = 0;
    Sha256Hex(canon, h);
    const char* ps[7] = { caseid, "闻简", "文件入库", detail, at, prev ? prev : "GENESIS", h };
    int ok = DbRun("INSERT INTO case_events(case_id,actor,kind,detail,at,prev_hash,hash) "
                   "VALUES(?,?,?,?,?,?,?)", ps, 7);
    free(prev);
    return ok;
}

/* 调用方必须持有 g_db_lock，且 g_db 非空。
 * 只有 caseid 已解析时才关联；缺少必填字段时诚实置 none。 */
static void AssociateLocked(const char* caseid, const char* sha, const char* name,
                            const ClassRes* cr, const char* text, const char* at,
                            LinkRes* lr) {
    memset(lr, 0, sizeof(*lr));
    CopyS(lr->module, sizeof(lr->module), "none");
    lr->ok = 1;

    if (!caseid || !caseid[0]) {
        CopyS(lr->note, sizeof(lr->note), "未匹配到案件，未自动关联");
        return;
    }
    if (!cr->target[0] || _stricmp(cr->target, "none") == 0) {
        CopyS(lr->note, sizeof(lr->note), "分类未指定关联模块");
        return;
    }

    char code[64];
    _snprintf(code, sizeof(code), "FILE-%s", sha ? sha : "");
    code[sizeof(code) - 1] = 0;
    if (sha && strlen(sha) >= 8) {
        char c[64];
        _snprintf(c, sizeof(c), "FILE-%.8s", sha);
        c[sizeof(c) - 1] = 0;
        CopyS(code, sizeof(code), c);
    }

    char desc[4096];
    _snprintf(desc, sizeof(desc), "%s%s%s", cr->title,
              cr->summary[0] ? "：" : "", cr->summary);
    desc[sizeof(desc) - 1] = 0;

    if (_stricmp(cr->target, "evidence") == 0) {
        const char* dupPs[2] = { code, caseid };
        char* dup = DbScalar("SELECT id FROM evidence WHERE code=? AND case_id=? LIMIT 1", dupPs, 2);
        if (dup && dup[0]) {
            CopyS(lr->module, sizeof(lr->module), "evidence");
            CopyS(lr->id, sizeof(lr->id), dup);
            CopyS(lr->note, sizeof(lr->note), "相同哈希证据已存在，复用现有记录");
            free(dup);
            return;
        }
        free(dup);

        char evid[128], custid[128];
        NewId("ev", evid, sizeof(evid));
        NewId("cust", custid, sizeof(custid));
        const char* evType = cr->kind;
        size_t nn = name ? strlen(name) : 0;
        if (nn >= 4 && (_stricmp(name + nn - 4, ".ply") == 0 || _stricmp(name + nn - 4, ".glb") == 0 ||
                        (nn >= 5 && (_stricmp(name + nn - 5, ".gltf") == 0 || _stricmp(name + nn - 5, ".gltf") == 0)))) evType = "三维重建";

        BeginTx();
        const char* eps[9] = { evid, caseid, code, evType, "DISCOVERED",
                               "文件导入", sha ? sha : "", desc, at };
        int ok1 = DbRun("INSERT INTO evidence(id,case_id,code,type,status,source,hash,description,collected_at) "
                        "VALUES(?,?,?,?,?,?,?,?,?)", eps, 9);

        char ccanon[1024], chash[65];
        _snprintf(ccanon, sizeof(ccanon), "GENESIS|%s|DISCOVERED|闻简|ingest|%s", evid, at);
        ccanon[sizeof(ccanon) - 1] = 0;
        Sha256Hex(ccanon, chash);
        const char* cps[8] = { custid, evid, "DISCOVERED", "闻简", "ingest", at, "GENESIS", chash };
        int ok2 = DbRun("INSERT INTO evidence_custody(id,evidence_id,action,from_party,to_party,at,prev_hash,hash) "
                        "VALUES(?,?,?,?,?,?,?,?)", cps, 8);

        int ok3 = 1;
        if (ok1 && ok2) ok3 = CaseEventLocked(caseid, code, at);

        if (ok1 && ok2 && ok3 && CommitTx()) {
            CopyS(lr->module, sizeof(lr->module), "evidence");
            CopyS(lr->id, sizeof(lr->id), evid);
        } else {
            RollbackTx();
            lr->ok = 0;
            CopyS(lr->note, sizeof(lr->note), "证据及保管链写入失败");
        }
        return;
    }

    if (_stricmp(cr->target, "document") == 0) {
        char docid[128];
        NewId("doc", docid, sizeof(docid));
        const char* content = (text && text[0]) ? text : cr->summary;
        const char* ps[8] = { docid, caseid, cr->kind, cr->title, "DRAFT", content, "1", at };
        if (DbRun("INSERT INTO documents(id,case_id,type,title,status,content,version,created_at) "
                  "VALUES(?,?,?,?,?,?,?,?)", ps, 8)) {
            CopyS(lr->module, sizeof(lr->module), "document");
            CopyS(lr->id, sizeof(lr->id), docid);
        } else {
            lr->ok = 0;
            CopyS(lr->note, sizeof(lr->note), "文书草稿写入失败");
        }
        return;
    }

    if (_stricmp(cr->target, "person") == 0) {
        char pname[256], gender[32], idno[256];
        FieldToBuf(cr->fields, "name", "姓名", pname, sizeof(pname));
        FieldToBuf(cr->fields, "gender", "性别", gender, sizeof(gender));
        FieldToBuf(cr->fields, "id_no", "身份证号", idno, sizeof(idno));
        if (!pname[0]) {
            CopyS(lr->note, sizeof(lr->note), "人员记录缺少姓名字段，未自动关联");
            return;
        }
        char* enc = idno[0] ? ProtectHex(idno) : _strdup("");
        if (!enc) {
            if (idno[0]) { CopyS(lr->note, sizeof(lr->note), "人员证件号加密失败，未自动关联"); return; }
            enc = _strdup("");
        }
        char pid[128], cpid[128];
        NewId("person", pid, sizeof(pid));
        NewId("cp", cpid, sizeof(cpid));

        BeginTx();
        const char* pps[6] = { pid, pname, gender, enc ? enc : "", "文件导入", at };
        int ok1 = DbRun("INSERT INTO persons(id,name,gender,id_no,tags,created_at) VALUES(?,?,?,?,?,?)", pps, 6);
        const char* cps[4] = { cpid, caseid, pid, "文件导入" };
        int ok2 = DbRun("INSERT INTO case_persons(id,case_id,person_id,role) VALUES(?,?,?,?)", cps, 4);
        free(enc);

        if (ok1 && ok2 && CommitTx()) {
            CopyS(lr->module, sizeof(lr->module), "person");
            CopyS(lr->id, sizeof(lr->id), pid);
        } else {
            RollbackTx();
            lr->ok = 0;
            CopyS(lr->note, sizeof(lr->note), "人员记录写入失败");
        }
        return;
    }

    if (_stricmp(cr->target, "property") == 0) {
        char pname[256], cat[128], val[128];
        FieldToBuf(cr->fields, "name", "名称", pname, sizeof(pname));
        FieldToBuf(cr->fields, "category", "类别", cat, sizeof(cat));
        FieldToBuf(cr->fields, "value", "价值", val, sizeof(val));
        if (!pname[0]) {
            CopyS(lr->note, sizeof(lr->note), "财物记录缺少名称字段，未自动关联");
            return;
        }
        if (!cat[0]) CopyS(cat, sizeof(cat), "文件导入");
        char propid[128];
        NewId("prop", propid, sizeof(propid));
        const char* ps[8] = { propid, caseid, code, pname, cat, "SEIZED", val, at };
        if (DbRun("INSERT INTO properties(id,case_id,code,name,category,status,value,created_at) "
                  "VALUES(?,?,?,?,?,?,?,?)", ps, 8)) {
            CopyS(lr->module, sizeof(lr->module), "property");
            CopyS(lr->id, sizeof(lr->id), propid);
        } else {
            lr->ok = 0;
            CopyS(lr->note, sizeof(lr->note), "财物记录写入失败");
        }
        return;
    }

    if (_stricmp(cr->target, "meeting") == 0) {
        char mid[128];
        NewId("meeting", mid, sizeof(mid));
        const char* ps[6] = { mid, cr->title, "FILE_IMPORT", caseid, "NEW", at };
        if (DbRun("INSERT INTO meetings(id,title,kind,case_id,status,created_at) VALUES(?,?,?,?,?,?)", ps, 6)) {
            CopyS(lr->module, sizeof(lr->module), "meeting");
            CopyS(lr->id, sizeof(lr->id), mid);
        } else {
            lr->ok = 0;
            CopyS(lr->note, sizeof(lr->note), "会议记录写入失败");
        }
        return;
    }

    CopyS(lr->note, sizeof(lr->note), "未知的关联模块");
}

/* ---- 元数据补充 ---------------------------------------------------------- */

static char* BuildMetaJson(const char* scriptMeta, const ParseRes* pr, const ClassRes* cr,
                           const char* originalName) {
    cJSON* m = scriptMeta && scriptMeta[0] ? cJSON_Parse(scriptMeta) : NULL;
    if (m && !cJSON_IsObject(m)) {
        cJSON* wrap = cJSON_CreateObject();
        if (wrap) {
            cJSON_AddItemToObject(wrap, "script_meta", m);
            m = wrap;
        } else {
            cJSON_Delete(m);
            m = NULL;
        }
    }
    if (!m) m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "parse_kind", pr->kind);
    cJSON_AddStringToObject(m, "format_mime", pr->mime);
    cJSON_AddBoolToObject(m, "ai_classified", cr->ai_used ? 1 : 0);
    cJSON_AddNumberToObject(m, "confidence", cr->confidence);
    if (cr->case_hint[0]) cJSON_AddStringToObject(m, "case_hint", cr->case_hint);
    if (cr->fields && cJSON_IsObject(cr->fields))
        cJSON_AddItemToObject(m, "fields", cJSON_Duplicate(cr->fields, 1));
    if (originalName && originalName[0])
        cJSON_AddStringToObject(m, "original_name", originalName);
    char* out = cJSON_PrintUnformatted(m);
    cJSON_Delete(m);
    return out ? out : _strdup("{}");
}

/* ---- GET /phone-upload --------------------------------------------------- */
/* 手机浏览器直连上传页：打开后多选/拍照，逐个 POST /ingest/file 并自动关联案件。
 * 访问需携带同步令牌（?token=...），页面本身不泄露案件数据。 */
static void SafeJsToken(const char* in, char* out, int cap) {
    int j = 0;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!in) return;
    for (; *in && j < cap - 1; in++) {
        unsigned char c = (unsigned char)*in;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == ':')
            out[j++] = (char)c;
    }
    out[j] = 0;
}

/* 生成手机上传页链接（管理员通过消息桥调用）：使用本机首个非回环 IPv4 + 8767 端口 */
int IngestPhoneUploadUrl(const char* caseId, char* out, int cap) {
    char host[256] = {0};
    char ip[64] = {0};
    char tok[256] = {0};
    char tokClean[256] = {0};
    char cid[128] = {0};
    struct hostent* he = NULL;
    if (!out || cap <= 0) return 0;
    out[0] = 0;
#ifdef XIZHAO_OHOS
    /* 鸿蒙端：直接枚举本机网卡（gethostbyname 依赖 /etc/hosts，鸿蒙通常无法解析主机名），
     * 采用与桌面端相同的局域网可达地址评分：192.168 > 10 > 172.16-31 > 其他。 */
    {
        struct ifaddrs* ifa0 = NULL;
        if (getifaddrs(&ifa0) == 0) {
            int bestScore = -1;
            char best[64] = {0};
            for (struct ifaddrs* it = ifa0; it; it = it->ifa_next) {
                if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET) continue;
                const unsigned char* a = (const unsigned char*)&((struct sockaddr_in*)it->ifa_addr)->sin_addr;
                char cand[64];
                int score = 0;
                if (a[0] == 0 || a[0] == 127 || (a[0] == 169 && a[1] == 254)) continue;
                if (a[0] == 192 && a[1] == 168) score = 4;
                else if (a[0] == 10) score = 3;
                else if (a[0] == 172 && a[1] >= 16 && a[1] <= 31) score = 2;
                else score = 1;
                _snprintf(cand, sizeof(cand), "%u.%u.%u.%u", a[0], a[1], a[2], a[3]);
                if (score > bestScore) { bestScore = score; CopyS(best, sizeof(best), cand); }
            }
            freeifaddrs(ifa0);
            if (best[0]) CopyS(ip, sizeof(ip), best);
        }
    }
#endif
    if (!ip[0] && gethostname(host, (int)sizeof(host) - 1) == 0) {
        he = gethostbyname(host);
        if (he && he->h_addr_list) {
            /* 多网卡环境（含 WSL/Hyper-V 虚拟网卡）优先选同局域网可达地址：192.168 > 10 > 172 > 其他 */
            int i, bestScore = -1;
            char best[64] = {0};
            for (i = 0; he->h_addr_list[i]; i++) {
                const unsigned char* a = (const unsigned char*)he->h_addr_list[i];
                char cand[64];
                int score = 0;
                if (a[0] == 127 || (a[0] == 169 && a[1] == 254)) continue;
                if (a[0] == 192 && a[1] == 168) score = 4;
                else if (a[0] == 10) score = 3;
                else if (a[0] == 172 && a[1] >= 16 && a[1] <= 31) score = 2;
                else score = 1;
                _snprintf(cand, sizeof(cand), "%u.%u.%u.%u", a[0], a[1], a[2], a[3]);
                if (score > bestScore) { bestScore = score; CopyS(best, sizeof(best), cand); }
            }
            if (best[0]) CopyS(ip, sizeof(ip), best);
            else if (he->h_addr_list[0]) {
                const unsigned char* a = (const unsigned char*)he->h_addr_list[0];
                _snprintf(ip, sizeof(ip), "%u.%u.%u.%u", a[0], a[1], a[2], a[3]);
            }
        }
    }
    if (!ip[0]) strcpy(ip, "127.0.0.1");
    DbLock();
    AiGetSetting("sync_token", tok, (int)sizeof(tok));
    DbUnlock();
    if (!tok[0]) return 0;
    SafeJsToken(tok, tokClean, (int)sizeof(tokClean));
    SafeJsToken(caseId ? caseId : "", cid, (int)sizeof(cid));
    _snprintf(out, cap,
              "{\"ok\":true,\"ip\":\"%s\",\"port\":8767,\"url\":\"http://%s:8767/phone-upload?token=%s&case_id=%s\"}",
              ip, ip, tokClean, cid);
    out[cap - 1] = 0;
    return 1;
}

static void HandlePhoneUploadPage(SOCKET cs, const char* query) {
    char tok[256] = {0};
    char cid[128] = {0};
    char tokSafe[256] = {0};
    char cidSafe[128] = {0};
    char* html = NULL;
    QueryGet(query, "token", tok, (int)sizeof(tok));
    QueryGet(query, "case_id", cid, (int)sizeof(cid));
    if (!tok[0] || !CheckToken(tok, PeerIsLoopback(cs))) {
        const char* deny =
            "<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
            "<body style='font-family:sans-serif;background:#0b1220;color:#e8f1ff;padding:32px'>"
            "<h2>犀照 · 手机拍照上传</h2><p>同步令牌无效或已过期，请回到犀照桌面端重新打开上传链接。</p></body>";
        SendHttp(cs, 401, "text/html; charset=utf-8", deny);
        return;
    }
    SafeJsToken(tok, tokSafe, (int)sizeof(tokSafe));
    SafeJsToken(cid, cidSafe, (int)sizeof(cidSafe));
    html = (char*)malloc(12288);
    if (!html) {
        ReplyMsg(cs, 500, "内存不足");
        return;
    }
    _snprintf(html, 12288,
        "<!doctype html><html lang=zh-CN><head><meta charset=utf-8>"
        "<meta name=viewport content='width=device-width,initial-scale=1,maximum-scale=1'>"
        "<title>犀照 · 手机拍照上传</title>"
        "<style>body{margin:0;font-family:-apple-system,'HarmonyOS Sans SC','PingFang SC',sans-serif;background:#0b1220;color:#e8f1ff}"
        ".w{max-width:560px;margin:0 auto;padding:18px}"
        "h1{font-size:18px;margin:6px 0 4px}p{font-size:13px;color:#9db8d6;line-height:1.6;margin:6px 0}"
        ".cid{display:inline-block;margin-top:4px;padding:3px 9px;border-radius:99px;background:#15294a;color:#a9f1ff;font-size:12px}"
        ".row{display:flex;gap:10px;margin:16px 0}"
        "button,.pick{flex:1;display:flex;align-items:center;justify-content:center;height:46px;border-radius:12px;border:0;"
        "font-size:15px;font-weight:600;cursor:pointer;background:#1f6feb;color:#fff}"
        ".pick.ghost{background:#16243d;color:#cfe6ff;border:1px solid #2b4a77}"
        "input[type=file]{display:none}"
        ".list{margin-top:12px;display:flex;flex-direction:column;gap:8px}"
        ".it{display:flex;align-items:center;gap:10px;padding:9px 11px;border-radius:10px;background:#111c31;border:1px solid #1e3459;font-size:12px}"
        ".it b{font-weight:500;flex:1;min-width:0;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}"
        ".st{font-size:11px;color:#8fb6dd;flex:none}"
        ".st.ok{color:#6fe3a1}.st.err{color:#ff8aa8}.st.up{color:#ffd88a}"
        ".msg{margin-top:14px;padding:10px 12px;border-radius:10px;background:#0e1a2f;border:1px solid #1e3459;font-size:12px;color:#bcd6f2;line-height:1.7;display:none}"
        "</style></head><body><div class=w>"
        "<h1>犀照 · 手机拍照上传</h1>"
        "<p>选择或拍摄照片，将自动上传到犀照桌面端并关联指定案件、触发文件入库与视觉分析。</p>"
        "<div class=cid id=caseTag>案件：%s</div>"
        "<div class=row>"
        "<label class='pick' for=fCam>拍照上传</label>"
        "<label class='pick ghost' for=fPick>从相册选择</label>"
        "</div>"
        "<input type=file id=fCam accept='image/*' capture='environment'>"
        "<input type=file id=fPick accept='image/*,video/*' multiple>"
        "<div class=list id=list></div>"
        "<div class=msg id=msg></div>"
        "</div><script>"
        "var TOKEN='%s',CID='%s';"
        "var list=document.getElementById('list'),msg=document.getElementById('msg');"
        "function info(t){msg.style.display='block';msg.textContent=t;}"
        "function add(files){var arr=Array.prototype.slice.call(files||[]);if(!arr.length)return;"
        "arr.forEach(function(f){up(f);});}"
        "function up(f){"
        "var it=document.createElement('div');it.className='it';"
        "var b=document.createElement('b');b.textContent=f.name||'照片';"
        "var st=document.createElement('span');st.className='st up';st.textContent='上传中 0%%';"
        "it.appendChild(b);it.appendChild(st);list.insertBefore(it,list.firstChild);"
        "var u='/ingest/file?name='+encodeURIComponent(f.name||('photo_'+Date.now()+'.jpg'))+(CID?('&case_id='+encodeURIComponent(CID)):'');"
        "fetch(u,{method:'POST',headers:{'X-Sync-Token':TOKEN,'Content-Type':f.type||'application/octet-stream'},body:f})"
        ".then(function(r){return r.text().then(function(t){var j=null;try{j=JSON.parse(t);}catch(e){}return {ok:r.ok,j:j,t:t};});})"
        ".then(function(o){"
        "if(o.ok&&o.j&&o.j.ok!==false){st.className='st ok';st.textContent='已上传';"
        "var m=(o.j.message||o.j.title||'入库成功');if(o.j.analysis_error)m+='（视觉分析：'+o.j.analysis_error+'）';"
        "info('已上传 '+b.textContent+'：'+m);}"
        "else{st.className='st err';st.textContent='失败';info('上传失败 '+b.textContent+'：'+((o.j&&o.j.message)||o.t||'未知错误'));}"
        "}).catch(function(e){st.className='st err';st.textContent='失败';info('上传失败：'+(e&&e.message||e));});"
        "}"
        "document.getElementById('fCam').addEventListener('change',function(e){add(e.target.files);e.target.value='';});"
        "document.getElementById('fPick').addEventListener('change',function(e){add(e.target.files);e.target.value='';});"
        "</script></body></html>",
        cidSafe[0] ? cidSafe : "（未指定案件，按文件名自动识别）", tokSafe, cidSafe);
    html[12287] = 0;
    SendHttp(cs, 200, "text/html; charset=utf-8", html);
    free(html);
}

/* ---- POST /ingest/file --------------------------------------------------- */

/* 入库后自动触发取证插件解析的扩展名白名单（iOS 备份 zip 不自动触发，避免误解析普通 zip） */
static int AutoForensicsExt(const char* name) {
    static const char* exts[] = { ".apk", ".pcap", ".pcapng", ".evtx", ".ab", ".ufdr" };
    if (!name) return 0;
    const char* dot = strrchr(name, '.');
    if (!dot) return 0;
    for (int i = 0; i < (int)(sizeof(exts) / sizeof(exts[0])); i++) {
        if (_stricmp(dot, exts[i]) == 0) return 1;
    }
    return 0;
}

static void HandleUpload(SOCKET cs, Conn* c, int head_end, const char* query) {
    char clbuf[64] = {0};
    char rawname[2048] = {0};
    char qcase[256] = {0};
    char safename[160] = {0};
    char sha[65] = {0};
    char note[1024] = {0};
    char finalNote[1024] = {0};
    char message[512] = {0};
    char err[512] = {0};

    wchar_t tempW[1024] = {0};
    wchar_t finalW[1024] = {0};
    char* pathU8 = NULL;
    HANDLE fh = INVALID_HANDLE_VALUE;
    Sha256Ctx shaCtx;
    int shaStarted = 0;
    unsigned long long total = 0;
    ParseRes pr;
    int prReady = 0;
    ClassRes cls;
    int clsReady = 0;
    char* metaJson = NULL;
    char kindOut[32] = {0};
    char mimeOut[160] = {0};
    char titleOut[512] = {0};
    char summaryOut[2048] = {0};
    char linkedModule[32] = "none";
    char linkedId[128] = {0};
    char caseSaved[256] = {0};
    char ingestId[128] = {0};
    char pluginJobId[128] = {0};
    char at[32] = {0};
    char status[32] = "partial";
    unsigned long long sizeTotal = 0;
    cJSON* resp = NULL;
    int http = 500;
    int okAll = 0;

    memset(&pr, 0, sizeof(pr));
    memset(&cls, 0, sizeof(cls));
    memset(&shaCtx, 0, sizeof(shaCtx));

    QueryGet(query, "name", rawname, (int)sizeof(rawname));
    QueryGet(query, "case_id", qcase, (int)sizeof(qcase));
    SafeName(rawname[0] ? rawname : "file.bin", safename, (int)sizeof(safename));

    if (!GetHeader(c->buf, head_end, "Content-Length", clbuf, (int)sizeof(clbuf))) {
        ReplyMsg(cs, 411, "缺少 Content-Length");
        return;
    }
    char* endp = NULL;
    int clDigitsOk = (clbuf[0] != 0);
    for (const char* q = clbuf; *q; q++) {
        if (*q < '0' || *q > '9') { clDigitsOk = 0; break; }
    }
    unsigned long long clen = _strtoui64(clbuf, &endp, 10);
    if (!clDigitsOk || !endp || endp == clbuf || *endp != 0) {
        ReplyMsg(cs, 400, "Content-Length 无效");
        return;
    }
    if (clen > INGEST_MAX_BODY) {
        ReplyMsg(cs, 413, "请求体超过 200MB 限制");
        return;
    }

    {
        char expect[64] = {0};
        if (GetHeader(c->buf, head_end, "Expect", expect, (int)sizeof(expect)) &&
            _stricmp(expect, "100-continue") == 0) {
            SendAll(cs, "HTTP/1.1 100 Continue\r\n\r\n", 25);
        }
    }

    if (!g_dataDir[0]) {
        ReplyMsg(cs, 500, "数据目录未初始化（数据库未打开）");
        return;
    }

    wchar_t ingestDir[1024], tmpDir[1024];
    _snwprintf(ingestDir, sizeof(ingestDir) / sizeof(ingestDir[0]), L"%s\\ingest", g_dataDir);
    ingestDir[(sizeof(ingestDir) / sizeof(ingestDir[0])) - 1] = 0;
    _snwprintf(tmpDir, sizeof(tmpDir) / sizeof(tmpDir[0]), L"%s\\tmp", ingestDir);
    tmpDir[(sizeof(tmpDir) / sizeof(tmpDir[0])) - 1] = 0;
    EnsureDirW(ingestDir);
    EnsureDirW(tmpDir);

    char rnd[33] = {0};
    RandomHex(12, rnd, sizeof(rnd));
    wchar_t rndW[64];
    MultiByteToWideChar(CP_UTF8, 0, rnd, -1, rndW, (int)(sizeof(rndW) / sizeof(rndW[0])));
    _snwprintf(tempW, sizeof(tempW) / sizeof(tempW[0]), L"%s\\%s.part", tmpDir, rndW);
    tempW[(sizeof(tempW) / sizeof(tempW[0])) - 1] = 0;

    fh = CreateFileW(tempW, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                     FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (fh == INVALID_HANDLE_VALUE) {
        ReplyMsg(cs, 500, "无法创建临时文件");
        return;
    }
    if (!Sha256Begin(&shaCtx)) {
        CloseHandle(fh);
        DeleteFileW(tempW);
        ReplyMsg(cs, 500, "SHA-256 初始化失败");
        return;
    }
    shaStarted = 1;

    /* 先把请求头之后已读入的字节写入 */
    {
        int pre = c->len - head_end;
        if (pre > 0) {
            DWORD take = (DWORD)pre;
            if ((unsigned long long)take > clen) take = (DWORD)clen;
            if (!WriteAll(fh, c->buf + head_end, take) ||
                !Sha256Feed(&shaCtx, c->buf + head_end, take)) {
                SetErr(err, sizeof(err), "写入请求体失败");
                goto upload_fail;
            }
            total += take;
        }
    }

    {
    ULONGLONG bodyDeadline = NdNow() + ND_BODY_UPLOAD_TOTAL_MS;
    ULONGLONG idleDeadline = NdNow() + ND_BODY_IDLE_MS;
    while (total < clen) {
        char tmp[65536];
        unsigned long long remain = clen - total;
        int want = remain > sizeof(tmp) ? (int)sizeof(tmp) : (int)remain;
        ULONGLONG dl = idleDeadline < bodyDeadline ? idleDeadline : bodyDeadline;
        int n = NdRecv(c->s, tmp, want, dl);
        if (n <= 0) {
            if (NdNow() >= dl) {
                SetErr(err, sizeof(err), "请求体读取超时（已接收 %llu 字节）", (unsigned long long)total);
                goto upload_fail;
            }
            SetErr(err, sizeof(err), "读取请求体中断（已接收 %llu 字节）", (unsigned long long)total);
            goto upload_fail;
        }
        idleDeadline = NdNow() + ND_BODY_IDLE_MS;
        if (!WriteAll(fh, tmp, (DWORD)n) || !Sha256Feed(&shaCtx, tmp, (DWORD)n)) {
            SetErr(err, sizeof(err), "写入请求体失败");
            goto upload_fail;
        }
        total += (unsigned long long)n;
    }
    }

    if (!Sha256End(&shaCtx, sha)) {
        shaStarted = 0;
        SetErr(err, sizeof(err), "SHA-256 计算失败");
        goto upload_fail;
    }
    shaStarted = 0;
    CloseHandle(fh);
    fh = INVALID_HANDLE_VALUE;
    sizeTotal = total;

    /* 移到 data/ingest/<sha前16>/<安全文件名> */
    {
        wchar_t sha16w[32];
        MultiByteToWideChar(CP_UTF8, 0, sha, 17, sha16w, (int)(sizeof(sha16w) / sizeof(sha16w[0])));
        sha16w[16] = 0;
        wchar_t dirW[1024];
        _snwprintf(dirW, sizeof(dirW) / sizeof(dirW[0]), L"%s\\%s", ingestDir, sha16w);
        dirW[(sizeof(dirW) / sizeof(dirW[0])) - 1] = 0;
        EnsureDirW(dirW);

        wchar_t* nameW = (wchar_t*)U82W_Alloc(safename);
        if (!nameW) {
            SetErr(err, sizeof(err), "内存不足");
            goto upload_fail;
        }
        _snwprintf(finalW, sizeof(finalW) / sizeof(finalW[0]), L"%s\\%s", dirW, nameW);
        finalW[(sizeof(finalW) / sizeof(finalW[0])) - 1] = 0;
        free(nameW);

        if (!MoveFileExW(tempW, finalW, MOVEFILE_REPLACE_EXISTING)) {
            if (!CopyFileW(tempW, finalW, FALSE)) {
                SetErr(err, sizeof(err), "保存文件失败（错误码 %lu）", (unsigned long)GetLastError());
                goto upload_fail;
            }
            DeleteFileW(tempW);
        }
    }
    pathU8 = W2U8_Alloc(finalW);

    /* Python 解析（不持锁） */
    {
        char* pyOut = NULL;
        char* pyErr = NULL;
        int started = RunPythonParser(finalW, &pyOut, &pyErr);
        if (!started) {
            CopyS(note, sizeof(note), pyErr ? pyErr : "Python 不可用");
            ParseScriptOut("", &pr);
            prReady = 1;
        } else {
            ParseScriptOut(pyOut, &pr);
            prReady = 1;
            if (!pr.ok) {
                const char* pe = pr.error[0] ? pr.error : "解析失败";
                if ((!pyOut || !pyOut[0]) && pyErr && pyErr[0]) pe = pyErr;
                AppendNote(note, sizeof(note), "%s", pe);
            }
        }
        free(pyOut);
        free(pyErr);
    }
    if (!pr.text) pr.text = _strdup("");
    if (!pr.meta) pr.meta = _strdup("{}");

    /* 格式兜底识别 */
    if (!pr.kind[0] || !KindValid(pr.kind)) {
        DetectKind(safename, finalW, kindOut, sizeof(kindOut), mimeOut, sizeof(mimeOut));
    } else {
        CopyS(kindOut, sizeof(kindOut), pr.kind);
        CopyS(mimeOut, sizeof(mimeOut), pr.mime[0] ? pr.mime : "application/octet-stream");
    }
    if (!mimeOut[0]) CopyS(mimeOut, sizeof(mimeOut), "application/octet-stream");
    if (!pr.kind[0]) CopyS(pr.kind, sizeof(pr.kind), kindOut);
    if (!pr.mime[0]) CopyS(pr.mime, sizeof(pr.mime), mimeOut);

    /* 图片视觉分析（不持锁） */
    if (!_stricmp(kindOut, "image")) {
        if (VisionConfigured()) {
            unsigned char* img = NULL;
            size_t imgn = 0;
            if (ReadFileBytesW(finalW, &img, &imgn, INGEST_MAX_VISION_BYTES)) {
                char* b64 = B64Encode(img, imgn);
                free(img);
                if (b64) {
                    char* vout = (char*)malloc(65536);
                    char verr[512] = {0};
                    if (vout && VisionAnalyze(b64, mimeOut[0] ? mimeOut : "image/jpeg",
                                              "scene", vout, 65536, verr, sizeof(verr))) {
                        size_t n1 = pr.text ? strlen(pr.text) : 0;
                        size_t n2 = strlen(vout);
                        char* nt = (char*)realloc(pr.text, n1 + n2 + 64);
                        if (nt) {
                            pr.text = nt;
                            if (n1) {
                                memcpy(nt + n1, "\n\n[视觉分析]\n", strlen("\n\n[视觉分析]\n"));
                                n1 += strlen("\n\n[视觉分析]\n");
                            }
                            memcpy(nt + n1, vout, n2 + 1);
                        }
                    } else {
                        AppendNote(note, sizeof(note), "视觉分析失败：%s",
                                   verr[0] ? verr : "未配置或请求失败");
                    }
                    free(vout);
                    free(b64);
                }
            } else {
                AppendNote(note, sizeof(note), "图片超过 16MB，未做视觉分析");
            }
        }
    }

    /* 文本清洗与截断 */
    if (pr.text) {
        SanitizeText(pr.text);
        TruncateUtf8(pr.text, INGEST_MAX_TEXT);
    }

    /* 智能分类（不持锁） */
    ClassifyFile(safename, mimeOut, kindOut, pr.text, &cls);
    clsReady = 1;

    CopyS(titleOut, sizeof(titleOut), cls.title[0] ? cls.title : safename);
    CopyS(summaryOut, sizeof(summaryOut), cls.summary[0] ? cls.summary : "");
    if (!summaryOut[0]) {
        _snprintf(summaryOut, sizeof(summaryOut), "文件导入：%s", safename);
        summaryOut[sizeof(summaryOut) - 1] = 0;
    }
    CopyS(linkedModule, sizeof(linkedModule), "none");

    metaJson = BuildMetaJson(pr.meta ? pr.meta : "{}", &pr, &cls, rawname);
    if (!metaJson) metaJson = _strdup("{}");
    NewId("ing", ingestId, sizeof(ingestId));
    NowStr(at, sizeof(at));

    /* 入库（持锁，串行 SQLite） */
    {
        LinkRes lr;
        memset(&lr, 0, sizeof(lr));
        CopyS(lr.module, sizeof(lr.module), "none");
        lr.ok = 1;

        int dbok = 1;
        char dberr[512] = {0};

        DbLock();
        if (!g_db) {
            dbok = 0;
            CopyS(dberr, sizeof(dberr), "数据库未就绪");
        } else {
            EnsureIngestTables();
            char* caseid = ResolveCase(qcase, cls.case_hint);
            if (caseid && caseid[0]) CopyS(caseSaved, sizeof(caseSaved), caseid);

            const char* ins[17] = {
                ingestId, caseSaved, safename, mimeOut, "0", sha,
                pathU8 ? pathU8 : "", cls.kind, titleOut, summaryOut,
                pr.text ? pr.text : "", metaJson, "none", "", "processing", note, at
            };
            char sizebuf[32];
            _snprintf(sizebuf, sizeof(sizebuf), "%llu", (unsigned long long)sizeTotal);
            ins[4] = sizebuf;

            int insOk = DbRun(
                "INSERT INTO ingested_files(id,case_id,name,mime,size,sha256,path,kind,title,"
                "summary,extracted_text,meta_json,linked_module,linked_id,status,error,created_at) "
                "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", ins, 17);
            if (!insOk) {
                dbok = 0;
                CopyS(dberr, sizeof(dberr), "入库记录写入失败");
            } else {
                AssociateLocked(caseSaved, sha, safename, &cls, pr.text, at, &lr);
                if (!lr.ok) {
                    dbok = 0;
                    CopyS(dberr, sizeof(dberr), lr.note[0] ? lr.note : "自动关联失败");
                }
                CopyS(linkedModule, sizeof(linkedModule), lr.module);
                CopyS(linkedId, sizeof(linkedId), lr.id);

                /* 3DGS/模型资产：建立重建任务与场景模型对象，供 Agent/鸿蒙识别 */
                {
                    size_t nn = safename[0] ? strlen(safename) : 0;
                    int isPly = nn >= 4 && _stricmp(safename + nn - 4, ".ply") == 0;
                    int isGlb = nn >= 4 && _stricmp(safename + nn - 4, ".glb") == 0;
                    if (isPly || isGlb) {
                        DbRun("CREATE TABLE IF NOT EXISTS recon_jobs(id TEXT PRIMARY KEY, provider_job_id TEXT, case_id TEXT, status TEXT, result_json TEXT, error TEXT, created_at TEXT, updated_at TEXT)", NULL, 0);
                        DbRun("CREATE TABLE IF NOT EXISTS scene_annotations(id TEXT PRIMARY KEY, case_id TEXT, evidence_id TEXT, kind TEXT, label TEXT, x REAL, y REAL, z REAL, note TEXT, created_at TEXT, media_url TEXT, media_type TEXT, thumbnail_url TEXT, observed_at TEXT, source TEXT, status TEXT, metadata TEXT)", NULL, 0);
                        char rjid[128]; NewId("recon", rjid, sizeof(rjid));
                        cJSON* rr = cJSON_CreateObject();
                        cJSON_AddStringToObject(rr, "ply", isPly ? (pathU8 ? pathU8 : "") : "");
                        cJSON_AddStringToObject(rr, "glb", isGlb ? (pathU8 ? pathU8 : "") : "");
                        cJSON_AddStringToObject(rr, "source", "native_scan");
                        cJSON_AddStringToObject(rr, "sha256", sha ? sha : "");
                        cJSON* mm = cJSON_Parse(metaJson ? metaJson : "{}");
                        if (mm) cJSON_AddItemToObject(rr, "meta", mm);
                        char* rj = cJSON_PrintUnformatted(rr); cJSON_Delete(rr);
                        const char* rps[8] = { rjid, sha ? sha : "", caseSaved, "succeeded", rj ? rj : "{}", "", at, at };
                        DbRun("INSERT OR REPLACE INTO recon_jobs(id,provider_job_id,case_id,status,result_json,error,created_at,updated_at) VALUES(?,?,?,?,?,?,?,?)", rps, 8);
                        free(rj);
                        char aid[128], at2[40]; NewId("ann", aid, sizeof(aid)); NowStr(at2, sizeof(at2));
                        const char* aps[17] = { aid, caseSaved, linkedId, "reconstruction", titleOut,
                            "0.5", "0.5", "0.5", "端侧 3DGS 重建资产", at2, pathU8 ? pathU8 : "", isPly ? "model/ply" : "model/glb", "", at2,
                            "native_scan", "confirmed", metaJson ? metaJson : "{}" };
                        DbRun("INSERT INTO scene_annotations(id,case_id,evidence_id,kind,label,x,y,z,note,created_at,media_url,media_type,thumbnail_url,observed_at,source,status,metadata) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", aps, 17);
                        CaseEventLocked(caseSaved, "3DGS模型入库", at2);
                    }
                }

                char allNote[1024] = {0};
                CopyS(allNote, sizeof(allNote), note);
                if (lr.note[0]) AppendNote(allNote, sizeof(allNote), "%s", lr.note);
                if (!dbok && dberr[0]) AppendNote(allNote, sizeof(allNote), "%s", dberr);
                CopyS(finalNote, sizeof(finalNote), allNote);

                const char* up[6] = {
                    caseSaved, linkedModule, linkedId, dbok ? "success" : "partial",
                    allNote, ingestId
                };
                if (!DbRun("UPDATE ingested_files SET case_id=?,linked_module=?,linked_id=?,"
                           "status=?,error=? WHERE id=?", up, 6)) {
                    dbok = 0;
                    CopyS(dberr, sizeof(dberr), "入库状态更新失败");
                }
                if (dbok) {
                    char detail[128];
                    _snprintf(detail, sizeof(detail), "%s/%s", cls.kind,
                              linkedModule[0] ? linkedModule : "none");
                    detail[sizeof(detail) - 1] = 0;
                    Audit("闻简", "FILE_INGESTED", "ingest", ingestId, detail);
                }
            }
            free(caseid);
        }
        DbUnlock();

        if (dbok) {
            okAll = 1;
            CopyS(status, sizeof(status), "success");
            CopyS(message, sizeof(message), "文件已入库");
        } else {
            CopyS(status, sizeof(status), "partial");
            CopyS(message, sizeof(message), dberr[0] ? dberr : "入库失败");
        }
    }

    if (okAll) {
        /* 每次成功入库后同步现场对象（媒体/证据/文书/模型），幂等去重 */
        if (caseSaved[0]) {
#ifdef XIZHAO_OHOS
            /* 鸿蒙端无 Python：直接调用原生 C + SQLite 实现（等价 scripts/auto_scene.py） */
            {
                char* sceneJs = XzAutoSceneRunJson(caseSaved, NULL);
                if (sceneJs) free(sceneJs);
            }
#else
            char exedir[MAX_PATH] = {0};
            GetModuleFileNameA(NULL, exedir, MAX_PATH);
            char* sl = strrchr(exedir, '\\');
            if (sl) *sl = 0;
            char pyq[MAX_PATH + 8] = "python";
            char candid[MAX_PATH + 32];
            _snprintf(candid, sizeof(candid), "%s\\python\\python.exe", exedir);
            if (GetFileAttributesA(candid) != INVALID_FILE_ATTRIBUTES) {
                _snprintf(pyq, sizeof(pyq), "\"%s\"", candid);
            }
            char acmd[1200];
            _snprintf(acmd, sizeof(acmd),
                "%s \"%s\\scripts\\auto_scene.py\" \"%s\"", pyq, exedir, caseSaved);
            acmd[sizeof(acmd) - 1] = 0;
            WinExec(acmd, SW_HIDE);
#endif
        }
        /* 电子取证插件网关：扩展名匹配则自动创建并执行解析任务 */
        if (caseSaved[0] && pathU8 && pathU8[0] && AutoForensicsExt(safename)) {
            char* fxres = NULL;
            ForensicsParse(ingestId, pathU8, caseSaved, NULL, "{}", &fxres);
            if (fxres) {
                cJSON* rj = cJSON_Parse(fxres);
                if (rj) {
                    const char* jid = JStr(rj, "job_id");
                    if (jid[0]) CopyS(pluginJobId, sizeof(pluginJobId), jid);
                    else {
                        const char* ec = JStr(rj, "error_code");
                        if (ec[0]) AppendNote(note, sizeof(note), "取证解析失败:%s", ec);
                    }
                    cJSON_Delete(rj);
                }
                free(fxres);
            }
        }
        cJSON* pj = cJSON_CreateObject();
        if (pj) {
            cJSON_AddStringToObject(pj, "id", ingestId);
            cJSON_AddStringToObject(pj, "case_id", caseSaved);
            cJSON_AddStringToObject(pj, "name", safename);
            cJSON_AddStringToObject(pj, "kind", cls.kind);
            cJSON_AddStringToObject(pj, "title", titleOut);
            cJSON_AddStringToObject(pj, "linked_module", linkedModule);
            cJSON_AddStringToObject(pj, "linked_id", linkedId);
            char* s = cJSON_PrintUnformatted(pj);
            cJSON_Delete(pj);
            if (s) {
                AgentApiPushEvent("file.ingested", s);
                free(s);
            }
        }
    }

    resp = cJSON_CreateObject();
    if (resp) {
        cJSON_AddBoolToObject(resp, "ok", okAll ? 1 : 0);
        cJSON_AddStringToObject(resp, "message", message);
        cJSON* f = cJSON_CreateObject();
        if (f) {
            cJSON_AddStringToObject(f, "id", ingestId);
            cJSON_AddStringToObject(f, "case_id", caseSaved);
            cJSON_AddStringToObject(f, "name", safename);
            cJSON_AddStringToObject(f, "mime", mimeOut);
            cJSON_AddNumberToObject(f, "size", (double)sizeTotal);
            cJSON_AddStringToObject(f, "sha256", sha);
            cJSON_AddStringToObject(f, "path", pathU8 ? pathU8 : "");
            cJSON_AddStringToObject(f, "format_kind", kindOut);
            cJSON_AddStringToObject(f, "kind", cls.kind);
            cJSON_AddStringToObject(f, "title", titleOut);
            cJSON_AddStringToObject(f, "summary", summaryOut);
            cJSON_AddStringToObject(f, "linked_module", linkedModule);
            cJSON_AddStringToObject(f, "linked_id", linkedId);
            cJSON_AddStringToObject(f, "status", status);
            cJSON_AddStringToObject(f, "error", finalNote[0] ? finalNote : note);
            cJSON_AddStringToObject(f, "plugin_job_id", pluginJobId);
            cJSON_AddStringToObject(f, "created_at", at);
            cJSON_AddItemToObject(resp, "file", f);
        }
        cJSON_AddStringToObject(resp, "plugin_job_id", pluginJobId);
    }
    SendJsonTake(cs, okAll ? 200 : 500, resp);
    goto cleanup;

upload_fail:
    if (shaStarted) Sha256Abort(&shaCtx);
    if (fh != INVALID_HANDLE_VALUE) CloseHandle(fh);
    if (tempW[0]) DeleteFileW(tempW);
    ReplyMsg(cs, http, err[0] ? err : "文件接收失败");

cleanup:
    if (prReady) {
        free(pr.text);
        free(pr.meta);
    }
    if (clsReady && cls.fields) cJSON_Delete(cls.fields);
    free(pathU8);
    free(metaJson);
    return;
}

/* ---- GET /ingest/list ---------------------------------------------------- */

static void HandleList(SOCKET cs, const char* query) {
    char q[256] = {0};
    QueryGet(query, "case_id", q, (int)sizeof(q));
    char filter[256] = {0};
    int dbReady = 0;

    DbLock();
    if (g_db) {
        dbReady = 1;
        EnsureIngestTables();
        if (q[0]) {
            char* cid = ResolveCase(q, NULL);
            if (cid && cid[0]) CopyS(filter, sizeof(filter), cid);
            else CopyS(filter, sizeof(filter), q);
            free(cid);
        }
    }
    DbUnlock();

    if (!dbReady) {
        ReplyMsg(cs, 500, "数据库未就绪");
        return;
    }

    cJSON* arr = cJSON_CreateArray();
    int count = 0;
    if (arr) {
        const char* sql =
            "SELECT id,COALESCE(case_id,''),COALESCE(name,''),COALESCE(mime,''),"
            "COALESCE(size,0),COALESCE(sha256,''),COALESCE(kind,''),COALESCE(title,''),"
            "COALESCE(summary,''),COALESCE(linked_module,''),COALESCE(linked_id,''),"
            "COALESCE(status,''),COALESCE(created_at,''),COALESCE(error,'') "
            "FROM ingested_files";
        char full[1024];
        if (filter[0])
            _snprintf(full, sizeof(full), "%s WHERE case_id=? ORDER BY created_at DESC, id DESC LIMIT 500", sql);
        else
            _snprintf(full, sizeof(full), "%s ORDER BY created_at DESC, id DESC LIMIT 500", sql);
        full[sizeof(full) - 1] = 0;

        DbLock();
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, full, -1, &st, NULL) == SQLITE_OK) {
            if (filter[0]) S.bind_text(st, 1, filter, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                if (!o) break;
                const unsigned char* v;
                v = S.column_text(st, 0); cJSON_AddStringToObject(o, "id", v ? (const char*)v : "");
                v = S.column_text(st, 1); cJSON_AddStringToObject(o, "case_id", v ? (const char*)v : "");
                v = S.column_text(st, 2); cJSON_AddStringToObject(o, "name", v ? (const char*)v : "");
                v = S.column_text(st, 3); cJSON_AddStringToObject(o, "mime", v ? (const char*)v : "");
                cJSON_AddNumberToObject(o, "size", (double)S.column_int64(st, 4));
                v = S.column_text(st, 5); cJSON_AddStringToObject(o, "sha256", v ? (const char*)v : "");
                v = S.column_text(st, 6); cJSON_AddStringToObject(o, "kind", v ? (const char*)v : "");
                v = S.column_text(st, 7); cJSON_AddStringToObject(o, "title", v ? (const char*)v : "");
                v = S.column_text(st, 8); cJSON_AddStringToObject(o, "summary", v ? (const char*)v : "");
                v = S.column_text(st, 9); cJSON_AddStringToObject(o, "linked_module", v ? (const char*)v : "");
                v = S.column_text(st, 10); cJSON_AddStringToObject(o, "linked_id", v ? (const char*)v : "");
                v = S.column_text(st, 11); cJSON_AddStringToObject(o, "status", v ? (const char*)v : "");
                v = S.column_text(st, 12); cJSON_AddStringToObject(o, "created_at", v ? (const char*)v : "");
                v = S.column_text(st, 13); cJSON_AddStringToObject(o, "error", v ? (const char*)v : "");
                cJSON_AddItemToArray(arr, o);
                count++;
            }
            S.finalize(st);
        }
        DbUnlock();
    }

    cJSON* resp = cJSON_CreateObject();
    if (!resp) { if (arr) cJSON_Delete(arr); ReplyMsg(cs, 500, "内存不足"); return; }
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddNumberToObject(resp, "count", count);
    if (arr) cJSON_AddItemToObject(resp, "files", arr);
    else cJSON_AddItemToObject(resp, "files", cJSON_CreateArray());
    SendJsonTake(cs, 200, resp);
}

/* ---- GET /ingest/file?id= ------------------------------------------------ */

static cJSON* QueryRowJsonLocked(const char* sql, const char* id) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return NULL;
    sqlite3_stmt* st = NULL;
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) {
        cJSON_Delete(o);
        return NULL;
    }
    S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
    int rc = S.step(st);
    if (rc == SQLITE_ROW) {
        int n = S.column_count(st);
        for (int i = 0; i < n; i++) {
            const char* cn = S.column_name(st, i);
            const unsigned char* v = S.column_text(st, i);
            cJSON_AddStringToObject(o, cn ? cn : "col", v ? (const char*)v : "");
        }
    }
    S.finalize(st);
    if (rc != SQLITE_ROW) { cJSON_Delete(o); return NULL; }
    return o;
}

static void HandleGetFile(SOCKET cs, const char* query) {
    char id[128] = {0};
    QueryGet(query, "id", id, (int)sizeof(id));
    if (!id[0]) {
        ReplyMsg(cs, 400, "缺少 id");
        return;
    }

    cJSON* fileJson = NULL;
    cJSON* linked = NULL;
    cJSON* caseJson = NULL;
    char module[32] = {0};
    char linkedId[128] = {0};
    char caseId[256] = {0};

    DbLock();
    if (g_db) {
        EnsureIngestTables();
        sqlite3_stmt* st = NULL;
        const char* sql =
            "SELECT id,COALESCE(case_id,''),COALESCE(name,''),COALESCE(mime,''),"
            "COALESCE(size,0),COALESCE(sha256,''),COALESCE(path,''),COALESCE(kind,''),"
            "COALESCE(title,''),COALESCE(summary,''),COALESCE(extracted_text,''),"
            "COALESCE(meta_json,'{}'),COALESCE(linked_module,''),COALESCE(linked_id,''),"
            "COALESCE(status,''),COALESCE(error,''),COALESCE(created_at,'') "
            "FROM ingested_files WHERE id=? LIMIT 1";
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                const unsigned char* v;
                fileJson = cJSON_CreateObject();
                if (fileJson) {
                    v = S.column_text(st, 0); cJSON_AddStringToObject(fileJson, "id", v ? (const char*)v : "");
                    v = S.column_text(st, 1); cJSON_AddStringToObject(fileJson, "case_id", v ? (const char*)v : "");
                    CopyS(caseId, sizeof(caseId), v ? (const char*)v : "");
                    v = S.column_text(st, 2); cJSON_AddStringToObject(fileJson, "name", v ? (const char*)v : "");
                    v = S.column_text(st, 3); cJSON_AddStringToObject(fileJson, "mime", v ? (const char*)v : "");
                    cJSON_AddNumberToObject(fileJson, "size", (double)S.column_int64(st, 4));
                    v = S.column_text(st, 5); cJSON_AddStringToObject(fileJson, "sha256", v ? (const char*)v : "");
                    v = S.column_text(st, 6); cJSON_AddStringToObject(fileJson, "path", v ? (const char*)v : "");
                    v = S.column_text(st, 7); cJSON_AddStringToObject(fileJson, "kind", v ? (const char*)v : "");
                    v = S.column_text(st, 8); cJSON_AddStringToObject(fileJson, "title", v ? (const char*)v : "");
                    v = S.column_text(st, 9); cJSON_AddStringToObject(fileJson, "summary", v ? (const char*)v : "");
                    v = S.column_text(st, 10); cJSON_AddStringToObject(fileJson, "text", v ? (const char*)v : "");
                    v = S.column_text(st, 11);
                    {
                        const char* mj = v ? (const char*)v : "{}";
                        cJSON* meta = cJSON_Parse(mj);
                        if (meta) cJSON_AddItemToObject(fileJson, "meta", meta);
                        else cJSON_AddItemToObject(fileJson, "meta", cJSON_CreateObject());
                    }
                    v = S.column_text(st, 12); cJSON_AddStringToObject(fileJson, "linked_module", v ? (const char*)v : "");
                    CopyS(module, sizeof(module), v ? (const char*)v : "");
                    v = S.column_text(st, 13); cJSON_AddStringToObject(fileJson, "linked_id", v ? (const char*)v : "");
                    CopyS(linkedId, sizeof(linkedId), v ? (const char*)v : "");
                    v = S.column_text(st, 14); cJSON_AddStringToObject(fileJson, "status", v ? (const char*)v : "");
                    v = S.column_text(st, 15); cJSON_AddStringToObject(fileJson, "error", v ? (const char*)v : "");
                    v = S.column_text(st, 16); cJSON_AddStringToObject(fileJson, "created_at", v ? (const char*)v : "");
                }
            }
            S.finalize(st);
        }

        if (linkedId[0]) {
            if (!_stricmp(module, "evidence")) {
                linked = QueryRowJsonLocked(
                    "SELECT id,COALESCE(case_id,'') AS case_id,COALESCE(code,'') AS code,"
                    "COALESCE(type,'') AS type,COALESCE(status,'') AS status,"
                    "COALESCE(source,'') AS source,COALESCE(hash,'') AS hash,"
                    "COALESCE(description,'') AS description,COALESCE(collected_at,'') AS collected_at "
                    "FROM evidence WHERE id=? LIMIT 1", linkedId);
            } else if (!_stricmp(module, "document")) {
                linked = QueryRowJsonLocked(
                    "SELECT id,COALESCE(case_id,'') AS case_id,COALESCE(type,'') AS type,"
                    "COALESCE(title,'') AS title,COALESCE(status,'') AS status,"
                    "COALESCE(version,1) AS version,COALESCE(created_at,'') AS created_at "
                    "FROM documents WHERE id=? LIMIT 1", linkedId);
            } else if (!_stricmp(module, "person")) {
                linked = QueryRowJsonLocked(
                    "SELECT id,COALESCE(name,'') AS name,COALESCE(gender,'') AS gender,"
                    "COALESCE(tags,'') AS tags,COALESCE(created_at,'') AS created_at "
                    "FROM persons WHERE id=? LIMIT 1", linkedId);
            } else if (!_stricmp(module, "property")) {
                linked = QueryRowJsonLocked(
                    "SELECT id,COALESCE(case_id,'') AS case_id,COALESCE(code,'') AS code,"
                    "COALESCE(name,'') AS name,COALESCE(category,'') AS category,"
                    "COALESCE(status,'') AS status,COALESCE(value,'') AS value,"
                    "COALESCE(created_at,'') AS created_at "
                    "FROM properties WHERE id=? LIMIT 1", linkedId);
            } else if (!_stricmp(module, "meeting")) {
                linked = QueryRowJsonLocked(
                    "SELECT id,COALESCE(title,'') AS title,COALESCE(kind,'') AS kind,"
                    "COALESCE(case_id,'') AS case_id,COALESCE(status,'') AS status,"
                    "COALESCE(created_at,'') AS created_at "
                    "FROM meetings WHERE id=? LIMIT 1", linkedId);
            }
        }

        if (caseId[0]) {
            caseJson = QueryRowJsonLocked(
                "SELECT id,COALESCE(case_no,'') AS case_no,COALESCE(type,'') AS type,"
                "COALESCE(title,'') AS title,COALESCE(status,'') AS status,"
                "COALESCE(severity,'') AS severity,COALESCE(owner,'') AS owner,"
                "COALESCE(created_at,'') AS created_at FROM cases WHERE id=? LIMIT 1", caseId);
        }
    }
    DbUnlock();

    if (!fileJson) {
        if (linked) cJSON_Delete(linked);
        if (caseJson) cJSON_Delete(caseJson);
        ReplyMsg(cs, 404, "文件记录不存在");
        return;
    }

    cJSON* resp = cJSON_CreateObject();
    if (!resp) {
        cJSON_Delete(fileJson);
        if (linked) cJSON_Delete(linked);
        if (caseJson) cJSON_Delete(caseJson);
        ReplyMsg(cs, 500, "内存不足");
        return;
    }
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddItemToObject(resp, "file", fileJson);
    if (linked) cJSON_AddItemToObject(resp, "linked_object", linked);
    else cJSON_AddItemToObject(resp, "linked_object", cJSON_CreateNull());
    if (caseJson) cJSON_AddItemToObject(resp, "case", caseJson);
    else cJSON_AddItemToObject(resp, "case", cJSON_CreateNull());
    SendJsonTake(cs, 200, resp);
}

/* ---- HTTP 连接处理 ------------------------------------------------------- */

static void HandleMedia(SOCKET cs, const char* query) {
    char id[128] = {0};
    char path[MAX_PATH * 2] = {0};
    char mime[128] = "application/octet-stream";
    if (!QueryGet(query, "id", id, (int)sizeof(id)) || !id[0]) { ReplyMsg(cs, 400, "缺少 id"); return; }
    DbLock();
    if (g_db) {
        EnsureIngestTables();
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(path,''),COALESCE(mime,'') FROM ingested_files WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                const char* p = (const char*)S.column_text(st, 0);
                const char* m = (const char*)S.column_text(st, 1);
                if (p) _snprintf(path, sizeof(path), "%s", p);
                if (m && m[0]) {
                    int mi = 0;
                    for (int k = 0; m[k] && mi < (int)sizeof(mime) - 1; k++) {
                        unsigned char ch = (unsigned char)m[k];
                        mime[mi++] = (ch < 0x20 || ch == 0x7f) ? ' ' : (char)ch;
                    }
                    mime[mi] = 0;
                }
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    if (!path[0]) { ReplyMsg(cs, 404, "文件不存在"); return; }
    if (!g_dataDir[0]) { ReplyMsg(cs, 403, "文件路径不允许访问"); return; }
    wchar_t* wp = (wchar_t*)U82W_Alloc(path);
    if (!wp) { ReplyMsg(cs, 500, "内存不足"); return; }
    /* 路径规范化：必须位于 data\ingest 目录内，禁止重解析点/符号链接/junction 越权读取 */
    wchar_t baseW[1024], fullW[MAX_PATH * 2];
    _snwprintf(baseW, sizeof(baseW) / sizeof(baseW[0]), L"%s\\ingest", g_dataDir);
    baseW[(sizeof(baseW) / sizeof(baseW[0])) - 1] = 0;
    if (PgPathHasReparseW(baseW) || !PgSafeWithinW(baseW, wp, 1, fullW, MAX_PATH * 2)) {
        free(wp);
        ReplyMsg(cs, 403, "文件路径不在入库目录内或包含重解析点");
        return;
    }
    free(wp);
    FILE* f = _wfopen(fullW, L"rb");
    if (!f) { ReplyMsg(cs, 404, "无法打开文件"); return; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    char hdr[768];
    int hn = _snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %ld\r\n"
        "Accept-Ranges: none\r\nAccess-Control-Allow-Origin: https://app.local\r\n"
        "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
        "Access-Control-Allow-Headers: Content-Type, X-Sync-Token, X-Device-Token\r\nConnection: close\r\n\r\n",
        mime, sz);
    SendAll(cs, hdr, hn);
    char buf[65536]; size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        if (!SendAll(cs, buf, (int)n)) break;
    }
    fclose(f);
}

static void HandleForensicsParse(SOCKET cs, Conn* c, int head_end);
static void HandleForensicsJobs(SOCKET cs, const char* query);
static void HandleForensicsJob(SOCKET cs, const char* query);
static void HandleForensicsEntities(SOCKET cs, const char* query);
static void HandleForensicsPlugins(SOCKET cs);

/* ---- 多设备协同现场扫描路由（/scan/*） ---------------------------------- */

static void ScanSendJson(SOCKET cs, int status, char* json) {
    if (!json) { ReplyMsg(cs, status ? status : 500, "内存不足"); return; }
    cJSON* j = cJSON_Parse(json);
    if (j) {
        free(json);
        SendJsonTake(cs, status, j);
    } else {
        SendHttp(cs, status, "application/json; charset=utf-8", json);
        free(json);
    }
}

static void MaybeSendContinue(SOCKET cs, Conn* c, int head_end) {
    char expect[64] = {0};
    if (GetHeader(c->buf, head_end, "Expect", expect, (int)sizeof(expect)) &&
        _stricmp(expect, "100-continue") == 0) {
        SendAll(cs, "HTTP/1.1 100 Continue\r\n\r\n", 25);
    }
}

static unsigned char* ReadScanBody(SOCKET cs, Conn* c, int head_end, size_t maxBytes,
                                   size_t* outLen, int* status, char* err, int ecap) {
    *outLen = 0;
    *status = 0;
    char clbuf[64] = {0};
    if (!GetHeader(c->buf, head_end, "Content-Length", clbuf, (int)sizeof(clbuf)) || !clbuf[0]) {
        *status = 411;
        SetErr(err, ecap, "缺少 Content-Length");
        return NULL;
    }
    for (const char* q = clbuf; *q; q++) {
        if (*q < '0' || *q > '9') {
            *status = 400;
            SetErr(err, ecap, "Content-Length 无效");
            return NULL;
        }
    }
    unsigned long long clen = _strtoui64(clbuf, NULL, 10);
    if (clen > (unsigned long long)maxBytes) {
        *status = 413;
        SetErr(err, ecap, "请求体超过上限");
        return NULL;
    }
    MaybeSendContinue(cs, c, head_end);
    unsigned char* body = (unsigned char*)malloc((size_t)clen + 1);
    if (!body) {
        *status = 500;
        SetErr(err, ecap, "内存不足");
        return NULL;
    }
    int pre = c->len - head_end;
    if (pre < 0) pre = 0;
    unsigned long long copied = 0;
    if (pre > 0) {
        unsigned long long take = (unsigned long long)pre;
        if (take > clen) take = clen;
        memcpy(body, c->buf + head_end, (size_t)take);
        copied = take;
    }
    {
    ULONGLONG bodyDeadline = NdNow() + ND_BODY_UPLOAD_TOTAL_MS;
    ULONGLONG idleDeadline = NdNow() + ND_BODY_IDLE_MS;
    while (copied < clen) {
        int want = (int)((clen - copied) > 65536 ? 65536 : (clen - copied));
        ULONGLONG dl = idleDeadline < bodyDeadline ? idleDeadline : bodyDeadline;
        int n = NdRecv(c->s, (char*)body + copied, want, dl);
        if (n <= 0) {
            int timedOut = (NdNow() >= dl);
            free(body);
            *status = timedOut ? 408 : 400;
            SetErr(err, ecap, timedOut ? "读取请求体超时" : "读取请求体中断");
            return NULL;
        }
        copied += (unsigned long long)n;
        idleDeadline = NdNow() + ND_BODY_IDLE_MS;
    }
    }
    body[clen] = 0;
    *outLen = (size_t)clen;
    return body;
}

/* ---- /scan/session/join 限速：同 IP 每分钟最多 20 次失败，超限锁定 1 分钟 ---- */
typedef struct { char ip[64]; ULONGLONG win_start; int fails; ULONGLONG lock_until; } JoinRateEntry;
static JoinRateEntry g_join_rl[64];

static void JoinPeerIp(SOCKET cs, char* out, int cap) {
    struct sockaddr_storage ss;
    int slen = (int)sizeof(ss);
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (getpeername(cs, (struct sockaddr*)&ss, &slen) == 0) {
        if (ss.ss_family == AF_INET) {
            struct sockaddr_in* s4 = (struct sockaddr_in*)&ss;
            inet_ntop(AF_INET, &s4->sin_addr, out, (socklen_t)cap);
        } else if (ss.ss_family == AF_INET6) {
            struct sockaddr_in6* s6 = (struct sockaddr_in6*)&ss;
            inet_ntop(AF_INET6, &s6->sin6_addr, out, (socklen_t)cap);
        }
    }
    if (!out[0]) _snprintf(out, (size_t)cap, "unknown");
    out[cap - 1] = 0;
}

static JoinRateEntry* JoinRateFind(const char* ip, int create) {
    int i, freeIdx = -1;
    for (i = 0; i < 64; i++) {
        if (g_join_rl[i].ip[0] && _stricmp(g_join_rl[i].ip, ip) == 0) return &g_join_rl[i];
        if (freeIdx < 0 && !g_join_rl[i].ip[0]) freeIdx = i;
    }
    if (!create) return NULL;
    if (freeIdx < 0) freeIdx = 0; /* 表满时复用 0 槽 */
    memset(&g_join_rl[freeIdx], 0, sizeof(g_join_rl[freeIdx]));
    _snprintf(g_join_rl[freeIdx].ip, sizeof(g_join_rl[freeIdx].ip), "%s", ip);
    return &g_join_rl[freeIdx];
}

static int JoinRateLocked(const char* ip, ULONGLONG now) {
    int locked;
    EnterCriticalSection(&g_sock_lock); /* 多连接工作线程并发访问全局限速表，需互斥 */
    {
        JoinRateEntry* e = JoinRateFind(ip, 0);
        locked = 0;
        if (e) {
            if (e->lock_until > now) locked = 1;
            else if (e->lock_until && e->lock_until <= now) { e->lock_until = 0; e->fails = 0; e->win_start = now; }
        }
    }
    LeaveCriticalSection(&g_sock_lock);
    return locked;
}

static void JoinRateRecordFail(const char* ip, ULONGLONG now) {
    EnterCriticalSection(&g_sock_lock);
    {
        JoinRateEntry* e = JoinRateFind(ip, 1);
        if (e) {
            if (!e->win_start || now - e->win_start > 60000ULL) { e->win_start = now; e->fails = 0; }
            e->fails++;
            if (e->fails >= 20) { e->lock_until = now + 60000ULL; e->fails = 0; e->win_start = now; }
        }
    }
    LeaveCriticalSection(&g_sock_lock);
}

static void HandleScanRoute(SOCKET cs, Conn* c, int head_end, const char* path, const char* query,
                            int is_trusted) {
    int st = 0;
    int debug_ok = PeerIsLoopback(cs);
    char devtok[256] = {0};
    GetHeader(c->buf, head_end, "X-Device-Token", devtok, (int)sizeof(devtok));

    if (!strcmp(path, "/scan/session/status")) {
        char sid[128] = {0};
        QueryGet(query, "session_id", sid, (int)sizeof(sid));
        char* js = ScanSessionStatusJson(sid, &st);
        ScanSendJson(cs, st ? st : 200, js);
        return;
    }
    if (!strcmp(path, "/scan/sessions")) {
        char cid[256] = {0};
        QueryGet(query, "case_id", cid, (int)sizeof(cid));
        char* js = ScanSessionsListJson(cid[0] ? cid : NULL, &st);
        ScanSendJson(cs, st ? st : 200, js);
        return;
    }
    if (!strcmp(path, "/scan/chunk")) {
        if (!g_dataDir[0]) { ReplyMsg(cs, 500, "数据目录未初始化"); return; }
        char uid[128] = {0}, idxS[32] = {0};
        QueryGet(query, "upload_id", uid, (int)sizeof(uid));
        QueryGet(query, "index", idxS, (int)sizeof(idxS));
        if (!uid[0]) { ReplyMsg(cs, 400, "缺少 upload_id"); return; }
        if (!idxS[0]) { ReplyMsg(cs, 400, "缺少 index"); return; }
        for (const char* q = idxS; *q; q++) {
            if (*q < '0' || *q > '9') { ReplyMsg(cs, 400, "index 非法"); return; }
        }
        long idxL = strtol(idxS, NULL, 10);
        if (idxL < 0 || idxL > 1000000) { ReplyMsg(cs, 416, "index 越界"); return; }
        char err[128] = {0};
        size_t blen = 0;
        unsigned char* body = ReadScanBody(cs, c, head_end, (size_t)SCAN_CHUNK_SIZE_MAX,
                                           &blen, &st, err, (int)sizeof(err));
        if (!body) {
            ReplyMsg(cs, st ? st : 400, err[0] ? err : "读取请求体失败");
            return;
        }
        char chunkSha[128] = {0};
        GetHeader(c->buf, head_end, "X-Chunk-SHA256", chunkSha, (int)sizeof(chunkSha));
        char* js = chunkSha[0]
            ? ScanFragmentChunkRawEx(devtok, debug_ok, uid, (int)idxL, body, blen, chunkSha, &st)
            : ScanFragmentChunkRaw(devtok, debug_ok, uid, (int)idxL, body, blen, &st);
        free(body);
        ScanSendJson(cs, st ? st : 200, js);
        return;
    }

    char err[128] = {0};
    size_t blen = 0;
    unsigned char* body = ReadScanBody(cs, c, head_end, 4ULL * 1024ULL * 1024ULL,
                                       &blen, &st, err, (int)sizeof(err));
    if (!body) {
        ReplyMsg(cs, st ? st : 400, err[0] ? err : "读取请求体失败");
        return;
    }
    cJSON* root = cJSON_Parse((const char*)body);
    free(body);
    if (!root) {
        ReplyMsg(cs, 400, "请求体不是有效 JSON");
        return;
    }
    char* js = NULL;
    if (!strcmp(path, "/scan/session/create")) js = ScanCreateSessionJson(root, &st);
    else if (!strcmp(path, "/scan/session/join")) {
        char ip[64];
        ULONGLONG now = GetTickCount64();
        JoinPeerIp(cs, ip, (int)sizeof(ip));
        if (JoinRateLocked(ip, now)) {
            cJSON_Delete(root);
            ScanSendJson(cs, 429, _strdup("{\"ok\":false,\"code\":\"E_JOIN_RATE_LIMIT\",\"message\":\"加入尝试失败过于频繁，请 1 分钟后重试\"}"));
            return;
        }
        js = ScanJoinSessionJson(root, &st);
        if (!js || st >= 400) JoinRateRecordFail(ip, GetTickCount64());
    }
    else if (!strcmp(path, "/scan/session/close")) {
        const char* sidc = JStr(root, "session_id");
        if (!sidc[0]) sidc = JStr(root, "id");
        js = ScanCloseSessionJson(sidc, &st);
    }
    else if (!strcmp(path, "/scan/session/heartbeat")) js = ScanHeartbeatJson(devtok, debug_ok, root, &st);
    else if (!strcmp(path, "/scan/fragment_begin")) js = ScanFragmentBeginJson(devtok, debug_ok, root, &st);
    else if (!strcmp(path, "/scan/fragment_finish")) js = ScanFragmentFinishJson(devtok, debug_ok, root, &st);
    else if (!strcmp(path, "/scan/session/merge")) {
        /* 仅回环或有效同步令牌（受信任端）可触发融合；普通设备令牌走 FromDevice 一律 403 */
        js = is_trusted ? ScanMergeTrustedJson(root, &st) : ScanMergeFromDeviceJson(root, &st);
    }
    cJSON_Delete(root);
    if (!js) { ReplyMsg(cs, 404, "接口不存在"); return; }
    ScanSendJson(cs, st ? st : 200, js);
}

/* Origin/Host 防护拒绝：HTTP 403 + 统一 JSON 错误码（保留 CORS 头由 SendHttp 负责） */
static void SendOriginForbidden(SOCKET cs) {
    SendHttp(cs, 403, "application/json; charset=utf-8",
             "{\"ok\":false,\"code\":\"E_ORIGIN_FORBIDDEN\",\"message\":\"请求来源不被允许\"}");
}

static void HandleClient(SOCKET cs) {
    DWORD tmo = INGEST_RECV_TIMEOUT_MS;
    setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tmo, sizeof(tmo));
    setsockopt(cs, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tmo, sizeof(tmo));

    Conn c;
    if (!ConnInit(&c, cs)) {
        ReplyMsg(cs, 500, "内存不足");
        return;
    }

    int head_end = 0;
    int hr = ReadHeaders(&c, &head_end);
    if (hr == -1) {
        ReplyMsg(cs, 431, "请求头过大");
        ConnFree(&c);
        return;
    }
    if (hr == 0) {
        if (c.timed_out && c.len > 0) ReplyMsg(cs, 408, "请求头读取超时");
        else if (c.len > 0) ReplyMsg(cs, 400, "请求不完整或读取超时");
        ConnFree(&c);
        return;
    }

    char method[16] = {0};
    char path[2048] = {0};
    if (!GetRequestLine(c.buf, head_end, method, sizeof(method), path, sizeof(path))) {
        ReplyMsg(cs, 400, "请求行无效");
        ConnFree(&c);
        return;
    }
    char* qmark = strchr(path, '?');
    char* query = "";
    if (qmark) {
        *qmark = 0;
        query = qmark + 1;
    }

    /* Origin / Host 防护：校验 Host 与 Origin，拒绝跨站/ DNS rebinding 请求 */
    {
        char h_host[256] = {0}, h_orig[256] = {0}, h_cookie[512] = {0};
        GetHeader(c.buf, head_end, "Host", h_host, (int)sizeof(h_host));
        GetHeader(c.buf, head_end, "Origin", h_orig, (int)sizeof(h_orig));
        GetHeader(c.buf, head_end, "Cookie", h_cookie, (int)sizeof(h_cookie));
        if (OriginGuardCheck(method, path, h_host, h_orig, h_cookie) != 0) {
            SendOriginForbidden(cs);
            ConnFree(&c);
            return;
        }
    }

    if (strcmp(method, "OPTIONS") == 0) {
        SendHttp(cs, 204, "text/plain; charset=utf-8", "");
        ConnFree(&c);
        return;
    }
    int is_ping = (strcmp(method, "GET") == 0 && strcmp(path, "/ping") == 0);
    int is_phone_page = (strcmp(method, "GET") == 0 && strcmp(path, "/phone-upload") == 0);
    int is_upload = (strcmp(method, "POST") == 0 && strcmp(path, "/ingest/file") == 0);
    int is_list = (strcmp(method, "GET") == 0 && strcmp(path, "/ingest/list") == 0);
    int is_get = (strcmp(method, "GET") == 0 && strcmp(path, "/ingest/file") == 0);
    int is_media = (strcmp(method, "GET") == 0 && strcmp(path, "/media") == 0);
    int is_fx_parse = (strcmp(method, "POST") == 0 && strcmp(path, "/forensics/parse") == 0);
    int is_fx_jobs = (strcmp(method, "GET") == 0 && strcmp(path, "/forensics/jobs") == 0);
    int is_fx_job = (strcmp(method, "GET") == 0 && strcmp(path, "/forensics/job") == 0);
    int is_fx_entities = (strcmp(method, "GET") == 0 && strcmp(path, "/forensics/entities") == 0);
    int is_fx_plugins = (strcmp(method, "GET") == 0 && strcmp(path, "/forensics/plugins") == 0);
    int is_scan_create = (strcmp(method, "POST") == 0 && strcmp(path, "/scan/session/create") == 0);
    int is_scan_join = (strcmp(method, "POST") == 0 && strcmp(path, "/scan/session/join") == 0);
    int is_scan_hb = (strcmp(method, "POST") == 0 && strcmp(path, "/scan/session/heartbeat") == 0);
    int is_scan_fbeg = (strcmp(method, "POST") == 0 && strcmp(path, "/scan/fragment_begin") == 0);
    int is_scan_chunk = (strcmp(method, "POST") == 0 && strcmp(path, "/scan/chunk") == 0);
    int is_scan_ffin = (strcmp(method, "POST") == 0 && strcmp(path, "/scan/fragment_finish") == 0);
    int is_scan_merge = (strcmp(method, "POST") == 0 && strcmp(path, "/scan/session/merge") == 0);
    int is_scan_close = (strcmp(method, "POST") == 0 && strcmp(path, "/scan/session/close") == 0);
    int is_scan_status = (strcmp(method, "GET") == 0 && strcmp(path, "/scan/session/status") == 0);
    int is_scan_sessions = (strcmp(method, "GET") == 0 && strcmp(path, "/scan/sessions") == 0);
    int is_scan = is_scan_create || is_scan_join || is_scan_hb || is_scan_fbeg ||
                  is_scan_chunk || is_scan_ffin || is_scan_merge || is_scan_close ||
                  is_scan_status || is_scan_sessions;

    if (!is_ping && !is_phone_page && !is_upload && !is_list && !is_get && !is_media &&
        !is_fx_parse && !is_fx_jobs && !is_fx_job && !is_fx_entities && !is_fx_plugins && !is_scan) {
        if (strcmp(path, "/ping") == 0 || strcmp(path, "/phone-upload") == 0 || strcmp(path, "/ingest/file") == 0 ||
            strcmp(path, "/ingest/list") == 0 || strcmp(path, "/media") == 0 ||
            strcmp(path, "/forensics/parse") == 0 || strcmp(path, "/forensics/jobs") == 0 ||
            strcmp(path, "/forensics/job") == 0 || strcmp(path, "/forensics/entities") == 0 ||
            strcmp(path, "/forensics/plugins") == 0 ||
            strcmp(path, "/scan/session/create") == 0 || strcmp(path, "/scan/session/join") == 0 ||
            strcmp(path, "/scan/session/heartbeat") == 0 || strcmp(path, "/scan/fragment_begin") == 0 ||
            strcmp(path, "/scan/chunk") == 0 || strcmp(path, "/scan/fragment_finish") == 0 ||
            strcmp(path, "/scan/session/merge") == 0 || strcmp(path, "/scan/session/close") == 0 ||
            strcmp(path, "/scan/session/status") == 0 ||
            strcmp(path, "/scan/sessions") == 0) {
            ReplyMsg(cs, 405, "方法不允许");
        } else {
            ReplyMsg(cs, 404, "接口不存在");
        }
        ConnFree(&c);
        return;
    }

    if (is_ping) {
        SendHttp(cs, 200, "text/plain; charset=utf-8", "xizhao-ingest ok");
        ConnFree(&c);
        return;
    }
    if (is_phone_page) {
        HandlePhoneUploadPage(cs, query);
        ConnFree(&c);
        return;
    }
    if (is_media) {
        /* /media 同样需要令牌校验，防止未授权下载证据原文件 */
        char token[256] = {0};
        GetHeader(c.buf, head_end, "X-Sync-Token", token, sizeof(token));
        if (!CheckToken(token, PeerIsLoopback(cs))) {
            if (!token[0]) {
                ReplyMsg(cs, 401, "缺少同步令牌 X-Sync-Token：请在闻简“设置→同步与令牌”填写犀照桌面端令牌");
            } else {
                ReplyMsg(cs, 401, "同步令牌校验失败：请核对设置中的 X-Sync-Token");
            }
            ConnFree(&c);
            return;
        }
        HandleMedia(cs, query);
        ConnFree(&c);
        return;
    }

    /* 令牌校验：除 /ping 外（含本机回环）一律要求正确 X-Sync-Token */
    int is_trusted = 0;
    {
        int loopback = PeerIsLoopback(cs);
        char token[256] = {0};
        GetHeader(c.buf, head_end, "X-Sync-Token", token, sizeof(token));
        if (!CheckToken(token, loopback)) {
            if (!token[0]) {
                ReplyMsg(cs, 401, "缺少同步令牌 X-Sync-Token：请在闻简“设置→同步与令牌”填写犀照桌面端令牌");
            } else {
                ReplyMsg(cs, 401, "同步令牌校验失败：请核对设置中的 X-Sync-Token");
            }
            ConnFree(&c);
            return;
        }
        /* 已完成令牌校验的入口视为受信任（与回环与否无关） */
        is_trusted = 1;
    }

    if (is_scan) {
        HandleScanRoute(cs, &c, head_end, path, query, is_trusted);
    } else if (is_upload) {
        HandleUpload(cs, &c, head_end, query);
    } else if (is_list) {
        HandleList(cs, query);
    } else if (is_fx_parse) {
        HandleForensicsParse(cs, &c, head_end);
    } else if (is_fx_jobs) {
        HandleForensicsJobs(cs, query);
    } else if (is_fx_job) {
        HandleForensicsJob(cs, query);
    } else if (is_fx_entities) {
        HandleForensicsEntities(cs, query);
    } else if (is_fx_plugins) {
        HandleForensicsPlugins(cs);
    } else {
        HandleGetFile(cs, query);
    }
    ConnFree(&c);
}

/* ---- 电子取证插件网关 HTTP 接口 ------------------------------------------ */

static char* MakeSimpleJson(int ok, const char* code, const char* msg) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return _strdup("{\"ok\":false,\"code\":\"E_INTERNAL\",\"message\":\"内存不足\"}");
    cJSON_AddBoolToObject(o, "ok", ok ? 1 : 0);
    if (code && code[0]) cJSON_AddStringToObject(o, "code", code);
    cJSON_AddStringToObject(o, "message", msg ? msg : "");
    char* s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s ? s : _strdup("{\"ok\":false,\"code\":\"E_INTERNAL\",\"message\":\"内存不足\"}");
}

static void SendJsonText(SOCKET cs, int status, char* json) {
    if (!json) { ReplyMsg(cs, status, "内存不足"); return; }
    cJSON* j = cJSON_Parse(json);
    if (j) {
        free(json);
        SendJsonTake(cs, status, j);
    } else {
        SendHttp(cs, status, "application/json; charset=utf-8", json);
        free(json);
    }
}

static char* ReadHttpJsonBody(Conn* c, int head_end, int* status, char* err, int ecap) {
    *status = 0;
    char clbuf[64] = {0};
    if (!GetHeader(c->buf, head_end, "Content-Length", clbuf, (int)sizeof(clbuf)) || !clbuf[0]) {
        *status = 411;
        SetErr(err, ecap, "缺少 Content-Length");
        return NULL;
    }
    for (const char* q = clbuf; *q; q++) {
        if (*q < '0' || *q > '9') {
            *status = 400;
            SetErr(err, ecap, "Content-Length 无效");
            return NULL;
        }
    }
    unsigned long long clen = _strtoui64(clbuf, NULL, 10);
    if (clen > 4ULL * 1024ULL * 1024ULL) {
        *status = 413;
        SetErr(err, ecap, "请求体超过 4MB");
        return NULL;
    }
    char* body = (char*)malloc((size_t)clen + 1);
    if (!body) {
        *status = 500;
        SetErr(err, ecap, "内存不足");
        return NULL;
    }
    int pre = c->len - head_end;
    if (pre < 0) pre = 0;
    unsigned long long copied = 0;
    if (pre > 0) {
        unsigned long long take = (unsigned long long)pre;
        if (take > clen) take = clen;
        memcpy(body, c->buf + head_end, (size_t)take);
        copied = take;
    }
    {
    ULONGLONG bodyDeadline = NdNow() + ND_BODY_TOTAL_MS;
    ULONGLONG idleDeadline = NdNow() + ND_BODY_IDLE_MS;
    while (copied < clen) {
        int want = (int)((clen - copied) > 65536 ? 65536 : (clen - copied));
        ULONGLONG dl = idleDeadline < bodyDeadline ? idleDeadline : bodyDeadline;
        int n = NdRecv(c->s, body + copied, want, dl);
        if (n <= 0) {
            int timedOut = (NdNow() >= dl);
            free(body);
            *status = timedOut ? 408 : 400;
            SetErr(err, ecap, timedOut ? "读取请求体超时" : "读取请求体中断");
            return NULL;
        }
        copied += (unsigned long long)n;
        idleDeadline = NdNow() + ND_BODY_IDLE_MS;
    }
    }
    body[clen] = 0;
    return body;
}

static void HandleForensicsParse(SOCKET cs, Conn* c, int head_end) {
    char err[256] = {0};
    int status = 0;
    char* body = ReadHttpJsonBody(c, head_end, &status, err, (int)sizeof(err));
    if (!body) {
        if (err[0]) SendJsonText(cs, status ? status : 400, MakeSimpleJson(0, "E_BAD_INPUT", err));
        else ReplyMsg(cs, status ? status : 400, "请求体读取失败");
        return;
    }
    cJSON* root = cJSON_Parse(body);
    free(body);
    if (!root) {
        SendJsonText(cs, 400, MakeSimpleJson(0, "E_BAD_INPUT", "请求体不是有效 JSON"));
        return;
    }
    const char* case_id = JStr(root, "case_id");
    const char* evidence_id = JStr(root, "evidence_id");
    const char* path = JStr(root, "path");
    const char* plugin_id = JStr(root, "plugin_id");
    char options[8192] = "{}";
    {
        cJSON* opt = cJSON_GetObjectItemCaseSensitive(root, "options");
        if (opt && cJSON_IsObject(opt)) {
            char* os = cJSON_PrintUnformatted(opt);
            if (os) {
                _snprintf(options, sizeof(options), "%s", os);
                options[sizeof(options) - 1] = 0;
                free(os);
            }
        } else if (opt && cJSON_IsString(opt) && opt->valuestring && opt->valuestring[0]) {
            _snprintf(options, sizeof(options), "%s", opt->valuestring);
            options[sizeof(options) - 1] = 0;
        }
    }
    char* res = NULL;
    int ok = ForensicsParse(evidence_id, path, case_id, plugin_id,
                            strcmp(options, "{}") == 0 ? NULL : options, &res);
    cJSON_Delete(root);
    SendJsonText(cs, ok ? 200 : 400, res);
}

static void HandleForensicsJobs(SOCKET cs, const char* query) {
    char cid[256] = {0}, lbuf[32] = {0};
    QueryGet(query, "case_id", cid, (int)sizeof(cid));
    QueryGet(query, "limit", lbuf, (int)sizeof(lbuf));
    char* js = ForensicsJobsJson(cid, lbuf[0] ? atoi(lbuf) : 0);
    SendJsonText(cs, 200, js);
}

static void HandleForensicsJob(SOCKET cs, const char* query) {
    char id[128] = {0};
    QueryGet(query, "id", id, (int)sizeof(id));
    char* js = ForensicsJobJson(id);
    int ok = 0;
    if (js) {
        cJSON* j = cJSON_Parse(js);
        if (j) {
            cJSON* okj = cJSON_GetObjectItem(j, "ok");
            ok = okj && cJSON_IsTrue(okj);
            cJSON_Delete(j);
        }
    }
    SendJsonText(cs, ok ? 200 : 404, js);
}

static void HandleForensicsEntities(SOCKET cs, const char* query) {
    char cid[256] = {0}, type[128] = {0}, lbuf[32] = {0}, obuf[32] = {0};
    QueryGet(query, "case_id", cid, (int)sizeof(cid));
    QueryGet(query, "type", type, (int)sizeof(type));
    QueryGet(query, "limit", lbuf, (int)sizeof(lbuf));
    QueryGet(query, "offset", obuf, (int)sizeof(obuf));
    char* js = ForensicsEntitiesJson(cid, type, lbuf[0] ? atoi(lbuf) : 0, obuf[0] ? atoi(obuf) : 0);
    SendJsonText(cs, 200, js);
}

static void HandleForensicsPlugins(SOCKET cs) {
    char* js = ForensicsPluginsJson();
    SendJsonText(cs, 200, js);
}

/* ---- 接收线程 ------------------------------------------------------------ */

/* 每连接工作线程：处理完关闭套接字并回收槽位 */
static DWORD WINAPI ConnWorkerProc(LPVOID param) {
    int slot = (int)(intptr_t)param;
    SOCKET cs;
    EnterCriticalSection(&g_sock_lock);
    cs = g_clients[slot];
    LeaveCriticalSection(&g_sock_lock);
    if (cs != INVALID_SOCKET) HandleClient(cs);
    EnterCriticalSection(&g_sock_lock);
    if (cs != INVALID_SOCKET) closesocket(cs);
    g_clients[slot] = INVALID_SOCKET;
    if (g_client_threads[slot]) { CloseHandle(g_client_threads[slot]); g_client_threads[slot] = NULL; }
    if (g_active_conns > 0) g_active_conns--;
    LeaveCriticalSection(&g_sock_lock);
    return 0;
}

static DWORD WINAPI ServerThreadProc(LPVOID param) {
    (void)param;
    for (;;) {
        if (g_stop) break;

        SOCKET ls;
        EnterCriticalSection(&g_sock_lock);
        ls = g_listen;
        LeaveCriticalSection(&g_sock_lock);
        if (ls == INVALID_SOCKET) break;

        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(ls, &rf);
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 200000;
        int sel = select(0, &rf, NULL, NULL, &tv);
        if (g_stop) break;
        if (sel == SOCKET_ERROR) { Sleep(50); continue; }
        if (sel == 0) continue;

        SOCKET cs = accept(ls, NULL, NULL);
        if (cs == INVALID_SOCKET) {
            if (g_stop) break;
            Sleep(20);
            continue;
        }

        EnterCriticalSection(&g_sock_lock);
        if (g_stop) {
            LeaveCriticalSection(&g_sock_lock);
            closesocket(cs);
            break;
        }
        int slot = -1;
        for (int i = 0; i < SRV_MAX_CONN; i++) {
            if (g_clients[i] == INVALID_SOCKET) { slot = i; break; }
        }
        if (slot < 0) {
            LeaveCriticalSection(&g_sock_lock);
            closesocket(cs);
            continue;
        }
        g_clients[slot] = cs;
        g_active_conns++;
        HANDLE h = CreateThread(NULL, 0, ConnWorkerProc, (LPVOID)(intptr_t)slot, CREATE_SUSPENDED, NULL);
        if (!h) {
            g_clients[slot] = INVALID_SOCKET;
            g_active_conns--;
            LeaveCriticalSection(&g_sock_lock);
            closesocket(cs);
            continue;
        }
        g_client_threads[slot] = h;
        LeaveCriticalSection(&g_sock_lock);
        ResumeThread(h);
    }
    return 0;
}

/* ---- 对外接口 ------------------------------------------------------------ */

int IngestApiStart(int port, char* err, int ecap) {
    if (err && ecap > 0) err[0] = 0;
    if (g_running) return 1;
    if (port <= 0) port = INGEST_DEFAULT_PORT;
    if (port > 65535) {
        SetErr(err, ecap, "端口无效：%d", port);
        return 0;
    }

    if (!g_locks_ready) {
        InitializeCriticalSection(&g_sock_lock);
        InitializeCriticalSection(&g_db_lock);
        g_locks_ready = 1;
    }

    WSADATA wsa;
    int wr = WSAStartup(MAKEWORD(2, 2), &wsa);
    if (wr != 0) {
        SetErr(err, ecap, "WSAStartup 失败（错误码 %d）", wr);
        return 0;
    }
    g_wsa_ready = 1;

    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) {
        int e = WSAGetLastError();
        WSACleanup();
        g_wsa_ready = 0;
        SetErr(err, ecap, "创建监听套接字失败（错误码 %d）", e);
        return 0;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((u_short)port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    /* Windows 使用 SO_EXCLUSIVEADDRUSE 独占端口；鸿蒙/Linux 用 SO_REUSEADDR 仅放行 TIME_WAIT */
    XZ_LISTEN_SET_ADDR_OPT(ls);
    if (bind(ls, (struct sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
        int e = WSAGetLastError();
        closesocket(ls);
        WSACleanup();
        g_wsa_ready = 0;
        SetErr(err, ecap, "绑定端口 %d 失败（错误码 %d）%s", port, e,
               XZ_IS_ADDR_BUSY(e) ? "：端口已被占用，可能已有犀照实例或程序在监听" : "");
        return 0;
    }
    if (listen(ls, SOMAXCONN) == SOCKET_ERROR) {
        int e = WSAGetLastError();
        closesocket(ls);
        WSACleanup();
        g_wsa_ready = 0;
        SetErr(err, ecap, "监听端口 %d 失败（错误码 %d）", port, e);
        return 0;
    }

    EnterCriticalSection(&g_sock_lock);
    g_listen = ls;
    for (int i = 0; i < SRV_MAX_CONN; i++) { g_clients[i] = INVALID_SOCKET; g_client_threads[i] = NULL; }
    g_active_conns = 0;
    g_stop = 0;
    g_running = 1;
    LeaveCriticalSection(&g_sock_lock);

    if (g_db) {
        DbLock();
        EnsureIngestTables();
        DbUnlock();
    }

    g_thread = CreateThread(NULL, 0, ServerThreadProc, NULL, 0, &g_thread_id);
    if (!g_thread) {
        int e = (int)GetLastError();
        SOCKET tmp = INVALID_SOCKET;
        EnterCriticalSection(&g_sock_lock);
        g_running = 0;
        g_stop = 1;
        tmp = g_listen;
        g_listen = INVALID_SOCKET;
        LeaveCriticalSection(&g_sock_lock);
        if (tmp != INVALID_SOCKET) closesocket(tmp);
        WSACleanup();
        g_wsa_ready = 0;
        SetErr(err, ecap, "创建接收线程失败（错误码 %d）", e);
        return 0;
    }
    return 1;
}

void IngestApiStop(void) {
    SOCKET ls = INVALID_SOCKET;
    SOCKET victims[SRV_MAX_CONN];
    if (!g_locks_ready) return;

    InterlockedExchange(&g_stop, 1);

    EnterCriticalSection(&g_sock_lock);
    ls = g_listen;
    g_listen = INVALID_SOCKET;
    for (int i = 0; i < SRV_MAX_CONN; i++) victims[i] = g_clients[i];
    LeaveCriticalSection(&g_sock_lock);

    for (int i = 0; i < SRV_MAX_CONN; i++)
        if (victims[i] != INVALID_SOCKET) shutdown(victims[i], SD_BOTH);
    if (ls != INVALID_SOCKET) {
        shutdown(ls, SD_BOTH);
        closesocket(ls);
    }

    if (g_thread) {
        WaitForSingleObject(g_thread, 10000);
        CloseHandle(g_thread);
        g_thread = NULL;
    }

    for (int i = 0; i < 200; i++) {
        int active;
        EnterCriticalSection(&g_sock_lock);
        active = g_active_conns;
        LeaveCriticalSection(&g_sock_lock);
        if (active <= 0) break;
        Sleep(50);
    }

    EnterCriticalSection(&g_sock_lock);
    for (int i = 0; i < SRV_MAX_CONN; i++) { g_clients[i] = INVALID_SOCKET; }
    g_running = 0;
    LeaveCriticalSection(&g_sock_lock);

    if (g_wsa_ready) {
        WSACleanup();
        g_wsa_ready = 0;
    }
}

int IngestApiRunning(void) {
    return g_running ? 1 : 0;
}
