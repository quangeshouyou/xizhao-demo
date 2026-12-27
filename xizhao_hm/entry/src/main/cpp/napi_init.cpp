#include <napi/native_api.h>
#include <string>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <deque>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <vector>
#include <atomic>
#include "multimodalinput/oh_input_manager.h"

extern "C" {
int XizhaoBackendStart(const char* dataDir);
int XizhaoBackendStop(void);
const char* XizhaoBackendVersion(void);
char* XizhaoPollJob(void);
void XizhaoCompleteJob(int id, int status, const char* headers, const char* body, int body_len, const char* err);
void XizhaoWsEvent(int wsid, int evtype, const char* data, int len);
int XzHandleCommand(const char* cmd, const char* a1, const char* a2, char* out, int cap);
int XzGetSyncToken(char* out, int cap);
void XzOhosBootLog(const char* msg);
/* 以下能力供鸿蒙宿主操控（host.*）ArkTS 模块复用后端既有实现：
 * - Audit：写入统一 SHA-256 审计链（db.c）；
 * - AiJsonSimple / AiHasDeepSeek：低温度 JSON 大模型调用（未配置时如实失败）；
 * - AiGetSetting / AiSetSetting：app_settings 读写（host_config 与桌面同键）。 */
int Audit(const char* actor, const char* action, const char* resource, const char* id, const char* detail);
int AiJsonSimple(const char* system, const char* user, char* out, int cap, char* err, int ecap);
int AiHasDeepSeek(void);
int AiGetSetting(const char* key, char* out, int cap);
int AiSetSetting(const char* key, const char* value);
/* C 层宿主桥（xz_host_ohos.c）：host.* 请求队列 <-> ArkTS HostBridge */
void XzHostOhosBridgeEnable(void);
char* XzHostOhosPollRequest(void);
void XzHostOhosCompleteCall(int id, const char* payload);
}

/* ---------- Web 前端宿主命令桥（对应桌面端 webui.cpp 的 MsgHandler） ----------
 * ArkWeb 的 javaScriptProxy 同步方法把消息入队后立即返回；独立工作线程串行执行
 * XzHandleCommand，避免阻塞 ArkTS 主线程上的 16ms 网络桥轮询（否则会与 C 后端经
 * http_bridge 发起的请求互相等待）。结果放入结果队列，由 ArkTS 轮询取回并调用
 * window.__xzResolve(id, payload) 回传页面。 */
struct HostCommand {
    std::string id;
    std::string cmd;
    std::string a1;
    std::string a2;
};
struct HostResultItem {
    std::string id;
    std::string out;
};

static std::mutex g_host_mu;
static std::condition_variable g_host_cv;
static std::deque<HostCommand> g_host_cmds;
static std::deque<HostResultItem> g_host_results;
static bool g_host_worker_started = false;
static bool g_host_stop = false;

/* 按桌面端 webui.cpp 的规则解析制表符分隔消息：id \t cmd \t a1 \t a2（a2 取第三个制表符后的全部内容） */
static void SplitHostMessage(const std::string& msg, HostCommand& c) {
    size_t t1 = msg.find('\t');
    if (t1 == std::string::npos) {
        c.id = msg;
        c.cmd.clear();
        return;
    }
    c.id = msg.substr(0, t1);
    size_t t2 = msg.find('\t', t1 + 1);
    if (t2 == std::string::npos) {
        c.cmd = msg.substr(t1 + 1);
        return;
    }
    c.cmd = msg.substr(t1 + 1, t2 - t1 - 1);
    size_t t3 = msg.find('\t', t2 + 1);
    if (t3 == std::string::npos) {
        c.a1 = msg.substr(t2 + 1);
    } else {
        c.a1 = msg.substr(t2 + 1, t3 - t2 - 1);
        c.a2 = msg.substr(t3 + 1);
    }
}

static void HostWorkerLoop() {
    for (;;) {
        HostCommand task;
        {
            std::unique_lock<std::mutex> lk(g_host_mu);
            g_host_cv.wait(lk, [] { return g_host_stop || !g_host_cmds.empty(); });
            if (g_host_stop && g_host_cmds.empty()) return;
            task = std::move(g_host_cmds.front());
            g_host_cmds.pop_front();
        }
        std::string out;
        if (task.cmd == "window" || task.cmd == "openurl") {
            /* 窗口控制/外链在鸿蒙端安全忽略，返回空串 */
            out.clear();
        } else {
            /* 与桌面端一致的 4MB 输出缓冲 */
            std::vector<char> buf(4 * 1024 * 1024);
            buf[0] = 0;
            char logm[256];
            snprintf(logm, sizeof(logm), "host cmd=%s a1len=%u a2len=%u", task.cmd.c_str(),
                     (unsigned)task.a1.size(), (unsigned)task.a2.size());
            XzOhosBootLog(logm);
            if (XzHandleCommand(task.cmd.c_str(), task.a1.c_str(), task.a2.c_str(), buf.data(), (int)buf.size())) {
                out.assign(buf.data());
            }
            snprintf(logm, sizeof(logm), "host done cmd=%s outlen=%u head=%.300s", task.cmd.c_str(),
                     (unsigned)out.size(), out.c_str());
            XzOhosBootLog(logm);
        }
        {
            std::lock_guard<std::mutex> lk(g_host_mu);
            HostResultItem r;
            r.id = std::move(task.id);
            r.out = std::move(out);
            g_host_results.push_back(std::move(r));
        }
    }
}

static void ReadString(napi_env env, napi_value v, std::string& out) {
    if (!v) return;
    napi_valuetype t;
    if (napi_typeof(env, v, &t) != napi_ok || t != napi_string) return;
    size_t len = 0;
    napi_get_value_string_utf8(env, v, nullptr, 0, &len);
    out.resize(len);
    if (len > 0) {
        napi_get_value_string_utf8(env, v, &out[0], len + 1, &len);
        out.resize(len);
    }
}

/* 异步启动后端：首次打开数据库需要做 PBKDF2（12 万次迭代），
 * 放在 NAPI 工作线程执行，避免阻塞 ArkTS 主线程触发 appfreeze。 */
struct StartBackendCtx {
    napi_deferred deferred;
    napi_async_work work;
    std::string dir;
    int rc;
};

static void StartBackendExec(napi_env env, void* data) {
    (void)env;
    StartBackendCtx* c = (StartBackendCtx*)data;
    c->rc = XizhaoBackendStart(c->dir.c_str());
}

static void StartBackendDone(napi_env env, napi_status status, void* data) {
    (void)status;
    StartBackendCtx* c = (StartBackendCtx*)data;
    napi_value v;
    napi_create_int32(env, c->rc, &v);
    napi_resolve_deferred(env, c->deferred, v);
    napi_delete_async_work(env, c->work);
    delete c;
}

static napi_value StartBackend(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    StartBackendCtx* c = new StartBackendCtx();
    c->rc = -1;
    if (argc >= 1) ReadString(env, args[0], c->dir);
    napi_value promise;
    napi_create_promise(env, &c->deferred, &promise);
    napi_value name;
    napi_create_string_utf8(env, "xizhaoStartBackend", NAPI_AUTO_LENGTH, &name);
    if (napi_create_async_work(env, nullptr, name, StartBackendExec, StartBackendDone, c, &c->work) != napi_ok) {
        /* 创建异步任务失败：以 -1 明确拒绝，避免页面永久停留在加载态 */
        napi_value failv;
        napi_create_int32(env, -1, &failv);
        napi_resolve_deferred(env, c->deferred, failv);
        delete c;
        return promise;
    }
    napi_queue_async_work(env, c->work);
    return promise;
}

static napi_value StopBackend(napi_env env, napi_callback_info info) {
    int rc = XizhaoBackendStop();
    napi_value ret;
    napi_create_int32(env, rc, &ret);
    return ret;
}

static napi_value BackendVersion(napi_env env, napi_callback_info info) {
    napi_value ret;
    napi_create_string_utf8(env, XizhaoBackendVersion(), NAPI_AUTO_LENGTH, &ret);
    return ret;
}

static napi_value PollJob(napi_env env, napi_callback_info info) {
    char* s = XizhaoPollJob();
    if (!s) {
        napi_value undef;
        napi_get_undefined(env, &undef);
        return undef;
    }
    napi_value ret;
    napi_create_string_utf8(env, s, NAPI_AUTO_LENGTH, &ret);
    free(s);
    return ret;
}

static napi_value CompleteJob(napi_env env, napi_callback_info info) {
    size_t argc = 6;
    napi_value args[6] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    int32_t id = 0, status = 0, bodyLen = 0;
    if (argc > 0) napi_get_value_int32(env, args[0], &id);
    if (argc > 1) napi_get_value_int32(env, args[1], &status);
    std::string headers, body, err;
    if (argc > 2) ReadString(env, args[2], headers);
    if (argc > 3) ReadString(env, args[3], body);
    if (argc > 4) napi_get_value_int32(env, args[4], &bodyLen);
    if (argc > 5) ReadString(env, args[5], err);
    /* JS 侧传的 bodyLen 是 UTF-16 字符数（中文/二进制与 UTF-8 字节数不等），这里统一以实际 UTF-8 字节数为准 */
    bodyLen = (int)body.size();
    XizhaoCompleteJob(id, status, headers.c_str(), body.c_str(), bodyLen, err.c_str());
    napi_value ret;
    napi_get_undefined(env, &ret);
    return ret;
}

static napi_value WsEvent(napi_env env, napi_callback_info info) {
    size_t argc = 4;
    napi_value args[4] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    int32_t id = 0, type = 0;
    if (argc > 0) napi_get_value_int32(env, args[0], &id);
    if (argc > 1) napi_get_value_int32(env, args[1], &type);
    std::string data;
    if (argc > 2) ReadString(env, args[2], data);
    /* 必须用 UTF-8 字节数：调用方传的 JS string.length 是 UTF-16 字符数，中文会少截断消息 */
    XizhaoWsEvent(id, type, data.c_str(), (int)data.size());
    napi_value ret;
    napi_get_undefined(env, &ret);
    return ret;
}

/* 入队一条 Web 前端宿主消息（制表符分隔 id/cmd/a1/a2），立即返回；结果经 pollHostResult 取回 */
static napi_value PostHostMessage(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string msg;
    if (argc >= 1) ReadString(env, args[0], msg);
    if (msg.find('\t') != std::string::npos) {
        HostCommand c;
        SplitHostMessage(msg, c);
        {
            std::lock_guard<std::mutex> lk(g_host_mu);
            if (!g_host_worker_started) {
                g_host_worker_started = true;
                std::thread(HostWorkerLoop).detach();
            }
            g_host_cmds.push_back(std::move(c));
        }
        g_host_cv.notify_one();
    }
    napi_value ret;
    napi_get_undefined(env, &ret);
    return ret;
}

/* 取一条已完成命令结果的 id；同时把结果正文暂存到 g_last_out，供 takeHostResultBody 取回 */
static std::mutex g_last_out_mu;
static std::string g_last_out;

static napi_value PollHostResultId(napi_env env, napi_callback_info info) {
    (void)info;
    HostResultItem r;
    bool has = false;
    {
        std::lock_guard<std::mutex> lk(g_host_mu);
        if (!g_host_results.empty()) {
            has = true;
            r = std::move(g_host_results.front());
            g_host_results.pop_front();
        }
    }
    if (!has) {
        napi_value undef;
        napi_get_undefined(env, &undef);
        return undef;
    }
    {
        std::lock_guard<std::mutex> lk(g_last_out_mu);
        g_last_out = std::move(r.out);
    }
    napi_value ret;
    napi_create_string_utf8(env, r.id.c_str(), r.id.size(), &ret);
    return ret;
}

static napi_value TakeHostResultBody(napi_env env, napi_callback_info info) {
    (void)info;
    std::string out;
    {
        std::lock_guard<std::mutex> lk(g_last_out_mu);
        out.swap(g_last_out);
    }
    napi_value ret;
    napi_create_string_utf8(env, out.c_str(), out.size(), &ret);
    return ret;
}

/* ---------- C 层宿主桥（host.* -> ArkTS HostBridge） ----------
 * C 层（Omni 中枢/助手工具/HTTP /host/action）的 host.* 调用在 xz_host_ohos.c 入队并带超时等待；
 * ArkTS 主线程在 Index.ets 轮询中调 pollHostCall 取出请求，交给 HostBridge.handleAction 执行，
 * 完成后调 completeHostCall(id, payload) 回填给等待中的 C 线程。 */
static napi_value PollHostCall(napi_env env, napi_callback_info info) {
    (void)info;
    char* s = XzHostOhosPollRequest();
    if (!s) {
        napi_value undef;
        napi_get_undefined(env, &undef);
        return undef;
    }
    napi_value ret;
    napi_create_string_utf8(env, s, NAPI_AUTO_LENGTH, &ret);
    free(s);
    return ret;
}

static napi_value CompleteHostCall(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    int32_t id = 0;
    std::string payload;
    if (argc > 0) napi_get_value_int32(env, args[0], &id);
    if (argc > 1) ReadString(env, args[1], payload);
    XzHostOhosCompleteCall((int)id, payload.c_str());
    napi_value ret;
    napi_get_undefined(env, &ret);
    return ret;
}

/* 读取本机同步令牌（进程内直接调用 XzGetSyncToken，不经过 HTTP） */
static napi_value GetSyncToken(napi_env env, napi_callback_info info) {
    (void)info;
    char tok[256] = {0};
    if (!XzGetSyncToken(tok, (int)sizeof(tok))) tok[0] = 0;
    tok[sizeof(tok) - 1] = 0;
    napi_value ret;
    napi_create_string_utf8(env, tok, NAPI_AUTO_LENGTH, &ret);
    return ret;
}

/* ---------- 宿主操控（host.*）辅助 NAPI ---------- */
/* 当前登录会话（对应桌面端 g_user/g_role）：返回 auth.me 的 JSON；未登录返回 "ERR: ..." */
static napi_value HostSession(napi_env env, napi_callback_info info) {
    (void)info;
    char buf[1024] = {0};
    if (!XzHandleCommand("auth.me", "", "", buf, (int)sizeof(buf))) buf[0] = 0;
    buf[sizeof(buf) - 1] = 0;
    napi_value ret;
    napi_create_string_utf8(env, buf, NAPI_AUTO_LENGTH, &ret);
    return ret;
}

/* 写入统一 SHA-256 审计链（actor, action, resource, id, detail） */
static napi_value HostAudit(napi_env env, napi_callback_info info) {
    size_t argc = 5;
    napi_value args[5] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string actor, action, resource, rid, detail;
    if (argc > 0) ReadString(env, args[0], actor);
    if (argc > 1) ReadString(env, args[1], action);
    if (argc > 2) ReadString(env, args[2], resource);
    if (argc > 3) ReadString(env, args[3], rid);
    if (argc > 4) ReadString(env, args[4], detail);
    int ok = Audit(actor.c_str(), action.c_str(), resource.c_str(), rid.c_str(), detail.c_str());
    napi_value ret;
    napi_create_int32(env, ok, &ret);
    return ret;
}

/* app_settings 读取（host_config 等与桌面端同键） */
static napi_value HostSettingGet(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string key;
    if (argc > 0) ReadString(env, args[0], key);
    std::vector<char> buf(256 * 1024);
    buf[0] = 0;
    if (!AiGetSetting(key.c_str(), buf.data(), (int)buf.size())) buf[0] = 0;
    buf[buf.size() - 1] = 0;
    napi_value ret;
    napi_create_string_utf8(env, buf.data(), NAPI_AUTO_LENGTH, &ret);
    return ret;
}

/* app_settings 写入 */
static napi_value HostSettingSet(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string key, val;
    if (argc > 0) ReadString(env, args[0], key);
    if (argc > 1) ReadString(env, args[1], val);
    int ok = key.empty() ? 0 : AiSetSetting(key.c_str(), val.c_str());
    napi_value ret;
    napi_create_int32(env, ok ? 1 : 0, &ret);
    return ret;
}

static napi_value HostAiAvailable(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value ret;
    napi_create_int32(env, AiHasDeepSeek() ? 1 : 0, &ret);
    return ret;
}

/* 异步调用低温度 JSON 大模型（AiJsonSimple）：避免阻塞 ArkTS 主线程；
 * 网络仍经 http_bridge 由 ArkTS 16ms 轮询完成，因此本函数在工作线程调用后主线程保持响应。 */
struct HostAiCtx {
    napi_deferred deferred;
    napi_async_work work;
    std::string sys;
    std::string user;
    std::string out;
};
static void HostAiExec(napi_env env, void* data) {
    (void)env;
    HostAiCtx* c = (HostAiCtx*)data;
    std::vector<char> buf(256 * 1024);
    char err[512] = {0};
    buf[0] = 0;
    if (!AiJsonSimple(c->sys.c_str(), c->user.c_str(), buf.data(), (int)buf.size(), err, (int)sizeof(err))) {
        c->out = std::string("ERR: ") + (err[0] ? err : "AI 调用失败");
    } else {
        c->out.assign(buf.data());
    }
}
static void HostAiDone(napi_env env, napi_status status, void* data) {
    (void)status;
    HostAiCtx* c = (HostAiCtx*)data;
    napi_value v;
    napi_create_string_utf8(env, c->out.c_str(), c->out.size(), &v);
    napi_resolve_deferred(env, c->deferred, v);
    napi_delete_async_work(env, c->work);
    delete c;
}
static napi_value HostAiJson(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    HostAiCtx* c = new HostAiCtx();
    if (argc > 0) ReadString(env, args[0], c->sys);
    if (argc > 1) ReadString(env, args[1], c->user);
    napi_value promise;
    napi_create_promise(env, &c->deferred, &promise);
    napi_value name;
    napi_create_string_utf8(env, "xizhaoHostAiJson", NAPI_AUTO_LENGTH, &name);
    if (napi_create_async_work(env, nullptr, name, HostAiExec, HostAiDone, c, &c->work) != napi_ok) {
        c->out = "ERR: 无法创建异步任务";
        napi_value v;
        napi_create_string_utf8(env, c->out.c_str(), c->out.size(), &v);
        napi_resolve_deferred(env, c->deferred, v);
        delete c;
        return promise;
    }
    napi_queue_async_work(env, c->work);
    return promise;
}


/* ---------- 宿主全局输入注入（libohinput.so，API 20+ 运行时用户授权，不依赖 ACL 权限） ----------
 * 官方流程：OH_Input_RequestInjection(callback) 弹系统授权框 → 用户允许后
 * QueryAuthorizedStatus == AUTHORIZED(2) → OH_Input_InjectKeyEvent / InjectMouseEventGlobal 全局注入。
 * 仅 PC/2in1 设备生效；返回 INPUT_SUCCESS(0) 表示成功，201/801/3800001/390000x 等为错误码。 */
static std::atomic<int> g_inject_cb_status{-1};
static std::atomic<int> g_inject_authorizing{0};

static void OnInjectAuthorizeStatus(Input_InjectionStatus st) {
    g_inject_cb_status.store((int)st);
    if (st != AUTHORIZING) {
        g_inject_authorizing.store(0);
    }
}

/* 查询注入授权状态：JSON {"ok":bool,"code":int,"status":0|1|2,"requesting":0|1,"last_cb":int} */
static napi_value InputAuthState(napi_env env, napi_callback_info info) {
    (void)info;
    Input_InjectionStatus st = UNAUTHORIZED;
    int qrc = (int)OH_Input_QueryAuthorizedStatus(&st);
    char buf[256];
    snprintf(buf, sizeof(buf),
             "{\"ok\":%s,\"code\":%d,\"status\":%d,\"requesting\":%d,\"last_cb\":%d}",
             qrc == (int)INPUT_SUCCESS ? "true" : "false", qrc, (int)st,
             g_inject_authorizing.load() ? 1 : 0, g_inject_cb_status.load());
    napi_value ret;
    napi_create_string_utf8(env, buf, NAPI_AUTO_LENGTH, &ret);
    return ret;
}

/* 发起注入授权（系统弹窗/引导）；返回 JSON {"ok":bool,"code":int,"requesting":0|1} */
static napi_value InputRequestAuth(napi_env env, napi_callback_info info) {
    (void)info;
    g_inject_cb_status.store(-1);
    g_inject_authorizing.store(1);
    int rc = (int)OH_Input_RequestInjection(OnInjectAuthorizeStatus);
    if (!(rc == (int)INPUT_SUCCESS || rc == (int)INPUT_INJECTION_AUTHORIZING)) {
        g_inject_authorizing.store(0);
    }
    char buf[160];
    snprintf(buf, sizeof(buf), "{\"ok\":%s,\"code\":%d,\"requesting\":%d}",
             (rc == (int)INPUT_SUCCESS || rc == (int)INPUT_INJECTION_AUTHORIZING ||
              rc == (int)INPUT_INJECTION_AUTHORIZED) ? "true" : "false",
             rc, g_inject_authorizing.load() ? 1 : 0);
    napi_value ret;
    napi_create_string_utf8(env, buf, NAPI_AUTO_LENGTH, &ret);
    return ret;
}

static napi_value InputCancelAuth(napi_env env, napi_callback_info info) {
    (void)info;
    OH_Input_CancelInjection();
    g_inject_cb_status.store(-1);
    g_inject_authorizing.store(0);
    napi_value ret;
    napi_get_undefined(env, &ret);
    return ret;
}

/* 注入全局鼠标事件：args(x, y, action, button, axisType, axisValue)
 * action: 1=MOVE 2=BUTTON_DOWN 3=BUTTON_UP 4=AXIS_BEGIN 5=AXIS_UPDATE 6=AXIS_END
 * button: 0=LEFT 1=MIDDLE 2=RIGHT；axisType: 0=垂直 1=水平。返回 Input_Result 整型。 */
static int g_input_mouse_mode = 0; /* 0=global, 1=display-relative (for diagnostics) */

static napi_value InputMouse(napi_env env, napi_callback_info info) {
    size_t argc = 7;
    napi_value args[7] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    int32_t x = 0, y = 0, action = 0, button = -1, axisType = 0, mode = g_input_mouse_mode;
    double axisValue = 0.0;
    if (argc > 0) napi_get_value_int32(env, args[0], &x);
    if (argc > 1) napi_get_value_int32(env, args[1], &y);
    if (argc > 2) napi_get_value_int32(env, args[2], &action);
    if (argc > 3) napi_get_value_int32(env, args[3], &button);
    if (argc > 4) napi_get_value_int32(env, args[4], &axisType);
    if (argc > 5) napi_get_value_double(env, args[5], &axisValue);
    if (argc > 6) napi_get_value_int32(env, args[6], &mode);
    Input_MouseEvent* me = OH_Input_CreateMouseEvent();
    if (!me) {
        napi_value r;
        napi_create_int32(env, (int32_t)INPUT_PARAMETER_ERROR, &r);
        return r;
    }
    OH_Input_SetMouseEventAction(me, action);
    if (mode == 1) {
        OH_Input_SetMouseEventDisplayId(me, 0);
        OH_Input_SetMouseEventDisplayX(me, x);
        OH_Input_SetMouseEventDisplayY(me, y);
    } else {
        OH_Input_SetMouseEventGlobalX(me, x);
        OH_Input_SetMouseEventGlobalY(me, y);
    }
    if (action == (int)MOUSE_ACTION_BUTTON_DOWN || action == (int)MOUSE_ACTION_BUTTON_UP) {
        OH_Input_SetMouseEventButton(me, button);
    }
    if (action == (int)MOUSE_ACTION_AXIS_BEGIN || action == (int)MOUSE_ACTION_AXIS_UPDATE ||
        action == (int)MOUSE_ACTION_AXIS_END) {
        OH_Input_SetMouseEventAxisType(me, axisType);
        OH_Input_SetMouseEventAxisValue(me, (float)axisValue);
    }
    int rc = mode == 1 ? (int)OH_Input_InjectMouseEvent(me) : (int)OH_Input_InjectMouseEventGlobal(me);
    OH_Input_DestroyMouseEvent(&me);
    napi_value r;
    napi_create_int32(env, rc, &r);
    return r;
}

/* 注入全局触屏事件：args(x, y, action, fingerId)；action: 0取消 1按下 2移动 3抬起 */
static napi_value InputTouch(napi_env env, napi_callback_info info) {
    size_t argc = 4;
    napi_value args[4] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    int32_t x = 0, y = 0, action = 0, fingerId = 0;
    if (argc > 0) napi_get_value_int32(env, args[0], &x);
    if (argc > 1) napi_get_value_int32(env, args[1], &y);
    if (argc > 2) napi_get_value_int32(env, args[2], &action);
    if (argc > 3) napi_get_value_int32(env, args[3], &fingerId);
    Input_TouchEvent* te = OH_Input_CreateTouchEvent();
    if (!te) {
        napi_value r;
        napi_create_int32(env, (int32_t)INPUT_PARAMETER_ERROR, &r);
        return r;
    }
    OH_Input_SetTouchEventAction(te, action);
    OH_Input_SetTouchEventFingerId(te, fingerId);
    OH_Input_SetTouchEventGlobalX(te, x);
    OH_Input_SetTouchEventGlobalY(te, y);
    int rc = (int)OH_Input_InjectTouchEventGlobal(te);
    OH_Input_DestroyTouchEvent(&te);
    napi_value r;
    napi_create_int32(env, rc, &r);
    return r;
}

/* 查询鼠标指针位置：JSON {"code":int,"displayId":int,"x":num,"y":num} */
static napi_value InputPointer(napi_env env, napi_callback_info info) {
    (void)info;
    int32_t dispId = -1;
    double dx = -1.0, dy = -1.0;
    int rc = (int)OH_Input_GetPointerLocation(&dispId, &dx, &dy);
    char buf[200];
    snprintf(buf, sizeof(buf), "{\"code\":%d,\"displayId\":%d,\"x\":%.1f,\"y\":%.1f}", rc, dispId, dx, dy);
    napi_value r;
    napi_create_string_utf8(env, buf, NAPI_AUTO_LENGTH, &r);
    return r;
}

/* 注入按键事件：args(keyCode, action) action: 1=DOWN 2=UP。返回 Input_Result 整型。 */
static napi_value InputKey(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    int32_t keyCode = 0, action = 0;
    if (argc > 0) napi_get_value_int32(env, args[0], &keyCode);
    if (argc > 1) napi_get_value_int32(env, args[1], &action);
    Input_KeyEvent* ke = OH_Input_CreateKeyEvent();
    if (!ke) {
        napi_value r;
        napi_create_int32(env, (int32_t)INPUT_PARAMETER_ERROR, &r);
        return r;
    }
    OH_Input_SetKeyEventKeyCode(ke, keyCode);
    OH_Input_SetKeyEventAction(ke, action);
    int rc = (int)OH_Input_InjectKeyEvent(ke);
    OH_Input_DestroyKeyEvent(&ke);
    napi_value r;
    napi_create_int32(env, rc, &r);
    return r;
}

EXTERN_C_START
static napi_value Init(napi_env env, napi_value exports) {
    /* 注册 C 层宿主桥回调：此后 Omni/助手/HTTP 触发的 host.* 经队列转交 ArkTS HostBridge 真实执行 */
    XzHostOhosBridgeEnable();
    napi_property_descriptor desc[] = {
        {"startBackend", nullptr, StartBackend, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"stopBackend", nullptr, StopBackend, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"backendVersion", nullptr, BackendVersion, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"pollJob", nullptr, PollJob, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"completeJob", nullptr, CompleteJob, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"wsEvent", nullptr, WsEvent, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"postHostMessage", nullptr, PostHostMessage, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"pollHostResultId", nullptr, PollHostResultId, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"takeHostResultBody", nullptr, TakeHostResultBody, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"pollHostCall", nullptr, PollHostCall, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"completeHostCall", nullptr, CompleteHostCall, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"getSyncToken", nullptr, GetSyncToken, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"hostSession", nullptr, HostSession, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"hostAudit", nullptr, HostAudit, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"hostSettingGet", nullptr, HostSettingGet, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"hostSettingSet", nullptr, HostSettingSet, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"hostAiAvailable", nullptr, HostAiAvailable, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"hostAiJson", nullptr, HostAiJson, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"inputAuthState", nullptr, InputAuthState, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"inputRequestAuth", nullptr, InputRequestAuth, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"inputCancelAuth", nullptr, InputCancelAuth, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"inputMouse", nullptr, InputMouse, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"inputKey", nullptr, InputKey, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"inputTouch", nullptr, InputTouch, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"inputPointer", nullptr, InputPointer, nullptr, nullptr, nullptr, napi_default, nullptr},
    };
    napi_define_properties(env, exports, 25, desc);
    return exports;
}
EXTERN_C_END

static napi_module xizhaoModule = {
    1, 0, nullptr, Init, "xizhao", nullptr, {0}
};
extern "C" __attribute__((constructor)) void RegisterXizhaoModule(void) {
    napi_module_register(&xizhaoModule);
}
