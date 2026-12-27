# -*- coding: utf-8 -*-
"""修复 winhttp.c / http_bridge.c 的收发细节，并生成 hm_main.c 与清理旧占位。"""
import os
D = os.path.dirname(os.path.abspath(__file__))

# ---- http_bridge.c：WS 接收返回长度 ----
p = os.path.join(D, 'http_bridge.c')
s = open(p, encoding='utf-8').read()
s = s.replace('''/* 返回：0 收到数据（type 1=消息 2=关闭）；1 超时；2 已关闭 */
int XizhaoWsRecv(int wsid, char* buf, int cap, int timeout_ms, int* type_out) {''',
'''/* 返回：0 收到数据（type 1=消息 2=关闭）；1 超时；2 已关闭 */
int XizhaoWsRecv(int wsid, char* buf, int cap, int timeout_ms, int* type_out, int* out_len) {''')
s = s.replace('''    int take = l < cap ? l : cap;
    if (take > 0) memcpy(buf, m, (size_t)take);
    if (len_more_dummy) {}
    free(m);
    return 0;
}''', '''    int take = l < cap ? l : cap;
    if (take > 0) memcpy(buf, m, (size_t)take);
    if (out_len) *out_len = take;
    free(m);
    return 0;
}''')
s = s.replace('''    if (!q) return 2;
    pthread_mutex_lock(&q->mu);
    if (q->head == q->tail) {
        if (q->closed) { pthread_mutex_unlock(&q->mu); if (type_out) *type_out = 2; return 2; }''',
'''    if (out_len) *out_len = 0;
    if (!q) return 2;
    pthread_mutex_lock(&q->mu);
    if (q->head == q->tail) {
        if (q->closed) { pthread_mutex_unlock(&q->mu); if (type_out) *type_out = 2; return 2; }''')
open(p, 'w', encoding='utf-8').write(s)

# ---- winhttp.c：清理 WebSocketReceive 与 AddRequestHeaders ----
p = os.path.join(D, 'winhttp.c')
s = open(p, encoding='utf-8').read()
s = s.replace('int XizhaoWsRecv(int wsid, char* buf, int cap, int timeout_ms, int* type_out);',
              'int XizhaoWsRecv(int wsid, char* buf, int cap, int timeout_ms, int* type_out, int* out_len);')
s = s.replace('''    int clen = (int)strlen(u);
    x_append(&r->headers, &(int){0}, u, 0); /* noop to keep type */
    {
        size_t old = r->headers ? strlen(r->headers) : 0;
        char* nh = (char*)realloc(r->headers, old + (size_t)clen + 1);
        if (nh) {
            memcpy(nh + old, u, (size_t)clen);
            nh[old + (size_t)clen] = 0;
            r->headers = nh;
        }
    }
    free(u);
    return TRUE;''', '''    int clen = (int)strlen(u);
    size_t old = r->headers ? strlen(r->headers) : 0;
    char* nh = (char*)realloc(r->headers, old + (size_t)clen + 1);
    if (nh) {
        memcpy(nh + old, u, (size_t)clen);
        nh[old + (size_t)clen] = 0;
        r->headers = nh;
    }
    free(u);
    return TRUE;''')
s = s.replace('''    int t = 0;
    int rc = XizhaoWsRecv(w->wsid, (char*)buf, (int)len, w->recv_timeout_ms, &t);
    if (rc == 1) return ERROR_WINHTTP_TIMEOUT;
    if (rc == 2) {
        if (bytesRead) *bytesRead = 0;
        if (type) *type = WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE;
        return ERROR_SUCCESS;
    }
    if (bytesRead) {
        char* b = (char*)buf;
        b[len < 1 ? 0 : 0] = b[0]; /* noop */
        *bytesRead = (DWORD)wcslen_utf8_bounded(b, len);
    }
    if (type) *type = WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE;
    return ERROR_SUCCESS;''', '''    int t = 0, got = 0;
    int rc = XizhaoWsRecv(w->wsid, (char*)buf, (int)len, w->recv_timeout_ms, &t, &got);
    if (rc == 1) return ERROR_WINHTTP_TIMEOUT;
    if (rc == 2) {
        if (bytesRead) *bytesRead = 0;
        if (type) *type = WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE;
        return ERROR_SUCCESS;
    }
    if (bytesRead) *bytesRead = (DWORD)got;
    if (type) *type = WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE;
    return ERROR_SUCCESS;''')
open(p, 'w', encoding='utf-8').write(s)

# ---- ohos_compat.c：去掉占位 XizhaoBackendStart/Stop/Version（由 hm_main.c 提供） ----
p = os.path.join(D, 'ohos_compat.c')
s = open(p, encoding='utf-8').read()
import re
s = re.sub(r'int XizhaoBackendStart\(const char\* dataDir\) \{.*?\n\}\n', '', s, flags=re.S)
s = re.sub(r'int XizhaoBackendStop\(void\) \{.*?\n\}\n', '', s, flags=re.S)
s = re.sub(r'const char\* XizhaoBackendVersion\(void\) \{.*?\n\}\n', '', s, flags=re.S)
# 删除旧的 g_started/g_lock（占位遗留）如存在
s = s.replace('static volatile int g_started = 0;\nstatic pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;\n', '')
# 路径归一化：对路径类 API 把反斜杠转成正斜杠
if 'x_path_u8' not in s:
    s = s.replace('/* ---------------- 基础目录 ---------------- */', '''static char* x_path_u8(LPCWSTR path) {
    char* u = X_W2U8_Alloc(path);
    if (u) { for (char* q = u; *q; ++q) if (*q == '\\\\') *q = '/'; }
    return u;
}

/* ---------------- 基础目录 ---------------- */''')
    for a, b in [
        ('FILE* X_wfopen(const wchar_t* path, const wchar_t* mode) {\n    char* p = X_W2U8_Alloc(path);',
         'FILE* X_wfopen(const wchar_t* path, const wchar_t* mode) {\n    char* p = x_path_u8(path);'),
        ('HANDLE CreateFileW(LPCWSTR path, DWORD access, DWORD share, LPVOID sa, DWORD disp, DWORD flags, HANDLE templ) {\n    (void)share; (void)sa; (void)flags; (void)templ;\n    char* u = X_W2U8_Alloc(path);',
         'HANDLE CreateFileW(LPCWSTR path, DWORD access, DWORD share, LPVOID sa, DWORD disp, DWORD flags, HANDLE templ) {\n    (void)share; (void)sa; (void)flags; (void)templ;\n    char* u = x_path_u8(path);'),
        ('BOOL DeleteFileW(LPCWSTR path) {\n    char* u = X_W2U8_Alloc(path);',
         'BOOL DeleteFileW(LPCWSTR path) {\n    char* u = x_path_u8(path);'),
        ('BOOL MoveFileExW(LPCWSTR src, LPCWSTR dst, DWORD flags) {\n    char* s = X_W2U8_Alloc(src);\n    char* d = X_W2U8_Alloc(dst);',
         'BOOL MoveFileExW(LPCWSTR src, LPCWSTR dst, DWORD flags) {\n    char* s = x_path_u8(src);\n    char* d = x_path_u8(dst);'),
        ('BOOL CopyFileW(LPCWSTR src, LPCWSTR dst, BOOL fail_if_exists) {\n    char* s = X_W2U8_Alloc(src);\n    char* d = X_W2U8_Alloc(dst);',
         'BOOL CopyFileW(LPCWSTR src, LPCWSTR dst, BOOL fail_if_exists) {\n    char* s = x_path_u8(src);\n    char* d = x_path_u8(dst);'),
        ('BOOL CreateDirectoryW(LPCWSTR path, LPVOID sa) {\n    (void)sa;\n    char* u = X_W2U8_Alloc(path);',
         'BOOL CreateDirectoryW(LPCWSTR path, LPVOID sa) {\n    (void)sa;\n    char* u = x_path_u8(path);'),
        ('BOOL RemoveDirectoryW(LPCWSTR path) {\n    char* u = X_W2U8_Alloc(path);',
         'BOOL RemoveDirectoryW(LPCWSTR path) {\n    char* u = x_path_u8(path);'),
        ('DWORD GetFileAttributesW(LPCWSTR path) {\n    char* u = X_W2U8_Alloc(path);',
         'DWORD GetFileAttributesW(LPCWSTR path) {\n    char* u = x_path_u8(path);'),
        ('HANDLE FindFirstFileW(LPCWSTR pattern, WIN32_FIND_DATAW* data) {\n    char* u = X_W2U8_Alloc(pattern);',
         'HANDLE FindFirstFileW(LPCWSTR pattern, WIN32_FIND_DATAW* data) {\n    char* u = x_path_u8(pattern);'),
        ('BOOL GetFileAttributesExW(LPCWSTR path, int infoLevel, LPVOID data) {\n    (void)infoLevel;\n    if (!path || !data) return FALSE;\n    char* u = X_W2U8_Alloc(path);',
         'BOOL GetFileAttributesExW(LPCWSTR path, int infoLevel, LPVOID data) {\n    (void)infoLevel;\n    if (!path || !data) return FALSE;\n    char* u = x_path_u8(path);'),
    ]:
        if a in s:
            s = s.replace(a, b)
    # XizhaoSetBaseDir 里 chdir
    s = s.replace('    mkdir(g_base_dir, 0777);\n}\nconst char* XizhaoGetBaseDir', '    mkdir(g_base_dir, 0777);\n    chdir(g_base_dir);\n}\nconst char* XizhaoGetBaseDir')
    # GetFullPathNameW 用 x_path_u8
    s = s.replace('DWORD GetFullPathNameW(LPCWSTR path, DWORD nBufferLength, LPWSTR buffer, LPWSTR* filePart) {\n    if (!path) return 0;\n    char* u = X_W2U8_Alloc(path);',
                  'DWORD GetFullPathNameW(LPCWSTR path, DWORD nBufferLength, LPWSTR buffer, LPWSTR* filePart) {\n    if (!path) return 0;\n    char* u = x_path_u8(path);')
open(p, 'w', encoding='utf-8').write(s)

# ---- hm_main.c ----
hm = r'''/* 鸿蒙端后端启动入口：替换 Windows 版 main.c 的 Win32 窗口/WebView2 壳，直接启动 4 个本地服务。 */
#include "ohos_compat.h"
#include "db.h"
#include "ai.h"
#include "agents.h"
#include "sync_server.h"
#include "agent_api.h"
#include "ingest_api.h"
#include "voice_identity_api.h"
#include <string.h>
#include <stdio.h>

static int g_started = 0;

int XizhaoBackendStart(const char* dataDir) {
    if (g_started) return 0;
    if (!dataDir || !*dataDir) return -1;
    XizhaoSetBaseDir(dataDir);
    if (!DbOpen()) return -2;
    AiInit();
    AgentRecoverStaleProposals();
    {
        char serr[256] = {0};
        if (!SyncServerStart(8765, serr, sizeof(serr))) { fprintf(stderr, "sync: %s\n", serr); return -3; }
        if (!AgentApiStart(8766, serr, sizeof(serr))) { fprintf(stderr, "agent: %s\n", serr); return -4; }
        if (!IngestApiStart(8767, serr, sizeof(serr))) { fprintf(stderr, "ingest: %s\n", serr); return -5; }
        if (!VoiceIdentityApiStart(8768, serr, sizeof(serr))) { fprintf(stderr, "voice: %s\n", serr); return -6; }
    }
    g_started = 1;
    return 0;
}

int XizhaoBackendStop(void) {
    if (!g_started) return 0;
    SyncServerStop();
    AgentApiStop();
    IngestApiStop();
    VoiceIdentityApiStop();
    DbClose();
    g_started = 0;
    return 0;
}

const char* XizhaoBackendVersion(void) {
    return "7.0.0-harmony";
}
'''
open(os.path.join(D, 'hm_main.c'), 'w', encoding='utf-8').write(hm)

# ---- try_build.sh 增加 http_bridge.c / winhttp.c / win_crypto.c / ohos_compat.c 的编译验证 ----
print('patch3 ok')
