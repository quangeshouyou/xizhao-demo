/* 鸿蒙端宿主操控 C 桥：把 C 层 host.* 调用（Omni 中枢/助手工具/HTTP /host/action/命令桥）
 * 真实转发到 ArkTS 原生 HostBridge（entry/src/main/ets/host/）执行并取回结果。
 *
 * 跨线程机制（C 工作线程阻塞等待，ArkTS 主线程异步执行，避免互相阻塞/deadlock）：
 *   1) C 线程（HTTP 连接线程 / Omni 专家线程 / 命令工作线程）调用 XzHostActionEx；
 *   2) 桥把请求 {id, action, args_json} 挂入待取队列，随后在条件变量上带超时等待结果；
 *   3) ArkTS 主线程在 Index.ets 的 16ms 轮询里调用 NAPI pollHostCall() 取出请求，
 *      交给 HostBridge.handleAction(action, argsJson) 执行，完成后调用 completeHostCall(id, payload) 回填；
 *   4) C 线程被唤醒，返回 HostBridge 产出的 JSON 信封（与桌面端 host.* 契约一致）。
 * 超时（普通 60s / 计划·任务·导出类 240s）或桥未启用时如实返回错误 JSON，绝不伪造成功；
 * 平台不支持的能力由 HostBridge 返回 E_UNSUPPORTED 并原样回传。
 * 桌面端 Win32 实现 c_app/xz_host.c 不参与鸿蒙构建，行为不变。 */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <pthread.h>
#include <time.h>
#include <errno.h>
#include "cJSON.h"
#include "xz_host.h"

typedef struct HostCallReq {
    int id;
    char* action;
    char* args_json;
    char* user;                /* C 侧已鉴权的调用身份（可为空：由 ArkTS 会话自行判定） */
    char* role;
    char* result;              /* HostBridge 回填的 JSON（malloc） */
    int done;
    int in_pending;            /* 仍在待 ArkTS 取走队列中 */
    struct HostCallReq* pnext; /* 待取队列链 */
    struct HostCallReq* wnext; /* 等待者链（含已取走但未完成） */
} HostCallReq;

static pthread_mutex_t g_hc_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_hc_cv = PTHREAD_COND_INITIALIZER;
static HostCallReq* g_hc_pending_head = NULL;
static HostCallReq* g_hc_pending_tail = NULL;
static HostCallReq* g_hc_waiters = NULL;
static int g_hc_next_id = 1;
static volatile int g_hc_enabled = 0;
/* 可注入的宿主执行回调（xz_host.h 契约）；鸿蒙端由 XzHostOhosBridgeEnable 注册 HcDispatch */
static XzHostDispatchFn g_hc_dispatch = NULL;
void XzHostSetDispatch(XzHostDispatchFn fn) { g_hc_dispatch = fn; }

/* 错误信封：与桌面端/ArkTS HostBridge 契约同构（ok=false + code + message），不伪造成功 */
static char* HcErrJson(const char* action, const char* code, const char* msg) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddBoolToObject(o, "ok", 0);
    cJSON_AddStringToObject(o, "action", action ? action : "");
    cJSON_AddStringToObject(o, "code", code ? code : "E_INTERNAL");
    cJSON_AddStringToObject(o, "message", msg ? msg : "");
    cJSON_AddStringToObject(o, "risk", "low");
    cJSON_AddItemToObject(o, "result", cJSON_CreateObject());
    char* js = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return js;
}

/* 从待取队列摘除（超时/取消时） */
static void HcPendingRemoveLocked(HostCallReq* req) {
    if (!req->in_pending) return;
    HostCallReq* prev = NULL;
    HostCallReq* cur = g_hc_pending_head;
    while (cur) {
        if (cur == req) {
            if (prev) prev->pnext = cur->pnext;
            else g_hc_pending_head = cur->pnext;
            if (g_hc_pending_tail == cur) g_hc_pending_tail = prev;
            cur->pnext = NULL;
            cur->in_pending = 0;
            return;
        }
        prev = cur;
        cur = cur->pnext;
    }
    req->in_pending = 0;
}

/* 从等待者链摘除并释放（仅当调用线程仍持有锁且不再使用 req 时） */
static void HcWaiterRemoveLocked(HostCallReq* req) {
    HostCallReq* prev = NULL;
    HostCallReq* cur = g_hc_waiters;
    while (cur) {
        if (cur == req) {
            if (prev) prev->wnext = cur->wnext;
            else g_hc_waiters = cur->wnext;
            cur->wnext = NULL;
            return;
        }
        prev = cur;
        cur = cur->wnext;
    }
}

static void HcReqFree(HostCallReq* req) {
    if (!req) return;
    free(req->action);
    free(req->args_json);
    free(req->user);
    free(req->role);
    free(req->result);
    free(req);
}

/* 按动作类型决定等待超时（毫秒）：计划/任务/导出/确认回放可能执行多步或调用大模型 */
static int HcTimeoutMs(const char* name) {
    if (!name) return 60000;
    if (strstr(name, "plan") || strstr(name, "run") || strstr(name, ".task.") ||
        strstr(name, "export") || strstr(name, "confirm") || strstr(name, "replay") ||
        strstr(name, "rerun")) {
        return 240000;
    }
    return 60000;
}

/* 宿主回调实现：入队 -> 带超时等待 ArkTS HostBridge 回填 */
static char* HcDispatch(const char* name, cJSON* args, const char* user, const char* role) {
    if (!name || strncmp(name, "host.", 5) != 0) return NULL;
    if (!g_hc_enabled) {
        return HcErrJson(name, "E_UNSUPPORTED",
                         "鸿蒙端宿主桥未初始化（ArkTS HostBridge 未就绪），无法执行 host.*");
    }
    char* args_js = NULL;
    if (args && cJSON_IsObject(args)) args_js = cJSON_PrintUnformatted(args);
    if (!args_js) {
        args_js = (char*)malloc(3);
        if (!args_js) return HcErrJson(name, "E_INTERNAL", "内存不足（参数序列化失败）");
        memcpy(args_js, "{}", 3); /* 原实现 malloc 后未初始化即读取 args_js[0] */
    }
    if (args_js[0] == 0) strcpy(args_js, "{}");

    HostCallReq* req = (HostCallReq*)calloc(1, sizeof(HostCallReq));
    if (!req) {
        free(args_js);
        return HcErrJson(name, "E_INTERNAL", "内存不足");
    }
    req->action = (char*)malloc(strlen(name) + 1);
    if (!req->action) {
        free(args_js);
        free(req);
        return HcErrJson(name, "E_INTERNAL", "内存不足");
    }
    strcpy(req->action, name);
    req->args_json = args_js;
    /* 透传 C 侧调用身份（桌面端 XzHostActionEx(user, role) 同义）：HTTP/Omni 以令牌鉴权后的角色执行；
     * 为空时由 ArkTS HostBridge 回退到进程内会话判定 */
    if (user && user[0]) {
        req->user = (char*)malloc(strlen(user) + 1);
        if (req->user) strcpy(req->user, user);
    }
    if (role && role[0]) {
        req->role = (char*)malloc(strlen(role) + 1);
        if (req->role) strcpy(req->role, role);
    }

    int timeout_ms = HcTimeoutMs(name);
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += timeout_ms / 1000;
    deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec += 1;
        deadline.tv_nsec -= 1000000000L;
    }

    pthread_mutex_lock(&g_hc_mu);
    req->id = g_hc_next_id++;
    if (g_hc_next_id <= 0) g_hc_next_id = 1;
    req->in_pending = 1;
    req->pnext = NULL;
    if (g_hc_pending_tail) g_hc_pending_tail->pnext = req;
    else g_hc_pending_head = req;
    g_hc_pending_tail = req;
    req->wnext = g_hc_waiters;
    g_hc_waiters = req;

    int timedout = 0;
    while (!req->done) {
        int rc = pthread_cond_timedwait(&g_hc_cv, &g_hc_mu, &deadline);
        if (rc == ETIMEDOUT) {
            if (!req->done) { timedout = 1; break; }
        }
    }
    char* result = NULL;
    if (req->done) {
        result = req->result;
        req->result = NULL;
        /* 完成回调已把 req 移出等待者链；这里只清理自身 */
    } else {
        timedout = 1;
        HcPendingRemoveLocked(req);
        HcWaiterRemoveLocked(req);
    }
    pthread_mutex_unlock(&g_hc_mu);

    int rid = req->id;
    HcReqFree(req);
    if (result) return result;
    if (timedout) {
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "宿主桥等待 ArkTS HostBridge 响应超时（%dms，请求 #%d）：可能是宿主界面未在前台或 ArkTS 主线程繁忙",
                 timeout_ms, rid);
        return HcErrJson(name, "E_HOST_BRIDGE_TIMEOUT", msg);
    }
    return HcErrJson(name, "E_HOST_BRIDGE_EMPTY", "HostBridge 返回了空结果");
}

/* 供 NAPI Init 调用：启用并注册宿主回调（幂等） */
void XzHostOhosBridgeEnable(void) {
    g_hc_enabled = 1;
    XzHostSetDispatch(HcDispatch);
}

/* 供 NAPI pollHostCall 调用：取出最早一条待执行请求，返回 malloc 的 JSON
 * {"id":123,"action":"host.sense","args":"{...}"}；无请求返回 NULL。 */
char* XzHostOhosPollRequest(void) {
    pthread_mutex_lock(&g_hc_mu);
    HostCallReq* req = g_hc_pending_head;
    while (req && !req->in_pending) req = req->pnext;
    if (!req) {
        pthread_mutex_unlock(&g_hc_mu);
        return NULL;
    }
    HcPendingRemoveLocked(req);
    cJSON* o = cJSON_CreateObject();
    if (!o) {
        /* 放回队首，等待下次轮询（避免请求丢失） */
        req->in_pending = 1;
        req->pnext = g_hc_pending_head;
        if (!g_hc_pending_tail) g_hc_pending_tail = req;
        g_hc_pending_head = req;
        pthread_mutex_unlock(&g_hc_mu);
        return NULL;
    }
    cJSON_AddNumberToObject(o, "id", req->id);
    cJSON_AddStringToObject(o, "action", req->action ? req->action : "");
    cJSON_AddStringToObject(o, "args", req->args_json ? req->args_json : "{}");
    if (req->user && req->user[0]) cJSON_AddStringToObject(o, "user", req->user);
    if (req->role && req->role[0]) cJSON_AddStringToObject(o, "role", req->role);
    char* js = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    pthread_mutex_unlock(&g_hc_mu);
    return js;
}

/* 供 NAPI completeHostCall 调用：把 HostBridge 执行结果回填给等待中的 C 线程 */
void XzHostOhosCompleteCall(int id, const char* payload) {
    pthread_mutex_lock(&g_hc_mu);
    HostCallReq* cur = g_hc_waiters;
    HostCallReq* hit = NULL;
    while (cur) {
        if (cur->id == id && !cur->done) { hit = cur; break; }
        cur = cur->wnext;
    }
    if (hit) {
        hit->result = payload ? (char*)malloc(strlen(payload) + 1) : NULL;
        if (hit->result && payload) strcpy(hit->result, payload);
        hit->done = 1;
        HcPendingRemoveLocked(hit);
        HcWaiterRemoveLocked(hit);
        hit->wnext = NULL;
        pthread_cond_broadcast(&g_hc_cv);
    }
    pthread_mutex_unlock(&g_hc_mu);
}

/* 兼容既有链接符号：C 层（data_cmds.inc / agent_api.c / xz_omni.c）统一经此进入。
 * 非 host.* 返回 NULL；host.* 经可注入回调（NAPI 初始化注册 HcDispatch）真实转发到 ArkTS HostBridge；
 * 未注册时如实返回 E_UNSUPPORTED（不伪造成功）。 */
char* XzHostActionEx(const char* name, cJSON* args, const char* user, const char* role) {
    if (!name || strncmp(name, "host.", 5) != 0) return NULL;
    if (g_hc_dispatch) {
        char* js = g_hc_dispatch(name, args, user, role);
        if (js) return js;
    }
    return HcErrJson(name, "E_UNSUPPORTED",
                     "鸿蒙端宿主桥未初始化（ArkTS HostBridge 未就绪），无法执行 host.*");
}
