/* origin_guard.c - HTTP 服务统一 Origin / Host 防护实现 */
#define _CRT_SECURE_NO_WARNINGS
#include "origin_guard.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

static void OgSetReason(char* reason, int cap, const char* msg) {
    if (!reason || cap <= 0) return;
    _snprintf(reason, (size_t)cap, "%s", msg ? msg : "");
    reason[cap - 1] = 0;
}

/* 去除首尾空白，拷贝到 out；返回 0 表示超长/非法控制字符 */
static int OgTrimCopy(const char* in, char* out, int cap) {
    if (!out || cap <= 0) return 0;
    out[0] = 0;
    if (!in) return 1;
    while (*in == ' ' || *in == '\t') in++;
    size_t len = strlen(in);
    while (len > 0 && (in[len - 1] == ' ' || in[len - 1] == '\t')) len--;
    if ((int)len >= cap) return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c < 0x20 || c == 0x7f) return 0;
        out[i] = (char)c;
    }
    out[len] = 0;
    return 1;
}

/* 解析并校验端口字符串（纯数字，1..65535） */
static int OgValidPort(const char* p) {
    if (!p || !p[0]) return 0;
    int n = 0;
    long v = 0;
    for (; *p; p++, n++) {
        if (n >= 5 || *p < '0' || *p > '9') return 0;
        v = v * 10 + (*p - '0');
    }
    return v >= 1 && v <= 65535;
}

static int OgIsDottedIPv4(const char* h) {
    int dots = 0, digits = 0, part = 0;
    for (const char* p = h; *p; p++) {
        if (*p >= '0' && *p <= '9') {
            part = part * 10 + (*p - '0');
            if (++digits > 3 || part > 255) return 0;
        } else if (*p == '.') {
            if (digits == 0) return 0;
            dots++;
            if (dots > 3) return 0;
            part = 0;
            digits = 0;
        } else {
            return 0;
        }
    }
    return dots == 3 && digits > 0;
}

/* 枚举本机全部网卡地址（GetAdaptersAddresses，动态加载 iphlpapi.dll 以不增加链接依赖），
 * 判断 Host 头中的 IP 是否为本机接口地址。 */
typedef ULONG (WINAPI *OgGaaFn)(ULONG, ULONG, PVOID, PIP_ADAPTER_ADDRESSES, PULONG);
static int OgIsLocalInterfaceAddr(const char* hostLower, int wantV6) {
    HMODULE hm;
    OgGaaFn gaa;
    ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG size = 16384;
    PIP_ADAPTER_ADDRESSES addrs = NULL;
    ULONG rc;
    int hit = 0;
    unsigned char v6Host[16];
    if (!hostLower || !hostLower[0]) return 0;
    if (wantV6) {
        if (InetPtonA(AF_INET6, hostLower, v6Host) != 1) return 0;
    } else {
        if (!OgIsDottedIPv4(hostLower)) return 0;
    }
    hm = LoadLibraryW(L"iphlpapi.dll");
    if (!hm) return 0;
    gaa = (OgGaaFn)(void*)GetProcAddress(hm, "GetAdaptersAddresses");
    if (!gaa) { FreeLibrary(hm); return 0; }
    for (int attempt = 0; attempt < 3; attempt++) {
        addrs = (PIP_ADAPTER_ADDRESSES)malloc(size);
        if (!addrs) break;
        rc = gaa(wantV6 ? AF_INET6 : AF_INET, flags, NULL, addrs, &size);
        if (rc == NO_ERROR) break;
        free(addrs);
        addrs = NULL;
        if (rc != ERROR_BUFFER_OVERFLOW) break;
    }
    if (addrs) {
        PIP_ADAPTER_ADDRESSES a;
        for (a = addrs; a && !hit; a = a->Next) {
            PIP_ADAPTER_UNICAST_ADDRESS u;
            for (u = a->FirstUnicastAddress; u && !hit; u = u->Next) {
                struct sockaddr* sa = u->Address.lpSockaddr;
                if (!sa) continue;
                if (!wantV6 && sa->sa_family == AF_INET) {
                    char buf[64] = { 0 };
                    struct sockaddr_in* sin = (struct sockaddr_in*)sa;
                    if (inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf)) &&
                        _stricmp(buf, hostLower) == 0) hit = 1;
                } else if (wantV6 && sa->sa_family == AF_INET6) {
                    struct sockaddr_in6* s6 = (struct sockaddr_in6*)sa;
                    if (memcmp(&s6->sin6_addr, v6Host, 16) == 0) hit = 1;
                }
            }
        }
        free(addrs);
    }
    FreeLibrary(hm);
    return hit;
}
static int OgIsLocalInterfaceIPv4(const char* hostLower) {
    return OgIsLocalInterfaceAddr(hostLower, 0);
}
static int OgIsLocalInterfaceIPv6(const char* hostLower) {
    return OgIsLocalInterfaceAddr(hostLower, 1);
}

/* Host 头校验：可带端口；仅允许 localhost / 127.0.0.1 / [::1] / app.local / 本机 IPv4 */
static int OgHostCheck(const char* raw, const char* pre, char* reason, int rcap) {
    if (!raw || !raw[0]) {
        OgSetReason(reason, rcap, "缺少 Host 请求头");
        return 0;
    }
    /* 拒绝空白/控制字符/用户信息/路径等 */
    for (const char* p = raw; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c <= 0x20 || c >= 0x7f) {
            OgSetReason(reason, rcap, "Host 含非法字符");
            return 0;
        }
        if (*p == '@' || *p == '/' || *p == '\\' || *p == '#' || *p == '?') {
            OgSetReason(reason, rcap, "Host 含非法字符");
            return 0;
        }
    }
    char host[256] = { 0 };
    const char* portStr = NULL;
    if (raw[0] == '[') {
        const char* close = strchr(raw, ']');
        if (!close) {
            OgSetReason(reason, rcap, "Host IPv6 格式非法");
            return 0;
        }
        size_t hl = (size_t)(close - raw - 1);
        if (hl == 0 || hl >= sizeof(host)) {
            OgSetReason(reason, rcap, "Host IPv6 格式非法");
            return 0;
        }
        memcpy(host, raw + 1, hl);
        host[hl] = 0;
        if (close[1]) {
            if (close[1] != ':' || !OgValidPort(close + 2)) {
                OgSetReason(reason, rcap, "Host 端口非法");
                return 0;
            }
            portStr = close + 2;
        }
        if (_stricmp(host, "::1") != 0 && !OgIsLocalInterfaceIPv6(host)) {
            OgSetReason(reason, rcap, "Host 不允许");
            return 0;
        }
        return 1;
    }
    const char* colon = strchr(raw, ':');
    if (colon) {
        if (strchr(colon + 1, ':')) {
            OgSetReason(reason, rcap, "Host 含多个冒号");
            return 0;
        }
        size_t hl = (size_t)(colon - raw);
        if (hl == 0 || hl >= sizeof(host)) {
            OgSetReason(reason, rcap, "Host 格式非法");
            return 0;
        }
        memcpy(host, raw, hl);
        host[hl] = 0;
        if (!OgValidPort(colon + 1)) {
            OgSetReason(reason, rcap, "Host 端口非法");
            return 0;
        }
        portStr = colon + 1;
    } else {
        if (strlen(raw) >= sizeof(host)) {
            OgSetReason(reason, rcap, "Host 过长");
            return 0;
        }
        strcpy(host, raw);
    }
    (void)portStr;
    for (char* q = host; *q; q++) {
        unsigned char c = (unsigned char)*q;
        if (c >= 'A' && c <= 'Z') { *q = (char)(c - 'A' + 'a'); continue; }
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-') continue;
        OgSetReason(reason, rcap, "Host 字符非法");
        return 0;
    }
    if (!host[0] || host[0] == '.' || host[strlen(host) - 1] == '.') {
        OgSetReason(reason, rcap, "Host 不允许");
        return 0;
    }
    if (!strcmp(host, "localhost") || !strcmp(host, "127.0.0.1") || !strcmp(host, "app.local"))
        return 1;
    if (OgIsLocalInterfaceIPv4(host))
        return 1;
    (void)pre;
    OgSetReason(reason, rcap, "Host 不允许（疑似 DNS rebinding/跨站请求）");
    return 0;
}

int OriginGuardOriginAllowed(const char* originHeader) {
    char buf[256];
    if (!originHeader || !originHeader[0]) return 1; /* 缺失视为本机非浏览器客户端 */
    if (!OgTrimCopy(originHeader, buf, (int)sizeof(buf))) return 0;
    if (!buf[0]) return 1;
    if (_stricmp(buf, "https://app.local") == 0) return 1;
    return 0; /* 包含 "null"、http://、file://、其他来源 */
}

int OriginGuardHostAllowed(const char* hostHeader) {
    char buf[256];
    char reason[128];
    reason[0] = 0;
    if (!hostHeader || !hostHeader[0]) return 0; /* 无 Host 一律拒绝 */
    if (!OgTrimCopy(hostHeader, buf, (int)sizeof(buf))) return 0;
    return OgHostCheck(buf, NULL, reason, (int)sizeof(reason));
}

int OriginGuardCheckEx(const char* method, const char* path, const char* hostHeader,
                       const char* originHeader, const char* cookieHeader,
                       char* reason, int reasonCap) {
    (void)method;
    (void)path;
    if (reason && reasonCap > 0) reason[0] = 0;

    /* 1) Origin：允许 https://app.local 或与 Host 完全一致的同源页面（如手机上传页 http://<局域网IP>:8767） */
    if (originHeader && originHeader[0]) {
        char ob[256];
        if (!OgTrimCopy(originHeader, ob, (int)sizeof(ob))) {
            OgSetReason(reason, reasonCap, "Origin 含非法字符");
            return 403;
        }
        if (ob[0] && _stricmp(ob, "https://app.local") != 0) {
            int sameOrigin = 0;
            const char* auth = NULL;
            if (_strnicmp(ob, "http://", 7) == 0) auth = ob + 7;
            else if (_strnicmp(ob, "https://", 8) == 0) auth = ob + 8;
            if (auth && hostHeader && hostHeader[0]) {
                char hb2[256];
                if (OgTrimCopy(hostHeader, hb2, (int)sizeof(hb2))) {
                    size_t al = strcspn(auth, "/?#");
                    if (al > 0 && al < 200 && strcspn(hb2, "/?#") == strlen(hb2)) {
                        if (strlen(hb2) == al && _strnicmp(auth, hb2, al) == 0) sameOrigin = 1;
                    }
                }
            }
            if (!sameOrigin) {
                OgSetReason(reason, reasonCap, "Origin 不允许（仅允许 https://app.local 或同源请求）");
                return 403;
            }
        }
    }

    /* 2) Host：必须为受信本机/应用主机 */
    if (!hostHeader || !hostHeader[0]) {
        OgSetReason(reason, reasonCap, "缺少 Host 请求头");
        return 403;
    }
    {
        char hb[256];
        if (!OgTrimCopy(hostHeader, hb, (int)sizeof(hb))) {
            OgSetReason(reason, reasonCap, "Host 含非法字符");
            return 403;
        }
        if (!OgHostCheck(hb, NULL, reason, reasonCap)) return 403;
    }

    /* 3) Cookie：保留参数，仅拒绝控制字符（防头注入），不作来源判定 */
    if (cookieHeader && cookieHeader[0]) {
        for (const char* p = cookieHeader; *p; p++) {
            unsigned char c = (unsigned char)*p;
            if (c == '\r' || c == '\n' || c == 0) {
                OgSetReason(reason, reasonCap, "Cookie 含非法控制字符");
                return 403;
            }
        }
    }
    return 0;
}

int OriginGuardCheck(const char* method, const char* path, const char* hostHeader,
                     const char* originHeader, const char* cookieHeader) {
    return OriginGuardCheckEx(method, path, hostHeader, originHeader, cookieHeader, NULL, 0);
}
