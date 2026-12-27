#define _CRT_SECURE_NO_WARNINGS
/* winsock2.h 必须先于 windows.h（db.h 会引入 windows.h） */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>

#include "voice_identity_api.h"
#include "db.h"
#include "ai.h"
#include "vision_ai.h"
#include "agent_api.h"
#include "cJSON.h"
#include "origin_guard.h"
#include "net_deadline.h"
#include "net_listen.h"
#ifdef XIZHAO_OHOS
#include "xz_voice.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <wchar.h>

/*
 * 犀照·闻简声纹与多模态身份候选后端
 *
 * 真实能力：
 *   POST /voice/enroll    -> scripts/voice_analyze.py enroll 计算声纹 embedding 并入库
 *   POST /voice/analyze   -> VAD + MFCC + 层次聚类做说话人分离；C 侧最多 20 段调 AiAsr
 *                            （豆包）合成带说话人的转写
 *   POST /identity/analyze-> 声纹候选 + FaceServiceCall 人脸原文 + VisionAnalyze(face)
 *                            描述，按 0.6/0.3/0.1 的可得项归一融合
 *   GET  /voice/profiles、/voice/analyses、/ping
 *
 * 线程模型：接收线程串行处理连接；所有 SQLite 访问由 g_db_lock 串行化；
 * Python 子进程、ASR/人脸/视觉网络调用期间不持有任何锁。
 *
 * 合规约束：相似度只输出“候选/相似度，需人工确认”，绝不输出同一性结论。
 * 请求体上限 32MB；Python 调用走临时文件 + 120s 超时；临时文件用后删除。
 */

#define VOICE_DEFAULT_PORT       8768
#define VOICE_MAX_BODY           (32ULL * 1024ULL * 1024ULL) /* 32MB */
#define VOICE_MAX_HEADER         (64 * 1024)
#define VOICE_RECV_TIMEOUT_MS    30000
#define VOICE_PY_TIMEOUT_MS      120000
#define VOICE_PY_OUT_CAP         (256 * 1024 * 1024)
#define VOICE_MAX_ASR_SEGMENTS   20
#define VOICE_MAX_FRAMES         8
#define VOICE_W_VOICE            0.6
#define VOICE_W_FACE             0.3
#define VOICE_W_VISION           0.1

#ifndef SRV_MAX_CONN
#define SRV_MAX_CONN 32
#endif
static SOCKET         g_listen      = INVALID_SOCKET;
static SOCKET         g_clients[SRV_MAX_CONN];          /* 活动连接槽位，供 Stop 打断 */
static HANDLE         g_client_threads[SRV_MAX_CONN];
static int            g_active_conns = 0;
static HANDLE         g_thread      = NULL;
static DWORD          g_thread_id   = 0;
static volatile LONG  g_stop        = 0;
static volatile LONG  g_running     = 0;
static int            g_wsa_ready   = 0;
static int            g_locks_ready = 0;
static CRITICAL_SECTION g_sock_lock;
static CRITICAL_SECTION g_db_lock;

/* ---- 通用小工具 ---------------------------------------------------------- */

static void CopyS(char* d, int cap, const char* s) {
    if (!d || cap <= 0) return;
    _snprintf(d, (size_t)cap, "%s", s ? s : "");
    d[cap - 1] = 0;
}

static void SetErr2(char* err, int ecap, const char* fmt, ...) {
    if (!err || ecap <= 0) return;
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf(err, (size_t)ecap, fmt, ap);
    err[ecap - 1] = 0;
    va_end(ap);
}

static const char* HttpReason(int status) {
    switch (status) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 411: return "Length Required";
    case 413: return "Payload Too Large";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 503: return "Service Unavailable";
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
    char hdr[768];
    int hn = _snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %d\r\n"
        "Access-Control-Allow-Origin: https://app.local\r\n"
        "Access-Control-Allow-Methods: GET,POST,OPTIONS\r\n"
        "Access-Control-Allow-Headers: Content-Type, X-Sync-Token\r\n"
        "Connection: close\r\n"
        "\r\n",
        status, HttpReason(status), ctype ? ctype : "text/plain", blen);
    if (hn < 0 || hn >= (int)sizeof(hdr)) hn = (int)sizeof(hdr) - 1;
    SendAll(s, hdr, hn);
    if (blen > 0) SendAll(s, body, blen);
}

static void ReplyMsg(SOCKET s, int status, const char* msg) {
    cJSON* o = cJSON_CreateObject();
    char* text = NULL;
    if (o) {
        cJSON_AddBoolToObject(o, "ok", 0);
        cJSON_AddStringToObject(o, "message", msg && msg[0] ? msg : "请求失败");
        text = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
    }
    SendHttp(s, status, "application/json; charset=utf-8",
             text ? text : "{\"ok\":false,\"message\":\"请求失败\"}");
    free(text);
}

static void SendJsonTake(SOCKET s, int status, cJSON* obj) {
    char* text = obj ? cJSON_PrintUnformatted(obj) : NULL;
    SendHttp(s, status, "application/json; charset=utf-8",
             text ? text : "{\"ok\":false,\"message\":\"内存不足\"}");
    free(text);
    if (obj) cJSON_Delete(obj);
}

/* ---- 连接与 HTTP 报文 ---------------------------------------------------- */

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
        if (c->len >= VOICE_MAX_HEADER) return -1;
        int want = c->len + 4096;
        if (want > VOICE_MAX_HEADER + 1) want = VOICE_MAX_HEADER + 1;
        if (!ConnGrow(c, want)) return 0;
        int n = NdRecv(c->s, c->buf + c->len, c->cap - c->len, deadline);
        if (n <= 0) {
            if (NdNow() >= deadline) c->timed_out = 1;
            return 0;
        }
        c->len += n;
    }
}

/* 读取请求体：totalMs 总时长上限；idleMs 无新字节进展上限（<=0 不启用） */
static int ReadBodyLen(Conn* c, int clen, char** body, int totalMs, int idleMs) {
    int total = c->pos + clen + 1;
    if (!ConnGrow(c, total)) return 0;
    ULONGLONG deadline = NdNow() + (ULONGLONG)totalMs;
    ULONGLONG idleDeadline = idleMs > 0 ? NdNow() + (ULONGLONG)idleMs : deadline;
    while (c->len - c->pos < clen) {
        ULONGLONG dl = idleDeadline < deadline ? idleDeadline : deadline;
        int n = NdRecv(c->s, c->buf + c->len, c->cap - c->len, dl);
        if (n <= 0) {
            if (NdNow() >= dl) c->timed_out = 1;
            return 0;
        }
        c->len += n;
        if (idleMs > 0) idleDeadline = NdNow() + (ULONGLONG)idleMs;
    }
    c->buf[c->pos + clen] = 0;
    *body = c->buf + c->pos;
    return 1;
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

/* ---- 查询串 -------------------------------------------------------------- */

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

/* ---- JSON 取值 ----------------------------------------------------------- */

static const char* JStr(cJSON* obj, const char* key) {
    if (!obj) return "";
    cJSON* it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (it && cJSON_IsString(it) && it->valuestring) return it->valuestring;
    return "";
}

static double JNum(cJSON* obj, const char* key, double def) {
    if (!obj) return def;
    cJSON* it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!it) return def;
    double v;
    if (cJSON_IsNumber(it)) v = cJSON_GetNumberValue(it);
    else if (cJSON_IsString(it) && it->valuestring && it->valuestring[0]) v = atof(it->valuestring);
    else return def;
    if (!(v == v) || v > 1e15 || v < -1e15) return def;
    return v;
}

/* UTF-8 安全截断：最多 max_bytes 字节，但只在完整字符边界结束。 */
static void Utf8Snippet(const char* s, int max_bytes, char* out, int cap) {
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!s) return;
    int n = (int)strlen(s);
    int end = n > max_bytes ? max_bytes : n;
    while (end > 0 && end < n && (((unsigned char)s[end]) & 0xC0) == 0x80) end--;
    if (end >= cap) end = cap - 1;
    memcpy(out, s, (size_t)end);
    out[end] = 0;
}

/* ---- Base64 / SHA-256 ---------------------------------------------------- */

static int B64Val(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

/* 解码标准 base64；支持 data:*;base64, 前缀与空白字符。失败返回 NULL。 */
static unsigned char* B64Decode(const char* s, int n, size_t* outn) {
    if (outn) *outn = 0;
    if (!s || n <= 0) return NULL;
    int start = 0;
    for (int i = 0; i < n && i < 160; i++) {
        if (i + 7 <= n && _strnicmp(s + i, "base64,", 7) == 0) {
            start = i + 7;
            break;
        }
    }
    unsigned char* out = (unsigned char*)malloc((size_t)(n / 4 + 4) * 3 + 8);
    if (!out) return NULL;
    int val = 0, bits = -8;
    size_t j = 0;
    for (int i = start; i < n; i++) {
        char c = s[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        if (c == '=') break;
        int d = B64Val(c);
        if (d < 0) { free(out); return NULL; }
        val = (val << 6) | d;
        bits += 6;
        if (bits >= 0) {
            out[j++] = (unsigned char)((val >> bits) & 0xFF);
            bits -= 8;
        }
    }
    if (j == 0) { free(out); return NULL; }
    out[j] = 0;
    if (outn) *outn = j;
    return out;
}

/* 对任意二进制做 SHA-256，输出 64 位十六进制。 */
static void Sha256Bytes(const unsigned char* d, size_t n, char out[65]) {
    static const char* hx = "0123456789abcdef";
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE h = NULL;
    UCHAR hash[32];
    int ok = 0;
    out[0] = 0;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) != 0)
        return;
    if (BCryptCreateHash(alg, &h, NULL, 0, NULL, 0, 0) != 0) {
        BCryptCloseAlgorithmProvider(alg, 0);
        return;
    }
    {
        size_t off = 0;
        while (off < n) {
            ULONG chunk = (ULONG)((n - off > (size_t)0x40000000) ? (size_t)0x40000000 : (n - off));
            if (BCryptHashData(h, (PUCHAR)(d + off), chunk, 0) != 0) break;
            off += chunk;
        }
        if (off >= n && BCryptFinishHash(h, hash, 32, 0) == 0) {
            for (int i = 0; i < 32; i++) {
                out[i * 2] = hx[hash[i] >> 4];
                out[i * 2 + 1] = hx[hash[i] & 15];
            }
            out[64] = 0;
            ok = 1;
        }
    }
    if (!ok) out[0] = 0;
    BCryptDestroyHash(h);
    BCryptCloseAlgorithmProvider(alg, 0);
}

/* ---- 临时文件 ------------------------------------------------------------ */

static int VoiceTempDir(wchar_t* out, int cap) {
    if (!out || cap <= 0) return 0;
    if (g_dataDir[0]) {
        _snwprintf(out, (size_t)cap, L"%s\\voice_tmp", g_dataDir);
    } else {
        wchar_t base[MAX_PATH] = {0};
        DWORD n = GetTempPathW(MAX_PATH, base);
        if (n == 0 || n >= (DWORD)MAX_PATH) return 0;
        _snwprintf(out, (size_t)cap, L"%sxizhao_voice", base);
    }
    out[cap - 1] = 0;
    CreateDirectoryW(out, NULL);
    return GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES ? 1 : 0;
}

/* 生成唯一临时文件名（GetTempFileNameW 会创建空文件）。 */
static int MakeTempPath(const wchar_t* dir, const wchar_t* prefix, wchar_t* out, int cap) {
    out[0] = 0;
    UINT u = GetTempFileNameW(dir, prefix, 0, out);
    out[cap - 1] = 0;
    return u != 0;
}

static int WriteAllW(const wchar_t* path, const void* data, size_t n) {
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    const char* p = (const char*)data;
    size_t off = 0;
    int ok = 1;
    while (off < n) {
        DWORD want = (DWORD)((n - off > (size_t)0x40000000) ? (size_t)0x40000000 : (n - off));
        DWORD got = 0;
        if (!WriteFile(f, p + off, want, &got, NULL) || got == 0) { ok = 0; break; }
        off += got;
    }
    CloseHandle(f);
    return ok;
}

/* 读取整个文件（UTF-8/文本或二进制），追加结尾 0。失败返回 NULL。 */
static char* ReadAllW(const wchar_t* path, size_t* outLen) {
    if (outLen) *outLen = 0;
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return NULL;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(f, &sz) || sz.QuadPart < 0 ||
        sz.QuadPart > (LONGLONG)VOICE_PY_OUT_CAP) {
        CloseHandle(f);
        return NULL;
    }
    size_t n = (size_t)sz.QuadPart;
    char* buf = (char*)malloc(n + 1);
    if (!buf) { CloseHandle(f); return NULL; }
    size_t off = 0;
    while (off < n) {
        DWORD want = (DWORD)((n - off > (size_t)0x40000000) ? (size_t)0x40000000 : (n - off));
        DWORD got = 0;
        if (!ReadFile(f, buf + off, want, &got, NULL) || got == 0) break;
        off += got;
    }
    CloseHandle(f);
    buf[off] = 0;
    if (outLen) *outLen = off;
    return buf;
}

static void DeleteFileQuiet(const wchar_t* path) {
    if (path && path[0]) DeleteFileW(path);
}

/* ---- Python 调用 --------------------------------------------------------- */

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

static int VoiceScriptPath(wchar_t* out, int cap) {
    wchar_t exe[MAX_PATH] = {0};
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    wchar_t* slash = wcsrchr(exe, L'\\');
    if (slash) slash[1] = 0;
    _snwprintf(out, (size_t)cap, L"%sscripts\\voice_analyze.py", exe);
    out[cap - 1] = 0;
    if (GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES) return 1;
    {
        const wchar_t* fallback = L"E:\\yixiang\\c_app\\scripts\\voice_analyze.py";
        int n = 0;
        while (fallback[n] && n < cap - 1) { out[n] = fallback[n]; n++; }
        out[n] = 0;
        return GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES ? 1 : 0;
    }
}

/*
 * 运行 python scripts/voice_analyze.py <mode> <wav> [profiles_json]。
 * 子进程 stdout/stderr 重定向到临时文件（避免超长命令行与管道死锁），
 * 120 秒超时后 TerminateProcess。成功启动返回 1，*outJson 为 stdout 内容
 * （可能为空，失败时为空字符串）；未找到 Python 返回 0 并写 err。
 */
static int RunVoicePy(const wchar_t* mode, const wchar_t* wavPath,
                      const wchar_t* profPath, char** outJson,
                      char* err, int ecap) {
    *outJson = NULL;
    if (err && ecap > 0) err[0] = 0;

#ifdef XIZHAO_OHOS
    /* 鸿蒙端无 Python：直接调用原生 C 实现（等价 scripts/voice_analyze.py） */
    {
        char* modeU8 = W2U8_Alloc(mode);
        char* wavU8 = W2U8_Alloc(wavPath);
        char* profU8 = profPath ? W2U8_Alloc(profPath) : NULL;
        char* js;
        if (!modeU8 || !wavU8 || (profPath && !profU8)) {
            free(modeU8);
            free(wavU8);
            free(profU8);
            SetErr2(err, ecap, "路径编码失败");
            return 0;
        }
        js = XzVoiceRunJson(modeU8, wavU8, profU8);
        free(modeU8);
        free(wavU8);
        free(profU8);
        if (!js) {
            SetErr2(err, ecap, "原生声纹分析失败");
            return 0;
        }
        *outJson = js;
        return 1;
    }
#else
    wchar_t script[MAX_PATH * 2] = {0};
    if (!VoiceScriptPath(script, (int)(sizeof(script) / sizeof(script[0])))) {
        SetErr2(err, ecap, "未找到 scripts/voice_analyze.py");
        return 0;
    }
    wchar_t dir[MAX_PATH] = {0};
    if (!VoiceTempDir(dir, MAX_PATH)) {
        SetErr2(err, ecap, "无法创建 Python 临时目录");
        return 0;
    }
    wchar_t outPath[MAX_PATH] = {0}, errPath[MAX_PATH] = {0};
    if (!MakeTempPath(dir, L"vpo", outPath, MAX_PATH) ||
        !MakeTempPath(dir, L"vpe", errPath, MAX_PATH)) {
        SetErr2(err, ecap, "无法创建 Python 输出临时文件");
        return 0;
    }

    wchar_t qScript[MAX_PATH * 4 + 16], qWav[MAX_PATH * 4 + 16];
    wchar_t qProf[MAX_PATH * 4 + 16];
    QuoteArgW(script, qScript, (int)(sizeof(qScript) / sizeof(qScript[0])));
    QuoteArgW(wavPath, qWav, (int)(sizeof(qWav) / sizeof(qWav[0])));
    qProf[0] = 0;
    if (profPath)
        QuoteArgW(profPath, qProf, (int)(sizeof(qProf) / sizeof(qProf[0])));

    const wchar_t* exes[] = { L"python", L"python3" };
    int started = 0;
    PROCESS_INFORMATION pi;
    HANDLE outR = NULL, outW = NULL, errR = NULL, errW = NULL, nulIn = NULL;
    memset(&pi, 0, sizeof(pi));

    for (int e = 0; e < 2 && !started; e++) {
        wchar_t cmd[16384];
        if (profPath && profPath[0])
            _snwprintf(cmd, sizeof(cmd) / sizeof(cmd[0]), L"%s %s %s %s %s",
                       exes[e], qScript, mode, qWav, qProf);
        else
            _snwprintf(cmd, sizeof(cmd) / sizeof(cmd[0]), L"%s %s %s %s",
                       exes[e], qScript, mode, qWav);
        cmd[(sizeof(cmd) / sizeof(cmd[0])) - 1] = 0;

        SECURITY_ATTRIBUTES sa;
        memset(&sa, 0, sizeof(sa));
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;

        outW = CreateFileW(outPath, GENERIC_WRITE | GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        errW = CreateFileW(errPath, GENERIC_WRITE | GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (outW == INVALID_HANDLE_VALUE || errW == INVALID_HANDLE_VALUE) {
            if (outW != INVALID_HANDLE_VALUE) CloseHandle(outW);
            if (errW != INVALID_HANDLE_VALUE) CloseHandle(errW);
            outW = errW = NULL;
            break;
        }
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

        if (CreateProcessW(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW,
                           NULL, NULL, &si, &pi)) {
            started = 1;
        } else {
            if (nulIn && nulIn != INVALID_HANDLE_VALUE) CloseHandle(nulIn);
            nulIn = NULL;
            CloseHandle(outW); CloseHandle(errW);
            outW = errW = NULL;
        }
    }

    if (!started) {
        DeleteFileQuiet(outPath);
        DeleteFileQuiet(errPath);
        SetErr2(err, ecap, "未找到 python（PATH 中不可用）");
        return 0;
    }

    if (nulIn && nulIn != INVALID_HANDLE_VALUE) CloseHandle(nulIn);
    CloseHandle(outW);
    CloseHandle(errW);

    DWORD start = GetTickCount();
    int timed_out = 0;
    for (;;) {
        DWORD wr = WaitForSingleObject(pi.hProcess, 50);
        if (wr == WAIT_OBJECT_0) break;
        if (GetTickCount() - start > VOICE_PY_TIMEOUT_MS) {
            timed_out = 1;
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 5000);
            break;
        }
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    char* obuf = ReadAllW(outPath, NULL);
    char* ebuf = ReadAllW(errPath, NULL);
    DeleteFileQuiet(outPath);
    DeleteFileQuiet(errPath);

    if (timed_out) {
        free(obuf);
        free(ebuf);
        *outJson = _strdup("");
        SetErr2(err, ecap, "Python 声纹分析执行超时（120 秒）");
        return 1;
    }
    if (!obuf) obuf = _strdup("");
    if (!ebuf) ebuf = _strdup("");
    *outJson = obuf;
    if ((!obuf || !obuf[0]) && ebuf && ebuf[0]) {
        char snip[900];
        Utf8Snippet(ebuf, 800, snip, (int)sizeof(snip));
        SetErr2(err, ecap, "Python 无输出：%s", snip);
    }
    free(ebuf);
    return 1;
#endif /* XIZHAO_OHOS */
}

/* ---- 数据库辅助 ---------------------------------------------------------- */

static void EnsureTables(void) {
    if (!g_db) return;
    /* persons 由 db.c 创建，这里兜底，结构保持一致 */
    DbRun("CREATE TABLE IF NOT EXISTS persons("
          "id TEXT PRIMARY KEY, name TEXT, gender TEXT, id_no TEXT, tags TEXT, created_at TEXT)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS voice_profiles("
          "id TEXT PRIMARY KEY, person_id TEXT, name TEXT, case_id TEXT, "
          "embedding_json TEXT, source_sha256 TEXT, consent INTEGER DEFAULT 0, created_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_voice_profiles_person ON voice_profiles(person_id)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_voice_profiles_case ON voice_profiles(case_id)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS voice_analyses("
          "id TEXT PRIMARY KEY, case_id TEXT, media_id TEXT, audio_sha256 TEXT, "
          "result_json TEXT, created_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_voice_analyses_case ON voice_analyses(case_id)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS identity_hypotheses("
          "id TEXT PRIMARY KEY, case_id TEXT, person_id TEXT, score REAL, "
          "details_json TEXT, created_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_identity_case ON identity_hypotheses(case_id)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS app_settings(k TEXT PRIMARY KEY, v TEXT)", NULL, 0);
}

static char* Q1(const char* sql, const char* p) {
    const char* ps[1] = { p ? p : "" };
    return DbScalar(sql, ps, 1);
}

static char* ResolveCase(const char* case_id) {
    if (case_id && case_id[0]) {
        char* id = Q1("SELECT id FROM cases WHERE id=? LIMIT 1", case_id);
        if (id && id[0]) return id;
        free(id);
        id = Q1("SELECT id FROM cases WHERE case_no=? ORDER BY created_at DESC LIMIT 1", case_id);
        if (id && id[0]) return id;
        free(id);
    }
    return NULL;
}

static const char* Txt(sqlite3_stmt* st, int i) {
    const unsigned char* t = S.column_text(st, i);
    return t ? (const char*)t : "";
}

/* 令牌校验：回环免令牌；非回环必须提供正确 X-Sync-Token；-1 表示数据库未就绪。 */
static int CheckToken(const char* hdr, int loopback) {
    if (!g_db) return -1;
    return SyncTokenCheck(hdr, loopback) ? 1 : 0;
}

/* 调用前需持有 g_db_lock */
static int VisionConfiguredLocked(void) {
    char base[1024] = {0}, key[1024] = {0};
    if (!AiGetSetting("vision_base", base, (int)sizeof(base)) || !base[0]) return 0;
    if (!AiGetSecret("vision_key", key, (int)sizeof(key)) || !key[0]) return 0;
    return 1;
}

/* 调用前需持有 g_db_lock */
static int FaceConfiguredLocked(void) {
    char base[1024] = {0}, key[1024] = {0};
    if (!AiGetSetting("face_base", base, (int)sizeof(base)) || !base[0]) return 0;
    if (!AiGetSecret("face_key", key, (int)sizeof(key)) || !key[0]) return 0;
    return 1;
}

/* 取该案件可用档案：本案档案 + 全局（case_id 为空）档案。调用前需持锁。 */
static cJSON* BuildProfilesLocked(const char* caseid) {
    cJSON* arr = cJSON_CreateArray();
    if (!arr) return NULL;
    sqlite3_stmt* st = NULL;
    int rc;
    if (caseid && caseid[0]) {
        rc = S.prepare_v2(g_db,
            "SELECT id,COALESCE(person_id,''),COALESCE(name,''),COALESCE(embedding_json,'') "
            "FROM voice_profiles WHERE (case_id=? OR COALESCE(case_id,'')='') "
            "ORDER BY created_at DESC LIMIT 1000", -1, &st, NULL);
        if (rc == SQLITE_OK) S.bind_text(st, 1, caseid, -1, SQLITE_TRANSIENT);
    } else {
        rc = S.prepare_v2(g_db,
            "SELECT id,COALESCE(person_id,''),COALESCE(name,''),COALESCE(embedding_json,'') "
            "FROM voice_profiles ORDER BY created_at DESC LIMIT 1000", -1, &st, NULL);
    }
    if (rc != SQLITE_OK) return arr;
    while (S.step(st) == SQLITE_ROW) {
        const char* emb_s = Txt(st, 3);
        cJSON* emb = emb_s[0] ? cJSON_Parse(emb_s) : NULL;
        if (!emb || !cJSON_IsArray(emb) || cJSON_GetArraySize(emb) <= 0) {
            if (emb) cJSON_Delete(emb);
            continue;
        }
        cJSON* p = cJSON_CreateObject();
        if (!p) { cJSON_Delete(emb); continue; }
        cJSON_AddStringToObject(p, "id", Txt(st, 0));
        cJSON_AddStringToObject(p, "person_id", Txt(st, 1));
        cJSON_AddStringToObject(p, "name", Txt(st, 2));
        cJSON_AddItemToObject(p, "embedding", emb);
        cJSON_AddItemToArray(arr, p);
    }
    S.finalize(st);
    return arr;
}

/* 声纹相似度候选分级（只描述相似程度，不做同一性判断）。 */
static const char* SimLevel(double sim) {
    if (sim >= 0.80) return "高相似候选（需人工确认）";
    if (sim >= 0.65) return "需人工复核";
    return "低相似";
}

/* ---- 动态字符串 ---------------------------------------------------------- */

typedef struct {
    char* p;
    int   len;
    int   cap;
    int   max;
} StrBuf;

static void StrInit(StrBuf* b, int cap, int max) {
    b->p = (char*)malloc((size_t)cap);
    b->len = 0;
    b->cap = cap > 0 ? cap : 1024;
    b->max = max > 0 ? max : 1024 * 1024;
    if (b->p) b->p[0] = 0;
}

static void StrAppend(StrBuf* b, const char* fmt, ...) {
    if (!b || !b->p || b->len >= b->max) return;
    va_list ap;
    va_start(ap, fmt);
    int room = b->cap - b->len;
    int n = _vsnprintf(b->p + b->len, (size_t)room, fmt, ap);
    va_end(ap);
    if (n < 0) { b->p[b->len] = 0; return; }
    b->len += n;
    if (b->len >= b->cap) b->len = b->cap - 1;
    b->p[b->len] = 0;
    if (b->len > b->max) { b->len = b->max; b->p[b->len] = 0; }
}

static void StrFree(StrBuf* b) {
    free(b->p);
    b->p = NULL;
}

/* ---- 声纹分析流水线 ------------------------------------------------------ */

/*
 * 写临时 WAV，导出档案摘要，调用 Python analyze，返回其 JSON 对象。
 * 不持有数据库锁。成功返回 1；*out 为 cJSON 对象（调用方释放）。
 */
static int RunVoicePipeline(const char* caseid, const unsigned char* audio,
                            size_t alen, cJSON** out, char* err, int ecap) {
    *out = NULL;
    wchar_t dir[MAX_PATH] = {0};
    if (!VoiceTempDir(dir, MAX_PATH)) {
        SetErr2(err, ecap, "无法创建声纹临时目录");
        return 0;
    }
    wchar_t wavPath[MAX_PATH] = {0}, profPath[MAX_PATH] = {0};
    if (!MakeTempPath(dir, L"vwv", wavPath, MAX_PATH)) {
        SetErr2(err, ecap, "无法创建临时 WAV");
        return 0;
    }
    if (!WriteAllW(wavPath, audio, alen)) {
        DeleteFileQuiet(wavPath);
        SetErr2(err, ecap, "写入临时 WAV 失败");
        return 0;
    }

    /* 档案摘要：仅在取数据库时短暂持锁 */
    cJSON* profs = NULL;
    char* profJson = NULL;
    DbLock();
    if (g_db) {
        EnsureTables();
        profs = BuildProfilesLocked(caseid);
    }
    DbUnlock();
    if (!profs) profs = cJSON_CreateArray();
    if (!profs) {
        DeleteFileQuiet(wavPath);
        SetErr2(err, ecap, "内存不足");
        return 0;
    }
    profJson = cJSON_PrintUnformatted(profs);
    cJSON_Delete(profs);
    if (!profJson) {
        DeleteFileQuiet(wavPath);
        SetErr2(err, ecap, "内存不足");
        return 0;
    }
    if (!MakeTempPath(dir, L"vpr", profPath, MAX_PATH) ||
        !WriteAllW(profPath, profJson, strlen(profJson))) {
        free(profJson);
        DeleteFileQuiet(wavPath);
        SetErr2(err, ecap, "写入档案摘要临时文件失败");
        return 0;
    }
    free(profJson);

    char* pyOut = NULL;
    char pyErr[900] = {0};
    int launched = RunVoicePy(L"analyze", wavPath, profPath, &pyOut, pyErr, (int)sizeof(pyErr));
    DeleteFileQuiet(wavPath);
    DeleteFileQuiet(profPath);

    if (!launched) {
        free(pyOut);
        SetErr2(err, ecap, "%s", pyErr[0] ? pyErr : "Python 调用失败");
        return 0;
    }
    if (!pyOut || !pyOut[0]) {
        free(pyOut);
        SetErr2(err, ecap, "%s", pyErr[0] ? pyErr : "声纹脚本无输出");
        return 0;
    }
    cJSON* root = cJSON_Parse(pyOut);
    size_t outLen = strlen(pyOut);
    free(pyOut);
    if (!root) {
        SetErr2(err, ecap, "声纹脚本输出不是有效 JSON");
        return 0;
    }
    (void)outLen;
    cJSON* okIt = cJSON_GetObjectItemCaseSensitive(root, "ok");
    if (!cJSON_IsTrue(okIt)) {
        const char* e = JStr(root, "error");
        SetErr2(err, ecap, "声纹分析失败：%s", e[0] ? e : "未知错误");
        cJSON_Delete(root);
        return 0;
    }
    *out = root;
    return 1;
}

/* 对 Python 返回的 matches 增补分级说明。 */
static void AnnotateMatches(cJSON* root) {
    cJSON* matches = cJSON_GetObjectItemCaseSensitive(root, "matches");
    if (!matches || !cJSON_IsArray(matches)) return;
    int n = cJSON_GetArraySize(matches);
    for (int i = 0; i < n; i++) {
        cJSON* m = cJSON_GetArrayItem(matches, i);
        if (!m || !cJSON_IsObject(m)) continue;
        double sim = JNum(m, "similarity", -1.0);
        if (sim < 0) continue;
        cJSON_AddStringToObject(m, "level", SimLevel(sim));
        cJSON_AddStringToObject(m, "note",
            "仅为声纹相似度候选，需人工确认；不能作为同一性鉴定结论。");
    }
}

/* ---- POST /voice/enroll -------------------------------------------------- */

static void HandleEnroll(SOCKET cs, const char* body, int blen) {
    cJSON* root = NULL;
    unsigned char* audio = NULL;
    size_t alen = 0;
    cJSON* emb = NULL;
    char* embJson = NULL;
    char* caseid = NULL;
    char msg[512] = {0};
    char pid[64] = {0};
    char vpid[64] = {0};
    char created[32] = {0};
    char sha[65] = {0};
    char person_name[256] = {0};
    const char* case_in = "";
    const char* person_in = "";
    const char* name = "";
    int ok = 0;
    int http = 500;

    root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }

    {
        cJSON* consent = cJSON_GetObjectItemCaseSensitive(root, "consent");
        if (!consent || !cJSON_IsTrue(consent)) {
            ReplyMsg(cs, 403, "必须明确同意（consent=true）才能录入选声纹");
            cJSON_Delete(root);
            return;
        }
    }
    case_in   = JStr(root, "case_id");
    person_in = JStr(root, "person_id");
    name      = JStr(root, "name");
    {
        const char* b64 = JStr(root, "audio");
        if (!b64[0]) {
            http = 400;
            CopyS(msg, sizeof(msg), "缺少 audio（WAV base64）");
            goto fail;
        }
        audio = B64Decode(b64, (int)strlen(b64), &alen);
        if (!audio || alen < 100) {
            http = 400;
            CopyS(msg, sizeof(msg), "audio base64 解码失败或内容为空");
            goto fail;
        }
        Sha256Bytes(audio, alen, sha);
    }

    /* 人员与案件（短锁） */
    DbLock();
    if (!g_db) {
        CopyS(msg, sizeof(msg), "数据库未就绪");
        DbUnlock();
        goto fail;
    }
    EnsureTables();

    if (case_in[0]) {
        caseid = ResolveCase(case_in);
        if (!caseid || !caseid[0]) {
            free(caseid);
            caseid = _strdup(case_in);
        }
    } else {
        caseid = _strdup("");
    }
    if (!caseid) {
        CopyS(msg, sizeof(msg), "内存不足");
        DbUnlock();
        goto fail;
    }

    if (person_in[0]) {
        CopyS(pid, sizeof(pid), person_in);
        {
            char* pn = Q1("SELECT name FROM persons WHERE id=? LIMIT 1", pid);
            if (pn && pn[0]) {
                CopyS(person_name, sizeof(person_name), pn);
            } else {
                if (!name[0]) {
                    free(pn);
                    http = 400;
                    CopyS(msg, sizeof(msg), "人员不存在时 name 必填");
                    DbUnlock();
                    goto fail;
                }
                CopyS(person_name, sizeof(person_name), name);
                NowStr(created, sizeof(created));
                {
                    const char* ps[6] = { pid, person_name, "", "", "", created };
                    if (!DbRun("INSERT INTO persons(id,name,gender,id_no,tags,created_at) "
                               "VALUES(?,?,?,?,?,?)", ps, 6)) {
                        free(pn);
                        CopyS(msg, sizeof(msg), "人员入库失败");
                        DbUnlock();
                        goto fail;
                    }
                }
            }
            free(pn);
        }
    } else {
        if (!name[0]) {
            http = 400;
            CopyS(msg, sizeof(msg), "name 必填");
            DbUnlock();
            goto fail;
        }
        NewId("p", pid, sizeof(pid));
        CopyS(person_name, sizeof(person_name), name);
        NowStr(created, sizeof(created));
        {
            const char* ps[6] = { pid, person_name, "", "", "", created };
            if (!DbRun("INSERT INTO persons(id,name,gender,id_no,tags,created_at) "
                       "VALUES(?,?,?,?,?,?)", ps, 6)) {
                CopyS(msg, sizeof(msg), "人员入库失败");
                DbUnlock();
                goto fail;
            }
        }
    }
    DbUnlock();

    /* Python 计算 embedding（不持锁） */
    {
        wchar_t dir[MAX_PATH] = {0}, wavPath[MAX_PATH] = {0};
        char* pyOut = NULL;
        char pyErr[900] = {0};
        int launched;
        if (!VoiceTempDir(dir, MAX_PATH) || !MakeTempPath(dir, L"vew", wavPath, MAX_PATH) ||
            !WriteAllW(wavPath, audio, alen)) {
            DeleteFileQuiet(wavPath);
            CopyS(msg, sizeof(msg), "无法写入临时 WAV");
            goto fail;
        }
        launched = RunVoicePy(L"enroll", wavPath, NULL, &pyOut, pyErr, (int)sizeof(pyErr));
        DeleteFileQuiet(wavPath);
        if (!launched || !pyOut || !pyOut[0]) {
            free(pyOut);
            SetErr2(msg, sizeof(msg), "%s", pyErr[0] ? pyErr : "声纹注册脚本执行失败");
            goto fail;
        }
        {
            cJSON* pr = cJSON_Parse(pyOut);
            free(pyOut);
            if (!pr) {
                CopyS(msg, sizeof(msg), "声纹脚本输出不是有效 JSON");
                goto fail;
            }
            {
                cJSON* okIt = cJSON_GetObjectItemCaseSensitive(pr, "ok");
                if (!cJSON_IsTrue(okIt)) {
                    const char* e = JStr(pr, "error");
                    SetErr2(msg, sizeof(msg), "声纹注册失败：%s", e[0] ? e : "未知错误");
                    cJSON_Delete(pr);
                    goto fail;
                }
            }
            {
                cJSON* e2 = cJSON_GetObjectItemCaseSensitive(pr, "embedding");
                int n, good = 1;
                if (!e2 || !cJSON_IsArray(e2) || cJSON_GetArraySize(e2) <= 0) {
                    CopyS(msg, sizeof(msg), "声纹脚本未返回有效 embedding");
                    cJSON_Delete(pr);
                    goto fail;
                }
                n = cJSON_GetArraySize(e2);
                for (int i = 0; i < n; i++) {
                    cJSON* v = cJSON_GetArrayItem(e2, i);
                    if (!v || !cJSON_IsNumber(v)) { good = 0; break; }
                }
                if (!good) {
                    CopyS(msg, sizeof(msg), "embedding 含非数值元素");
                    cJSON_Delete(pr);
                    goto fail;
                }
                emb = cJSON_Duplicate(e2, 1);
            }
            cJSON_Delete(pr);
            if (!emb) {
                CopyS(msg, sizeof(msg), "内存不足");
                goto fail;
            }
            embJson = cJSON_PrintUnformatted(emb);
            if (!embJson) {
                CopyS(msg, sizeof(msg), "内存不足");
                goto fail;
            }
        }
    }

    /* 入库 + 审计（短锁） */
    DbLock();
    if (!g_db) {
        CopyS(msg, sizeof(msg), "数据库未就绪");
        DbUnlock();
        goto fail;
    }
    EnsureTables();
    NewId("vp", vpid, sizeof(vpid));
    NowStr(created, sizeof(created));
    {
        const char* ps[8] = { vpid, pid, person_name, caseid, embJson, sha, "1", created };
        if (!DbRun("INSERT INTO voice_profiles("
                   "id,person_id,name,case_id,embedding_json,source_sha256,consent,created_at) "
                   "VALUES(?,?,?,?,?,?,?,?)", ps, 8)) {
            CopyS(msg, sizeof(msg), "声纹档案入库失败");
            DbUnlock();
            goto fail;
        }
    }
    Audit("闻简", "VOICE_ENROLLED", "voice_profile", vpid,
          caseid && caseid[0] ? caseid : person_name);
    DbUnlock();

    {
        cJSON* resp = cJSON_CreateObject();
        cJSON* prof = cJSON_CreateObject();
        if (!resp || !prof) {
            if (resp) cJSON_Delete(resp);
            if (prof) cJSON_Delete(prof);
            CopyS(msg, sizeof(msg), "内存不足");
            goto fail;
        }
        cJSON_AddStringToObject(prof, "id", vpid);
        cJSON_AddStringToObject(prof, "person_id", pid);
        cJSON_AddStringToObject(prof, "name", person_name);
        cJSON_AddStringToObject(prof, "case_id", caseid ? caseid : "");
        cJSON_AddStringToObject(prof, "source_sha256", sha);
        cJSON_AddBoolToObject(prof, "consent", 1);
        cJSON_AddStringToObject(prof, "created_at", created);
        cJSON_AddNumberToObject(prof, "embedding_dim", (double)cJSON_GetArraySize(emb));
        {
            cJSON* embDup = cJSON_Duplicate(emb, 1);
            if (embDup) cJSON_AddItemToObject(prof, "embedding", embDup);
        }
        cJSON_AddBoolToObject(resp, "ok", 1);
        cJSON_AddItemToObject(resp, "profile", prof);
        cJSON_AddStringToObject(resp, "disclaimer",
            "声纹相似度仅为候选参考，需人工确认；不能作为同一性鉴定结论。");
        SendJsonTake(cs, 200, resp);
        ok = 1;
    }

fail:
    if (!ok) {
        if (http <= 0) http = 500;
        ReplyMsg(cs, http, msg[0] ? msg : "声纹注册失败");
    }
    free(audio);
    if (emb) cJSON_Delete(emb);
    free(embJson);
    free(caseid);
    cJSON_Delete(root);
}

/* ---- POST /voice/analyze & 身份分析共用 ---------------------------------- */

/* 把 matches 中的分级写入；返回匹配数量。 */
static int CountMatches(cJSON* root) {
    cJSON* m = cJSON_GetObjectItemCaseSensitive(root, "matches");
    return (m && cJSON_IsArray(m)) ? cJSON_GetArraySize(m) : 0;
}

/* 解析案件并返回审计用的实际案件 id；失败已回复响应。 */
static int ResolveCaseForHandler(SOCKET cs, const char* case_in, char** out_id) {
    char* id = NULL;
    *out_id = NULL;
    if (!case_in || !case_in[0]) {
        ReplyMsg(cs, 400, "缺少 case_id");
        return 0;
    }
    DbLock();
    if (!g_db) {
        DbUnlock();
        ReplyMsg(cs, 500, "数据库未就绪");
        return 0;
    }
    EnsureTables();
    id = ResolveCase(case_in);
    DbUnlock();
    if (!id || !id[0]) {
        free(id);
        ReplyMsg(cs, 404, "案件不存在");
        return 0;
    }
    *out_id = id;
    return 1;
}

/* 为每个 segment 调 AiAsr（最多 20 段），生成转写与入库摘要。 */
static void RunAsrAndBuildStored(cJSON* root, const char* media_id, const char* language,
                                 cJSON** outStored, char* transcript_text, int tcap) {
    cJSON* speakers = cJSON_GetObjectItemCaseSensitive(root, "speakers");
    cJSON* transcript = cJSON_CreateArray();
    cJSON* stored = cJSON_CreateObject();
    StrBuf tb;
    int used = 0;

    StrInit(&tb, 4096, 1024 * 1024);
    if (!transcript) transcript = cJSON_CreateArray();

    if (speakers && cJSON_IsArray(speakers) && transcript) {
        int ns = cJSON_GetArraySize(speakers);
        for (int si = 0; si < ns; si++) {
            cJSON* sp = cJSON_GetArrayItem(speakers, si);
            if (!sp || !cJSON_IsObject(sp)) continue;
            const char* spk = JStr(sp, "speaker");
            cJSON* segs = cJSON_GetObjectItemCaseSensitive(sp, "segments");
            if (!segs || !cJSON_IsArray(segs)) continue;
            int nseg = cJSON_GetArraySize(segs);
            for (int gi = 0; gi < nseg; gi++) {
                cJSON* seg = cJSON_GetArrayItem(segs, gi);
                if (!seg || !cJSON_IsObject(seg)) continue;
                const char* wav = JStr(seg, "wav");
                double start = JNum(seg, "start", 0);
                double end = JNum(seg, "end", 0);
                if (used < VOICE_MAX_ASR_SEGMENTS && wav[0]) {
                    char text[65536];
                    char aerr[512] = {0};
                    int okAsr = AiAsr(wav, text, (int)sizeof(text), aerr, (int)sizeof(aerr));
                    used++;
                    cJSON* t = cJSON_CreateObject();
                    cJSON_AddStringToObject(seg, "speaker", spk);
                    if (okAsr) {
                        cJSON_AddStringToObject(seg, "text", text);
                        if (t) {
                            cJSON_AddStringToObject(t, "speaker", spk);
                            cJSON_AddNumberToObject(t, "start", start);
                            cJSON_AddNumberToObject(t, "end", end);
                            cJSON_AddStringToObject(t, "text", text);
                            cJSON_AddBoolToObject(t, "ok", 1);
                        }
                        StrAppend(&tb, "%s [%.2f-%.2f]: %s\n", spk, start, end, text);
                    } else {
                        cJSON_AddStringToObject(seg, "asr_error",
                            aerr[0] ? aerr : "ASR 失败");
                        if (t) {
                            cJSON_AddStringToObject(t, "speaker", spk);
                            cJSON_AddNumberToObject(t, "start", start);
                            cJSON_AddNumberToObject(t, "end", end);
                            cJSON_AddStringToObject(t, "text", "");
                            cJSON_AddStringToObject(t, "error",
                                aerr[0] ? aerr : "ASR 失败");
                            cJSON_AddBoolToObject(t, "ok", 0);
                        }
                        StrAppend(&tb, "%s [%.2f-%.2f]: [ASR失败] %s\n",
                                  spk, start, end, aerr[0] ? aerr : "ASR 失败");
                    }
                    if (t) cJSON_AddItemToArray(transcript, t);
                } else if (wav[0]) {
                    cJSON_AddStringToObject(seg, "asr_skipped",
                        "超过 20 段转写上限，未调用 ASR");
                    used++;
                }
            }
        }
    }

    if (transcript_text && tcap > 0) {
        CopyS(transcript_text, tcap, tb.p ? tb.p : "");
    }
    StrFree(&tb);

    /* 入库摘要：不含 WAV base64，避免数据库膨胀 */
    cJSON_AddBoolToObject(stored, "ok", 1);
    cJSON_AddNumberToObject(stored, "duration", JNum(root, "duration", 0));
    cJSON_AddNumberToObject(stored, "sample_rate", JNum(root, "sample_rate", 0));
    cJSON_AddStringToObject(stored, "media_id", media_id ? media_id : "");
    cJSON_AddStringToObject(stored, "language", language ? language : "zh-CN");
    cJSON_AddStringToObject(stored, "disclaimer",
        "声纹相似度仅为候选参考，需人工确认；不能作为同一性鉴定结论。");
    cJSON_AddBoolToObject(stored, "segments_wav_omitted", 1);

    {
        cJSON* outSpk = cJSON_CreateArray();
        if (outSpk && speakers && cJSON_IsArray(speakers)) {
            int ns = cJSON_GetArraySize(speakers);
            for (int si = 0; si < ns; si++) {
                cJSON* sp = cJSON_GetArrayItem(speakers, si);
                if (!sp || !cJSON_IsObject(sp)) continue;
                cJSON* o = cJSON_CreateObject();
                if (!o) continue;
                cJSON_AddStringToObject(o, "speaker", JStr(sp, "speaker"));
                cJSON_AddNumberToObject(o, "windows", JNum(sp, "windows", 0));
                cJSON* segs = cJSON_GetObjectItemCaseSensitive(sp, "segments");
                cJSON* osg = cJSON_CreateArray();
                if (segs && cJSON_IsArray(segs) && osg) {
                    int nseg = cJSON_GetArraySize(segs);
                    for (int gi = 0; gi < nseg; gi++) {
                        cJSON* seg = cJSON_GetArrayItem(segs, gi);
                        if (!seg || !cJSON_IsObject(seg)) continue;
                        cJSON* os = cJSON_CreateObject();
                        if (!os) continue;
                        cJSON_AddNumberToObject(os, "start", JNum(seg, "start", 0));
                        cJSON_AddNumberToObject(os, "end", JNum(seg, "end", 0));
                        {
                            cJSON* t = cJSON_GetObjectItemCaseSensitive(seg, "text");
                            if (t && cJSON_IsString(t))
                                cJSON_AddStringToObject(os, "text", t->valuestring ? t->valuestring : "");
                        }
                        {
                            cJSON* e = cJSON_GetObjectItemCaseSensitive(seg, "asr_error");
                            if (e && cJSON_IsString(e))
                                cJSON_AddStringToObject(os, "asr_error", e->valuestring ? e->valuestring : "");
                        }
                        {
                            cJSON* sk = cJSON_GetObjectItemCaseSensitive(seg, "asr_skipped");
                            if (sk && cJSON_IsString(sk))
                                cJSON_AddStringToObject(os, "asr_skipped", sk->valuestring ? sk->valuestring : "");
                        }
                        cJSON_AddItemToArray(osg, os);
                    }
                }
                if (osg) cJSON_AddItemToObject(o, "segments", osg);
                cJSON_AddItemToArray(outSpk, o);
            }
        }
        if (outSpk) cJSON_AddItemToObject(stored, "speakers", outSpk);
    }
    {
        cJSON* m = cJSON_GetObjectItemCaseSensitive(root, "matches");
        cJSON* dup = m ? cJSON_Duplicate(m, 1) : NULL;
        if (dup) cJSON_AddItemToObject(stored, "matches", dup);
    }
    if (transcript) cJSON_AddItemToObject(stored, "transcript", transcript);
    cJSON_AddStringToObject(stored, "transcript_text", transcript_text ? transcript_text : "");
    *outStored = stored;
}

/* ---- POST /voice/analyze ------------------------------------------------- */

static void HandleVoiceAnalyze(SOCKET cs, const char* body, int blen) {
    cJSON* root = NULL;
    unsigned char* audio = NULL;
    size_t alen = 0;
    char* caseid = NULL;
    cJSON* result = NULL;
    cJSON* stored = NULL;
    char* storedJson = NULL;
    char msg[512] = {0};
    char sha[65] = {0};
    char analysis_id[64] = {0};
    char created[32] = {0};
    char* transcript_text = NULL;
    const char* media_id = "";
    const char* language = "";
    int ok = 0;

    root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }

    media_id = JStr(root, "media_id");
    language = JStr(root, "language");
    if (!language[0]) language = "zh-CN";

    if (!ResolveCaseForHandler(cs, JStr(root, "case_id"), &caseid)) {
        cJSON_Delete(root);
        return;
    }
    {
        const char* b64 = JStr(root, "audio");
        if (!b64[0]) { ReplyMsg(cs, 400, "缺少 audio（WAV base64）"); goto done; }
        audio = B64Decode(b64, (int)strlen(b64), &alen);
        if (!audio || alen < 100) {
            ReplyMsg(cs, 400, "audio base64 解码失败或内容为空");
            goto done;
        }
        Sha256Bytes(audio, alen, sha);
    }

    {
        char perr[900] = {0};
        if (!RunVoicePipeline(caseid, audio, alen, &result, perr, (int)sizeof(perr))) {
            ReplyMsg(cs, 500, perr[0] ? perr : "声纹分析失败");
            goto done;
        }
    }

    AnnotateMatches(result);

    /* ASR 与摘要（不持锁） */
    transcript_text = (char*)malloc(1024 * 1024);
    if (!transcript_text) { ReplyMsg(cs, 500, "内存不足"); goto done; }
    transcript_text[0] = 0;
    RunAsrAndBuildStored(result, media_id, language, &stored,
                         transcript_text, 1024 * 1024);
    if (!stored) {
        ReplyMsg(cs, 500, "内存不足");
        goto done;
    }
    storedJson = cJSON_PrintUnformatted(stored);
    if (!storedJson) {
        ReplyMsg(cs, 500, "内存不足");
        goto done;
    }

    NewId("va", analysis_id, sizeof(analysis_id));
    NowStr(created, sizeof(created));

    DbLock();
    if (!g_db) {
        DbUnlock();
        ReplyMsg(cs, 500, "数据库未就绪");
        goto done;
    }
    EnsureTables();
    {
        const char* ps[6] = { analysis_id, caseid, media_id, sha, storedJson, created };
        if (!DbRun("INSERT INTO voice_analyses("
                   "id,case_id,media_id,audio_sha256,result_json,created_at) "
                   "VALUES(?,?,?,?,?,?)", ps, 6)) {
            DbUnlock();
            ReplyMsg(cs, 500, "声纹分析结果入库失败");
            goto done;
        }
    }
    Audit("闻简", "VOICE_ANALYZED", "voice_analysis", analysis_id, caseid);
    DbUnlock();

    /* 事件推送（不持锁） */
    {
        cJSON* ev = cJSON_CreateObject();
        if (ev) {
            char* evj = NULL;
            cJSON_AddStringToObject(ev, "analysis_id", analysis_id);
            cJSON_AddStringToObject(ev, "case_id", caseid);
            cJSON_AddStringToObject(ev, "media_id", media_id);
            {
                cJSON* speakers = cJSON_GetObjectItemCaseSensitive(result, "speakers");
                cJSON_AddNumberToObject(ev, "speakers",
                    speakers && cJSON_IsArray(speakers) ? cJSON_GetArraySize(speakers) : 0);
            }
            cJSON_AddNumberToObject(ev, "matches", CountMatches(result));
            evj = cJSON_PrintUnformatted(ev);
            cJSON_Delete(ev);
            if (evj) {
                AgentApiPushEvent("voice.analyzed", evj);
                free(evj);
            }
        }
    }

    /* 响应：Python 结果 + 媒体/语言/转写/编号 */
    cJSON_AddStringToObject(result, "analysis_id", analysis_id);
    cJSON_AddStringToObject(result, "case_id", caseid);
    cJSON_AddStringToObject(result, "media_id", media_id);
    cJSON_AddStringToObject(result, "language", language);
    cJSON_AddStringToObject(result, "transcript_text", transcript_text);
    {
        cJSON* tr = cJSON_GetObjectItemCaseSensitive(stored, "transcript");
        cJSON* dup = tr ? cJSON_Duplicate(tr, 1) : NULL;
        if (dup) cJSON_AddItemToObject(result, "transcript", dup);
    }
    SendJsonTake(cs, 200, result);
    result = NULL;
    ok = 1;
    (void)ok;

done:
    free(transcript_text);
    free(audio);
    if (result) cJSON_Delete(result);
    if (stored) cJSON_Delete(stored);
    free(storedJson);
    free(caseid);
    cJSON_Delete(root);
}

/* ---- 人脸数值分提取 ------------------------------------------------------ */

static void NormKey(const char* k, char* out, int cap) {
    int j = 0;
    if (!out || cap <= 0) return;
    for (int i = 0; k && k[i] && j < cap - 1; i++) {
        char c = k[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
            out[j++] = c;
    }
    out[j] = 0;
}

static int KeyLooksScore(const char* norm) {
    return strstr(norm, "similar") || strstr(norm, "confidence") ||
           strstr(norm, "probability") || strstr(norm, "matchscore") ||
           strcmp(norm, "score") == 0 || strstr(norm, "match");
}

static void FindScoreRec(cJSON* j, int depth, double* best, char* bestKey, int kcap) {
    if (!j || depth > 6) return;
    if (cJSON_IsObject(j)) {
        for (cJSON* ch = j->child; ch; ch = ch->next) {
            char norm[96];
            NormKey(ch->string ? ch->string : "", norm, (int)sizeof(norm));
            if (KeyLooksScore(norm)) {
                double v = -1;
                int has = 0;
                if (cJSON_IsNumber(ch)) { v = cJSON_GetNumberValue(ch); has = 1; }
                else if (cJSON_IsString(ch) && ch->valuestring && ch->valuestring[0]) {
                    v = atof(ch->valuestring); has = 1;
                }
                if (has && v == v && v >= 0) {
                    if (v > 1.0 && v <= 100.0) v /= 100.0;  /* 百分制归一 */
                    if (v >= 0 && v <= 1.0 && v > *best) {
                        *best = v;
                        CopyS(bestKey, kcap, norm);
                    }
                }
            }
            FindScoreRec(ch, depth + 1, best, bestKey, kcap);
        }
    } else if (cJSON_IsArray(j)) {
        for (cJSON* ch = j->child; ch; ch = ch->next)
            FindScoreRec(ch, depth + 1, best, bestKey, kcap);
    }
}

static int FaceScoreFromText(const char* text, double* score, char* key, int kcap) {
    *score = -1;
    if (key && kcap > 0) key[0] = 0;
    if (!text || !text[0]) return 0;
    cJSON* rj = cJSON_Parse(text);
    if (!rj) return 0;
    double best = -1;
    char k[96] = {0};
    FindScoreRec(rj, 0, &best, k, (int)sizeof(k));
    cJSON_Delete(rj);
    if (best < 0) return 0;
    *score = best;
    if (key) CopyS(key, kcap, k);
    return 1;
}

static const char* SkipDataUrl(const char* s) {
    if (!s) return "";
    for (int i = 0; i < 160 && s[i]; i++) {
        if (_strnicmp(s + i, "base64,", 7) == 0) return s + i + 7;
    }
    return s;
}

/* ---- POST /identity/analyze ---------------------------------------------- */

static void HandleIdentity(SOCKET cs, const char* body, int blen) {
    cJSON* root = NULL;
    unsigned char* audio = NULL;
    size_t alen = 0;
    char* caseid = NULL;
    cJSON* voice = NULL;
    cJSON* frames = NULL;
    cJSON* faceResults = NULL;
    cJSON* visionResults = NULL;
    cJSON* stored = NULL;
    char* storedJson = NULL;
    char msg[512] = {0};
    char person_name[256] = {0};
    const char* person_id = "";
    const char* context = "";
    const char* reference = "";
    int face_configured = 0, vision_configured = 0;
    double voice_sim = -1.0;
    double face_score = -1.0;
    double vision_score = -1.0;
    char face_key[96] = {0};
    char voice_note[512] = {0};
    char face_note[512] = {0};
    char vision_note[512] = {0};
    char face_snippet[700] = {0};
    char vision_snippet[700] = {0};
    char idbuf[64] = {0};
    char created[32] = {0};

    root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }

    person_id = JStr(root, "person_id");
    context   = JStr(root, "context");
    reference = JStr(root, "compare_image");
    if (!reference[0]) reference = JStr(root, "reference_image");
    frames = cJSON_GetObjectItemCaseSensitive(root, "frames");

    if (!ResolveCaseForHandler(cs, JStr(root, "case_id"), &caseid)) {
        cJSON_Delete(root);
        return;
    }
    if (!person_id[0]) {
        ReplyMsg(cs, 400, "缺少 person_id");
        goto done;
    }
    {
        const char* b64 = JStr(root, "audio");
        int have_frames = (frames && cJSON_IsArray(frames) && cJSON_GetArraySize(frames) > 0);
        if (!b64[0] && !have_frames) {
            ReplyMsg(cs, 400, "缺少 audio 与 frames，无法形成候选");
            goto done;
        }
        if (b64[0]) {
            audio = B64Decode(b64, (int)strlen(b64), &alen);
            if (!audio || alen < 100) {
                ReplyMsg(cs, 400, "audio base64 解码失败或内容为空");
                goto done;
            }
        }
    }

    /* 人员名与服务配置（短锁） */
    DbLock();
    if (g_db) {
        EnsureTables();
        {
            char* pn = Q1("SELECT name FROM persons WHERE id=? LIMIT 1", person_id);
            if (pn && pn[0]) CopyS(person_name, sizeof(person_name), pn);
            free(pn);
        }
        face_configured = FaceConfiguredLocked();
        vision_configured = VisionConfiguredLocked();
    }
    DbUnlock();

    /* 声纹（不持锁） */
    if (audio && alen > 0) {
        char perr[900] = {0};
        if (RunVoicePipeline(caseid, audio, alen, &voice, perr, (int)sizeof(perr))) {
            AnnotateMatches(voice);
            cJSON* matches = cJSON_GetObjectItemCaseSensitive(voice, "matches");
            if (matches && cJSON_IsArray(matches)) {
                int n = cJSON_GetArraySize(matches);
                for (int i = 0; i < n; i++) {
                    cJSON* m = cJSON_GetArrayItem(matches, i);
                    if (!m || !cJSON_IsObject(m)) continue;
                    const char* mp = JStr(m, "person_id");
                    if (_stricmp(mp, person_id) == 0) {
                        double s = JNum(m, "similarity", -1);
                        if (s > voice_sim) {
                            voice_sim = s;
                            _snprintf(voice_note, sizeof(voice_note),
                                "声纹：%s 与档案 %s 余弦相似度 %.4f（%s）",
                                JStr(m, "speaker"), JStr(m, "profile_id"), s,
                                SimLevel(s));
                            voice_note[sizeof(voice_note) - 1] = 0;
                        }
                    }
                }
            }
            if (voice_sim < 0)
                CopyS(voice_note, sizeof(voice_note),
                      "声纹：本次音频未给出该人员的相似度候选");
        } else {
            _snprintf(voice_note, sizeof(voice_note), "声纹不可用：%s",
                      perr[0] ? perr : "分析失败");
            voice_note[sizeof(voice_note) - 1] = 0;
        }
    } else {
        CopyS(voice_note, sizeof(voice_note), "声纹不可用：未提供音频");
    }

    /* 人脸与视觉（不持锁） */
    faceResults = cJSON_CreateArray();
    visionResults = cJSON_CreateArray();
    if (frames && cJSON_IsArray(frames)) {
        int nf = cJSON_GetArraySize(frames);
        int cap = nf > VOICE_MAX_FRAMES ? VOICE_MAX_FRAMES : nf;
        for (int i = 0; i < cap; i++) {
            cJSON* it = cJSON_GetArrayItem(frames, i);
            if (!it || !cJSON_IsString(it) || !it->valuestring || !it->valuestring[0])
                continue;
            const char* img = SkipDataUrl(it->valuestring);
            if (face_configured) {
                cJSON* payload = cJSON_CreateObject();
                char* pj = NULL;
                char outbuf[65536];
                char ferr[512] = {0};
                int okf = 0;
                if (payload) {
                    cJSON_AddStringToObject(payload, "image", img);
                    cJSON_AddStringToObject(payload, "mime", "image/jpeg");
                    if (reference[0])
                        cJSON_AddStringToObject(payload, "compare_image",
                                                SkipDataUrl(reference));
                    pj = cJSON_PrintUnformatted(payload);
                    cJSON_Delete(payload);
                }
                outbuf[0] = 0;
                if (pj)
                    okf = FaceServiceCall(pj, outbuf, (int)sizeof(outbuf),
                                          ferr, (int)sizeof(ferr));
                free(pj);
                {
                    cJSON* r = cJSON_CreateObject();
                    if (r) {
                        cJSON_AddNumberToObject(r, "index", (double)i);
                        cJSON_AddBoolToObject(r, "ok", okf ? 1 : 0);
                        if (okf) {
                            cJSON* rj = cJSON_Parse(outbuf);
                            if (rj) cJSON_AddItemToObject(r, "result", rj);
                            else cJSON_AddStringToObject(r, "result", outbuf);
                            {
                                double s = -1;
                                char k[96] = {0};
                                if (FaceScoreFromText(outbuf, &s, k, (int)sizeof(k)) && s > face_score) {
                                    face_score = s;
                                    CopyS(face_key, sizeof(face_key), k);
                                }
                            }
                        } else {
                            cJSON_AddStringToObject(r, "error",
                                ferr[0] ? ferr : "人脸服务调用失败");
                        }
                        cJSON_AddItemToArray(faceResults, r);
                    }
                }
            }
            if (vision_configured) {
                char vout[65536];
                char verr[512] = {0};
                int okv = VisionAnalyze(img, "image/jpeg", "face",
                                        vout, (int)sizeof(vout), verr, (int)sizeof(verr));
                {
                    cJSON* r = cJSON_CreateObject();
                    if (r) {
                        cJSON_AddNumberToObject(r, "index", (double)i);
                        cJSON_AddBoolToObject(r, "ok", okv ? 1 : 0);
                        if (okv) cJSON_AddStringToObject(r, "text", vout);
                        else cJSON_AddStringToObject(r, "error",
                            verr[0] ? verr : "视觉服务调用失败");
                        cJSON_AddItemToArray(visionResults, r);
                    }
                }
                if (okv && vout[0] && vision_score < 0) {
                    /* 视觉描述可用度按 1.0 计，仅作辅助，不代表身份相似度 */
                    vision_score = 1.0;
                    Utf8Snippet(vout, 220, vision_snippet, (int)sizeof(vision_snippet));
                    CopyS(vision_note, sizeof(vision_note),
                          "视觉：已获得真实描述（仅辅助衣着/遮挡/环境，不代表身份相似度）");
                }
            }
        }
        if (nf > cap) {
            char tmp[128];
            _snprintf(tmp, sizeof(tmp), "仅分析前 %d 帧（共 %d 帧）", cap, nf);
            tmp[sizeof(tmp) - 1] = 0;
            CopyS(msg, sizeof(msg), tmp);
        }
    }
    if (!face_configured)
        CopyS(face_note, sizeof(face_note), "人脸不可用：未配置人脸服务（face_base/face_key）");
    else if (face_score < 0) {
        if (cJSON_GetArraySize(faceResults) == 0)
            CopyS(face_note, sizeof(face_note), "人脸不可用：未提供可用帧");
        else
            CopyS(face_note, sizeof(face_note),
                  "人脸不可用：服务未返回可解析的数值相似度，仅保留原文");
    } else {
        _snprintf(face_note, sizeof(face_note),
                  "人脸：服务数值分 %.4f（字段 %s，原文见 face_results）",
                  face_score, face_key[0] ? face_key : "score");
        face_note[sizeof(face_note) - 1] = 0;
        {
            int n = cJSON_GetArraySize(faceResults);
            for (int i = 0; i < n; i++) {
                cJSON* r = cJSON_GetArrayItem(faceResults, i);
                cJSON* res = r ? cJSON_GetObjectItemCaseSensitive(r, "result") : NULL;
                if (res) {
                    char* s = cJSON_PrintUnformatted(res);
                    if (s) {
                        Utf8Snippet(s, 220, face_snippet, (int)sizeof(face_snippet));
                        free(s);
                        break;
                    }
                }
            }
        }
    }
    if (!vision_configured)
        CopyS(vision_note, sizeof(vision_note), "视觉不可用：未配置视觉服务（vision_base/vision_key）");
    else if (vision_score < 0)
        CopyS(vision_note, sizeof(vision_note), "视觉不可用：未获得真实描述");

    /* 融合：仅按真实可得项归一 */
    {
        double wsum = 0.0, score = 0.0;
        int avail = 0;
        if (voice_sim >= 0) { wsum += VOICE_W_VOICE; score += VOICE_W_VOICE * voice_sim; avail++; }
        if (face_score >= 0) { wsum += VOICE_W_FACE; score += VOICE_W_FACE * face_score; avail++; }
        if (vision_score >= 0) { wsum += VOICE_W_VISION; score += VOICE_W_VISION * vision_score; avail++; }
        if (wsum > 0) score /= wsum;
        else score = 0.0;

        cJSON* candidates = cJSON_CreateArray();
        cJSON* cand = cJSON_CreateObject();
        cJSON* reasons = cJSON_CreateArray();
        cJSON* unavailable = cJSON_CreateArray();
        cJSON* components = cJSON_CreateObject();
        if (!candidates || !cand || !reasons || !unavailable || !components) {
            if (candidates) cJSON_Delete(candidates);
            if (cand) cJSON_Delete(cand);
            if (reasons) cJSON_Delete(reasons);
            if (unavailable) cJSON_Delete(unavailable);
            if (components) cJSON_Delete(components);
            ReplyMsg(cs, 500, "内存不足");
            goto done;
        }

        if (voice_sim >= 0) {
            cJSON* s = cJSON_CreateString(voice_note);
            if (s) cJSON_AddItemToArray(reasons, s);
        } else {
            cJSON* s = cJSON_CreateString(voice_note);
            if (s) cJSON_AddItemToArray(unavailable, s);
        }
        if (face_score >= 0) {
            char line[1200];
            _snprintf(line, sizeof(line), "%s；原文摘要：%s", face_note, face_snippet);
            line[sizeof(line) - 1] = 0;
            cJSON* s = cJSON_CreateString(line);
            if (s) cJSON_AddItemToArray(reasons, s);
        } else {
            cJSON* s = cJSON_CreateString(face_note);
            if (s) cJSON_AddItemToArray(unavailable, s);
        }
        if (vision_score >= 0) {
            char line[1200];
            _snprintf(line, sizeof(line), "%s；描述摘要：%s", vision_note, vision_snippet);
            line[sizeof(line) - 1] = 0;
            cJSON* s = cJSON_CreateString(line);
            if (s) cJSON_AddItemToArray(reasons, s);
        } else {
            cJSON* s = cJSON_CreateString(vision_note);
            if (s) cJSON_AddItemToArray(unavailable, s);
        }
        {
            char line[256];
            _snprintf(line, sizeof(line),
                      "融合：声纹0.6/人脸0.3/视觉0.1，按可得项归一（%d项）；仅为多模态候选。",
                      avail);
            line[sizeof(line) - 1] = 0;
            cJSON* s = cJSON_CreateString(line);
            if (s) cJSON_AddItemToArray(reasons, s);
        }

        /* 各模态组件 */
        {
            cJSON* cv = cJSON_CreateObject();
            cJSON* cf = cJSON_CreateObject();
            cJSON* cvis = cJSON_CreateObject();
            if (cv) {
                cJSON_AddBoolToObject(cv, "available", voice_sim >= 0);
                if (voice_sim >= 0) cJSON_AddNumberToObject(cv, "score", voice_sim);
                cJSON_AddNumberToObject(cv, "weight", VOICE_W_VOICE);
                cJSON_AddStringToObject(cv, "note", voice_note);
                cJSON_AddItemToObject(components, "voice", cv);
            }
            if (cf) {
                cJSON_AddBoolToObject(cf, "available", face_score >= 0);
                if (face_score >= 0) cJSON_AddNumberToObject(cf, "score", face_score);
                cJSON_AddNumberToObject(cf, "weight", VOICE_W_FACE);
                cJSON_AddStringToObject(cf, "note", face_note);
                cJSON_AddItemToObject(components, "face", cf);
            }
            if (cvis) {
                cJSON_AddBoolToObject(cvis, "available", vision_score >= 0);
                if (vision_score >= 0) cJSON_AddNumberToObject(cvis, "score", vision_score);
                cJSON_AddNumberToObject(cvis, "weight", VOICE_W_VISION);
                cJSON_AddStringToObject(cvis, "note", vision_note);
                cJSON_AddStringToObject(cvis, "meaning",
                    "视觉分仅为描述可用度（1.0），不代表身份相似度");
                cJSON_AddItemToObject(components, "vision", cvis);
            }
        }

        cJSON_AddStringToObject(cand, "person_id", person_id);
        cJSON_AddStringToObject(cand, "name", person_name);
        cJSON_AddNumberToObject(cand, "score", score);
        cJSON_AddItemToObject(cand, "reasons", reasons);
        cJSON_AddItemToObject(cand, "unavailable", unavailable);
        cJSON_AddStringToObject(cand, "disclaimer",
            "多模态候选，需人工审核；不能作为唯一证据，不构成同一性鉴定结论。");
        cJSON_AddItemToArray(candidates, cand);

        /* 入库 details */
        stored = cJSON_CreateObject();
        if (!stored) {
            cJSON_Delete(candidates);
            cJSON_Delete(components);
            ReplyMsg(cs, 500, "内存不足");
            goto done;
        }
        cJSON_AddStringToObject(stored, "person_id", person_id);
        cJSON_AddStringToObject(stored, "person_name", person_name);
        cJSON_AddStringToObject(stored, "context", context);
        cJSON_AddNumberToObject(stored, "score", score);
        cJSON_AddNumberToObject(stored, "available_components", avail);
        cJSON_AddItemToObject(stored, "components", components);
        {
            cJSON* dup = cJSON_Duplicate(candidates, 1);
            if (dup) cJSON_AddItemToObject(stored, "candidates", dup);
        }
        {
            cJSON* dup = cJSON_Duplicate(faceResults, 1);
            if (dup) cJSON_AddItemToObject(stored, "face_results", dup);
        }
        {
            cJSON* dup = cJSON_Duplicate(visionResults, 1);
            if (dup) cJSON_AddItemToObject(stored, "vision_results", dup);
        }
        if (voice) {
            cJSON* matches = cJSON_GetObjectItemCaseSensitive(voice, "matches");
            cJSON* dup = matches ? cJSON_Duplicate(matches, 1) : NULL;
            if (dup) cJSON_AddItemToObject(stored, "voice_matches", dup);
            {
                cJSON* sp = cJSON_GetObjectItemCaseSensitive(voice, "speakers");
                if (sp) {
                    /* 只保存说话人编号与时间，避免 WAV 入库 */
                    cJSON* slim = cJSON_CreateArray();
                    if (slim && cJSON_IsArray(sp)) {
                        int n = cJSON_GetArraySize(sp);
                        for (int i = 0; i < n; i++) {
                            cJSON* s = cJSON_GetArrayItem(sp, i);
                            cJSON* o = cJSON_CreateObject();
                            if (!s || !o) { if (o) cJSON_Delete(o); continue; }
                            cJSON_AddStringToObject(o, "speaker", JStr(s, "speaker"));
                            cJSON* segs = cJSON_GetObjectItemCaseSensitive(s, "segments");
                            cJSON* osg = cJSON_CreateArray();
                            if (segs && cJSON_IsArray(segs) && osg) {
                                int ns = cJSON_GetArraySize(segs);
                                for (int k = 0; k < ns; k++) {
                                    cJSON* g = cJSON_GetArrayItem(segs, k);
                                    cJSON* og = cJSON_CreateObject();
                                    if (!g || !og) { if (og) cJSON_Delete(og); continue; }
                                    cJSON_AddNumberToObject(og, "start", JNum(g, "start", 0));
                                    cJSON_AddNumberToObject(og, "end", JNum(g, "end", 0));
                                    cJSON_AddItemToArray(osg, og);
                                }
                            }
                            if (osg) cJSON_AddItemToObject(o, "segments", osg);
                            cJSON_AddItemToArray(slim, o);
                        }
                    }
                    if (slim) cJSON_AddItemToObject(stored, "speakers", slim);
                }
            }
        }
        cJSON_AddStringToObject(stored, "disclaimer",
            "多模态候选，需人工审核；不能作为唯一证据，不构成同一性鉴定结论。");
        storedJson = cJSON_PrintUnformatted(stored);
        if (!storedJson) {
            cJSON_Delete(candidates);
            ReplyMsg(cs, 500, "内存不足");
            goto done;
        }

        NewId("ih", idbuf, sizeof(idbuf));
        NowStr(created, sizeof(created));
        DbLock();
        if (!g_db) {
            DbUnlock();
            cJSON_Delete(candidates);
            ReplyMsg(cs, 500, "数据库未就绪");
            goto done;
        }
        EnsureTables();
        {
            char sc[64];
            _snprintf(sc, sizeof(sc), "%.6f", score);
            sc[sizeof(sc) - 1] = 0;
            const char* ps[6] = { idbuf, caseid, person_id, sc, storedJson, created };
            if (!DbRun("INSERT INTO identity_hypotheses("
                       "id,case_id,person_id,score,details_json,created_at) "
                       "VALUES(?,?,?,?,?,?)", ps, 6)) {
                DbUnlock();
                cJSON_Delete(candidates);
                ReplyMsg(cs, 500, "身份候选入库失败");
                goto done;
            }
        }
        Audit("闻简", "IDENTITY_ANALYZED", "identity", idbuf, caseid);
        DbUnlock();

        {
            cJSON* ev = cJSON_CreateObject();
            if (ev) {
                char* evj = NULL;
                cJSON_AddStringToObject(ev, "identity_id", idbuf);
                cJSON_AddStringToObject(ev, "case_id", caseid);
                cJSON_AddStringToObject(ev, "person_id", person_id);
                cJSON_AddNumberToObject(ev, "score", score);
                evj = cJSON_PrintUnformatted(ev);
                cJSON_Delete(ev);
                if (evj) { AgentApiPushEvent("identity.analyzed", evj); free(evj); }
            }
        }

        {
            cJSON* resp = cJSON_CreateObject();
            cJSON* dup;
            if (!resp) {
                cJSON_Delete(candidates);
                ReplyMsg(cs, 500, "内存不足");
                goto done;
            }
            cJSON_AddBoolToObject(resp, "ok", 1);
            cJSON_AddStringToObject(resp, "id", idbuf);
            cJSON_AddStringToObject(resp, "case_id", caseid);
            cJSON_AddItemToObject(resp, "candidates", candidates);
            dup = cJSON_Duplicate(faceResults, 1);
            if (dup) cJSON_AddItemToObject(resp, "face_results", dup);
            dup = cJSON_Duplicate(visionResults, 1);
            if (dup) cJSON_AddItemToObject(resp, "vision_results", dup);
            cJSON_AddStringToObject(resp, "disclaimer",
                "多模态候选，需人工审核；不能作为唯一证据，不构成同一性鉴定结论。");
            if (msg[0]) cJSON_AddStringToObject(resp, "note", msg);
            SendJsonTake(cs, 200, resp);
        }
    }

done:
    free(audio);
    if (voice) cJSON_Delete(voice);
    if (faceResults) cJSON_Delete(faceResults);
    if (visionResults) cJSON_Delete(visionResults);
    if (stored) cJSON_Delete(stored);
    free(storedJson);
    free(caseid);
    cJSON_Delete(root);
}

/* ---- GET /voice/profiles ------------------------------------------------- */

static void HandleProfiles(SOCKET cs, const char* query) {
    char cbuf[256] = {0};
    char* caseid = NULL;
    cJSON* resp = NULL;
    char msg[128] = {0};
    int http = 500;

    int has_case = QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf)) && cbuf[0];

    DbLock();
    if (!g_db) {
        CopyS(msg, sizeof(msg), "数据库未就绪");
        goto unlock;
    }
    EnsureTables();
    if (has_case) {
        caseid = ResolveCase(cbuf);
        if (!caseid || !caseid[0]) {
            http = 404;
            CopyS(msg, sizeof(msg), "案件不存在");
            goto unlock;
        }
    }
    {
        sqlite3_stmt* st = NULL;
        int rc;
        if (has_case) {
            rc = S.prepare_v2(g_db,
                "SELECT id,COALESCE(person_id,''),COALESCE(name,''),COALESCE(case_id,''),"
                "COALESCE(embedding_json,''),COALESCE(source_sha256,''),"
                "COALESCE(consent,0),COALESCE(created_at,'') "
                "FROM voice_profiles WHERE case_id=? ORDER BY created_at DESC LIMIT 500",
                -1, &st, NULL);
            if (rc == SQLITE_OK) S.bind_text(st, 1, caseid, -1, SQLITE_TRANSIENT);
        } else {
            rc = S.prepare_v2(g_db,
                "SELECT id,COALESCE(person_id,''),COALESCE(name,''),COALESCE(case_id,''),"
                "COALESCE(embedding_json,''),COALESCE(source_sha256,''),"
                "COALESCE(consent,0),COALESCE(created_at,'') "
                "FROM voice_profiles ORDER BY created_at DESC LIMIT 500",
                -1, &st, NULL);
        }
        if (rc != SQLITE_OK) {
            CopyS(msg, sizeof(msg), "声纹档案查询失败");
            goto unlock;
        }
        cJSON* arr = cJSON_CreateArray();
        if (!arr) {
            S.finalize(st);
            CopyS(msg, sizeof(msg), "内存不足");
            goto unlock;
        }
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            if (!o) continue;
            cJSON_AddStringToObject(o, "id", Txt(st, 0));
            cJSON_AddStringToObject(o, "person_id", Txt(st, 1));
            cJSON_AddStringToObject(o, "name", Txt(st, 2));
            cJSON_AddStringToObject(o, "case_id", Txt(st, 3));
            {
                const char* e = Txt(st, 4);
                cJSON* ej = e[0] ? cJSON_Parse(e) : NULL;
                if (ej) cJSON_AddItemToObject(o, "embedding", ej);
                else cJSON_AddStringToObject(o, "embedding", e);
            }
            cJSON_AddStringToObject(o, "source_sha256", Txt(st, 5));
            cJSON_AddBoolToObject(o, "consent", S.column_int(st, 6) ? 1 : 0);
            cJSON_AddStringToObject(o, "created_at", Txt(st, 7));
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);

        resp = cJSON_CreateObject();
        if (resp) {
            cJSON_AddBoolToObject(resp, "ok", 1);
            cJSON_AddItemToObject(resp, "profiles", arr);
            cJSON_AddStringToObject(resp, "disclaimer",
                "声纹相似度仅为候选参考，需人工确认；不能作为同一性鉴定结论。");
            http = 200;
        } else {
            cJSON_Delete(arr);
            CopyS(msg, sizeof(msg), "内存不足");
        }
    }

unlock:
    DbUnlock();
    if (http == 200) SendJsonTake(cs, 200, resp);
    else ReplyMsg(cs, http, msg);
    free(caseid);
}

/* ---- GET /voice/analyses ------------------------------------------------- */

static void HandleAnalyses(SOCKET cs, const char* query) {
    char cbuf[256] = {0};
    char* caseid = NULL;
    cJSON* resp = NULL;
    char msg[128] = {0};
    int http = 500;

    int has_case = QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf)) && cbuf[0];

    DbLock();
    if (!g_db) {
        CopyS(msg, sizeof(msg), "数据库未就绪");
        goto unlock;
    }
    EnsureTables();
    if (has_case) {
        caseid = ResolveCase(cbuf);
        if (!caseid || !caseid[0]) {
            http = 404;
            CopyS(msg, sizeof(msg), "案件不存在");
            goto unlock;
        }
    }
    {
        sqlite3_stmt* st = NULL;
        int rc;
        if (has_case) {
            rc = S.prepare_v2(g_db,
                "SELECT id,COALESCE(case_id,''),COALESCE(media_id,''),"
                "COALESCE(audio_sha256,''),COALESCE(result_json,''),COALESCE(created_at,'') "
                "FROM voice_analyses WHERE case_id=? ORDER BY created_at DESC LIMIT 200",
                -1, &st, NULL);
            if (rc == SQLITE_OK) S.bind_text(st, 1, caseid, -1, SQLITE_TRANSIENT);
        } else {
            rc = S.prepare_v2(g_db,
                "SELECT id,COALESCE(case_id,''),COALESCE(media_id,''),"
                "COALESCE(audio_sha256,''),COALESCE(result_json,''),COALESCE(created_at,'') "
                "FROM voice_analyses ORDER BY created_at DESC LIMIT 200",
                -1, &st, NULL);
        }
        if (rc != SQLITE_OK) {
            CopyS(msg, sizeof(msg), "声纹分析查询失败");
            goto unlock;
        }
        cJSON* arr = cJSON_CreateArray();
        if (!arr) {
            S.finalize(st);
            CopyS(msg, sizeof(msg), "内存不足");
            goto unlock;
        }
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            if (!o) continue;
            cJSON_AddStringToObject(o, "id", Txt(st, 0));
            cJSON_AddStringToObject(o, "case_id", Txt(st, 1));
            cJSON_AddStringToObject(o, "media_id", Txt(st, 2));
            cJSON_AddStringToObject(o, "audio_sha256", Txt(st, 3));
            {
                const char* r = Txt(st, 4);
                cJSON* rj = r[0] ? cJSON_Parse(r) : NULL;
                if (rj) cJSON_AddItemToObject(o, "result", rj);
                else cJSON_AddStringToObject(o, "result", r);
            }
            cJSON_AddStringToObject(o, "created_at", Txt(st, 5));
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
        resp = cJSON_CreateObject();
        if (resp) {
            cJSON_AddBoolToObject(resp, "ok", 1);
            cJSON_AddItemToObject(resp, "analyses", arr);
            cJSON_AddStringToObject(resp, "disclaimer",
                "声纹相似度仅为候选参考，需人工确认；不能作为同一性鉴定结论。");
            http = 200;
        } else {
            cJSON_Delete(arr);
            CopyS(msg, sizeof(msg), "内存不足");
        }
    }

unlock:
    DbUnlock();
    if (http == 200) SendJsonTake(cs, 200, resp);
    else ReplyMsg(cs, http, msg);
    free(caseid);
}

/* ---- 路由与连接 ---------------------------------------------------------- */

enum {
    R_UNKNOWN = 0,
    R_PING,
    R_ENROLL,
    R_ANALYZE,
    R_IDENTITY,
    R_PROFILES,
    R_ANALYSES
};

static int RouteOf(const char* path) {
    if (strcmp(path, "/ping") == 0)              return R_PING;
    if (strcmp(path, "/voice/enroll") == 0)      return R_ENROLL;
    if (strcmp(path, "/voice/analyze") == 0)     return R_ANALYZE;
    if (strcmp(path, "/identity/analyze") == 0)  return R_IDENTITY;
    if (strcmp(path, "/voice/profiles") == 0)    return R_PROFILES;
    if (strcmp(path, "/voice/analyses") == 0)    return R_ANALYSES;
    return R_UNKNOWN;
}

static int RouteIsPost(int route) {
    return route == R_ENROLL || route == R_ANALYZE || route == R_IDENTITY;
}

/* Origin/Host 防护拒绝：HTTP 403 + 统一 JSON 错误码（保留 CORS 头由 SendHttp 负责） */
static void SendOriginForbidden(SOCKET cs) {
    SendHttp(cs, 403, "application/json; charset=utf-8",
             "{\"ok\":false,\"code\":\"E_ORIGIN_FORBIDDEN\",\"message\":\"请求来源不被允许\"}");
}

static void HandleClient(SOCKET cs) {
    DWORD tmo = VOICE_RECV_TIMEOUT_MS;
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
    if (!GetRequestLine(c.buf, head_end, method, (int)sizeof(method), path, (int)sizeof(path))) {
        ReplyMsg(cs, 400, "请求行无效");
        ConnFree(&c);
        return;
    }

    char* query = "";
    {
        char* qmark = strchr(path, '?');
        if (qmark) { *qmark = 0; query = qmark + 1; }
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

    int route = RouteOf(path);
    if (route == R_UNKNOWN) {
        ReplyMsg(cs, 404, "接口不存在");
        ConnFree(&c);
        return;
    }
    {
        int is_post = RouteIsPost(route);
        int method_ok = is_post ? (strcmp(method, "POST") == 0)
                                : (strcmp(method, "GET") == 0);
        if (!method_ok) {
            ReplyMsg(cs, 405, "方法不允许");
            ConnFree(&c);
            return;
        }
    }

    if (route != R_PING) {
        char token[256] = {0};
        GetHeader(c.buf, head_end, "X-Sync-Token", token, (int)sizeof(token));
        {
            int tr = CheckToken(token, PeerIsLoopback(cs));
            if (tr < 0) {
                ReplyMsg(cs, 500, "数据库未就绪");
                ConnFree(&c);
                return;
            }
            if (tr == 0) {
                ReplyMsg(cs, 401, "令牌校验失败");
                ConnFree(&c);
                return;
            }
        }
    }

    char* body = NULL;
    int blen = 0;
    if (strcmp(method, "POST") == 0) {
        char clbuf[64] = {0};
        if (!GetHeader(c.buf, head_end, "Content-Length", clbuf, (int)sizeof(clbuf))) {
            ReplyMsg(cs, 411, "缺少 Content-Length");
            ConnFree(&c);
            return;
        }
        {
            char* endp = NULL;
            long long cl = _strtoi64(clbuf, &endp, 10);
            if (!endp || endp == clbuf || cl < 0 || *endp) {
                ReplyMsg(cs, 400, "Content-Length 无效");
                ConnFree(&c);
                return;
            }
            if (cl > (long long)VOICE_MAX_BODY) {
                ReplyMsg(cs, 413, "请求体超过 32MB 限制");
                ConnFree(&c);
                return;
            }
            {
                char expect[64] = {0};
                if (GetHeader(c.buf, head_end, "Expect", expect, (int)sizeof(expect)) &&
                    _stricmp(expect, "100-continue") == 0) {
                    SendAll(cs, "HTTP/1.1 100 Continue\r\n\r\n", 25);
                }
            }
            if (!ReadBodyLen(&c, (int)cl, &body, ND_BODY_UPLOAD_TOTAL_MS, ND_BODY_IDLE_MS)) {
                ReplyMsg(cs, c.timed_out ? 408 : 400, c.timed_out ? "请求体读取超时" : "读取请求体失败");
                ConnFree(&c);
                return;
            }
            blen = (int)cl;
        }
    }

    switch (route) {
    case R_PING:
        SendHttp(cs, 200, "text/plain; charset=utf-8", "xizhao-voice ok");
        break;
    case R_ENROLL:
        HandleEnroll(cs, body, blen);
        break;
    case R_ANALYZE:
        HandleVoiceAnalyze(cs, body, blen);
        break;
    case R_IDENTITY:
        HandleIdentity(cs, body, blen);
        break;
    case R_PROFILES:
        HandleProfiles(cs, query);
        break;
    case R_ANALYSES:
        HandleAnalyses(cs, query);
        break;
    default:
        ReplyMsg(cs, 404, "接口不存在");
        break;
    }

    ConnFree(&c);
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

int VoiceIdentityApiStart(int port, char* err, int ecap) {
    if (err && ecap > 0) err[0] = 0;
    if (g_running) return 1;
    if (port <= 0) port = VOICE_DEFAULT_PORT;
    if (port > 65535) {
        SetErr2(err, ecap, "端口无效：%d", port);
        return 0;
    }

    if (!g_locks_ready) {
        InitializeCriticalSection(&g_sock_lock);
        InitializeCriticalSection(&g_db_lock);
        g_locks_ready = 1;
    }

    {
        WSADATA wsa;
        int wr = WSAStartup(MAKEWORD(2, 2), &wsa);
        if (wr != 0) {
            SetErr2(err, ecap, "WSAStartup 失败（错误码 %d）", wr);
            return 0;
        }
        g_wsa_ready = 1;
    }

    {
        SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        int one = 1;
        if (ls == INVALID_SOCKET) {
            int e = WSAGetLastError();
            WSACleanup();
            g_wsa_ready = 0;
            SetErr2(err, ecap, "创建监听套接字失败（错误码 %d）", e);
            return 0;
        }
        (void)one;
        XZ_LISTEN_SET_ADDR_OPT(ls);
        {
            struct sockaddr_in addr;
            memset(&addr, 0, sizeof(addr));
            addr.sin_family = AF_INET;
            addr.sin_port = htons((u_short)port);
            addr.sin_addr.s_addr = htonl(INADDR_ANY);
            if (bind(ls, (struct sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
                int e = WSAGetLastError();
                closesocket(ls);
                WSACleanup();
                g_wsa_ready = 0;
                SetErr2(err, ecap, "绑定端口 %d 失败（错误码 %d）%s", port, e,
                        XZ_IS_ADDR_BUSY(e) ? "：端口已被占用，可能已有犀照实例或程序在监听" : "");
                return 0;
            }
            if (listen(ls, SOMAXCONN) == SOCKET_ERROR) {
                int e = WSAGetLastError();
                closesocket(ls);
                WSACleanup();
                g_wsa_ready = 0;
                SetErr2(err, ecap, "监听端口 %d 失败（错误码 %d）", port, e);
                return 0;
            }
        }

        EnterCriticalSection(&g_sock_lock);
        g_listen = ls;
        for (int i = 0; i < SRV_MAX_CONN; i++) { g_clients[i] = INVALID_SOCKET; g_client_threads[i] = NULL; }
        g_active_conns = 0;
        g_stop = 0;
        g_running = 1;
        LeaveCriticalSection(&g_sock_lock);
    }

    if (g_db) {
        DbLock();
        EnsureTables();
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
        SetErr2(err, ecap, "创建接收线程失败（错误码 %d）", e);
        return 0;
    }
    return 1;
}

void VoiceIdentityApiStop(void) {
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

int VoiceIdentityApiRunning(void) {
    return g_running ? 1 : 0;
}
