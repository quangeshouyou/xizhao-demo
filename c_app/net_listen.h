#pragma once
/* 监听套接字端口独占设置（桌面 Windows 与鸿蒙共用）
 *
 * Windows 下 SO_REUSEADDR 允许其他进程重复绑定同一端口（请求会被随机分流到
 * 不同实例/不同数据库），因此正式监听必须使用 SO_EXCLUSIVEADDRUSE，端口已被
 * 占用时 bind 明确失败。
 * 鸿蒙/Linux 下 SO_REUSEADDR 只放行 TIME_WAIT 重绑定，不允许两个活动监听
 * 套接字共享同一端口（冲突时 bind 返回 EADDRINUSE），保留它是为了快速重启。
 */
#if defined(_WIN32) && !defined(XIZHAO_OHOS)

#ifndef SO_EXCLUSIVEADDRUSE
#define SO_EXCLUSIVEADDRUSE ((int)(~SO_REUSEADDR))
#endif

#define XZ_LISTEN_SET_ADDR_OPT(ls) do { \
    int _xz_excl = 1; \
    setsockopt((ls), SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&_xz_excl, sizeof(_xz_excl)); \
} while (0)

#else

#if defined(XIZHAO_OHOS)
#include <errno.h>
#ifndef WSAEADDRINUSE
#define WSAEADDRINUSE EADDRINUSE
#endif
#ifndef WSAEACCES
#define WSAEACCES EACCES
#endif
#endif

#define XZ_LISTEN_SET_ADDR_OPT(ls) do { \
    int _xz_reuse = 1; \
    setsockopt((ls), SOL_SOCKET, SO_REUSEADDR, (const char*)&_xz_reuse, sizeof(_xz_reuse)); \
} while (0)

#endif

/* bind 失败是否属于"端口已被占用" */
#define XZ_IS_ADDR_BUSY(e) ((e) == WSAEADDRINUSE || (e) == WSAEACCES)
