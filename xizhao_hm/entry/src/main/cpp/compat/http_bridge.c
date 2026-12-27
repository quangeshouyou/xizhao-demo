/* HTTP / WebSocket 桥：Native 线程同步调用 -> ArkTS JS 侧轮询执行（@ohos.net.http / @ohos.net.webSocket）。
 * ArkTS 每 ~16ms 调用 XizhaoPollJob() 取任务，执行后用 XizhaoCompleteJob()/XizhaoWsEvent() 回填结果。 */
#include "ohos_compat.h"
#include "cJSON.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

typedef struct BridgeJob {
    int id;
    int kind;          /* 1=http 2=ws-open 3=ws-send 4=ws-close */
    int ws_id;
    char* method;
    char* url;
    char* headers;
    char* body;
    int body_len;
    int body_bin;      /* 1 = 请求体含非 UTF-8/二进制字节，经 base64 交给 ArkTS 以 ArrayBuffer 发送 */
    int connect_timeout;
    int read_timeout;
    int done;
    int status;
    char* resp_headers;
    char* resp_body;
    int resp_len;
    char* err;
    struct BridgeJob* next;      /* 全局链表 */
    struct BridgeJob* pnext;     /* 待处理队列 */
} BridgeJob;

typedef struct WsQueue {
    int id;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int closed;
    char* msgs[128];
    int lens[128];
    int types[128];
    int head, tail;
    char* cur;              /* 当前大消息未读完的部分（分片读取游标） */
    int cur_len;
    int cur_pos;
    struct WsQueue* next;
} WsQueue;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_done_cv = PTHREAD_COND_INITIALIZER;
static BridgeJob* g_jobs = NULL;
static BridgeJob* g_pending_head = NULL;
static BridgeJob* g_pending_tail = NULL;
static int g_next_id = 1;
static WsQueue* g_wsq = NULL;

static BridgeJob* find_job_locked(int id) {
    for (BridgeJob* j = g_jobs; j; j = j->next) if (j->id == id) return j;
    return NULL;
}

static int submit_and_wait(BridgeJob* job) {
    pthread_mutex_lock(&g_mu);
    job->id = g_next_id++;
    job->next = g_jobs;
    g_jobs = job;
    job->pnext = NULL;
    if (!g_pending_tail) g_pending_head = g_pending_tail = job;
    else { g_pending_tail->pnext = job; g_pending_tail = job; }
    while (!job->done) pthread_cond_wait(&g_done_cv, &g_mu);
    /* 从 g_jobs 摘除 */
    BridgeJob** pp = &g_jobs;
    while (*pp && *pp != job) pp = &(*pp)->next;
    if (*pp) *pp = job->next;
    pthread_mutex_unlock(&g_mu);
    return 0;
}

static void free_job(BridgeJob* j) {
    free(j->method); free(j->url); free(j->headers); free(j->body);
    free(j->resp_headers); free(j->resp_body); free(j->err);
    free(j);
}

/* ---------------- HTTP ---------------- */
/* 判断请求体是否无法作为 JSON 文本安全传输（含 NUL 或非法 UTF-8 字节） */
static int http_body_needs_b64(const char* body, int len) {
    if (!body || len <= 0) return 0;
    int i = 0;
    while (i < len) {
        unsigned char c = (unsigned char)body[i];
        if (c == 0) return 1;
        if (c < 0x80) { i++; continue; }
        int n = 0;
        if ((c & 0xE0) == 0xC0) { n = 2; if (c < 0xC2) return 1; }
        else if ((c & 0xF0) == 0xE0) n = 3;
        else if ((c & 0xF8) == 0xF0) { n = 4; if (c > 0xF4) return 1; }
        else return 1;
        if (i + n > len) return 1;
        for (int k = 1; k < n; k++) {
            if (((unsigned char)body[i + k] & 0xC0) != 0x80) return 1;
        }
        i += n;
    }
    return 0;
}

static char* http_b64_encode(const unsigned char* d, int n) {
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int olen = ((n + 2) / 3) * 4;
    char* o = (char*)malloc((size_t)olen + 1);
    if (!o) return NULL;
    int i = 0, j = 0;
    while (i + 2 < n) {
        unsigned v = ((unsigned)d[i] << 16) | ((unsigned)d[i + 1] << 8) | d[i + 2];
        o[j++] = t[(v >> 18) & 63]; o[j++] = t[(v >> 12) & 63];
        o[j++] = t[(v >> 6) & 63]; o[j++] = t[v & 63];
        i += 3;
    }
    if (i < n) {
        unsigned v = (unsigned)d[i] << 16;
        if (i + 1 < n) v |= (unsigned)d[i + 1] << 8;
        o[j++] = t[(v >> 18) & 63]; o[j++] = t[(v >> 12) & 63];
        o[j++] = (i + 1 < n) ? t[(v >> 6) & 63] : '=';
        o[j++] = '=';
    }
    o[j] = 0;
    return o;
}

int XizhaoHttpRequestLen(const char* method, const char* url, const char* headers, const char* body,
                         int body_len, int connect_to, int read_to, int* status, char** resp_headers,
                         char** resp_body, int* resp_len, char** err) {
    BridgeJob* j = (BridgeJob*)calloc(1, sizeof(BridgeJob));
    if (!j) return -1;
    j->kind = 1;
    j->method = strdup(method ? method : "GET");
    j->url = strdup(url ? url : "");
    j->headers = strdup(headers ? headers : "");
    if (body && body_len > 0) {
        j->body = (char*)malloc((size_t)body_len + 1);
        if (j->body) {
            memcpy(j->body, body, (size_t)body_len);
            j->body[body_len] = 0;
            j->body_len = body_len;
            j->body_bin = http_body_needs_b64(body, body_len);
        }
    }
    j->connect_timeout = connect_to > 0 ? connect_to : 30000;
    j->read_timeout = read_to > 0 ? read_to : 30000;
    submit_and_wait(j);
    if (status) *status = j->status;
    if (resp_headers) *resp_headers = j->resp_headers;
    if (resp_body) *resp_body = j->resp_body;
    if (resp_len) *resp_len = j->resp_len;
    if (err) *err = j->err;
    int rc = (j->err && j->err[0] && j->status == 0 && j->resp_len == 0) ? -1 : 0;
    free(j->method); free(j->url); free(j->headers); free(j->body);
    free(j);  /* resp_headers/resp_body/err 由调用方接管 */
    return rc;
}

int XizhaoHttpRequest(const char* method, const char* url, const char* headers, const char* body,
                      int connect_to, int read_to, int* status, char** resp_headers, char** resp_body,
                      int* resp_len, char** err) {
    return XizhaoHttpRequestLen(method, url, headers, body, body ? (int)strlen(body) : 0,
                                connect_to, read_to, status, resp_headers, resp_body, resp_len, err);
}

/* ---------------- WebSocket ---------------- */
static WsQueue* ws_find_locked(int id) {
    for (WsQueue* q = g_wsq; q; q = q->next) if (q->id == id) return q;
    return NULL;
}

/* 移除并释放一个尚未交付给接收方的 WsQueue（仅在 open 失败时使用，此时无接收者持有指针） */
static void ws_remove_locked(int id) {
    WsQueue** pp = &g_wsq;
    while (*pp) {
        if ((*pp)->id == id) {
            WsQueue* q = *pp;
            *pp = q->next;
            pthread_mutex_destroy(&q->mu);
            pthread_cond_destroy(&q->cv);
            free(q);
            return;
        }
        pp = &(*pp)->next;
    }
}

int XizhaoWsOpen(const char* url, const char* headers, int timeout_ms, int* wsid, char** err) {
    BridgeJob* j = (BridgeJob*)calloc(1, sizeof(BridgeJob));
    if (!j) return -1;
    j->kind = 2;
    j->url = strdup(url ? url : "");
    j->headers = strdup(headers ? headers : "");
    j->connect_timeout = timeout_ms > 0 ? timeout_ms : 15000;
    j->body = NULL;
    /* 在提交任务前先建立 WsQueue（id 在加锁提交时确定），避免 ArkTS 收到 open 后立即推送的
     * 首帧消息早于队列建立被丢弃。 */
    WsQueue* q = (WsQueue*)calloc(1, sizeof(WsQueue));
    if (!q) { free_job(j); return -1; }
    pthread_mutex_init(&q->mu, NULL);
    pthread_cond_init(&q->cv, NULL);

    pthread_mutex_lock(&g_mu);
    j->id = g_next_id++;
    j->next = g_jobs;
    g_jobs = j;
    j->pnext = NULL;
    if (!g_pending_tail) g_pending_head = g_pending_tail = j;
    else { g_pending_tail->pnext = j; g_pending_tail = j; }
    q->id = j->id;
    q->next = g_wsq; g_wsq = q;
    while (!j->done) pthread_cond_wait(&g_done_cv, &g_mu);
    BridgeJob** pp = &g_jobs;
    while (*pp && *pp != j) pp = &(*pp)->next;
    if (*pp) *pp = j->next;
    int ok = (j->status == 1);
    if (!ok) ws_remove_locked(j->id);
    pthread_mutex_unlock(&g_mu);

    int id = j->id;
    if (ok) {
        if (wsid) *wsid = id;
    } else if (err) {
        *err = j->err ? j->err : strdup("ws open failed");
        j->err = NULL;
    }
    free_job(j);
    return ok ? id : -1;
}

int XizhaoWsSend(int wsid, const char* data, int len) {
    if (len < 0) len = 0;
    if (len > 0 && !data) return -1;
    BridgeJob* j = (BridgeJob*)calloc(1, sizeof(BridgeJob));
    if (!j) return -1;
    j->kind = 3;
    j->ws_id = wsid;
    j->body = (char*)malloc((size_t)len + 1);
    if (!j->body) { free_job(j); return -1; }
    if (len > 0) memcpy(j->body, data, (size_t)len);
    j->body[len] = 0;
    j->body_len = len;
    submit_and_wait(j);
    int ok = (j->status == 1);
    free_job(j);
    return ok ? 0 : -1;
}

int XizhaoWsClose(int wsid, int code) {
    (void)code;
    BridgeJob* j = (BridgeJob*)calloc(1, sizeof(BridgeJob));
    if (!j) return -1;
    j->kind = 4;
    j->ws_id = wsid;
    submit_and_wait(j);
    free_job(j);
    return 0;
}

void XizhaoWsEvent(int wsid, int evtype, const char* data, int len) {
    pthread_mutex_lock(&g_mu);
    WsQueue* q = ws_find_locked(wsid);
    pthread_mutex_unlock(&g_mu);
    if (!q) return;
    pthread_mutex_lock(&q->mu);
    if (q->tail - q->head < 128) {
        q->msgs[q->tail & 127] = (char*)malloc((size_t)len + 1);
        if (len > 0 && data) memcpy(q->msgs[q->tail & 127], data, (size_t)len);
        q->msgs[q->tail & 127][len] = 0;
        q->lens[q->tail & 127] = len;
        q->types[q->tail & 127] = evtype;
        q->tail++;
    }
    if (evtype != 1) q->closed = 1;
    pthread_cond_broadcast(&q->cv);
    pthread_mutex_unlock(&q->mu);
}

/* 返回：0 收到数据（type 1=消息 2=关闭）；1 超时；2 已关闭 */
int XizhaoWsRecv(int wsid, char* buf, int cap, int timeout_ms, int* type_out, int* out_len) {
    pthread_mutex_lock(&g_mu);
    WsQueue* q = ws_find_locked(wsid);
    pthread_mutex_unlock(&g_mu);
    if (out_len) *out_len = 0;
    if (!q) return 2;
    if (cap <= 0) cap = 1;
    pthread_mutex_lock(&q->mu);
    if (!q->cur) {
        if (q->head == q->tail) {
            if (q->closed) { pthread_mutex_unlock(&q->mu); if (type_out) *type_out = 2; return 2; }
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += timeout_ms / 1000;
            ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            /* pthread_cond_timedwait 可能虚假唤醒：循环等待直到有数据/关闭/真正超时 */
            for (;;) {
                if (q->head != q->tail) break;
                int wrc = pthread_cond_timedwait(&q->cv, &q->mu, &ts);
                if (q->head != q->tail) break;
                if (wrc == ETIMEDOUT) break;
            }
            if (q->head == q->tail) {
                int closed = q->closed;
                pthread_mutex_unlock(&q->mu);
                if (closed) { if (type_out) *type_out = 2; return 2; }
                if (type_out) *type_out = 0;
                return 1;
            }
        }
        char* m = q->msgs[q->head & 127];
        int l = q->lens[q->head & 127];
        int t = q->types[q->head & 127];
        q->head++;
        if (t != 1) {
            pthread_mutex_unlock(&q->mu);
            free(m);
            if (type_out) *type_out = 2;
            return 2;
        }
        q->cur = m; q->cur_len = l; q->cur_pos = 0;
    }
    /* 按调用方缓冲大小分片交付：未读完的返回 type=3（沿用 WinHTTP 的 FRAGMENT 语义），
     * 避免长消息（如豆包音频 delta 常超 8KB）被截断成非法 JSON。 */
    int remain = q->cur_len - q->cur_pos;
    int take = remain < cap ? remain : cap;
    if (take > 0) memcpy(buf, q->cur + q->cur_pos, (size_t)take);
    q->cur_pos += take;
    int more = q->cur_pos < q->cur_len;
    if (!more) { free(q->cur); q->cur = NULL; q->cur_len = 0; q->cur_pos = 0; }
    pthread_mutex_unlock(&q->mu);
    if (out_len) *out_len = take;
    if (type_out) *type_out = more ? 3 : 1;
    return 0;
}

/* 由 ArkTS 调用：取一个待处理任务（JSON 字符串，调用方 free）。无任务返回 NULL。 */
char* XizhaoPollJob(void) {
    pthread_mutex_lock(&g_mu);
    BridgeJob* j = g_pending_head;
    if (j) {
        g_pending_head = j->pnext;
        if (!g_pending_head) g_pending_tail = NULL;
        j->pnext = NULL;
    }
    pthread_mutex_unlock(&g_mu);
    if (!j) return NULL;
    cJSON* o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "id", j->id);
    cJSON_AddNumberToObject(o, "kind", j->kind);
    if (j->ws_id) cJSON_AddNumberToObject(o, "wsId", j->ws_id);
    if (j->method) cJSON_AddStringToObject(o, "method", j->method);
    if (j->url) cJSON_AddStringToObject(o, "url", j->url);
    if (j->headers) cJSON_AddStringToObject(o, "headers", j->headers);
    if (j->body) {
        if (j->body_bin) {
            char* b64 = http_b64_encode((const unsigned char*)j->body, j->body_len);
            if (b64) { cJSON_AddStringToObject(o, "bodyBase64", b64); free(b64); }
            cJSON_AddNumberToObject(o, "bodyLen", j->body_len);
        } else {
            cJSON_AddStringToObject(o, "body", j->body);
            cJSON_AddNumberToObject(o, "bodyLen", j->body_len);
        }
    }
    cJSON_AddNumberToObject(o, "connectTimeout", j->connect_timeout);
    cJSON_AddNumberToObject(o, "readTimeout", j->read_timeout);
    char* s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s;
}

/* 由 ArkTS 调用：任务完成。body_len 为 UTF-8 字节长度，二进制响应可能含 NUL，必须按长度拷贝。 */
void XizhaoCompleteJob(int id, int status, const char* headers, const char* body, int body_len, const char* err) {
    pthread_mutex_lock(&g_mu);
    BridgeJob* j = find_job_locked(id);
    if (j) {
        int blen = 0;
        if (body) blen = body_len > 0 ? body_len : (int)strlen(body);
        j->status = status;
        free(j->resp_headers); j->resp_headers = strdup(headers ? headers : "");
        free(j->resp_body);
        j->resp_body = (char*)malloc((size_t)blen + 1);
        if (j->resp_body) {
            if (blen > 0 && body) memcpy(j->resp_body, body, (size_t)blen);
            j->resp_body[blen] = 0;
            j->resp_len = blen;
        } else {
            j->resp_len = 0;
        }
        free(j->err); j->err = strdup(err ? err : "");
        j->done = 1;
        pthread_cond_broadcast(&g_done_cv);
    }
    pthread_mutex_unlock(&g_mu);
}


/* 网页自动化：kind 5 = 导航(url=a) 6 = 执行JS(body=b) 7 = CDP(method=a, params=b) */
int XizhaoWebCall(int kind, const char* a, const char* b, char** out) {
    BridgeJob* j = (BridgeJob*)calloc(1, sizeof(BridgeJob));
    if (!j) return -1;
    j->kind = kind;
    if (kind == 5) j->url = strdup(a ? a : "");
    else if (kind == 7) { j->method = strdup(a ? a : ""); j->body = strdup(b ? b : "{}"); }
    else { j->body = strdup(b ? b : ""); }
    submit_and_wait(j);
    int ok = (j->status == 1);
    if (out) { *out = j->resp_body; j->resp_body = NULL; }
    free_job(j);
    return ok ? 1 : 0;
}
