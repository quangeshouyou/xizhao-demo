# -*- coding: utf-8 -*-
"""生成 OHOS 兼容层的小型 Windows 头文件（windows.h / winsock2.h / winhttp.h 等）。"""
import os
D = os.path.dirname(os.path.abspath(__file__))


def W(name, content):
    with open(os.path.join(D, name), 'w', encoding='utf-8', newline='\n') as f:
        f.write(content)
    print('wrote', name)


W('windows.h', r'''#pragma once
#include "ohos_compat.h"
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN 1
#endif
''')

W('winsock2.h', r'''#pragma once
#include "ohos_compat.h"
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/select.h>
#include <sys/time.h>

typedef int SOCKET;
#define INVALID_SOCKET (~(SOCKET)0)
#define SOCKET_ERROR (-1)
#define WSADATA_DUMMY 0
typedef struct WSADATA { int unused; } WSADATA;
#define MAKEWORD(a, b) ((WORD)(((BYTE)((a) & 0xff)) | ((WORD)((BYTE)((b) & 0xff))) << 8))
#define WSAStartup(ver, wsadata) (0)
#define WSACleanup() (0)
#define WSAGetLastError() errno
#define WSASetLastError(e) (errno = (e))
#define closesocket close
#define ioctlsocket(fd, cmd, argp) X_ioctlsocket(fd, cmd, argp)
#define WSAEWOULDBLOCK EWOULDBLOCK
#define WSAETIMEDOUT ETIMEDOUT
#define WSAECONNRESET ECONNRESET
#define WSAECONNREFUSED ECONNREFUSED
#define WSAENOTCONN ENOTCONN
#define WSAEINTR EINTR
#define SD_BOTH SHUT_RDWR
#define SO_REUSEADDR_ SO_REUSEADDR
#define FIONBIO 0x5421
#define TCP_NODELAY_ TCP_NODELAY

#ifdef __cplusplus
extern "C" {
#endif
int X_ioctlsocket(SOCKET s, long cmd, unsigned long* argp);
#ifdef __cplusplus
}
#endif
''')

W('ws2tcpip.h', r'''#pragma once
#include "winsock2.h"
''')

W('process.h', r'''#pragma once
#include "ohos_compat.h"
#include <unistd.h>
''')

W('iphlpapi.h', r'''#pragma once
#include "ohos_compat.h"
''')

W('shellapi.h', r'''#pragma once
#include "ohos_compat.h"
#define ShellExecuteW(a, b, c, d, e, f) ((HANDLE)0)
''')

W('commctrl.h', r'''#pragma once
#include "ohos_compat.h"
''')

W('windowsx.h', r'''#pragma once
#include "ohos_compat.h"
''')

W('bcrypt.h', r'''#pragma once
#include "ohos_compat.h"

typedef void* BCRYPT_ALG_HANDLE;
typedef void* BCRYPT_HASH_HANDLE;

#define BCRYPT_SHA256_ALGORITHM L"SHA256"
#define BCRYPT_SHA1_ALGORITHM L"SHA1"
#define BCRYPT_SHA512_ALGORITHM L"SHA512"
#define BCRYPT_MD5_ALGORITHM L"MD5"
#define BCRYPT_RNG_ALGORITHM L"RNG"
#define BCRYPT_USE_SYSTEM_PREFERRED_RNG 0x00000002
#define BCRYPT_ALG_HANDLE_HMAC_FLAG 0x00000008

#ifdef __cplusplus
extern "C" {
#endif
NTSTATUS BCryptOpenAlgorithmProvider(BCRYPT_ALG_HANDLE* phAlg, LPCWSTR alg, LPCWSTR impl, ULONG flags);
NTSTATUS BCryptCloseAlgorithmProvider(BCRYPT_ALG_HANDLE hAlg, ULONG flags);
NTSTATUS BCryptCreateHash(BCRYPT_ALG_HANDLE hAlg, BCRYPT_HASH_HANDLE* phHash, BYTE* obj, ULONG cbObj,
                          BYTE* secret, ULONG cbSecret, ULONG flags);
NTSTATUS BCryptHashData(BCRYPT_HASH_HANDLE hHash, BYTE* data, ULONG len, ULONG flags);
NTSTATUS BCryptFinishHash(BCRYPT_HASH_HANDLE hHash, BYTE* out, ULONG outLen, ULONG flags);
NTSTATUS BCryptDestroyHash(BCRYPT_HASH_HANDLE hHash);
NTSTATUS BCryptGenRandom(BCRYPT_ALG_HANDLE hAlg, BYTE* buf, ULONG len, ULONG flags);
NTSTATUS BCryptDeriveKeyPBKDF2(BCRYPT_ALG_HANDLE hAlg, BYTE* pwd, ULONG pwdLen, BYTE* salt, ULONG saltLen,
                               ULONGLONG iter, BYTE* out, ULONG outLen, ULONG flags);
#ifdef __cplusplus
}
#endif
''')

W('wincrypt.h', r'''#pragma once
#include "ohos_compat.h"

typedef struct _DATA_BLOB { DWORD cbData; BYTE* pbData; } DATA_BLOB;
#define CRYPTPROTECT_UI_FORBIDDEN 0x1
#define CRYPT_STRING_BASE64 0x00000001
#define CRYPT_STRING_NOCRLF 0x40000000

#ifdef __cplusplus
extern "C" {
#endif
BOOL CryptProtectData(DATA_BLOB* pDataIn, LPCWSTR szDataDescr, DATA_BLOB* pOptionalEntropy,
                      LPVOID pvReserved, LPVOID pPromptStruct, DWORD dwFlags, DATA_BLOB* pDataOut);
BOOL CryptUnprotectData(DATA_BLOB* pDataIn, LPWSTR* ppszDataDescr, DATA_BLOB* pOptionalEntropy,
                        LPVOID pvReserved, LPVOID pPromptStruct, DWORD dwFlags, DATA_BLOB* pDataOut);
BOOL CryptStringToBinaryA(const char* pszString, DWORD cchString, DWORD dwFlags, BYTE* pbBinary,
                          DWORD* pcbBinary, DWORD* pdwSkip, DWORD* pdwFlags);
BOOL CryptBinaryToStringA(const BYTE* pbBinary, DWORD cbBinary, DWORD dwFlags, char* pszString,
                          DWORD* pcchString);
#ifdef __cplusplus
}
#endif
''')

W('winhttp.h', r'''#pragma once
#include "ohos_compat.h"

typedef void* HINTERNET;
typedef WORD INTERNET_PORT;
typedef struct {
    DWORD dwStructSize;
    LPWSTR lpszScheme;
    DWORD dwSchemeLength;
    DWORD nScheme;
    LPWSTR lpszHostName;
    DWORD dwHostNameLength;
    INTERNET_PORT nPort;
    LPWSTR lpszUserName;
    DWORD dwUserNameLength;
    LPWSTR lpszPassword;
    DWORD dwPasswordLength;
    LPWSTR lpszUrlPath;
    DWORD dwUrlPathLength;
    LPWSTR lpszExtraInfo;
    DWORD dwExtraInfoLength;
} URL_COMPONENTS;

#define INTERNET_SCHEME_HTTP 1
#define INTERNET_SCHEME_HTTPS 2
#define WINHTTP_ACCESS_TYPE_DEFAULT_PROXY 0
#define WINHTTP_ACCESS_TYPE_NO_PROXY 1
#define WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY 4
#define WINHTTP_NO_PROXY_NAME NULL
#define WINHTTP_NO_PROXY_BYPASS NULL
#define WINHTTP_NO_REFERER NULL
#define WINHTTP_DEFAULT_ACCEPT_TYPES NULL
#define WINHTTP_NO_ADDITIONAL_HEADERS NULL
#define WINHTTP_NO_HEADER_INDEX NULL
#define WINHTTP_FLAG_SECURE 0x00800000
#define WINHTTP_QUERY_STATUS_CODE 19
#define WINHTTP_QUERY_FLAG_NUMBER 0x20000000
#define WINHTTP_HEADER_NAME_BY_INDEX NULL
#define WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET 6
#define WINHTTP_ADDREQ_FLAG_ADD 0x20000000
#define WINHTTP_ADDREQ_FLAG_REPLACE 0x80000000
#define WINHTTP_ADDREQ_FLAG_COALESCE_WITH_COMMA 0x40000000

typedef enum {
    WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE = 0,
    WINHTTP_WEB_SOCKET_BINARY_FRAGMENT_BUFFER_TYPE = 1,
    WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE = 2,
    WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE = 3,
    WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE = 4
} WINHTTP_WEB_SOCKET_BUFFER_TYPE;

#define ERROR_WINHTTP_TIMEOUT 12002
#define ERROR_WINHTTP_SECURE_FAILURE 12175
#define ERROR_WINHTTP_CANNOT_CONNECT 12029
#define ERROR_WINHTTP_NAME_NOT_RESOLVED 12007
#define ERROR_WINHTTP_CONNECTION_ERROR 12030
#define ERROR_WINHTTP_INVALID_SERVER_RESPONSE 12152

#ifdef __cplusplus
extern "C" {
#endif
HINTERNET WinHttpOpen(LPCWSTR agent, DWORD accessType, LPCWSTR proxy, LPCWSTR bypass, DWORD flags);
HINTERNET WinHttpConnect(HINTERNET session, LPCWSTR host, INTERNET_PORT port, DWORD reserved);
HINTERNET WinHttpOpenRequest(HINTERNET connect, LPCWSTR verb, LPCWSTR object, LPCWSTR version,
                             LPCWSTR referer, LPCWSTR* acceptTypes, DWORD flags);
BOOL WinHttpSendRequest(HINTERNET request, LPCWSTR headers, DWORD headersLen, LPVOID optional,
                        DWORD optionalLen, DWORD totalLen, DWORD_PTR ctx);
BOOL WinHttpReceiveResponse(HINTERNET request, LPVOID reserved);
BOOL WinHttpQueryHeaders(HINTERNET request, DWORD infoLevel, LPCWSTR name, LPVOID buffer,
                         DWORD* bufferLen, LPDWORD index);
BOOL WinHttpQueryDataAvailable(HINTERNET request, DWORD* avail);
BOOL WinHttpReadData(HINTERNET request, LPVOID buffer, DWORD toRead, DWORD* read);
BOOL WinHttpWriteData(HINTERNET request, LPCVOID buffer, DWORD toWrite, DWORD* written);
BOOL WinHttpAddRequestHeaders(HINTERNET request, LPCWSTR headers, DWORD len, DWORD modifiers);
BOOL WinHttpSetTimeouts(HINTERNET h, int resolve, int connect, int send, int receive);
BOOL WinHttpSetOption(HINTERNET h, DWORD option, LPVOID buffer, DWORD len);
BOOL WinHttpCrackUrl(LPCWSTR url, DWORD len, DWORD flags, URL_COMPONENTS* uc);
BOOL WinHttpCloseHandle(HINTERNET h);
DWORD WinHttpWebSocketCompleteUpgrade(HINTERNET request, DWORD_PTR ctx);
BOOL WinHttpWebSocketSend(HINTERNET ws, WINHTTP_WEB_SOCKET_BUFFER_TYPE type, LPVOID buf, DWORD len);
DWORD WinHttpWebSocketReceive(HINTERNET ws, LPVOID buf, DWORD len, DWORD* bytesRead,
                              WINHTTP_WEB_SOCKET_BUFFER_TYPE* type);
DWORD WinHttpWebSocketClose(HINTERNET ws, USHORT status, LPVOID reason, DWORD len);
DWORD WinHttpWebSocketShutdown(HINTERNET ws, USHORT status, LPVOID reason, DWORD len);
#ifdef __cplusplus
}
#endif
''')
print('shims written')
