#pragma once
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

/* Windows 语义 select：nfds 传 0 时自动按 fd_set 计算最大 fd+1（musl 必须） */
int X_select_win(int nfds, fd_set* rfds, fd_set* wfds, fd_set* efds, struct timeval* tv);
#define select X_select_win
