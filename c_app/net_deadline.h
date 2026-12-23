/* net_deadline.h - HTTP 服务端连接总截止时间公共内联助手（4 个服务复用）
 *
 * 设计目标：把“仅单次 recv 超时”升级为“整阶段总截止时间”：
 *   - 请求头阶段：自 accept 起总时长上限 ND_HEADER_TOTAL_MS（8s）
 *   - 请求体阶段：普通路由总时长上限 ND_BODY_TOTAL_MS（20s）；
 *                 大文件上传路由可放宽到 ND_BODY_UPLOAD_TOTAL_MS（120s）；
 *                 无论何种路由，ND_BODY_IDLE_MS（30s）内无新字节进展即断开
 *   - 响应阶段：NdSendAll 内部以绝对截止时间限制整次发送（默认 15s）
 * 所有等待都通过 select 以 <=1s 分片轮询，便于及时检查总截止与停止标志。
 * 不含任何状态，不引入新的链接依赖（只依赖 ws2_32）。
 */
#ifndef XIZHAO_NET_DEADLINE_H
#define XIZHAO_NET_DEADLINE_H

#include <winsock2.h>
#include <windows.h>

#define ND_HEADER_TOTAL_MS      8000
#define ND_BODY_TOTAL_MS        20000
#define ND_BODY_UPLOAD_TOTAL_MS 120000
#define ND_BODY_IDLE_MS         30000
#define ND_SEND_TOTAL_MS        15000

static __inline ULONGLONG NdNow(void) { return GetTickCount64(); }

/* 返回距绝对截止时间的等待片长（毫秒，1..1000）；已过期返回 0 */
static __inline int NdSliceMs(ULONGLONG deadline) {
    ULONGLONG now = GetTickCount64();
    if (now >= deadline) return 0;
    ULONGLONG r = deadline - now;
    return r > 1000 ? 1000 : (int)r;
}

/* 等待套接字可读直到 deadline。1=可读，0=超时/过期，-1=错误 */
static __inline int NdWaitRead(SOCKET s, ULONGLONG deadline) {
    for (;;) {
        int slice = NdSliceMs(deadline);
        if (slice <= 0) return 0;
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(s, &rf);
        struct timeval tv;
        tv.tv_sec = slice / 1000;
        tv.tv_usec = (slice % 1000) * 1000;
        int r = select(0, &rf, NULL, NULL, &tv);
        if (r > 0) return 1;
        if (r < 0) return -1;
    }
}

/* 等待套接字可写直到 deadline。1=可写，0=超时/过期，-1=错误 */
static __inline int NdWaitWrite(SOCKET s, ULONGLONG deadline) {
    for (;;) {
        int slice = NdSliceMs(deadline);
        if (slice <= 0) return 0;
        fd_set wf;
        FD_ZERO(&wf);
        FD_SET(s, &wf);
        struct timeval tv;
        tv.tv_sec = slice / 1000;
        tv.tv_usec = (slice % 1000) * 1000;
        int r = select(0, NULL, &wf, NULL, &tv);
        if (r > 0) return 1;
        if (r < 0) return -1;
    }
}

/* 带绝对截止时间的 recv：>0 字节；0 对端关闭/超时/错误（调用方用 NdNow()>=deadline 区分超时） */
static __inline int NdRecv(SOCKET s, char* buf, int cap, ULONGLONG deadline) {
    int w = NdWaitRead(s, deadline);
    if (w != 1) return 0;
    return recv(s, buf, cap, 0);
}

/* 带绝对截止时间的完整发送：1 成功；0 失败/超时 */
static __inline int NdSendAll(SOCKET s, const char* data, int len, ULONGLONG deadline) {
    int sent = 0;
    while (sent < len) {
        if (NdWaitWrite(s, deadline) != 1) return 0;
        int n = send(s, data + sent, len - sent, 0);
        if (n <= 0) return 0;
        sent += n;
    }
    return 1;
}

#endif /* XIZHAO_NET_DEADLINE_H */
