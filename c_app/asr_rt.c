#define _CRT_SECURE_NO_WARNINGS
#include "asr_rt.h"

#include <windows.h>
#include <winhttp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#include "cJSON.h"

#ifdef _MSC_VER
#pragma comment(lib, "winhttp.lib")
#endif

/* =========================================================================
 * 全局单会话状态
 * 约定：
 *  - g.ws 只在 Start 成功后赋值；Stop 在接收线程退出后才关闭它。
 *  - send_lock 保护 g.ws 上的发送与关闭操作，避免 Append/Stop 竞争。
 *  - err_lock 保护 g.err（接收线程写、调用方读）。
 *  - running：接收线程循环标志；active：会话可发送标志；failed：出错标志。
 * ========================================================================= */
static struct {
    HINTERNET hs;          /* WinHTTP 会话句柄 */
    HINTERNET hc;          /* WinHTTP 连接句柄 */
    HINTERNET ws;          /* WebSocket 句柄 */
    HANDLE    th;          /* 接收线程句柄 */
    DWORD     tid;         /* 接收线程 ID */
    volatile LONG running; /* 接收线程循环标志 */
    volatile LONG active;  /* 会话可发送标志 */
    volatile LONG failed;  /* 服务端错误/连接错误后禁止发送 */
    volatile LONG created; /* 已收到 session.created */
    volatile LONG seq;     /* event_id 自增序号 */
    AsrRtCallback cb;
    void* user;
    char err[600];         /* 最近一次可读错误 */
} g;

static INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_send_lock;
static CRITICAL_SECTION g_err_lock;

static BOOL CALLBACK InitLocksOnce(PINIT_ONCE once, PVOID param, PVOID* ctx) {
    (void)once; (void)param; (void)ctx;
    InitializeCriticalSection(&g_send_lock);
    InitializeCriticalSection(&g_err_lock);
    return TRUE;
}

static void EnsureInit(void) {
    InitOnceExecuteOnce(&g_once, InitLocksOnce, NULL, NULL);
}

/* ---------------- 错误记录 / 读取 ---------------- */

static void SetErr(const char* fmt, ...) {
    va_list ap;
    EnterCriticalSection(&g_err_lock);
    va_start(ap, fmt);
    _vsnprintf(g.err, sizeof(g.err), fmt, ap);
    va_end(ap);
    g.err[sizeof(g.err) - 1] = 0;
    LeaveCriticalSection(&g_err_lock);
}

/* 把全局错误复制给调用方；没有错误时使用 fallback */
static void CopyErr(char* err, int ecap, const char* fallback) {
    if (!err || ecap <= 0) return;
    EnterCriticalSection(&g_err_lock);
    if (g.err[0]) {
        _snprintf(err, (size_t)ecap, "%s", g.err);
    } else {
        _snprintf(err, (size_t)ecap, "%s", fallback ? fallback : "");
    }
    err[ecap - 1] = 0;
    LeaveCriticalSection(&g_err_lock);
}

/* ---------------- 文本 / 编码工具 ---------------- */

static wchar_t* W(const char* s) {
    int n;
    wchar_t* w;
    if (!s) return NULL;
    n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n <= 0) return NULL;
    w = (wchar_t*)malloc((size_t)n * sizeof(wchar_t));
    if (!w) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}

/* JSON 字符串转义（仅用于 session.create 里的 model 字段） */
static void JsonEsc(const char* in, char* out, int cap) {
    int j = 0;
    int i;
    if (cap <= 1) { if (cap == 1) out[0] = 0; return; }
    for (i = 0; in && in[i] && j < cap - 2; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == '"' || c == '\\') { out[j++] = '\\'; out[j++] = (char)c; }
        else if (c == '\n') { out[j++] = '\\'; out[j++] = 'n'; }
        else if (c == '\r') { out[j++] = '\\'; out[j++] = 'r'; }
        else if (c == '\t') { out[j++] = '\\'; out[j++] = 't'; }
        else if (c < 0x20) { out[j++] = ' '; }
        else out[j++] = (char)c;
    }
    out[j] = 0;
}

/* Base64 编码，返回 malloc 字符串（调用方 free），失败返回 NULL */
static char* B64Enc(const unsigned char* d, size_t n) {
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t olen = ((n + 2) / 3) * 4;
    char* o = (char*)malloc(olen + 1);
    size_t i = 0, j = 0;
    if (!o) return NULL;
    while (i + 2 < n) {
        unsigned v = ((unsigned)d[i] << 16) | ((unsigned)d[i + 1] << 8) | d[i + 2];
        o[j++] = t[(v >> 18) & 63]; o[j++] = t[(v >> 12) & 63];
        o[j++] = t[(v >> 6) & 63]; o[j++] = t[v & 63];
        i += 3;
    }
    if (i < n) {
        unsigned v = (unsigned)d[i] << 16;
        if (i + 1 < n) v |= (unsigned)d[i + 1] << 8;
        o[j++] = t[(v >> 18) & 63]; o[j++] = t[(v >> 12) & 63];
        o[j++] = (i + 1 < n) ? t[(v >> 6) & 63] : '=';
        o[j++] = '=';
    }
    o[j] = 0;
    return o;
}

/* ---------------- JSON 字段提取 ---------------- */

static const char* JsonStr(cJSON* obj, const char* name) {
    cJSON* it;
    if (!obj || !cJSON_IsObject(obj)) return NULL;
    it = cJSON_GetObjectItemCaseSensitive(obj, name);
    if (it && cJSON_IsString(it) && it->valuestring) return it->valuestring;
    return NULL;
}

/* 从 error / session.failed 事件中提取可读错误信息 */
static void ExtractApiError(cJSON* root, char* dst, size_t cap) {
    cJSON* e = cJSON_GetObjectItemCaseSensitive(root, "error");
    const char* code = NULL;
    const char* msg = NULL;
    if (cap == 0) return;
    if (e && cJSON_IsObject(e)) {
        cJSON* c = cJSON_GetObjectItemCaseSensitive(e, "code");
        cJSON* m = cJSON_GetObjectItemCaseSensitive(e, "message");
        if (c && cJSON_IsString(c)) code = c->valuestring;
        if (m && cJSON_IsString(m)) msg = m->valuestring;
        if (!msg && !code) {
            cJSON* t = cJSON_GetObjectItemCaseSensitive(e, "type");
            if (t && cJSON_IsString(t)) msg = t->valuestring;
        }
    }
    if (msg && code)
        _snprintf(dst, cap, "%s（code=%s）", msg, code);
    else if (msg)
        _snprintf(dst, cap, "%s", msg);
    else if (code)
        _snprintf(dst, cap, "code=%s", code);
    else
        _snprintf(dst, cap, "服务端返回错误但未提供详情");
    dst[cap - 1] = 0;
}

/* ---------------- WebSocket 收发 ---------------- */

/* 发送一个 UTF-8 文本帧；调用方需持有 send_lock（或确保无并发） */
static int SendRaw(HINTERNET ws, const char* json) {
    return WinHttpWebSocketSend(ws, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
                                (PVOID)json, (DWORD)strlen(json)) == ERROR_SUCCESS;
}

/* 接收一条完整消息（自动拼接分片）。返回：
 *   1  成功，*out 为 malloc 的以 NUL 结尾的消息
 *   0  对端发送关闭帧
 *  -1  接收失败（*outErr 为 WinHTTP 错误码）
 *  -2  接收超时（会话仍可继续）
 */
static int WsRecvAlloc(HINTERNET ws, char** out, DWORD* outErr) {
    size_t cap = 8192, len = 0;
    char* b;
    if (outErr) *outErr = 0;
    if (out) *out = NULL;
    b = (char*)malloc(cap);
    if (!b) return -1;
    for (;;) {
        DWORD got = 0;
        WINHTTP_WEB_SOCKET_BUFFER_TYPE type;
        DWORD r;
        if (cap - len < 2) {
            size_t nc = cap * 2;
            char* nb = (char*)realloc(b, nc);
            if (!nb) { free(b); return -1; }
            b = nb;
            cap = nc;
        }
        r = WinHttpWebSocketReceive(ws, b + len, (DWORD)(cap - len - 1), &got, &type);
        if (r != ERROR_SUCCESS) {
            free(b);
            if (outErr) *outErr = r;
            if (r == ERROR_WINHTTP_TIMEOUT) return -2;
            return -1;
        }
        len += got;
        if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) { free(b); return 0; }
        if (type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE ||
            type == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE) break;
        /* FRAGMENT / CONTINUATION：继续接收 */
    }
    b[len] = 0;
    if (out) *out = b; else free(b);
    return 1;
}

/* 发送 session.close（调用方需持有 send_lock） */
static void SendSessionCloseLocked(void) {
    char j[160];
    LONG n;
    if (!g.ws || !g.created) return;
    n = InterlockedIncrement(&g.seq);
    _snprintf(j, sizeof(j), "{\"type\":\"session.close\",\"event_id\":\"asr_evt_%ld\"}", (long)n);
    j[sizeof(j) - 1] = 0;
    SendRaw(g.ws, j);
}

/* ---------------- 服务端事件处理 ---------------- */

static void HandleServerMessage(const char* js) {
    cJSON* root = cJSON_Parse(js);
    const char* type;
    if (!root) return; /* 非 JSON 消息安全忽略 */
    type = JsonStr(root, "type");
    if (type) {
        if (!strcmp(type, "conversation.item.input_audio_transcription.partial")) {
            /* 临时识别结果：partial_transcript */
            const char* t = JsonStr(root, "partial_transcript");
            if (!t) t = JsonStr(root, "transcript");
            if (t && g.cb) g.cb(t, 0, g.user);
        } else if (!strcmp(type, "conversation.item.input_audio_transcription.completed")) {
            /* 本句最终识别结果：transcript */
            const char* t = JsonStr(root, "transcript");
            if (t && g.cb) g.cb(t, 1, g.user);
        } else if (!strcmp(type, "error") || !strcmp(type, "session.failed")) {
            char em[420];
            ExtractApiError(root, em, sizeof(em));
            SetErr("实时识别错误：%s", em);
            /* 按要求：记录错误并让 AsrRtAppend 失败；error 不强制结束会话，
             * session.failed 则结束会话。 */
            InterlockedExchange(&g.failed, 1);
            if (!strcmp(type, "session.failed")) {
                InterlockedExchange(&g.running, 0);
            }
        } else if (!strcmp(type, "session.closed")) {
            /* 服务端处理完毕：接收线程退出，句柄由 AsrRtStop 释放 */
            InterlockedExchange(&g.running, 0);
        }
        /* 其余事件（session.created / speech_started / committed / item.added 等）忽略 */
    }
    cJSON_Delete(root);
}

/* ---------------- 接收线程 ---------------- */

static DWORD WINAPI RecvThreadProc(LPVOID param) {
    HINTERNET ws = g.ws; /* 本线程固定使用启动时的句柄 */
    (void)param;
    for (;;) {
        char* msg = NULL;
        DWORD er = 0;
        int r;
        if (!g.running) break;
        r = WsRecvAlloc(ws, &msg, &er);
        if (r == 1) {
            HandleServerMessage(msg);
            free(msg);
            continue;
        }
        if (r == -2) {
            continue; /* 接收超时：会话仍在，继续等待 */
        }
        if (g.running) {
            if (r == 0) {
                SetErr("实时识别连接已被服务端关闭");
            } else {
                SetErr("实时识别接收失败（WinHTTP 错误 %lu）", (unsigned long)er);
            }
            InterlockedExchange(&g.failed, 1);
        }
        break;
    }
    InterlockedExchange(&g.active, 0);
    InterlockedExchange(&g.running, 0);
    return 0;
}

/* ---------------- 公共接口 ---------------- */

int AsrRtStart(const char* api_key, const char* model, int silence_ms,
               AsrRtCallback cb, void* user, char* err, int ecap)
{
    char key[512];
    char esc[768];
    char create[2500];
    char failmsg[420];
    const char* names[4];
    int i, created = 0, timeouts = 0;
    HINTERNET hs, hc, hr;
    HINTERNET ws = NULL;
    wchar_t* kw;
    wchar_t hdr[1200];

    if (err && ecap > 0) err[0] = 0;
    EnsureInit();
    AsrRtStop(); /* 若已有会话，先完整清理 */

    /* 1) 解析 API Key：参数优先，其次环境变量 */
    key[0] = 0;
    if (api_key && api_key[0]) {
        _snprintf(key, sizeof(key), "%s", api_key);
        key[sizeof(key) - 1] = 0;
    } else {
        names[0] = "DOUBAO_API_KEY";
        names[1] = "ARK_API_KEY";
        names[2] = "ASR_API_KEY";
        names[3] = "VOLC_API_KEY";
        for (i = 0; i < 4 && !key[0]; i++) {
            const char* v = getenv(names[i]);
            if (v && v[0]) {
                _snprintf(key, sizeof(key), "%s", v); /* 立即复制，避免后续 getenv 覆盖 */
                key[sizeof(key) - 1] = 0;
            }
        }
    }
    if (!key[0]) {
        SetErr("未提供 API Key（参数为空且环境变量 DOUBAO_API_KEY/ARK_API_KEY 未设置）");
        CopyErr(err, ecap, "未提供 API Key");
        return 0;
    }

    if (!model || !model[0]) model = "seed-asr-realtime-2.0";
    if (silence_ms <= 0) silence_ms = 800;
    if (silence_ms < 100) silence_ms = 100;
    if (silence_ms > 5000) silence_ms = 5000;

    EnterCriticalSection(&g_err_lock);
    g.err[0] = 0;
    LeaveCriticalSection(&g_err_lock);

    /* 2) 建立 WinHTTP 会话并升级 WebSocket */
    hs = WinHttpOpen(L"XizhaoASR/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hs) {
        SetErr("WinHTTP 初始化失败");
        CopyErr(err, ecap, "WinHTTP 初始化失败");
        return 0;
    }
    /* 握手阶段接收超时 15 秒 */
    WinHttpSetTimeouts(hs, 10000, 10000, 30000, 15000);

    hc = WinHttpConnect(hs, L"openspeech.bytedance.com", 443, 0);
    if (!hc) {
        WinHttpCloseHandle(hs);
        SetErr("连接服务端失败");
        CopyErr(err, ecap, "连接服务端失败");
        return 0;
    }
    hr = WinHttpOpenRequest(hc, L"GET", L"/api/v3/speech-to-text/realtime",
                            NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                            WINHTTP_FLAG_SECURE);
    if (!hr) {
        WinHttpCloseHandle(hc); WinHttpCloseHandle(hs);
        SetErr("创建请求失败");
        CopyErr(err, ecap, "创建请求失败");
        return 0;
    }

    /* 文档要求：X-Api-Key 必选；本接口无需 Resource-Id/Request-Id/Sequence */
    kw = W(key);
    _snwprintf(hdr, 1200, L"X-Api-Key: %s\r\n", kw ? kw : L"");
    hdr[1199] = 0;
    if (kw) free(kw);
    WinHttpAddRequestHeaders(hr, hdr, (DWORD)-1L,
                             WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
    WinHttpSetOption(hr, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, NULL, 0);

    {
        BOOL ok = WinHttpSendRequest(hr, WINHTTP_NO_ADDITIONAL_HEADERS, 0, NULL, 0, 0, 0);
        if (ok) ok = WinHttpReceiveResponse(hr, NULL);
        if (ok) ws = WinHttpWebSocketCompleteUpgrade(hr, 0);
        if (!ws) {
            DWORD status = 0, slen = sizeof(status);
            WinHttpQueryHeaders(hr, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &status, &slen,
                                WINHTTP_NO_HEADER_INDEX);
            if (status >= 400)
                SetErr("WebSocket 握手被拒绝（HTTP %lu），请检查 API Key 与参数",
                       (unsigned long)status);
            else
                SetErr("WebSocket 握手失败（网络或 TLS 错误）");
            WinHttpCloseHandle(hr);
            WinHttpCloseHandle(hc);
            WinHttpCloseHandle(hs);
            CopyErr(err, ecap, "WebSocket 握手失败");
            return 0;
        }
    }
    WinHttpCloseHandle(hr); /* 升级后请求句柄不再需要 */
    hr = NULL;

    /* 3) 发送 session.create 并等待 session.created */
    JsonEsc(model, esc, sizeof(esc));
    _snprintf(create, sizeof(create),
        "{\"type\":\"session.create\",\"session\":{"
        "\"type\":\"transcription\","
        "\"audio\":{\"input\":{\"format\":{\"type\":\"pcm\",\"rate\":16000}}},"
        "\"transcription\":{\"model\":\"%s\",\"delay\":\"low\","
        "\"turn_detection\":{\"type\":\"server_vad\",\"silence_duration_ms\":%d}}}}",
        esc, silence_ms);
    create[sizeof(create) - 1] = 0;
    failmsg[0] = 0;

    if (!SendRaw(ws, create)) {
        _snprintf(failmsg, sizeof(failmsg), "发送 session.create 失败");
        failmsg[sizeof(failmsg) - 1] = 0;
    } else {
        for (i = 0; i < 100 && !created && !failmsg[0]; i++) {
            char* msg = NULL;
            DWORD er = 0;
            int r = WsRecvAlloc(ws, &msg, &er);
            if (r == -2) {
                if (++timeouts >= 3) {
                    _snprintf(failmsg, sizeof(failmsg), "等待 session.created 超时");
                    failmsg[sizeof(failmsg) - 1] = 0;
                }
                continue;
            }
            timeouts = 0;
            if (r != 1) {
                if (r == 0)
                    _snprintf(failmsg, sizeof(failmsg), "连接在会话创建前被关闭");
                else
                    _snprintf(failmsg, sizeof(failmsg), "接收失败（WinHTTP 错误 %lu）",
                              (unsigned long)er);
                failmsg[sizeof(failmsg) - 1] = 0;
                break;
            }
            {
                cJSON* root = cJSON_Parse(msg);
                const char* type = root ? JsonStr(root, "type") : NULL;
                if (type) {
                    if (!strcmp(type, "session.created")) {
                        created = 1;
                    } else if (!strcmp(type, "error") || !strcmp(type, "session.failed")) {
                        ExtractApiError(root, failmsg, sizeof(failmsg));
                    }
                }
                if (root) cJSON_Delete(root);
            }
            free(msg);
        }
        if (!created && !failmsg[0]) {
            _snprintf(failmsg, sizeof(failmsg), "未收到 session.created");
            failmsg[sizeof(failmsg) - 1] = 0;
        }
    }

    if (!created) {
        SetErr("会话创建失败：%s", failmsg[0] ? failmsg : "未知原因");
        WinHttpWebSocketClose(ws, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, NULL, 0);
        WinHttpCloseHandle(ws);
        WinHttpCloseHandle(hc);
        WinHttpCloseHandle(hs);
        CopyErr(err, ecap, "会话创建失败");
        return 0;
    }

    /* 4) 会话阶段接收超时放宽到 60 秒（超时后线程自动重试） */
    WinHttpSetTimeouts(hs, 10000, 10000, 30000, 60000);

    /* 5) 提交全局状态并启动接收线程 */
    g.hs = hs;
    g.hc = hc;
    g.ws = ws;
    g.cb = cb;
    g.user = user;
    g.created = 1;
    g.failed = 0;
    g.seq = 1;
    InterlockedExchange(&g.active, 1);
    InterlockedExchange(&g.running, 1);

    g.th = CreateThread(NULL, 0, RecvThreadProc, NULL, 0, &g.tid);
    if (!g.th) {
        InterlockedExchange(&g.active, 0);
        InterlockedExchange(&g.running, 0);
        g.created = 0;
        WinHttpWebSocketClose(ws, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, NULL, 0);
        WinHttpCloseHandle(ws);
        WinHttpCloseHandle(hc);
        WinHttpCloseHandle(hs);
        g.ws = NULL; g.hc = NULL; g.hs = NULL; g.tid = 0;
        SetErr("创建接收线程失败");
        CopyErr(err, ecap, "创建接收线程失败");
        return 0;
    }
    return 1;
}

int AsrRtAppend(const void* pcm, int bytes, char* err, int ecap)
{
    char* b64;
    char* j;
    size_t jlen;
    LONG n;
    int ok;
    if (err && ecap > 0) err[0] = 0;
    EnsureInit();

    if (!pcm || bytes <= 0) {
        CopyErr(err, ecap, "PCM 数据为空");
        return 0;
    }
    if (g.failed || !g.active || !g.ws) {
        CopyErr(err, ecap, "实时识别会话未启动或已结束");
        return 0;
    }

    b64 = B64Enc((const unsigned char*)pcm, (size_t)bytes);
    if (!b64) {
        SetErr("音频 Base64 编码失败（内存不足）");
        CopyErr(err, ecap, "音频编码失败");
        return 0;
    }

    n = InterlockedIncrement(&g.seq);
    jlen = strlen(b64) + 160;
    j = (char*)malloc(jlen);
    if (!j) {
        free(b64);
        SetErr("内存不足");
        CopyErr(err, ecap, "内存不足");
        return 0;
    }
    _snprintf(j, jlen,
        "{\"type\":\"input_audio_buffer.append\",\"event_id\":\"asr_evt_%ld\","
        "\"audio\":\"%s\"}", (long)n, b64);
    j[jlen - 1] = 0;
    free(b64);

    EnterCriticalSection(&g_send_lock);
    /* 锁内再次检查，避免 Stop/线程结束后的竞争 */
    if (!g.active || g.failed || !g.ws) {
        LeaveCriticalSection(&g_send_lock);
        free(j);
        CopyErr(err, ecap, "实时识别会话未启动或已结束");
        return 0;
    }
    ok = SendRaw(g.ws, j);
    LeaveCriticalSection(&g_send_lock);
    free(j);

    if (!ok) {
        SetErr("发送音频数据失败（WebSocket 已断开）");
        InterlockedExchange(&g.failed, 1);
        CopyErr(err, ecap, "发送音频数据失败");
        return 0;
    }
    return 1;
}

void AsrRtStop(void)
{
    DWORD self, w;
    EnsureInit();

    if (!g.ws && !g.hs && !g.th) return; /* 从未启动或已清理 */

    /* 标记停止：接收线程尽快退出，Append 立即失败 */
    InterlockedExchange(&g.active, 0);
    InterlockedExchange(&g.running, 0);

    self = GetCurrentThreadId();
    if (g.th && self == g.tid) {
        /* 在回调线程内调用 AsrRtStop：只发送关闭事件后返回，
         * 线程会在回调返回后退出；句柄需由外部（主线程）再次调用 AsrRtStop 释放。
         * 已知限制：回调中同步调用 Stop 不会完成句柄回收。 */
        EnterCriticalSection(&g_send_lock);
        SendSessionCloseLocked();
        LeaveCriticalSection(&g_send_lock);
        return;
    }

    /* 1) 通知服务端结束会话，随后停止上传音频，继续接收剩余结果 */
    EnterCriticalSection(&g_send_lock);
    SendSessionCloseLocked();
    LeaveCriticalSection(&g_send_lock);

    /* 2) 等待接收线程退出（服务端返回 session.closed 后自然退出） */
    if (g.th) {
        w = WaitForSingleObject(g.th, 5000);
        if (w == WAIT_TIMEOUT) {
            /* 服务端未及时关闭：主动发送 WebSocket 关闭帧以唤醒阻塞接收 */
            EnterCriticalSection(&g_send_lock);
            if (g.ws)
                WinHttpWebSocketShutdown(g.ws, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, NULL, 0);
            LeaveCriticalSection(&g_send_lock);
            w = WaitForSingleObject(g.th, 3000);
        }
        if (w == WAIT_TIMEOUT) {
            EnterCriticalSection(&g_send_lock);
            if (g.ws)
                WinHttpWebSocketClose(g.ws, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, NULL, 0);
            LeaveCriticalSection(&g_send_lock);
            w = WaitForSingleObject(g.th, 3000);
        }
        if (w != WAIT_TIMEOUT) {
            CloseHandle(g.th);
            g.th = NULL;
        } else {
            /* 极端情况：关闭句柄以取消挂起的接收操作，再等待线程退出 */
            EnterCriticalSection(&g_send_lock);
            if (g.ws) { WinHttpCloseHandle(g.ws); g.ws = NULL; }
            LeaveCriticalSection(&g_send_lock);
            WaitForSingleObject(g.th, 3000);
            CloseHandle(g.th);
            g.th = NULL;
        }
    }

    /* 3) 关闭 WebSocket 与 WinHTTP 句柄 */
    EnterCriticalSection(&g_send_lock);
    if (g.ws) {
        WinHttpWebSocketClose(g.ws, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, NULL, 0);
        WinHttpCloseHandle(g.ws);
        g.ws = NULL;
    }
    LeaveCriticalSection(&g_send_lock);
    if (g.hc) { WinHttpCloseHandle(g.hc); g.hc = NULL; }
    if (g.hs) { WinHttpCloseHandle(g.hs); g.hs = NULL; }

    g.created = 0;
    g.failed = 0;
    g.seq = 0;
    g.tid = 0;
    EnterCriticalSection(&g_err_lock);
    g.err[0] = 0;
    LeaveCriticalSection(&g_err_lock);
}
