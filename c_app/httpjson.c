#define _CRT_SECURE_NO_WARNINGS
#include "httpjson.h"
#include <windows.h>
#include <winhttp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static wchar_t* W(const char* s) {
    if (!s) return NULL;
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n <= 0) return NULL;
    wchar_t* w = (wchar_t*)malloc((size_t)n * sizeof(wchar_t));
    if (w) MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}

static int Request(const wchar_t* method, const char* url, const char* headers, const char* body,
                   char* out, int cap, char* err, int ecap) {
    if (out && cap > 0) out[0] = 0;
    if (err && ecap > 0) err[0] = 0;
    if (!url || !url[0]) { if (err) snprintf(err, ecap, "URL 为空"); return -1; }
    wchar_t* wurl = W(url);
    if (!wurl) { if (err) snprintf(err, ecap, "URL 转换失败"); return -1; }

    URL_COMPONENTS uc;
    ZeroMemory(&uc, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    uc.dwHostNameLength = (DWORD)-1;
    uc.dwUrlPathLength = (DWORD)-1;
    uc.dwExtraInfoLength = (DWORD)-1;
    if (!WinHttpCrackUrl(wurl, 0, 0, &uc)) {
        if (err) snprintf(err, ecap, "URL 解析失败");
        free(wurl); return -1;
    }
    wchar_t host[256] = {0}, path[2048] = {0};
    wcsncpy(host, uc.lpszHostName, uc.dwHostNameLength < 255 ? uc.dwHostNameLength : 255);
    size_t pl = 0;
    if (uc.lpszUrlPath && uc.dwUrlPathLength) {
        size_t n = uc.dwUrlPathLength < 1000 ? uc.dwUrlPathLength : 1000;
        wcsncpy(path, uc.lpszUrlPath, n); pl = wcslen(path);
    }
    if (!pl) { path[0] = L'/'; path[1] = 0; pl = 1; }
    if (uc.lpszExtraInfo && uc.dwExtraInfoLength && pl + uc.dwExtraInfoLength < 2047) {
        wcsncat(path, uc.lpszExtraInfo, uc.dwExtraInfoLength);
    }
    BOOL secure = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    INTERNET_PORT port = uc.nPort;

    HINTERNET hs = WinHttpOpen(L"Xizhao/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                               WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hs) { if (err) snprintf(err, ecap, "WinHTTP 初始化失败"); free(wurl); return -1; }
    WinHttpSetTimeouts(hs, 15000, 15000, 60000, 60000);
    HINTERNET hc = WinHttpConnect(hs, host, port, 0);
    HINTERNET hr = hc ? WinHttpOpenRequest(hc, method, path, NULL,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0) : NULL;
    int status = -1;
    if (hr) {
        wchar_t* wh = W(headers);
        if (wh && wh[0]) WinHttpAddRequestHeaders(hr, wh, (DWORD)-1L, WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
        free(wh);
        const char* b = body ? body : "";
        BOOL ok = WinHttpSendRequest(hr, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
            body ? (LPVOID)b : WINHTTP_NO_REQUEST_DATA, (DWORD)strlen(b), (DWORD)strlen(b), 0);
        if (ok) ok = WinHttpReceiveResponse(hr, NULL);
        if (ok) {
            DWORD sc = 0, sz = sizeof(sc);
            WinHttpQueryHeaders(hr, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &sc, &sz, WINHTTP_NO_HEADER_INDEX);
            status = (int)sc;
            int total = 0;
            for (;;) {
                DWORD avail = 0;
                if (!WinHttpQueryDataAvailable(hr, &avail) || avail == 0) break;
                if (total >= cap - 1) break;
                DWORD want = avail;
                if ((int)want > cap - 1 - total) want = (DWORD)(cap - 1 - total);
                DWORD got = 0;
                if (!WinHttpReadData(hr, out + total, want, &got) || got == 0) break;
                total += (int)got;
            }
            out[total] = 0;
        }
        WinHttpCloseHandle(hr);
    }
    if (hc) WinHttpCloseHandle(hc);
    WinHttpCloseHandle(hs);
    free(wurl);
    if (status < 0 && err && !err[0]) snprintf(err, ecap, "网络请求失败");
    return status;
}

int HttpJsonPost(const char* url, const char* headers, const char* body,
                 char* out, int cap, char* err, int ecap) {
    return Request(L"POST", url, headers, body, out, cap, err, ecap);
}
int HttpJsonGet(const char* url, const char* headers,
                char* out, int cap, char* err, int ecap) {
    return Request(L"GET", url, headers, NULL, out, cap, err, ecap);
}
