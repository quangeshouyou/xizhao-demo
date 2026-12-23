/* scripts/test_origin_guard.c - origin_guard 模块自测
 * 编译: cl /nologo /MT /utf-8 test_origin_guard.c origin_guard.c ws2_32.lib /Fe:test_origin_guard.exe
 */
#define _CRT_SECURE_NO_WARNINGS
#include "../origin_guard.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <stdio.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; printf("  [PASS] %s\n", msg); } \
    else { g_fail++; printf("  [FAIL] %s (line %d)\n", msg, __LINE__); } \
} while (0)

int main(void) {
    char reason[256];
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    printf("== Origin ==\n");
    CHECK(OriginGuardOriginAllowed(NULL) == 1, "Origin 缺失允许");
    CHECK(OriginGuardOriginAllowed("") == 1, "Origin 空串允许");
    CHECK(OriginGuardOriginAllowed("https://app.local") == 1, "https://app.local 允许");
    CHECK(OriginGuardOriginAllowed("HTTPS://APP.LOCAL") == 1, "Origin 大小写不敏感");
    CHECK(OriginGuardOriginAllowed("null") == 0, "Origin null 拒绝");
    CHECK(OriginGuardOriginAllowed("http://app.local") == 0, "http://app.local 拒绝");
    CHECK(OriginGuardOriginAllowed("https://app.local.evil.com") == 0, "前缀混淆域名拒绝");
    CHECK(OriginGuardOriginAllowed("https://evil.com") == 0, "跨站 Origin 拒绝");
    CHECK(OriginGuardOriginAllowed("file://") == 0, "file:// 拒绝");

    printf("== Host ==\n");
    CHECK(OriginGuardHostAllowed("localhost") == 1, "localhost 允许");
    CHECK(OriginGuardHostAllowed("localhost:8767") == 1, "localhost:8767 允许");
    CHECK(OriginGuardHostAllowed("127.0.0.1:8765") == 1, "127.0.0.1:8765 允许");
    CHECK(OriginGuardHostAllowed("[::1]:8767") == 1, "[::1]:8767 允许");
    CHECK(OriginGuardHostAllowed("[::1]") == 1, "[::1] 允许");
    CHECK(OriginGuardHostAllowed("app.local") == 1, "app.local 允许");
    CHECK(OriginGuardHostAllowed("app.local:8768") == 1, "app.local:8768 允许");
    CHECK(OriginGuardHostAllowed(NULL) == 0, "Host 缺失拒绝");
    CHECK(OriginGuardHostAllowed("") == 0, "Host 空串拒绝");
    CHECK(OriginGuardHostAllowed("evil.com") == 0, "外部域名拒绝");
    CHECK(OriginGuardHostAllowed("localhost.evil.com") == 0, "localhost 前缀混淆拒绝");
    CHECK(OriginGuardHostAllowed("evil-localhost") == 0, "后缀混淆拒绝");
    CHECK(OriginGuardHostAllowed("user@localhost") == 0, "userinfo 拒绝");
    CHECK(OriginGuardHostAllowed("localhost:0") == 0, "端口 0 拒绝");
    CHECK(OriginGuardHostAllowed("localhost:99999") == 0, "端口越界拒绝");
    CHECK(OriginGuardHostAllowed("localhost:abc") == 0, "非数字端口拒绝");
    CHECK(OriginGuardHostAllowed("localhost:80/x") == 0, "Host 含路径拒绝");
    CHECK(OriginGuardHostAllowed("127.0.0.2") == 0, "非 127.0.0.1 回环拒绝");
    CHECK(OriginGuardHostAllowed("[::2]") == 0, "非 ::1 IPv6 拒绝");
    CHECK(OriginGuardHostAllowed("localhost.") == 0, "尾点域名拒绝");

    printf("== Local LAN IP ==\n");
    {
        char name[256] = {0};
        char lanip[64] = {0};
        if (gethostname(name, sizeof(name) - 1) == 0) {
            struct addrinfo hints, *res = NULL;
            memset(&hints, 0, sizeof(hints));
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_STREAM;
            if (getaddrinfo(name, NULL, &hints, &res) == 0 && res) {
                for (struct addrinfo* ai = res; ai; ai = ai->ai_next) {
                    struct sockaddr_in* sin = (struct sockaddr_in*)ai->ai_addr;
                    char b[64] = {0};
                    if (inet_ntop(AF_INET, &sin->sin_addr, b, sizeof(b)) && strcmp(b, "127.0.0.1") != 0) {
                        strncpy(lanip, b, sizeof(lanip) - 1);
                        break;
                    }
                }
                freeaddrinfo(res);
            }
        }
        if (lanip[0]) {
            char hostp[96];
            snprintf(hostp, sizeof(hostp), "%s:8767", lanip);
            CHECK(OriginGuardHostAllowed(hostp) == 1, "本机 LAN IP:端口 允许");
            printf("    (LAN IP = %s)\n", lanip);
        } else {
            printf("  [SKIP] 未能解析本机非回环 IPv4，跳过 LAN IP 用例\n");
        }
    }

    printf("== Full Check ==\n");
    CHECK(OriginGuardCheck("POST", "/api/x", "127.0.0.1:8765", NULL, NULL) == 0, "缺 Origin + 合法 Host 允许");
    CHECK(OriginGuardCheck("GET", "/ping", "localhost:8767", "https://app.local", "sid=1") == 0, "合法 Origin+Host+Cookie 允许");
    CHECK(OriginGuardCheck("POST", "/api/x", "127.0.0.1:8765", "https://evil.com", NULL) == 403, "跨站 Origin 返回 403");
    CHECK(OriginGuardCheck("POST", "/api/x", "127.0.0.1:8765", "null", NULL) == 403, "Origin null 返回 403");
    CHECK(OriginGuardCheck("POST", "/api/x", "evil.com:8765", "https://app.local", NULL) == 403, "非法 Host 返回 403");
    CHECK(OriginGuardCheck("POST", "/api/x", NULL, "https://app.local", NULL) == 403, "缺 Host 返回 403");
    CHECK(OriginGuardCheck("POST", "/api/x", "127.0.0.1:8765", NULL, "a=1\r\nX: y") == 403, "Cookie 含 CRLF 返回 403");
    {
        int rc = OriginGuardCheckEx("GET", "/", "evil.com", NULL, NULL, reason, (int)sizeof(reason));
        CHECK(rc == 403 && reason[0] != 0, "CheckEx 返回原因");
        printf("    reason: %s\n", reason);
    }

    WSACleanup();
    printf("\nSUMMARY pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
