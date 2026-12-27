#pragma once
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

#define WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS 1000
#define WINHTTP_NO_REQUEST_DATA NULL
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
HINTERNET WinHttpWebSocketCompleteUpgrade(HINTERNET request, DWORD_PTR ctx);
BOOL WinHttpWebSocketSend(HINTERNET ws, WINHTTP_WEB_SOCKET_BUFFER_TYPE type, LPVOID buf, DWORD len);
DWORD WinHttpWebSocketReceive(HINTERNET ws, LPVOID buf, DWORD len, DWORD* bytesRead,
                              WINHTTP_WEB_SOCKET_BUFFER_TYPE* type);
DWORD WinHttpWebSocketClose(HINTERNET ws, USHORT status, LPVOID reason, DWORD len);
DWORD WinHttpWebSocketShutdown(HINTERNET ws, USHORT status, LPVOID reason, DWORD len);
#ifdef __cplusplus
}
#endif
