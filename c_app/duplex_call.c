#define _CRT_SECURE_NO_WARNINGS
#include "duplex_call.h"

#include <stdarg.h>
#ifdef XIZHAO_OHOS
extern void XzOhosBootLog(const char* msg);
static void DuplexLog(const char* fmt, ...) {
    char b[600];
    va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof(b), fmt, ap); va_end(ap);
    XzOhosBootLog(b);
}
#else
static void DuplexLog(const char* fmt, ...) { (void)fmt; }
#endif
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
 * 模块说明
 *  - 单会话全局状态；Start 建立 WebSocket 并等待 session.created，
 *    随后启动接收线程阻塞读取事件，解析后进入固定容量环形队列。
 *  - 发送（Append/CommitText/Stop 的 session.close）由 send_lock 串行化；
 *    接收线程只读 ws，不持有 send_lock。
 *  - 队列由 q_lock 保护；事件文本内联在槽位中，音频 data 为 malloc，
 *    所有权随出队转移给调用方（DuplexPoll），队列清理时负责释放。
 *  - 队列满时丢弃最旧事件，并仅插入一次客户端 DUPLEX_ERROR 作为标记。
 * ========================================================================= */

#define DUPLEX_QUEUE_CAP 64
#define DUPLEX_HOST L"openspeech.bytedance.com"
#define DUPLEX_PATH L"/api/v3/duplex/realtime/dialogue"
#define DUPLEX_MODEL "1.2.6.0"
#define DUPLEX_DEFAULT_VOICE "zh_female_vv_jupiter_bigtts"
#define DUPLEX_DEFAULT_INSTRUCTIONS "你是犀照，用自然、专业的中文语气与用户实时对话。"

static struct {
    HINTERNET hs;          /* WinHTTP 会话句柄 */
    HINTERNET hc;          /* WinHTTP 连接句柄 */
    HINTERNET ws;          /* WebSocket 句柄 */
    HANDLE    th;          /* 接收线程句柄 */
    DWORD     tid;         /* 接收线程 ID */
    volatile LONG running; /* 接收线程循环标志 */
    volatile LONG active;  /* 会话可发送标志 */
    volatile LONG failed;  /* 服务端/连接错误后禁止发送 */
    volatile LONG created; /* 已收到 session.created */
    volatile LONG ended;   /* 会话已结束（队列排空后 Poll 返回 -1） */
    volatile LONG seq;     /* 音频事件 event_id 自增序号 */
    volatile LONG txtseq;  /* 文本事件 event_id 自增序号 */
    DuplexEvent q[DUPLEX_QUEUE_CAP];
    int q_head;
    int q_tail;
    int q_count;
    int overflow_marked;   /* 本次会话是否已提示过队列溢出 */
    char err[600];         /* 最近一次可读错误 */
} g;

static INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_send_lock;
static CRITICAL_SECTION g_q_lock;
static CRITICAL_SECTION g_err_lock;

static BOOL CALLBACK InitLocksOnce(PINIT_ONCE once, PVOID param, PVOID* ctx)
{
    (void)once; (void)param; (void)ctx;
    InitializeCriticalSection(&g_send_lock);
    InitializeCriticalSection(&g_q_lock);
    InitializeCriticalSection(&g_err_lock);
    return TRUE;
}

static void EnsureInit(void)
{
    InitOnceExecuteOnce(&g_once, InitLocksOnce, NULL, NULL);
}

/* ---------------- 错误记录 / 读取 ---------------- */

static void SetErr(const char* fmt, ...)
{
    va_list ap;
    EnterCriticalSection(&g_err_lock);
    va_start(ap, fmt);
    _vsnprintf(g.err, sizeof(g.err), fmt, ap);
    va_end(ap);
    g.err[sizeof(g.err) - 1] = 0;
    LeaveCriticalSection(&g_err_lock);
}

/* 把最近一次错误复制给调用方；没有记录时使用 fallback */
static void CopyErr(char* err, int ecap, const char* fallback)
{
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

/* ---------------- 事件队列（调用方需自行持有 g_q_lock） ---------------- */

static void FreeEventData(DuplexEvent* e)
{
    if (e->data) {
        free(e->data);
        e->data = NULL;
    }
    e->len = 0;
}

static void ClearQueueLocked(void)
{
    int i;
    for (i = 0; i < g.q_count; i++) {
        int idx = (g.q_head + i) % DUPLEX_QUEUE_CAP;
        FreeEventData(&g.q[idx]);
        g.q[idx].type = DUPLEX_NONE;
        g.q[idx].is_final = 0;
        g.q[idx].text[0] = 0;
    }
    g.q_head = 0;
    g.q_tail = 0;
    g.q_count = 0;
}

static void DropOldestLocked(void)
{
    if (g.q_count <= 0) return;
    FreeEventData(&g.q[g.q_head]);
    g.q[g.q_head].type = DUPLEX_NONE;
    g.q[g.q_head].is_final = 0;
    g.q[g.q_head].text[0] = 0;
    g.q_head = (g.q_head + 1) % DUPLEX_QUEUE_CAP;
    g.q_count--;
}

/* 不做溢出检查的入队；音频 data 所有权转移给队列 */
static void PushNoDropLocked(DuplexEvent* e)
{
    DuplexEvent* slot = &g.q[g.q_tail];
    *slot = *e;
    e->data = NULL; /* 所有权已转移，避免调用方重复释放 */
    g.q_tail = (g.q_tail + 1) % DUPLEX_QUEUE_CAP;
    g.q_count++;
}

/* 常规入队：满则丢最旧；首次溢出时插入一条客户端错误作为标记 */
static void PushLocked(DuplexEvent* e)
{
    int overflowed = 0;
    while (g.q_count >= DUPLEX_QUEUE_CAP) {
        DropOldestLocked();
        overflowed = 1;
    }
    if (overflowed && !g.overflow_marked) {
        DuplexEvent ee;
        g.overflow_marked = 1;
        memset(&ee, 0, sizeof(ee));
        ee.type = DUPLEX_ERROR;
        ee.is_final = 1;
        _snprintf(ee.text, sizeof(ee.text), "事件队列溢出：已丢弃最旧的事件");
        ee.text[sizeof(ee.text) - 1] = 0;
        while (g.q_count >= DUPLEX_QUEUE_CAP) DropOldestLocked();
        PushNoDropLocked(&ee);
    }
    while (g.q_count >= DUPLEX_QUEUE_CAP) DropOldestLocked();
    PushNoDropLocked(e);
}

static void EnqueueText(int type, int final, const char* text)
{
    DuplexEvent e;
    if (!text) text = "";
    memset(&e, 0, sizeof(e));
    e.type = type;
    e.is_final = final ? 1 : 0;
    _snprintf(e.text, sizeof(e.text), "%s", text);
    e.text[sizeof(e.text) - 1] = 0;
    EnterCriticalSection(&g_q_lock);
    PushLocked(&e);
    LeaveCriticalSection(&g_q_lock);
}

/* 接管 data（malloc）所有权；len 必须为正 */
static void EnqueueAudioOwned(unsigned char* data, int len)
{
    DuplexEvent e;
    memset(&e, 0, sizeof(e));
    e.type = DUPLEX_AUDIO;
    e.is_final = 0;
    e.data = data;
    e.len = len;
    EnterCriticalSection(&g_q_lock);
    PushLocked(&e);
    LeaveCriticalSection(&g_q_lock);
}

static void EnqueueErrorFmt(const char* fmt, ...)
{
    DuplexEvent e;
    va_list ap;
    memset(&e, 0, sizeof(e));
    e.type = DUPLEX_ERROR;
    e.is_final = 1;
    va_start(ap, fmt);
    _vsnprintf(e.text, sizeof(e.text), fmt, ap);
    va_end(ap);
    e.text[sizeof(e.text) - 1] = 0;
    EnterCriticalSection(&g_q_lock);
    PushLocked(&e);
    LeaveCriticalSection(&g_q_lock);
}

/* ---------------- 文本 / 编码工具 ---------------- */

static wchar_t* W(const char* s)
{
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

/* Base64 编码，返回 malloc 字符串（调用方 free），失败返回 NULL */
static char* B64Enc(const unsigned char* d, size_t n)
{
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

/* Base64 解码，返回实际写入字节数（不超过 cap） */
static int B64Dec(const char* s, unsigned char* out, int cap)
{
    int v = 0, bits = 0, n = 0;
    if (!s) return 0;
    for (; *s; s++) {
        int c = (unsigned char)*s;
        if (c >= 'A' && c <= 'Z') c -= 'A';
        else if (c >= 'a' && c <= 'z') c = c - 'a' + 26;
        else if (c >= '0' && c <= '9') c = c - '0' + 52;
        else if (c == '+') c = 62;
        else if (c == '/') c = 63;
        else continue; /* '=' 与空白等忽略 */
        v = (v << 6) | c;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n < cap) out[n++] = (unsigned char)((v >> bits) & 0xFF);
        }
    }
    return n;
}

/* JSON 字符串转义（保留 UTF-8 字节） */
static void JsonEsc(const char* in, char* out, int cap)
{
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

/* ---------------- JSON 字段提取 ---------------- */

static const char* JsonStr(cJSON* obj, const char* name)
{
    cJSON* it;
    if (!obj || !cJSON_IsObject(obj)) return NULL;
    it = cJSON_GetObjectItemCaseSensitive(obj, name);
    if (it && cJSON_IsString(it) && it->valuestring) return it->valuestring;
    return NULL;
}

/* 在对象/数组中递归按字段名找字符串（兼容字段位置不固定的服务端事件） */
static const char* FindStrRec(cJSON* node, const char* key, int depth)
{
    cJSON* it;
    const char* s;
    if (!node || depth < 0) return NULL;
    if (cJSON_IsObject(node)) {
        it = cJSON_GetObjectItemCaseSensitive(node, key);
        if (it && cJSON_IsString(it) && it->valuestring) return it->valuestring;
        for (it = node->child; it; it = it->next) {
            s = FindStrRec(it, key, depth - 1);
            if (s) return s;
        }
    } else if (cJSON_IsArray(node)) {
        cJSON* el;
        for (el = node->child; el; el = el->next) {
            s = FindStrRec(el, key, depth - 1);
            if (s) return s;
        }
    }
    return NULL;
}

static const char* FindFirstStr(cJSON* root, const char* const* names, int count)
{
    int i;
    for (i = 0; i < count; i++) {
        const char* s = FindStrRec(root, names[i], 4);
        if (s) return s;
    }
    return NULL;
}

/* 从 error / session.failed 事件中提取可读错误信息 */
static void ExtractApiError(cJSON* root, char* dst, size_t cap)
{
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
            const char* t = JsonStr(e, "type");
            if (t) msg = t;
        }
    }
    if (!msg && !code) {
        /* 兼容 code/message 直接挂在根上的形式 */
        code = JsonStr(root, "code");
        msg = JsonStr(root, "message");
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
static int SendRaw(HINTERNET ws, const char* json)
{
    return WinHttpWebSocketSend(ws, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
                                (PVOID)json, (DWORD)strlen(json)) == ERROR_SUCCESS;
}

/* 接收一条完整消息（自动拼接分片）。返回：
 *   1  成功，*out 为 malloc 的以 NUL 结尾的消息
 *   0  对端发送关闭帧
 *  -1  接收失败（*outErr 为 WinHTTP 错误码）
 *  -2  接收超时（会话仍可继续）
 */
static int WsRecvAlloc(HINTERNET ws, char** out, DWORD* outErr)
{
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
static void SendSessionCloseLocked(void)
{
    char j[160];
    LONG n;
    if (!g.ws || !g.created) return;
    n = InterlockedIncrement(&g.seq);
    _snprintf(j, sizeof(j),
              "{\"type\":\"session.close\",\"event_id\":\"duplex_close_%ld\"}", (long)n);
    j[sizeof(j) - 1] = 0;
    SendRaw(g.ws, j);
}

/* ---------------- 服务端事件处理 ---------------- */

static int TypeHas(const char* type, const char* sub)
{
    return strstr(type, sub) != NULL;
}

static int TypeIsFinal(const char* type)
{
    return TypeHas(type, "completed") || TypeHas(type, "done") || TypeHas(type, "final");
}

static void HandleAudioDelta(cJSON* root)
{
    const char* b = JsonStr(root, "delta");
    int ncap, n;
    unsigned char* buf;
    if (!b || !b[0]) b = JsonStr(root, "audio");
    if (!b || !b[0]) b = FindStrRec(root, "delta", 3); /* 兼容嵌套事件结构 */
    if (!b || !b[0]) return;
    ncap = (int)(strlen(b) / 4 * 3 + 8);
    if (ncap < 4) ncap = 4;
    buf = (unsigned char*)malloc((size_t)ncap);
    if (!buf) return;
    n = B64Dec(b, buf, ncap);
    /* 已知服务端分片会解出奇数字节，导致后续 16bit 样本错位产生噪声 */
    if (n & 1) n--;
    if (n > 0) {
        EnqueueAudioOwned(buf, n);
    } else {
        free(buf);
    }
}

static void HandleServerMessage(const char* js)
{
    cJSON* root = cJSON_Parse(js);
    const char* type;
    static const char* const userNameFields[] = { "transcript", "partial_transcript", "text", "delta" };
    static const char* const asstNameFields[] = { "transcript", "text", "delta" };
    if (!root) { char lb[340]; _snprintf(lb, sizeof(lb), "duplex recv nonjson len=%u head=%.200s", (unsigned)strlen(js), js); DuplexLog(lb); return; } /* 非 JSON 消息安全忽略 */
    type = JsonStr(root, "type");
    { char lb[700]; _snprintf(lb, sizeof(lb), "duplex recv type=%s len=%u head=%.620s", type ? type : "(null)", (unsigned)strlen(js), js); DuplexLog(lb); }
    if (type) {
        if (!strcmp(type, "error") || strstr(type, "session.failed")) {
            char em[420];
            ExtractApiError(root, em, sizeof(em));
            SetErr("实时通话错误：%s", em);
            EnqueueErrorFmt("实时通话错误：%s", em);
            InterlockedExchange(&g.failed, 1);
            /* 普通 error 保留接收线程以继续吐完剩余事件；
             * session.failed 才视为会话终止。 */
            if (strstr(type, "session.failed"))
                InterlockedExchange(&g.running, 0);
        } else if (TypeHas(type, "function_call_arguments")) {
            /* 模型请求工具调用：提取 items[{call_id,name,arguments}] 以 JSON 交给前端执行 */
            cJSON* items = cJSON_GetObjectItem(root, "items");
            cJSON* arr = cJSON_CreateArray();
            if (items && cJSON_IsArray(items)) {
                int ic = cJSON_GetArraySize(items);
                for (int ii = 0; ii < ic; ii++) {
                    cJSON* it = cJSON_GetArrayItem(items, ii);
                    if (!it) continue;
                    cJSON* eo = cJSON_CreateObject();
                    const char* v;
                    v = JsonStr(it, "call_id"); cJSON_AddStringToObject(eo, "call_id", v ? v : "");
                    v = JsonStr(it, "name"); cJSON_AddStringToObject(eo, "name", v ? v : "");
                    v = JsonStr(it, "arguments"); cJSON_AddStringToObject(eo, "arguments", v ? v : "{}");
                    cJSON_AddItemToArray(arr, eo);
                }
            }
            if (cJSON_GetArraySize(arr) > 0) {
                char* js = cJSON_PrintUnformatted(arr);
                if (js) { EnqueueText(DUPLEX_TOOL_CALL, 1, js); free(js); }
            }
            cJSON_Delete(arr);
        } else if (TypeHas(type, "input_audio_transcription") ||
                   (TypeHas(type, "user") && TypeHas(type, "transcript"))) {
            /* 用户语音转写：partial/delta 透传，completed 置 final */
            const char* t = FindFirstStr(root, userNameFields, 4);
            int final = TypeIsFinal(type);
            if (t || final) EnqueueText(DUPLEX_USER_TEXT, final, t ? t : "");
        } else if ((TypeHas(type, "output_audio.delta") ||
                    (TypeHas(type, "audio.delta") && !TypeHas(type, "transcript"))) &&
                   !TypeHas(type, "input_audio")) {
            /* 助手音频增量：base64 解码为 PCM（奇数末尾丢弃 1 字节） */
            HandleAudioDelta(root);
        } else if (TypeHas(type, "output_text")) {
            /* 助手文本：response.output_text.delta 透传，response.output_text.done 置 final */
            const char* t = FindFirstStr(root, asstNameFields, 3);
            int final = TypeIsFinal(type);
            if (t || final) EnqueueText(DUPLEX_ASSISTANT_TEXT, final, t ? t : "");
        } else if (TypeHas(type, "audio_transcript") ||
                   (TypeHas(type, "assistant") && TypeHas(type, "transcript"))) {
            /* 助手文本：delta 透传，done/completed 置 final */
            const char* t = FindFirstStr(root, asstNameFields, 3);
            int final = TypeIsFinal(type);
            if (t || final) EnqueueText(DUPLEX_ASSISTANT_TEXT, final, t ? t : "");
        } else if (TypeHas(type, "session.closed")) {
            /* 服务端处理完毕：接收线程退出 */
            InterlockedExchange(&g.running, 0);
        }
        /* 其余事件（session.created / response.done 等）忽略 */
    }
    cJSON_Delete(root);
}

/* ---------------- 接收线程 ---------------- */

static DWORD WINAPI RecvThreadProc(LPVOID param)
{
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
            if (!g.running) break;
            continue; /* 接收超时：会话仍在，继续等待 */
        }
        { char lb[200]; _snprintf(lb, sizeof(lb), "duplex recv end r=%d er=%lu", r, (unsigned long)er); DuplexLog(lb); }
        if (g.running) {
            if (r == 0) {
                SetErr("实时通话连接已被服务端关闭");
                EnqueueErrorFmt("实时通话连接已被服务端关闭");
            } else {
                SetErr("实时通话接收失败（WinHTTP 错误 %lu）", (unsigned long)er);
                EnqueueErrorFmt("实时通话接收失败（WinHTTP 错误 %lu）", (unsigned long)er);
            }
            InterlockedExchange(&g.failed, 1);
        }
        break;
    }
    InterlockedExchange(&g.active, 0);
    InterlockedExchange(&g.running, 0);
    InterlockedExchange(&g.ended, 1);
    return 0;
}

/* ---------------- 公共接口 ---------------- */

int DuplexStart(const char* api_key, const char* voice, const char* instructions,
                char* err, int ecap)
{
    const char* inst;
    char* esc_inst = NULL;
    char* esc_voice = NULL;
    char* create = NULL;
    size_t cap_inst, cap_voice, cap_create;
    HINTERNET hs = NULL, hc = NULL, hr = NULL, ws = NULL;
    wchar_t* kw;
    wchar_t hdr[1200];
    char failmsg[420];
    int created = 0, timeouts = 0, i;
    int ok = 0;

    if (err && ecap > 0) err[0] = 0;
    EnsureInit();
    DuplexStop(); /* 若已有会话，先完整清理（可重复调用） */

    if (!api_key || !api_key[0]) {
        SetErr("未配置 API Key");
        CopyErr(err, ecap, "未配置 API Key");
        return 0;
    }
    if (!voice || !voice[0]) voice = DUPLEX_DEFAULT_VOICE;
    /* Seeduplex 3.0 全双工实时对话仅支持 jupiter 系列音色（与康护 agent 一致），其他音色服务端会报错 */
    if (!strstr(voice, "jupiter_bigtts")) voice = DUPLEX_DEFAULT_VOICE;
    inst = (instructions && instructions[0]) ? instructions : DUPLEX_DEFAULT_INSTRUCTIONS;

    cap_inst = strlen(inst) * 2 + 8;
    cap_voice = strlen(voice) * 2 + 8;
    cap_create = cap_inst + cap_voice + 2400;
    esc_inst = (char*)malloc(cap_inst);
    esc_voice = (char*)malloc(cap_voice);
    create = (char*)malloc(cap_create);
    if (!esc_inst || !esc_voice || !create) {
        SetErr("内存不足");
        CopyErr(err, ecap, "内存不足");
        goto done;
    }
    JsonEsc(inst, esc_inst, (int)cap_inst);
    JsonEsc(voice, esc_voice, (int)cap_voice);
    _snprintf(create, cap_create,
        "{\"type\":\"session.create\",\"session\":{"
        "\"model\":\"" DUPLEX_MODEL "\",\"instructions\":\"%s\","
        "\"audio\":{\"input\":{\"format\":{\"type\":\"pcm\",\"rate\":16000}},"
        "\"output\":{\"format\":{\"type\":\"pcm_s16le\",\"rate\":24000},"
        "\"voice\":\"%s\"}},"
        "\"tools\":[{\"type\":\"function\",\"name\":\"xizhao_command\","
        "\"description\":\"执行犀照系统的功能指令：新建/保存/更新/删除/设置/调度/查询/打开界面/确认/取消等任何系统操作。参数 text 传用户原话。\","
        "\"parameters\":{\"type\":\"object\",\"properties\":{\"text\":{\"type\":\"string\",\"description\":\"用户原话指令\"}},\"required\":[\"text\"]}},"
        "{\"type\":\"function\",\"name\":\"xizhao_look\","
        "\"description\":\"查看摄像头实时画面并回答画面相关问题（用户问 你能看到我吗、看看我、看看现场、看看这是什么、画面里有什么、识别一下 等）。参数 question 传用户原话。\","
        "\"parameters\":{\"type\":\"object\",\"properties\":{\"question\":{\"type\":\"string\",\"description\":\"用户原话问题\"}},\"required\":[\"question\"]}}]}}", esc_inst, esc_voice);
    create[cap_create - 1] = 0;
    failmsg[0] = 0;

    /* 1) 建立 WinHTTP 会话并升级 WebSocket */
    hs = WinHttpOpen(L"XizhaoDuplex/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hs) {
        _snprintf(failmsg, sizeof(failmsg), "WinHTTP 初始化失败");
        failmsg[sizeof(failmsg) - 1] = 0;
        goto done;
    }
    /* 握手阶段接收超时 15 秒 */
    WinHttpSetTimeouts(hs, 10000, 10000, 30000, 15000);

    hc = WinHttpConnect(hs, DUPLEX_HOST, 443, 0);
    if (!hc) {
        _snprintf(failmsg, sizeof(failmsg), "连接服务端失败");
        failmsg[sizeof(failmsg) - 1] = 0;
        goto done;
    }
    hr = WinHttpOpenRequest(hc, L"GET", DUPLEX_PATH, NULL, WINHTTP_NO_REFERER,
                            WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!hr) {
        _snprintf(failmsg, sizeof(failmsg), "创建请求失败");
        failmsg[sizeof(failmsg) - 1] = 0;
        goto done;
    }

    kw = W(api_key);
    _snwprintf(hdr, 1200, L"X-Api-Key: %s\r\n", kw ? kw : L"");
    hdr[1199] = 0;
    if (kw) free(kw);
    WinHttpAddRequestHeaders(hr, hdr, (DWORD)-1L,
                             WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
    WinHttpSetOption(hr, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, NULL, 0);

    {
        BOOL wok = WinHttpSendRequest(hr, WINHTTP_NO_ADDITIONAL_HEADERS, 0, NULL, 0, 0, 0);
        if (wok) wok = WinHttpReceiveResponse(hr, NULL);
        if (wok) ws = WinHttpWebSocketCompleteUpgrade(hr, 0);
        if (!ws) {
            DWORD status = 0, slen = sizeof(status);
            WinHttpQueryHeaders(hr, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &status, &slen,
                                WINHTTP_NO_HEADER_INDEX);
            if (status >= 400)
                _snprintf(failmsg, sizeof(failmsg),
                          "WebSocket 握手被拒绝（HTTP %lu），请检查 API Key 与参数",
                          (unsigned long)status);
            else
                _snprintf(failmsg, sizeof(failmsg), "WebSocket 握手失败（网络或 TLS 错误）");
            failmsg[sizeof(failmsg) - 1] = 0;
            goto done;
        }
    }
    WinHttpCloseHandle(hr); /* 升级后请求句柄不再需要 */
    hr = NULL;

    /* 2) 发送 session.create 并等待 session.created */
    if (!SendRaw(ws, create)) {
        _snprintf(failmsg, sizeof(failmsg), "发送 session.create 失败");
        failmsg[sizeof(failmsg) - 1] = 0;
    } else {
        for (i = 0; i < 60 && !created && !failmsg[0]; i++) {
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
            { char lb[340]; _snprintf(lb, sizeof(lb), "duplex create-wait head=%.260s", msg ? msg : ""); DuplexLog(lb); }
            {
                cJSON* root = cJSON_Parse(msg);
                const char* type = root ? JsonStr(root, "type") : NULL;
                if (type) {
                    if (!strcmp(type, "session.created")) {
                        created = 1;
                    } else if (!strcmp(type, "error") || strstr(type, "session.failed")) {
                        ExtractApiError(root, failmsg, sizeof(failmsg));
                    }
                } else if (strstr(msg, "\"session.created\"")) {
                    /* 兼容事件被包一层时仅能靠原始文本识别创建成功 */
                    created = 1;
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
        goto done;
    }

    /* 3) 会话阶段接收超时放宽到 60 秒（超时后线程自动重试） */
    WinHttpSetTimeouts(hs, 10000, 10000, 30000, 60000);

    /* 4) 提交全局状态并启动接收线程 */
    EnterCriticalSection(&g_q_lock);
    ClearQueueLocked();
    g.overflow_marked = 0;
    LeaveCriticalSection(&g_q_lock);
    EnterCriticalSection(&g_err_lock);
    g.err[0] = 0;
    LeaveCriticalSection(&g_err_lock);

    g.hs = hs;
    g.hc = hc;
    g.ws = ws;
    g.created = 1;
    g.failed = 0;
    g.seq = 1;
    g.txtseq = 0;
    InterlockedExchange(&g.ended, 0);
    InterlockedExchange(&g.active, 1);
    InterlockedExchange(&g.running, 1);

    g.th = CreateThread(NULL, 0, RecvThreadProc, NULL, 0, &g.tid);
    if (!g.th) {
        InterlockedExchange(&g.active, 0);
        InterlockedExchange(&g.running, 0);
        InterlockedExchange(&g.ended, 1);
        g.created = 0;
        g.ws = NULL;
        g.hc = NULL;
        g.hs = NULL;
        g.tid = 0;
        _snprintf(failmsg, sizeof(failmsg), "创建接收线程失败");
        failmsg[sizeof(failmsg) - 1] = 0;
        goto done;
    }
    ok = 1;

done:
    if (!ok) {
        if (ws) {
            WinHttpWebSocketClose(ws, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, NULL, 0);
            WinHttpCloseHandle(ws);
            ws = NULL;
        }
        if (hr) { WinHttpCloseHandle(hr); hr = NULL; }
        if (hc) { WinHttpCloseHandle(hc); hc = NULL; }
        if (hs) { WinHttpCloseHandle(hs); hs = NULL; }
        CopyErr(err, ecap, failmsg[0] ? failmsg : "实时通话会话启动失败");
    }
    free(esc_inst);
    free(esc_voice);
    free(create);
    return ok;
}

int DuplexAppend(const void* pcm, int bytes, char* err, int ecap)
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
        CopyErr(err, ecap, "实时通话会话未启动或已结束");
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
        "{\"type\":\"input_audio_buffer.append\",\"audio\":\"%s\"}", b64);
    j[jlen - 1] = 0;
    free(b64);

    EnterCriticalSection(&g_send_lock);
    /* 锁内再次检查，避免 Stop/线程结束后的竞争 */
    if (!g.active || g.failed || !g.ws) {
        LeaveCriticalSection(&g_send_lock);
        free(j);
        CopyErr(err, ecap, "实时通话会话未启动或已结束");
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

int DuplexCommitText(const char* text, char* err, int ecap)
{
    char* esc;
    char* j;
    size_t jlen, n;
    LONG k;
    int ok;
    if (err && ecap > 0) err[0] = 0;
    EnsureInit();

    if (!text || !text[0]) {
        CopyErr(err, ecap, "待朗读文本为空");
        return 0;
    }
    if (g.failed || !g.active || !g.ws) {
        CopyErr(err, ecap, "实时通话会话未启动或已结束");
        return 0;
    }

    n = strlen(text);
    esc = (char*)malloc(n * 2 + 4);
    if (!esc) {
        SetErr("内存不足");
        CopyErr(err, ecap, "内存不足");
        return 0;
    }
    JsonEsc(text, esc, (int)(n * 2 + 4));

    k = InterlockedIncrement(&g.txtseq);
    jlen = strlen(esc) + 160;
    j = (char*)malloc(jlen);
    if (!j) {
        free(esc);
        SetErr("内存不足");
        CopyErr(err, ecap, "内存不足");
        return 0;
    }
    (void)k;
    _snprintf(j, jlen,
        "{\"type\":\"speech_text_buffer.commit\",\"text\":\"%s\"}", esc);
    j[jlen - 1] = 0;
    free(esc);

    EnterCriticalSection(&g_send_lock);
    if (!g.active || g.failed || !g.ws) {
        LeaveCriticalSection(&g_send_lock);
        free(j);
        CopyErr(err, ecap, "实时通话会话未启动或已结束");
        return 0;
    }
    ok = SendRaw(g.ws, j);
    LeaveCriticalSection(&g_send_lock);
    free(j);

    if (!ok) {
        SetErr("发送朗读文本失败（WebSocket 已断开）");
        InterlockedExchange(&g.failed, 1);
        CopyErr(err, ecap, "发送朗读文本失败");
        return 0;
    }
    return 1;
}

int DuplexCommitAudio(char* err, int ecap)
{
    char j[192];
    long n = InterlockedIncrement(&g.seq);
    int ok;
    if (err && ecap > 0) err[0] = 0;
    EnsureInit();
    (void)n;
    _snprintf(j, sizeof(j),
        "{\"type\":\"input_audio_buffer.commit\"}");
    EnterCriticalSection(&g_send_lock);
    if (!g.active || g.failed || !g.ws) {
        LeaveCriticalSection(&g_send_lock);
        CopyErr(err, ecap, "实时通话会话未启动或已结束");
        return 0;
    }
    ok = SendRaw(g.ws, j);
    LeaveCriticalSection(&g_send_lock);
    if (!ok) CopyErr(err, ecap, "发送音频结束事件失败");
    return ok;
}

int DuplexRequestResponse(char* err, int ecap)
{
    const char* j = "{\"type\":\"response.create\",\"response\":{\"modalities\":[\"audio\",\"text\"]}}";
    int ok;
    if (err && ecap > 0) err[0] = 0;
    EnsureInit();
    EnterCriticalSection(&g_send_lock);
    if (!g.active || g.failed || !g.ws) {
        LeaveCriticalSection(&g_send_lock);
        CopyErr(err, ecap, "实时通话会话未启动或已结束");
        return 0;
    }
    ok = SendRaw(g.ws, j);
    LeaveCriticalSection(&g_send_lock);
    if (!ok) CopyErr(err, ecap, "请求模型回复失败");
    return ok;
}

int DuplexToolResult(const char* call_id, const char* result, char* err, int ecap)
{
    char* esc_id = NULL;
    char* esc = NULL;
    char* j = NULL;
    size_t jlen, rn;
    int ok = 0;
    if (err && ecap > 0) err[0] = 0;
    EnsureInit();
    if (!call_id || !call_id[0]) { CopyErr(err, ecap, "工具调用 ID 为空"); return 0; }
    if (!result) result = "";
    rn = strlen(result);
    esc_id = (char*)malloc(strlen(call_id) * 2 + 4);
    esc = (char*)malloc(rn * 2 + 8);
    jlen = rn * 2 + strlen(call_id) * 2 + 340;
    j = (char*)malloc(jlen);
    if (!esc_id || !esc || !j) { free(esc_id); free(esc); free(j); CopyErr(err, ecap, "内存不足"); return 0; }
    JsonEsc(call_id, esc_id, (int)(strlen(call_id) * 2 + 4));
    JsonEsc(result, esc, (int)(rn * 2 + 8));
    _snprintf(j, jlen,
        "{\"type\":\"conversation.item.create\",\"items\":[{\"call_id\":\"%s\",\"role\":\"tool\","
        "\"content\":[{\"type\":\"input_text\",\"text\":\"%s\"}]}]}", esc_id, esc);
    j[jlen - 1] = 0;
    free(esc_id); free(esc);
    EnterCriticalSection(&g_send_lock);
    if (g.active && !g.failed && g.ws) ok = SendRaw(g.ws, j);
    LeaveCriticalSection(&g_send_lock);
    free(j);
    if (!ok) CopyErr(err, ecap, "回传工具结果失败（会话未启动或已断开）");
    return ok;
}

int DuplexCancelResponse(char* err, int ecap)
{
    int ok = 0;
    if (err && ecap > 0) err[0] = 0;
    EnsureInit();
    EnterCriticalSection(&g_send_lock);
    if (g.active && !g.failed && g.ws) ok = SendRaw(g.ws, "{\"type\":\"response.cancel\"}");
    LeaveCriticalSection(&g_send_lock);
    if (!ok && err && ecap > 0) _snprintf(err, (size_t)ecap, "%s", "取消回复失败（会话未启动或已断开）");
    return ok;
}

int DuplexPoll(DuplexEvent* ev)
{
    int r = 0;
    if (!ev) return 0;
    memset(ev, 0, sizeof(*ev));
    EnsureInit();

    EnterCriticalSection(&g_q_lock);
    if (g.q_count > 0) {
        *ev = g.q[g.q_head];
        /* 所有权转移；清空槽位避免重复释放 */
        g.q[g.q_head].data = NULL;
        g.q[g.q_head].type = DUPLEX_NONE;
        g.q[g.q_head].is_final = 0;
        g.q[g.q_head].text[0] = 0;
        g.q[g.q_head].len = 0;
        g.q_head = (g.q_head + 1) % DUPLEX_QUEUE_CAP;
        g.q_count--;
        r = 1;
    } else if (g.ended) {
        r = -1; /* 会话已结束且事件已排空 */
    }
    LeaveCriticalSection(&g_q_lock);
    return r;
}

void DuplexStop(void)
{
    DWORD self, w;
    EnsureInit();

    if (!g.ws && !g.hs && !g.th) {
        /* 从未启动或已清理：仍保证队列清空、会话标记为结束 */
        EnterCriticalSection(&g_q_lock);
        ClearQueueLocked();
        g.overflow_marked = 0;
        LeaveCriticalSection(&g_q_lock);
        InterlockedExchange(&g.ended, 1);
        EnterCriticalSection(&g_err_lock);
        g.err[0] = 0;
        LeaveCriticalSection(&g_err_lock);
        return;
    }

    /* 标记停止：接收线程尽快退出，Append/CommitText 立即失败 */
    InterlockedExchange(&g.active, 0);
    InterlockedExchange(&g.running, 0);

    self = GetCurrentThreadId();
    if (g.th && self == g.tid) {
        /* 接收线程内误调 Stop（本模块无回调，正常不会发生）：
         * 只发送关闭事件后返回，句柄留给外部再次调用 Stop 回收。 */
        EnterCriticalSection(&g_send_lock);
        SendSessionCloseLocked();
        LeaveCriticalSection(&g_send_lock);
        return;
    }

    /* 1) 通知服务端结束会话 */
    EnterCriticalSection(&g_send_lock);
    SendSessionCloseLocked();
    LeaveCriticalSection(&g_send_lock);

    /* 2) 等待接收线程退出；必要时用 shutdown/close 唤醒阻塞接收 */
    if (g.th) {
        w = WaitForSingleObject(g.th, 3000);
        if (w == WAIT_TIMEOUT) {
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
        if (w == WAIT_TIMEOUT) {
            /* 极端情况：关闭句柄以取消挂起的接收操作，再等待线程退出 */
            EnterCriticalSection(&g_send_lock);
            if (g.ws) { WinHttpCloseHandle(g.ws); g.ws = NULL; }
            LeaveCriticalSection(&g_send_lock);
            WaitForSingleObject(g.th, 3000);
        }
        CloseHandle(g.th);
        g.th = NULL;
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

    /* 4) 清理会话状态与队列 */
    g.created = 0;
    g.failed = 0;
    InterlockedExchange(&g.seq, 0);
    InterlockedExchange(&g.txtseq, 0);
    g.tid = 0;
    EnterCriticalSection(&g_q_lock);
    ClearQueueLocked();
    g.overflow_marked = 0;
    LeaveCriticalSection(&g_q_lock);
    InterlockedExchange(&g.ended, 1);
    EnterCriticalSection(&g_err_lock);
    g.err[0] = 0;
    LeaveCriticalSection(&g_err_lock);
}
