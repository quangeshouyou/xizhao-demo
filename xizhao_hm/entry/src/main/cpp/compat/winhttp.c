/* 鸿蒙兼容层：WinHTTP 同步 API -> ArkTS 网络桥（@ohos.net.http / @ohos.net.webSocket）。
 * 本文件只做协议状态机与宽/窄字符转换，真正的 HTTPS/WS 由鸿蒙原生网络栈执行。 */
#include "winhttp.h"
#include "ohos_compat.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* http_bridge.c */
int XizhaoHttpRequest(const char* method, const char* url, const char* headers, const char* body,
                      int connect_to, int read_to, int* status, char** resp_headers, char** resp_body,
                      int* resp_len, char** err);
int XizhaoHttpRequestLen(const char* method, const char* url, const char* headers, const char* body,
                         int body_len, int connect_to, int read_to, int* status, char** resp_headers,
                         char** resp_body, int* resp_len, char** err);
int XizhaoWsOpen(const char* url, const char* headers, int timeout_ms, int* wsid, char** err);
int XizhaoWsSend(int wsid, const char* data, int len);
int XizhaoWsClose(int wsid, int code);
int XizhaoWsRecv(int wsid, char* buf, int cap, int timeout_ms, int* type_out, int* out_len);

#define MAGIC_SESSION 0x57533101
#define MAGIC_CONNECT 0x57533202
#define MAGIC_REQUEST 0x57533303
#define MAGIC_WS      0x57533404

typedef struct WSession {
    int magic;
    int resolve_timeout, connect_timeout, send_timeout, receive_timeout;
} WSession;

typedef struct WConnect {
    int magic;
    WSession* sess;
    wchar_t host[256];
    unsigned short port;
} WConnect;

typedef struct WRequest {
    int magic;
    WConnect* conn;
    wchar_t verb[16];
    wchar_t object[2048];
    int secure;
    int upgrade_ws;
    char* headers;
    char* body;
    int body_len;
    int done;
    int status;
    char* resp_headers;
    char* resp_body;
    int resp_len;
    int resp_pos;
    int wsid;
} WRequest;

typedef struct WsHandle {
    int magic;
    int wsid;
    int recv_timeout_ms;
} WsHandle;

static char* x_u8_dup(const char* s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char* d = (char*)malloc(n + 1);
    if (d) memcpy(d, s, n + 1);
    return d;
}

static void x_append(char** dst, int* len, const char* data, int dlen) {
    if (!data || dlen <= 0) return;
    char* nd = (char*)realloc(*dst, (size_t)(*len + dlen + 1));
    if (!nd) return;
    memcpy(nd + *len, data, (size_t)dlen);
    nd[*len + dlen] = 0;
    *dst = nd;
    *len += dlen;
}

HINTERNET WinHttpOpen(LPCWSTR agent, DWORD accessType, LPCWSTR proxy, LPCWSTR bypass, DWORD flags) {
    (void)agent; (void)accessType; (void)proxy; (void)bypass; (void)flags;
    WSession* s = (WSession*)calloc(1, sizeof(WSession));
    if (!s) return NULL;
    s->magic = MAGIC_SESSION;
    s->resolve_timeout = 30000;
    s->connect_timeout = 30000;
    s->send_timeout = 30000;
    s->receive_timeout = 30000;
    return (HINTERNET)s;
}

HINTERNET WinHttpConnect(HINTERNET session, LPCWSTR host, INTERNET_PORT port, DWORD reserved) {
    (void)reserved;
    WSession* s = (WSession*)session;
    if (!s || s->magic != MAGIC_SESSION || !host) return NULL;
    WConnect* c = (WConnect*)calloc(1, sizeof(WConnect));
    if (!c) return NULL;
    c->magic = MAGIC_CONNECT;
    c->sess = s;
    wcsncpy(c->host, host, 255);
    c->host[255] = 0;
    c->port = port;
    return (HINTERNET)c;
}

HINTERNET WinHttpOpenRequest(HINTERNET connect, LPCWSTR verb, LPCWSTR object, LPCWSTR version,
                             LPCWSTR referer, LPCWSTR* acceptTypes, DWORD flags) {
    (void)version; (void)referer; (void)acceptTypes;
    WConnect* c = (WConnect*)connect;
    if (!c || c->magic != MAGIC_CONNECT) return NULL;
    WRequest* r = (WRequest*)calloc(1, sizeof(WRequest));
    if (!r) return NULL;
    r->magic = MAGIC_REQUEST;
    r->conn = c;
    wcsncpy(r->verb, verb ? verb : L"GET", 15);
    r->verb[15] = 0;
    wcsncpy(r->object, object ? object : L"/", 2047);
    r->object[2047] = 0;
    r->secure = (flags & WINHTTP_FLAG_SECURE) ? 1 : 0;
    r->wsid = 0;
    return (HINTERNET)r;
}

BOOL WinHttpAddRequestHeaders(HINTERNET request, LPCWSTR headers, DWORD len, DWORD modifiers) {
    (void)modifiers;
    WRequest* r = (WRequest*)request;
    if (!r || r->magic != MAGIC_REQUEST || !headers) return FALSE;
    int wlen = len == (DWORD)-1 ? -1 : (int)len;
    int need = WideCharToMultiByte(CP_UTF8, 0, headers, wlen, NULL, 0, NULL, NULL);
    if (need <= 0) return TRUE;
    char* u = (char*)malloc((size_t)need + 1);
    if (!u) return FALSE;
    WideCharToMultiByte(CP_UTF8, 0, headers, wlen, u, need, NULL, NULL);
    u[need] = 0;
    int clen = (int)strlen(u);
    size_t old = r->headers ? strlen(r->headers) : 0;
    char* nh = (char*)realloc(r->headers, old + (size_t)clen + 1);
    if (nh) {
        memcpy(nh + old, u, (size_t)clen);
        nh[old + (size_t)clen] = 0;
        r->headers = nh;
    }
    free(u);
    return TRUE;
}

BOOL WinHttpSetTimeouts(HINTERNET h, int resolve, int connect, int send, int receive) {
    WSession* s = (WSession*)h;
    if (s && s->magic == MAGIC_SESSION) {
        if (resolve > 0) s->resolve_timeout = resolve;
        if (connect > 0) s->connect_timeout = connect;
        if (send > 0) s->send_timeout = send;
        if (receive > 0) s->receive_timeout = receive;
        return TRUE;
    }
    WRequest* r = (WRequest*)h;
    if (r && r->magic == MAGIC_REQUEST && r->conn && r->conn->sess) {
        s = r->conn->sess;
        if (resolve > 0) s->resolve_timeout = resolve;
        if (connect > 0) s->connect_timeout = connect;
        if (send > 0) s->send_timeout = send;
        if (receive > 0) s->receive_timeout = receive;
        return TRUE;
    }
    return FALSE;
}

BOOL WinHttpSetOption(HINTERNET h, DWORD option, LPVOID buffer, DWORD len) {
    (void)buffer; (void)len;
    WRequest* r = (WRequest*)h;
    if (r && r->magic == MAGIC_REQUEST && option == WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET) {
        r->upgrade_ws = 1;
        return TRUE;
    }
    return FALSE;
}

BOOL WinHttpSendRequest(HINTERNET request, LPCWSTR headers, DWORD headersLen, LPVOID optional,
                        DWORD optionalLen, DWORD totalLen, DWORD_PTR ctx) {
    (void)totalLen; (void)ctx;
    WRequest* r = (WRequest*)request;
    if (!r || r->magic != MAGIC_REQUEST) return FALSE;
    if (headers) WinHttpAddRequestHeaders(request, headers, headersLen, 0);
    if (optional && optionalLen > 0) x_append(&r->body, &r->body_len, (const char*)optional, (int)optionalLen);
    return TRUE;
}

BOOL WinHttpWriteData(HINTERNET request, LPCVOID buffer, DWORD toWrite, DWORD* written) {
    WRequest* r = (WRequest*)request;
    if (!r || r->magic != MAGIC_REQUEST) return FALSE;
    x_append(&r->body, &r->body_len, (const char*)buffer, (int)toWrite);
    if (written) *written = toWrite;
    return TRUE;
}

BOOL WinHttpReceiveResponse(HINTERNET request, LPVOID reserved) {
    (void)reserved;
    WRequest* r = (WRequest*)request;
    if (!r || r->magic != MAGIC_REQUEST) return FALSE;
    WConnect* c = r->conn;
    char hostU[512] = {0};
    WideCharToMultiByte(CP_UTF8, 0, c->host, -1, hostU, sizeof(hostU), NULL, NULL);
    char objU[4096] = {0};
    WideCharToMultiByte(CP_UTF8, 0, r->object, -1, objU, sizeof(objU), NULL, NULL);
    char verbU[32] = {0};
    WideCharToMultiByte(CP_UTF8, 0, r->verb, -1, verbU, sizeof(verbU), NULL, NULL);
    WSession* s = c->sess;
    int port = c->port;
    int default_port = r->secure ? 443 : 80;

    if (r->upgrade_ws) {
        char url[4600];
        if (port == default_port || port == 0)
            snprintf(url, sizeof(url), "%s://%s%s", r->secure ? "wss" : "ws", hostU, objU);
        else
            snprintf(url, sizeof(url), "%s://%s:%d%s", r->secure ? "wss" : "ws", hostU, port, objU);
        int wsid = 0;
        char* err = NULL;
        int rc = XizhaoWsOpen(url, r->headers, s ? s->connect_timeout : 15000, &wsid, &err);
        if (err) free(err);
        if (rc < 0) return FALSE;
        r->wsid = wsid;
        r->status = 101;
        return TRUE;
    }

    char url[4600];
    if (port == default_port || port == 0)
        snprintf(url, sizeof(url), "%s://%s%s", r->secure ? "https" : "http", hostU, objU);
    else
        snprintf(url, sizeof(url), "%s://%s:%d%s", r->secure ? "https" : "http", hostU, port, objU);

    int status = 0;
    char* rh = NULL; char* rb = NULL; int rlen = 0; char* err = NULL;
    XizhaoHttpRequestLen(verbU, url, r->headers ? r->headers : "", r->body, r->body_len,
                         s ? s->connect_timeout : 30000,
                         s ? s->receive_timeout : 30000, &status, &rh, &rb, &rlen, &err);
    if (err) free(err);
    r->status = status;
    r->resp_headers = rh ? rh : x_u8_dup("");
    r->resp_body = rb ? rb : x_u8_dup("");
    r->resp_len = rb ? rlen : 0;
    r->resp_pos = 0;
    r->done = 1;
    return status > 0 ? TRUE : FALSE;
}

BOOL WinHttpQueryHeaders(HINTERNET request, DWORD infoLevel, LPCWSTR name, LPVOID buffer,
                         DWORD* bufferLen, LPDWORD index) {
    (void)name; (void)index;
    WRequest* r = (WRequest*)request;
    if (!r || r->magic != MAGIC_REQUEST || !buffer || !bufferLen) return FALSE;
    if ((infoLevel & WINHTTP_QUERY_STATUS_CODE) && (infoLevel & WINHTTP_QUERY_FLAG_NUMBER)) {
        if (*bufferLen < sizeof(DWORD)) { *bufferLen = sizeof(DWORD); return FALSE; }
        *(DWORD*)buffer = (DWORD)r->status;
        *bufferLen = sizeof(DWORD);
        return TRUE;
    }
    return FALSE;
}

BOOL WinHttpQueryDataAvailable(HINTERNET request, DWORD* avail) {
    WRequest* r = (WRequest*)request;
    if (!r || r->magic != MAGIC_REQUEST || !avail) return FALSE;
    *avail = (DWORD)(r->resp_len - r->resp_pos);
    return TRUE;
}

BOOL WinHttpReadData(HINTERNET request, LPVOID buffer, DWORD toRead, DWORD* read) {
    WRequest* r = (WRequest*)request;
    if (!r || r->magic != MAGIC_REQUEST || !buffer) return FALSE;
    int remain = r->resp_len - r->resp_pos;
    int take = remain < (int)toRead ? remain : (int)toRead;
    if (take < 0) take = 0;
    if (take > 0) memcpy(buffer, r->resp_body + r->resp_pos, (size_t)take);
    r->resp_pos += take;
    if (read) *read = (DWORD)take;
    return TRUE;
}

BOOL WinHttpCrackUrl(LPCWSTR url, DWORD len, DWORD flags, URL_COMPONENTS* uc) {
    (void)len; (void)flags;
    if (!url || !uc) return FALSE;
    char u[4096] = {0};
    WideCharToMultiByte(CP_UTF8, 0, url, -1, u, sizeof(u), NULL, NULL);
    const char* p = u;
    int scheme = 0;
    if (strncmp(p, "https://", 8) == 0) { scheme = 2; p += 8; }
    else if (strncmp(p, "http://", 7) == 0) { scheme = 1; p += 7; }
    else if (strncmp(p, "wss://", 6) == 0) { scheme = 2; p += 6; }
    else if (strncmp(p, "ws://", 5) == 0) { scheme = 1; p += 5; }
    else return FALSE;
    const char* slash = strchr(p, '/');
    char hostport[512] = {0};
    if (slash) { size_t hl = (size_t)(slash - p); if (hl >= sizeof(hostport)) hl = sizeof(hostport) - 1; memcpy(hostport, p, hl); hostport[hl] = 0; }
    else snprintf(hostport, sizeof(hostport), "%s", p);
    const char* path = slash ? slash : "/";

    char host[256] = {0};
    int port = scheme == 2 ? 443 : 80;
    char* colon = strchr(hostport, ':');
    if (colon) {
        size_t hl = (size_t)(colon - hostport);
        if (hl >= sizeof(host)) hl = sizeof(host) - 1;
        memcpy(host, hostport, hl); host[hl] = 0;
        port = atoi(colon + 1);
        if (port <= 0) port = scheme == 2 ? 443 : 80;
    } else snprintf(host, sizeof(host), "%s", hostport);

    uc->nScheme = scheme;
    uc->nPort = (INTERNET_PORT)port;
    size_t need;

    if (uc->dwSchemeLength == (DWORD)-1 || uc->lpszScheme == NULL) {
        uc->lpszScheme = (LPWSTR)malloc(sizeof(wchar_t) * 16);
        if (uc->lpszScheme) {
            /* 修正：此前对 http 把宽串误当窄串转换，导致 lpszScheme 变成乱码 L"h" */
            wcscpy(uc->lpszScheme, scheme == 2 ? L"https" : L"http");
            uc->dwSchemeLength = (DWORD)wcslen(uc->lpszScheme) + 1;
        }
    }
    if (uc->dwHostNameLength == (DWORD)-1 || uc->lpszHostName == NULL) {
        need = (size_t)MultiByteToWideChar(CP_UTF8, 0, host, -1, NULL, 0);
        uc->lpszHostName = (LPWSTR)malloc(sizeof(wchar_t) * (need + 1));
        MultiByteToWideChar(CP_UTF8, 0, host, -1, uc->lpszHostName, (int)need + 1);
        uc->dwHostNameLength = (DWORD)wcslen(uc->lpszHostName) + 1;
    }
    if (uc->dwUrlPathLength == (DWORD)-1 || uc->lpszUrlPath == NULL) {
        need = (size_t)MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
        uc->lpszUrlPath = (LPWSTR)malloc(sizeof(wchar_t) * (need + 1));
        MultiByteToWideChar(CP_UTF8, 0, path, -1, uc->lpszUrlPath, (int)need + 1);
        uc->dwUrlPathLength = (DWORD)wcslen(uc->lpszUrlPath) + 1;
    }
    if (uc->lpszExtraInfo == NULL) {
        uc->lpszExtraInfo = (LPWSTR)malloc(sizeof(wchar_t) * 2);
        uc->lpszExtraInfo[0] = 0;
        uc->dwExtraInfoLength = 1;
    }
    return TRUE;
}

BOOL WinHttpCloseHandle(HINTERNET h) {
    if (!h) return TRUE;
    int magic = *(int*)h;
    if (magic == MAGIC_REQUEST) {
        WRequest* r = (WRequest*)h;
        free(r->headers); free(r->body); free(r->resp_headers); free(r->resp_body);
        free(r);
        return TRUE;
    }
    if (magic == MAGIC_CONNECT) { free(h); return TRUE; }
    if (magic == MAGIC_SESSION) { free(h); return TRUE; }
    if (magic == MAGIC_WS) { free(h); return TRUE; }
    return TRUE;
}

HINTERNET WinHttpWebSocketCompleteUpgrade(HINTERNET request, DWORD_PTR ctx) {
    (void)ctx;
    WRequest* r = (WRequest*)request;
    if (!r || r->magic != MAGIC_REQUEST || !r->wsid) return NULL;
    WsHandle* ws = (WsHandle*)calloc(1, sizeof(WsHandle));
    if (!ws) return NULL;
    ws->magic = MAGIC_WS;
    ws->wsid = r->wsid;
    ws->recv_timeout_ms = (r->conn && r->conn->sess) ? r->conn->sess->receive_timeout : 15000;
    return (HINTERNET)ws;
}

BOOL WinHttpWebSocketSend(HINTERNET ws, WINHTTP_WEB_SOCKET_BUFFER_TYPE type, LPVOID buf, DWORD len) {
    (void)type;
    WsHandle* w = (WsHandle*)ws;
    if (!w || w->magic != MAGIC_WS) return ERROR_WINHTTP_INVALID_SERVER_RESPONSE;
    if (XizhaoWsSend(w->wsid, (const char*)buf, (int)len) == 0) return ERROR_SUCCESS;
    return ERROR_WINHTTP_CONNECTION_ERROR;
}

DWORD WinHttpWebSocketReceive(HINTERNET ws, LPVOID buf, DWORD len, DWORD* bytesRead,
                              WINHTTP_WEB_SOCKET_BUFFER_TYPE* type) {
    WsHandle* w = (WsHandle*)ws;
    if (!w || w->magic != MAGIC_WS) return ERROR_WINHTTP_INVALID_SERVER_RESPONSE;
    int t = 0, got = 0;
    int rc = XizhaoWsRecv(w->wsid, (char*)buf, (int)len, w->recv_timeout_ms, &t, &got);
    if (rc == 1) return ERROR_WINHTTP_TIMEOUT;
    if (rc == 2) {
        if (bytesRead) *bytesRead = 0;
        if (type) *type = WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE;
        return ERROR_SUCCESS;
    }
    if (bytesRead) *bytesRead = (DWORD)got;
    if (type) *type = (t == 3) ? WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE : WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE;
    return ERROR_SUCCESS;
}

DWORD WinHttpWebSocketClose(HINTERNET ws, USHORT status, LPVOID reason, DWORD len) {
    (void)status; (void)reason; (void)len;
    WsHandle* w = (WsHandle*)ws;
    if (!w || w->magic != MAGIC_WS) return ERROR_WINHTTP_INVALID_SERVER_RESPONSE;
    XizhaoWsClose(w->wsid, 0);
    return ERROR_SUCCESS;
}

DWORD WinHttpWebSocketShutdown(HINTERNET ws, USHORT status, LPVOID reason, DWORD len) {
    return WinHttpWebSocketClose(ws, status, reason, len);
}
