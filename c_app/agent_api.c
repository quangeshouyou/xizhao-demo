#define _CRT_SECURE_NO_WARNINGS
/* winsock2.h 必须先于 windows.h（db.h 会引入 windows.h） */
#include <winsock2.h>
#include <ws2tcpip.h>

#include "agent_api.h"
#include "db.h"
#include "ai.h"
#include "vision_ai.h"
#include "device_ops.h"
#include "proactive_brain.h"
#include "agents.h"
#include "kg.h"
#include "qc_rules.h"
#include "cite_verify.h"
#include "cJSON.h"
#include "origin_guard.h"
#include "path_guard.h"
#include "net_deadline.h"
#include "intent.h"
#include "captures.h"
#include "capture_platform.h"
#include "presence.h"
#include "wenjian_activity.h"
#include "system_api.h"
#include "net_listen.h"
#include "harness.h"
#include "care_mem.h"
#include "care_guard.h"
#include "care_reflect.h"
#include "xz_testimony.h"
#include "xz_nlu.h"
#include "xz_multimodal.h"
#include "xz_clues.h"
#include "xz_interview.h"
#include "xz_smartsearch.h"
#include "xz_caseqa.h"
#include "xz_auditpilot.h"
#include "xz_docgen.h"
#include "xz_timeline.h"
#include "xz_custody.h"
#include "xz_qtree.h"
#include "xz_transcript.h"
#include "xz_fileroute.h"
#include "xz_patternlink.h"
#include "xz_actionsuggest.h"
#include "xz_reconevidence.h"
#include "xz_spacetime.h"
#include "xz_deadlinewatch.h"
#include "xz_eventingest.h"
#include "xz_casebrief.h"
#include "xz_swarmpanel.h"
#include "xz_interroguard.h"
#include "xz_contradict.h"
#include "xz_evidgaps.h"
#include "xz_edata.h"
#include "xz_crosscam.h"
#include "xz_graphreason.h"
#include "xz_mocktrial.h"
#include "xz_signlang.h"
#include "xz_syncconflict.h"
#include "xz_casefile.h"
#include "xz_caseaudit.h"
#include "xz_proactive.h"
#include "xz_reconqa.h"
#include "xz_memkg.h"
#include "xz_autopilot.h"
#include "xz_doccheck.h"
#include "xz_sigloc.h"
#include "xz_equip.h"

extern const char* XzCurrentUser(void);

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <wchar.h>
#include <time.h>
#include <wincrypt.h>   /* CryptBinaryToStringA / CryptStringToBinaryA（base64） */

/*
 * 犀照 · 闻简实时 Agent 与现场标注后端
 *
 * 线程模型：
 *   一个接收线程循环 select + accept，每条连接同步处理（单连接串行）。
 *   网络收发与 HTTP 解析在接收线程内完成；本模块所有 SQLite 操作统一使用
 *   db.h 提供的全局递归锁 DbLock()/DbUnlock() 串行化。项目 SQLite 以
 *   SQLITE_THREADSAFE=0 编译，主界面/其他服务线程共享同一把全局锁。
 *
 * 真实调用：
 *   /agent/chat      -> AiTurn（DeepSeek）
 *   /vision/analyze  -> VisionAnalyze / VisionStoreAnalysis（视觉服务）
 *   /face/analyze    -> FaceServiceCall（人脸服务）
 *   未配置或调用失败时返回 503/500 与明确原因，绝不伪造结果。
 *
 * 不支持的协议特性：chunked 传输；要求 Content-Length，请求体上限 32MB。
 * 事件接口即时返回，不做长轮询。
 */

#define AGENT_DEFAULT_PORT     8766
#define AGENT_MAX_BODY         (32 * 1024 * 1024) /* 请求体上限 32MB（满足分块 base64） */
#define AGENT_MAX_HEADER       (64 * 1024)        /* 请求头上限 64KB */
#define AGENT_RECV_TIMEOUT_MS  5000               /* 连接读写超时 5s */
#define AGENT_EVENT_LIMIT      100                /* 事件接口单次最多返回 100 条 */
#define UPLOAD_MAX_TOTAL_BYTES (300LL * 1024LL * 1024LL)  /* 单模型 300MB 上限 */

#define SRV_MAX_CONN 32
static SOCKET         g_listen      = INVALID_SOCKET;
static SOCKET         g_clients[SRV_MAX_CONN];          /* 活动连接槽位，供 Stop 打断 */
static HANDLE         g_client_threads[SRV_MAX_CONN];   /* 每连接工作线程句柄 */
static int            g_active_conns = 0;               /* 当前工作线程数（受 g_sock_lock 保护） */
static HANDLE         g_thread      = NULL;
static DWORD          g_thread_id   = 0;
static HANDLE         g_sched_thread = NULL;
static DWORD          g_sched_id    = 0;
static volatile LONG  g_stop        = 0;
static volatile LONG  g_running     = 0;
static int            g_wsa_ready   = 0;
static int            g_locks_ready = 0;
static CRITICAL_SECTION g_sock_lock;  /* 监听/连接套接字状态 */
static CRITICAL_SECTION g_dag_lock;   /* DAG 控制结构串行化（短临界区，不跨步骤持锁） */

/* ---- 通用小工具 ---------------------------------------------------------- */

static void CopyS(char* d, int cap, const char* s) {
    if (!d || cap <= 0) return;
    _snprintf(d, (size_t)cap, "%s", s ? s : "");
    d[cap - 1] = 0;
}

static void SetErr2(char* err, int ecap, const char* fmt, ...) {
    if (!err || ecap <= 0) return;
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf(err, (size_t)ecap, fmt, ap);
    err[ecap - 1] = 0;
    va_end(ap);
}

static const char* HttpReason(int status) {
    switch (status) {
    case 200: return "OK";
    case 204: return "No Content";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 411: return "Length Required";
    case 413: return "Payload Too Large";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 503: return "Service Unavailable";
    default:  return "Internal Server Error";
    }
}

static int SendAll(SOCKET s, const char* data, int len) {
    /* 响应阶段整体写超时：以绝对截止时间限制整次发送，慢读客户端不会长期占用线程 */
    ULONGLONG deadline = NdNow() + ND_SEND_TOTAL_MS;
    return NdSendAll(s, data, len, deadline);
}

/* 连接对端是否为本机回环地址（127.0.0.0/8 或 ::1 / v4-mapped 127.x） */
static int PeerIsLoopback(SOCKET cs) {
    struct sockaddr_storage ss;
    int slen = (int)sizeof(ss);
    if (getpeername(cs, (struct sockaddr*)&ss, &slen) != 0) return 0;
    if (ss.ss_family == AF_INET) {
        struct sockaddr_in* s4 = (struct sockaddr_in*)&ss;
        return ((ntohl(s4->sin_addr.s_addr) >> 24) & 0xFF) == 127;
    }
    if (ss.ss_family == AF_INET6) {
        struct sockaddr_in6* s6 = (struct sockaddr_in6*)&ss;
        if (IN6_IS_ADDR_LOOPBACK(&s6->sin6_addr)) return 1;
        if (IN6_IS_ADDR_V4MAPPED(&s6->sin6_addr)) {
            const unsigned char* b = (const unsigned char*)&s6->sin6_addr;
            return b[12] == 127;
        }
    }
    return 0;
}

/* 发送完整 HTTP 响应；一律 Connection: close。
 * 统一附加 CORS 响应头，供桌面 UI（https://app.local）跨源访问 127.0.0.1:8766。 */
static void SendHttpEx(SOCKET s, int status, const char* ctype, const char* body, const char* extraHdr) {
    int blen = body ? (int)strlen(body) : 0;
    char hdr[1024];
    /* CORS 收紧为仅允许桌面 WebView 来源 https://app.local；Origin 缺失（本机非浏览器客户端）不校验 */
    int hn = _snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %d\r\n"
        "Access-Control-Allow-Origin: https://app.local\r\n"
        "Access-Control-Allow-Methods: GET,POST,OPTIONS\r\n"
        "Access-Control-Allow-Headers: Content-Type, X-Sync-Token, X-Auth-Token, X-Xz-Timestamp, X-Xz-Signature\r\n"
        "%s"
        "Connection: close\r\n"
        "\r\n",
        status, HttpReason(status), ctype ? ctype : "text/plain", blen,
        extraHdr ? extraHdr : "");
    if (hn < 0) hn = (int)sizeof(hdr) - 1;
    if (hn > (int)sizeof(hdr) - 1) hn = (int)sizeof(hdr) - 1;
    SendAll(s, hdr, hn);
    if (blen > 0) SendAll(s, body, blen);
}

static void SendHttp(SOCKET s, int status, const char* ctype, const char* body) {
    SendHttpEx(s, status, ctype, body, NULL);
}

/* 发送二进制 HTTP 响应（图片等原始字节）；统一附带 CORS 响应头 */
static void SendHttpBin(SOCKET s, int status, const char* ctype,
                        const unsigned char* body, int blen) {
    char hdr[1024];
    int hn = _snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %d\r\n"
        "Access-Control-Allow-Origin: https://app.local\r\n"
        "Access-Control-Allow-Methods: GET,POST,OPTIONS\r\n"
        "Access-Control-Allow-Headers: Content-Type, X-Sync-Token, X-Auth-Token, X-Xz-Timestamp, X-Xz-Signature\r\n"
        "Connection: close\r\n"
        "\r\n",
        status, HttpReason(status), ctype ? ctype : "application/octet-stream", blen);
    if (hn < 0) hn = (int)sizeof(hdr) - 1;
    if (hn > (int)sizeof(hdr) - 1) hn = (int)sizeof(hdr) - 1;
    SendAll(s, hdr, hn);
    if (blen > 0 && body) SendAll(s, (const char*)body, blen);
}

/* {"ok":false,"message":...} 错误响应 */
static void ReplyMsg(SOCKET s, int status, const char* msg) {
    cJSON* o = cJSON_CreateObject();
    char* text = NULL;
    if (o) {
        cJSON_AddBoolToObject(o, "ok", 0);
        cJSON_AddStringToObject(o, "message", msg && msg[0] ? msg : "请求失败");
        text = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
    }
    SendHttp(s, status, "application/json; charset=utf-8",
             text ? text : "{\"ok\":false,\"message\":\"请求失败\"}");
    free(text);
}

/* 带错误码/Retry-After 的错误响应：retryAfterSec>0 时附加 Retry-After 头与 JSON retry_after 字段 */
static void ReplyMsgEx(SOCKET s, int status, const char* msg, const char* code, int retryAfterSec) {
    cJSON* o = cJSON_CreateObject();
    char* text = NULL;
    if (o) {
        cJSON_AddBoolToObject(o, "ok", 0);
        if (code && code[0]) cJSON_AddStringToObject(o, "code", code);
        cJSON_AddStringToObject(o, "message", msg && msg[0] ? msg : "请求失败");
        if (retryAfterSec > 0) cJSON_AddNumberToObject(o, "retry_after", retryAfterSec);
        text = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
    }
    char extra[64] = "";
    if (retryAfterSec > 0) {
        _snprintf(extra, sizeof(extra), "Retry-After: %d\r\n", retryAfterSec);
        extra[sizeof(extra) - 1] = 0;
    }
    SendHttpEx(s, status, "application/json; charset=utf-8",
               text ? text : "{\"ok\":false,\"message\":\"请求失败\"}",
               extra[0] ? extra : NULL);
    free(text);
}

/* 序列化并发送 JSON 对象，随后释放 obj（接管所有权） */
static void SendJsonTake(SOCKET s, int status, cJSON* obj) {
    char* text = obj ? cJSON_PrintUnformatted(obj) : NULL;
    SendHttp(s, status, "application/json; charset=utf-8",
             text ? text : "{\"ok\":false,\"message\":\"内存不足\"}");
    free(text);
    if (obj) cJSON_Delete(obj);
}

/* ---- 连接缓冲与 HTTP 报文读取 ------------------------------------------- */

typedef struct {
    SOCKET s;
    char*  buf;   /* 已读入字节，始终多留 1 字节放结尾 0 */
    int    cap;
    int    len;
    int    pos;   /* 请求体起始游标 */
    ULONGLONG acceptedAt;  /* 连接接入时间戳（总截止基准） */
    int    timed_out;      /* 最近一次读取因总截止/空闲超时结束 */
} Conn;

static int ConnInit(Conn* c, SOCKET s) {
    c->s = s;
    c->cap = 4096;
    c->len = 0;
    c->pos = 0;
    c->acceptedAt = NdNow();
    c->timed_out = 0;
    c->buf = (char*)malloc((size_t)c->cap + 1);
    if (c->buf) c->buf[0] = 0;
    return c->buf != NULL;
}

static void ConnFree(Conn* c) {
    free(c->buf);
    c->buf = NULL;
}

static int ConnGrow(Conn* c, int need) {
    if (need <= c->cap) return 1;
    int ncap = c->cap;
    while (ncap < need) {
        if (ncap > (1 << 30)) return 0;
        ncap *= 2;
    }
    char* nb = (char*)realloc(c->buf, (size_t)ncap + 1);
    if (!nb) return 0;
    c->buf = nb;
    c->cap = ncap;
    return 1;
}

static int FindHeaderEnd(const char* b, int n) {
    for (int i = 0; i + 3 < n; i++) {
        if (b[i] == '\r' && b[i + 1] == '\n' && b[i + 2] == '\r' && b[i + 3] == '\n')
            return i + 4;
    }
    return -1;
}

/* 读取到完整请求头（\r\n\r\n）。1 成功；0 关闭/超时；-1 超限。
 * 请求头阶段总时长自 accept 起不超过 ND_HEADER_TOTAL_MS（8s）。 */
static int ReadHeaders(Conn* c, int* head_end) {
    ULONGLONG deadline = c->acceptedAt + ND_HEADER_TOTAL_MS;
    for (;;) {
        int e = FindHeaderEnd(c->buf, c->len);
        if (e > 0) {
            *head_end = e;
            c->pos = e;
            return 1;
        }
        if (c->len >= AGENT_MAX_HEADER) return -1;
        int want = c->len + 4096;
        if (want > AGENT_MAX_HEADER + 1) want = AGENT_MAX_HEADER + 1;
        if (!ConnGrow(c, want)) return 0;
        int n = NdRecv(c->s, c->buf + c->len, c->cap - c->len, deadline);
        if (n <= 0) {
            if (NdNow() >= deadline) c->timed_out = 1;
            return 0;
        }
        c->len += n;
    }
}

/* 按 Content-Length 读取请求体；成功时 body 指向内部缓冲并已补 0。
 * totalMs: 请求体阶段总时长上限；idleMs: 无新字节进展上限（<=0 不启用）。 */
static int ReadBodyLen(Conn* c, int clen, char** body, int totalMs, int idleMs) {
    int total = c->pos + clen + 1;
    if (!ConnGrow(c, total)) return 0;
    ULONGLONG deadline = NdNow() + (ULONGLONG)totalMs;
    ULONGLONG idleDeadline = idleMs > 0 ? NdNow() + (ULONGLONG)idleMs : deadline;
    while (c->len - c->pos < clen) {
        ULONGLONG dl = idleDeadline < deadline ? idleDeadline : deadline;
        int n = NdRecv(c->s, c->buf + c->len, c->cap - c->len, dl);
        if (n <= 0) {
            if (NdNow() >= dl) c->timed_out = 1;
            return 0;
        }
        c->len += n;
        if (idleMs > 0) idleDeadline = NdNow() + (ULONGLONG)idleMs;
    }
    c->buf[c->pos + clen] = 0;
    *body = c->buf + c->pos;
    return 1;
}

/* 解析请求行：METHOD SP PATH SP VERSION */
static int GetRequestLine(const char* buf, int head_end,
                          char* method, int mcap, char* path, int pcap) {
    int i = 0;
    while (i + 1 < head_end && !(buf[i] == '\r' && buf[i + 1] == '\n')) i++;
    if (i <= 0 || i >= 4096) return 0;
    char line[4096];
    memcpy(line, buf, (size_t)i);
    line[i] = 0;
    char m[16] = {0}, p[2048] = {0};
    if (sscanf(line, "%15s %2047s", m, p) != 2) return 0;
    CopyS(method, mcap, m);
    CopyS(path, pcap, p);
    return 1;
}

/* 在请求头中查找字段（名字大小写不敏感，值去首尾空白）。 */
static int GetHeader(const char* head, int head_end, const char* name,
                     char* out, int cap) {
    if (!out || cap <= 0) return 0;
    out[0] = 0;
    int i = 0;
    while (i + 1 < head_end && !(head[i] == '\r' && head[i + 1] == '\n')) i++;
    i += 2; /* 跳过请求行 */
    int nl = (int)strlen(name);
    while (i < head_end) {
        int e = i;
        while (e + 1 < head_end && !(head[e] == '\r' && head[e + 1] == '\n')) e++;
        if (e <= i) break;                 /* 空行，头部结束 */
        const char* colon = (const char*)memchr(head + i, ':', (size_t)(e - i));
        if (colon) {
            int kn = (int)(colon - (head + i));
            while (kn > 0 && (head[i + kn - 1] == ' ' || head[i + kn - 1] == '\t')) kn--;
            if (kn == nl && _strnicmp(head + i, name, (size_t)nl) == 0) {
                const char* v = colon + 1;
                const char* ve = head + e;
                while (v < ve && (*v == ' ' || *v == '\t')) v++;
                while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t')) ve--;
                int vn = (int)(ve - v);
                if (vn >= cap) vn = cap - 1;
                memcpy(out, v, (size_t)vn);
                out[vn] = 0;
                return 1;
            }
        }
        i = e + 2;
    }
    return 0;
}

/* ---- 查询串解析 ---------------------------------------------------------- */

static int HexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void UrlDecode(const char* s, int n, char* out, int cap) {
    int j = 0;
    for (int i = 0; i < n && j < cap - 1; i++) {
        char c = s[i];
        if (c == '%' && i + 2 < n) {
            int hi = HexVal(s[i + 1]), lo = HexVal(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out[j++] = (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        if (c == '+') c = ' ';
        out[j++] = c;
    }
    out[j] = 0;
}

/* 取查询参数 key（支持 %XX 与 '+' 解码），找到返回 1 */
static int QueryGet(const char* q, const char* key, char* out, int cap) {
    if (!out || cap <= 0) return 0;
    out[0] = 0;
    if (!q || !q[0]) return 0;
    int kl = (int)strlen(key);
    const char* p = q;
    while (*p) {
        const char* amp = strchr(p, '&');
        int segn = amp ? (int)(amp - p) : (int)strlen(p);
        const char* eq = (const char*)memchr(p, '=', (size_t)segn);
        int kn = eq ? (int)(eq - p) : segn;
        if (kn == kl && strncmp(p, key, (size_t)kl) == 0) {
            const char* v = eq ? eq + 1 : p + segn;
            int vn = eq ? (int)(p + segn - v) : 0;
            UrlDecode(v, vn, out, cap);
            return 1;
        }
        if (!amp) break;
        p = amp + 1;
    }
    return 0;
}

/* ---- JSON 取值辅助 ------------------------------------------------------- */

static const char* JStr(cJSON* obj, const char* key) {
    cJSON* it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (it && cJSON_IsString(it) && it->valuestring) return it->valuestring;
    return "";
}

/* 取数值字段：number 直接用；string 用 atof；非法/非有限值回退默认值 */
static double JNum(cJSON* obj, const char* key, double def) {
    cJSON* it = cJSON_GetObjectItemCaseSensitive(obj, key);
    double v;
    if (!it) return def;
    if (cJSON_IsNumber(it)) v = cJSON_GetNumberValue(it);
    else if (cJSON_IsString(it) && it->valuestring && it->valuestring[0]) v = atof(it->valuestring);
    else return def;
    if (!(v == v)) return def;                 /* NaN */
    if (v > 1e15 || v < -1e15) return def;     /* 防止 +-inf 形成非法 JSON */
    return v;
}

/* ---- 数据库辅助 ---------------------------------------------------------- */

/* 补建本模块所需表；重复调用安全。不改动其他模块的表语义。 */
static void EnsureTables(void) {
    if (!g_db) return;
    DbRun("CREATE TABLE IF NOT EXISTS event_stream("
          "seq INTEGER PRIMARY KEY AUTOINCREMENT, type TEXT, payload TEXT, created_at TEXT)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS scene_annotations("
          "id TEXT PRIMARY KEY, case_id TEXT, evidence_id TEXT, kind TEXT, label TEXT, "
          "x REAL, y REAL, z REAL, note TEXT, created_at TEXT, "
          "media_url TEXT, media_type TEXT, thumbnail_url TEXT, observed_at TEXT, "
          "source TEXT, status TEXT, metadata TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_scene_ann_case ON scene_annotations(case_id)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS scene_models("
          "id TEXT PRIMARY KEY, case_id TEXT, name TEXT, model_path TEXT, "
          "real_length REAL, real_width REAL, real_height REAL, "
          "scale_x REAL, scale_y REAL, scale_z REAL, "
          "rotation_x REAL, rotation_y REAL, rotation_z REAL, "
          "offset_x REAL, offset_y REAL, offset_z REAL, "
          "environment TEXT, weather TEXT, source TEXT, metadata TEXT, "
          "created_at TEXT, updated_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_scene_models_case ON scene_models(case_id)", NULL, 0);
    /* 现场户型图（图纸数据：墙/房间/底图/比例）与户型↔3DGS 区域匹配结果 */
    DbRun("CREATE TABLE IF NOT EXISTS scene_floorplans("
          "id TEXT PRIMARY KEY, case_id TEXT, name TEXT, source_type TEXT, data TEXT, "
          "created_at TEXT, updated_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_scene_fp_case ON scene_floorplans(case_id)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS scene_floorplan_matches("
          "id TEXT PRIMARY KEY, case_id TEXT, floorplan_id TEXT, model_id TEXT, data TEXT, "
          "created_at TEXT, updated_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_scene_fpm_case ON scene_floorplan_matches(case_id)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_scene_fpm_fp ON scene_floorplan_matches(floorplan_id)", NULL, 0);
    /* 语义工具下发的界面指令队列：前端轮询执行并回执 */
    DbRun("CREATE TABLE IF NOT EXISTS agent_ui_commands("
          "seq INTEGER PRIMARY KEY AUTOINCREMENT, id TEXT, case_id TEXT, action TEXT, params TEXT, "
          "status TEXT DEFAULT 'pending', result TEXT, created_at TEXT, acked_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_agent_ui_status ON agent_ui_commands(status)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS evidence_items(id TEXT PRIMARY KEY, case_id TEXT, kind TEXT, "
          "label TEXT, model_path TEXT, thumb_path TEXT, note TEXT, metadata TEXT, created_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_evidence_items_case ON evidence_items(case_id)", NULL, 0);
    /* 旧库补列（失败表示已存在） */
    DbRun("ALTER TABLE scene_annotations ADD COLUMN media_url TEXT", NULL, 0);
    DbRun("ALTER TABLE scene_annotations ADD COLUMN media_type TEXT", NULL, 0);
    DbRun("ALTER TABLE scene_annotations ADD COLUMN thumbnail_url TEXT", NULL, 0);
    DbRun("ALTER TABLE scene_annotations ADD COLUMN observed_at TEXT", NULL, 0);
    DbRun("ALTER TABLE scene_annotations ADD COLUMN source TEXT", NULL, 0);
    DbRun("ALTER TABLE scene_annotations ADD COLUMN status TEXT", NULL, 0);
    DbRun("ALTER TABLE scene_annotations ADD COLUMN metadata TEXT", NULL, 0);
    /* case_events 由 db.c/sync_server 维护，这里兜底创建（结构保持一致） */
    DbRun("CREATE TABLE IF NOT EXISTS case_events("
          "seq INTEGER PRIMARY KEY AUTOINCREMENT, case_id TEXT, actor TEXT, kind TEXT, "
          "detail TEXT, at TEXT, prev_hash TEXT, hash TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_case_events_case ON case_events(case_id)", NULL, 0);
    /* 令牌等设置存放于 app_settings（与 ai.c 保持一致） */
    DbRun("CREATE TABLE IF NOT EXISTS app_settings(k TEXT PRIMARY KEY, v TEXT)", NULL, 0);
    /* RBAC：HTTP 会话与高风险操作审批表（与 db.c 结构一致，幂等兜底） */
    DbRun("CREATE TABLE IF NOT EXISTS auth_sessions(token TEXT PRIMARY KEY, account TEXT, role TEXT, display_name TEXT, created_at TEXT, expires_at TEXT, last_seen_at TEXT)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS approvals(id TEXT PRIMARY KEY, case_id TEXT, action TEXT, payload_json TEXT, requested_by TEXT, status TEXT DEFAULT 'pending', reviewed_by TEXT, review_note TEXT, created_at TEXT, reviewed_at TEXT)", NULL, 0);
    /* Agent 共享黑板 / 写操作提案 / 任务状态扩展列 */
    AgentEnsureTables();
    /* 闻简态势与主动推送引擎表 */
    PresenceEnsureTables();
    /* 闻简全步骤接收/智能关联表 */
    WenjianEnsureTables();
    /* Harness 扩展表：agent_todos / agent_usage / agent_budgets（幂等） */
    HarnessEnsureTables();
    /* 办案能力扩展表：案件长期记忆 / 护栏规则 / Reflexion 复核记录 */
    CareMemEnsureTables();
    CareGuardEnsureTables();
    CareReflectEnsureTables();
    /* 主动蜂群调度表：事件消费位点 / DAG runs+steps / 熔断 / 巡检去重 / 预算 */
    {
        static int s_sched_ddl_done = 0;
        if (s_sched_ddl_done) return;
        DbRun("CREATE TABLE IF NOT EXISTS agent_event_offsets("
              "consumer TEXT PRIMARY KEY, seq INTEGER NOT NULL DEFAULT 0, updated_at TEXT)", NULL, 0);
        DbRun("CREATE TABLE IF NOT EXISTS agent_runs("
              "run_id TEXT PRIMARY KEY, case_id TEXT, trigger TEXT, trigger_key TEXT UNIQUE, "
              "status TEXT, budget_ms INTEGER, deadline_at TEXT, error TEXT, "
              "created_at TEXT, started_at TEXT, finished_at TEXT, "
              "agent_codes TEXT, reason TEXT)", NULL, 0);
        DbRun("CREATE INDEX IF NOT EXISTS ix_agent_runs_case ON agent_runs(case_id)", NULL, 0);
        DbRun("CREATE INDEX IF NOT EXISTS ix_agent_runs_status ON agent_runs(status)", NULL, 0);
        DbRun("CREATE TABLE IF NOT EXISTS agent_run_steps("
              "run_id TEXT, step_key TEXT, agent_code TEXT, status TEXT, attempt INTEGER DEFAULT 1, "
              "checkpoint TEXT, input_summary TEXT, output_summary TEXT, error TEXT, "
              "started_at TEXT, finished_at TEXT, PRIMARY KEY(run_id, step_key))", NULL, 0);
        DbRun("CREATE TABLE IF NOT EXISTS agent_health("
              "agent_code TEXT PRIMARY KEY, fails INTEGER DEFAULT 0, open_until TEXT, "
              "last_error TEXT, updated_at TEXT)", NULL, 0);
        DbRun("CREATE TABLE IF NOT EXISTS patrol_state("
              "patrol_type TEXT, case_id TEXT, dedupe_key TEXT, due_at TEXT, status TEXT, last_run_at TEXT, "
              "PRIMARY KEY(patrol_type, case_id, dedupe_key))", NULL, 0);
        DbRun("CREATE INDEX IF NOT EXISTS ix_patrol_case ON patrol_state(case_id)", NULL, 0);
        DbRun("CREATE TABLE IF NOT EXISTS agent_budget("
              "case_id TEXT, agent_code TEXT, window TEXT, used INTEGER DEFAULT 0, "
              "PRIMARY KEY(case_id, agent_code, window))", NULL, 0);
        /* agent_suggestions 扩展列（巡检建议需要 case_id 与 created_at，旧表平滑补列） */
        DbRun("ALTER TABLE agent_suggestions ADD COLUMN case_id TEXT", NULL, 0);
        DbRun("ALTER TABLE agent_suggestions ADD COLUMN created_at TEXT", NULL, 0);
        DbRun("CREATE INDEX IF NOT EXISTS ix_agent_sugg_case ON agent_suggestions(case_id)", NULL, 0);
        s_sched_ddl_done = 1;
    }
}

static char* Q1(const char* sql, const char* p) {
    const char* ps[1] = { p ? p : "" };
    return DbScalar(sql, ps, 1);
}

/* 解析案件：优先按 cases.id，其次按 case_no；成功返回 malloc 的案件 id。 */
static char* ResolveCase(const char* case_id) {
    if (case_id && case_id[0]) {
        char* id = Q1("SELECT id FROM cases WHERE id=? LIMIT 1", case_id);
        if (id && id[0]) return id;
        free(id);
        id = Q1("SELECT id FROM cases WHERE case_no=? ORDER BY created_at DESC LIMIT 1", case_id);
        if (id && id[0]) return id;
        free(id);
    }
    return NULL;
}

/* 已持有 g_db_lock 时向 event_stream 插入一条事件；定期裁剪仅保留最近 5000 条 */
static volatile LONG g_event_insert_seq = 0;
static int InsertEventLocked(const char* type, const char* payload, const char* at) {
    const char* ps[3] = { type ? type : "", payload ? payload : "{}", at ? at : "" };
    int ok = DbRun("INSERT INTO event_stream(type,payload,created_at) VALUES(?,?,?)", ps, 3);
    if (ok) {
        LONG n = InterlockedIncrement(&g_event_insert_seq);
        if ((n % 100) == 0) {
            DbRun("DELETE FROM event_stream WHERE seq <= "
                  "(SELECT COALESCE(MAX(seq),0)-5000 FROM event_stream)", NULL, 0);
        }
    }
    return ok;
}

/* 数据库错误安全的文本列读取 */
static const char* Txt(sqlite3_stmt* st, int i) {
    const unsigned char* t = S.column_text(st, i);
    return t ? (const char*)t : "";
}

/* UTF-8 安全截断 */
static void ClipText(const char* src, char* dst, int cap) {
    int n;
    if (!dst || cap <= 0) return;
    if (!src) { dst[0] = 0; return; }
    n = (int)strlen(src);
    if (n > cap - 1) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    memcpy(dst, src, (size_t)n);
    dst[n] = 0;
}

/* 清理无效 UTF-8 字节（旧库数据/字节截断可能产生），替换为 '?' */
static void Utf8Sanitize(char* s) {
    unsigned char* r;
    unsigned char* w;
    if (!s) return;
    r = (unsigned char*)s;
    w = (unsigned char*)s;
    while (*r) {
        unsigned char c = *r;
        int len = 0;
        if (c < 0x80) len = 1;
        else if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        if (len == 1) {
            *w++ = *r++;
            continue;
        }
        if (len > 1) {
            int ok = 1;
            for (int i = 1; i < len; i++) {
                if ((r[i] & 0xC0) != 0x80) { ok = 0; break; }
            }
            /* 过长编码/代理区/超范围简单校验 */
            if (ok && len == 3) {
                unsigned cp = ((unsigned)(r[0] & 0x0F) << 12) | ((unsigned)(r[1] & 0x3F) << 6) | (unsigned)(r[2] & 0x3F);
                if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) ok = 0;
            } else if (ok && len == 4) {
                unsigned cp = ((unsigned)(r[0] & 0x07) << 18) | ((unsigned)(r[1] & 0x3F) << 12) | ((unsigned)(r[2] & 0x3F) << 6) | (unsigned)(r[3] & 0x3F);
                if (cp < 0x10000 || cp > 0x10FFFF) ok = 0;
            } else if (ok && len == 2) {
                unsigned cp = ((unsigned)(r[0] & 0x1F) << 6) | (unsigned)(r[1] & 0x3F);
                if (cp < 0x80) ok = 0;
            }
            if (ok) {
                for (int i = 0; i < len; i++) *w++ = *r++;
            } else {
                *w++ = '?';
                r++;
            }
            continue;
        }
        *w++ = '?';
        r++;
    }
    *w = 0;
}

/* 令牌校验：回环免令牌；非回环必须提供与 app_settings.sync_token 恒定时间相等的令牌。
 * 返回 1 通过、0 未通过、-1 数据库未就绪。 */
static int CheckToken(const char* hdr) {
    if (!g_db) return -1;
    return SyncTokenCheck(hdr, 0) ? 1 : 0;
}

/* 密钥掩码：最多保留首 2 尾 2，其余以固定 **** 代替；短密钥（<6）完全不显示 */
static void MaskSecret(const char* key, char* out, int cap) {
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!key || !key[0]) return;
    size_t n = strlen(key);
    if (n >= 6) _snprintf(out, (size_t)cap, "%.2s****%s", key, key + n - 2);
    else _snprintf(out, (size_t)cap, "****");
    out[cap - 1] = 0;
}

/* 视觉/人脸是否已配置（调用前需持有 g_db_lock） */
static int DsConfigured(void) {
    char base[1024] = {0}, key[1024] = {0};
    if (!AiGetSetting("ds_base", base, (int)sizeof(base)) || !base[0]) return 0;
    if (!AiGetSecret("ds_key", key, (int)sizeof(key)) || !key[0]) return 0;
    return 1;
}

static int VisionConfigured(void) {
    char base[1024] = {0}, key[1024] = {0};
    if (AiGetSetting("vision_base", base, (int)sizeof(base)) && base[0] &&
        AiGetSecret("vision_key", key, (int)sizeof(key)) && key[0]) return 1;
    /* 未单独配置视觉服务时，默认复用 DeepSeek 配置（OpenAI 兼容多模态） */
    return DsConfigured();
}

static int FaceConfigured(void) {
    char base[1024] = {0}, key[1024] = {0};
    if (AiGetSetting("face_base", base, (int)sizeof(base)) && base[0] &&
        AiGetSecret("face_key", key, (int)sizeof(key)) && key[0]) return 1;
    /* 未单独配置人脸服务时，默认复用 DeepSeek 视觉配置（VisionAnalyze face 模式） */
    return DsConfigured();
}

/* 标注类型白名单 */
static int KindValid(const char* k) {
    static const char* kinds[] = {
        "evidence", "footprint", "tool", "body", "camera", "trace",
        "vehicle", "weapon", "document", "photo", "video", "audio",
        "witness", "measurement", "trajectory", "sensor", "reconstruction",
        "voiceprint", "fingerprint", "dna", "blood", "drug", "money",
        "phone", "computer", "other"
    };
    int n = (int)(sizeof(kinds) / sizeof(kinds[0]));
    for (int i = 0; i < n; i++)
        if (_stricmp(k, kinds[i]) == 0) return 1;
    return 0;
}

/* 组装标注 JSON 对象（与查询返回保持一致） */
static cJSON* AnnToJson(const char* id, const char* case_id, const char* evid,
                        const char* kind, const char* label,
                        double x, double y, double z,
                        const char* note, const char* at) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddStringToObject(o, "id", id ? id : "");
    cJSON_AddStringToObject(o, "case_id", case_id ? case_id : "");
    cJSON_AddStringToObject(o, "evidence_id", evid ? evid : "");
    cJSON_AddStringToObject(o, "kind", kind ? kind : "");
    cJSON_AddStringToObject(o, "label", label ? label : "");
    cJSON_AddNumberToObject(o, "x", x);
    cJSON_AddNumberToObject(o, "y", y);
    cJSON_AddNumberToObject(o, "z", z);
    cJSON_AddStringToObject(o, "note", note ? note : "");
    cJSON_AddStringToObject(o, "created_at", at ? at : "");
    return o;
}

/* 组装 cite_verify 索引 JSON（证据/文书/转写/标注），供回复引用校验 */
static char* BuildCiteIndexForCase(const char* cid) {
    cJSON* root = cJSON_CreateObject();
    if (!root) return NULL;
    cJSON_AddStringToObject(root, "case_id", cid ? cid : "");
    cJSON* ev = cJSON_CreateArray();
    cJSON* docs = cJSON_CreateArray();
    cJSON* utts = cJSON_CreateArray();
    cJSON* anns = cJSON_CreateArray();
    cJSON_AddItemToObject(root, "evidence", ev);
    cJSON_AddItemToObject(root, "documents", docs);
    cJSON_AddItemToObject(root, "utterances", utts);
    cJSON_AddItemToObject(root, "annotations", anns);
    if (cid && cid[0]) {
        DbLock();
        if (g_db) {
            EnsureTables();
            sqlite3_stmt* st = NULL;
            if (S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(code,''),COALESCE(description,'') "
                                   "FROM evidence WHERE case_id=? LIMIT 1000", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                while (S.step(st) == SQLITE_ROW) {
                    cJSON* e = cJSON_CreateObject();
                    if (!e) continue;
                    cJSON_AddStringToObject(e, "id", Txt(st, 0));
                    cJSON_AddStringToObject(e, "code", Txt(st, 1));
                    cJSON_AddStringToObject(e, "description", Txt(st, 2));
                    cJSON_AddItemToArray(ev, e);
                }
                S.finalize(st);
            }
            st = NULL;
            if (S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(title,'') "
                                   "FROM documents WHERE case_id=? LIMIT 500", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                while (S.step(st) == SQLITE_ROW) {
                    cJSON* d = cJSON_CreateObject();
                    if (!d) continue;
                    cJSON_AddStringToObject(d, "id", Txt(st, 0));
                    cJSON_AddStringToObject(d, "title", Txt(st, 1));
                    cJSON_AddItemToArray(docs, d);
                }
                S.finalize(st);
            }
            st = NULL;
            if (S.prepare_v2(g_db, "SELECT COALESCE(u.id,''),COALESCE(u.text,'') FROM utterances u "
                                   "JOIN meetings m ON m.id=u.meeting_id WHERE m.case_id=? LIMIT 2000",
                             -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                while (S.step(st) == SQLITE_ROW) {
                    cJSON* u = cJSON_CreateObject();
                    if (!u) continue;
                    cJSON_AddStringToObject(u, "id", Txt(st, 0));
                    cJSON_AddStringToObject(u, "text", Txt(st, 1));
                    cJSON_AddItemToArray(utts, u);
                }
                S.finalize(st);
            }
            st = NULL;
            if (S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(label,''),COALESCE(evidence_id,'') "
                                   "FROM scene_annotations WHERE case_id=? LIMIT 1000", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                while (S.step(st) == SQLITE_ROW) {
                    cJSON* a = cJSON_CreateObject();
                    if (!a) continue;
                    cJSON_AddStringToObject(a, "id", Txt(st, 0));
                    cJSON_AddStringToObject(a, "label", Txt(st, 1));
                    cJSON_AddStringToObject(a, "evidence_id", Txt(st, 2));
                    cJSON_AddItemToArray(anns, a);
                }
                S.finalize(st);
            }
        }
        DbUnlock();
    }
    char* out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

static int HasRefMarker(const char* s) {
    if (!s) return 0;
    if (strstr(s, "[ref:") || strstr(s, "[ref：")) return 1;
    for (const char* p = s; p[0] && p[1]; p++) {
        if (p[0] == 'E' && p[1] == 'V' &&
            (p[2] == '-' || p[2] == '_' || (p[2] >= '0' && p[2] <= '9'))) return 1;
    }
    return 0;
}

/* ---- POST /agent/chat ---------------------------------------------------- */

static void HandleChat(SOCKET cs, const char* body, int blen) {
    cJSON* root = NULL;
    const char* text = "";
    char reply[65536];
    char errbuf[512] = {0};
    char* resolved_cid = NULL;
    const char* case_in = "";
    const char* session = "";

    root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) {
        ReplyMsg(cs, 400, "请求体不是有效 JSON");
        return;
    }
    text = JStr(root, "text");
    if (!text[0]) {
        ReplyMsg(cs, 400, "缺少 text");
        cJSON_Delete(root);
        return;
    }
    case_in = JStr(root, "case_id");
    session = JStr(root, "session_id");

    /* 未配置 DeepSeek 时诚实报错，不生成替身回复 */
    if (!AiHasDeepSeek()) {
        ReplyMsg(cs, 503, "未配置 DeepSeek API Key");
        cJSON_Delete(root);
        return;
    }

    if (case_in[0]) {
        DbLock();
        resolved_cid = ResolveCase(case_in);
        DbUnlock();
        if (!resolved_cid || !resolved_cid[0]) {
            free(resolved_cid);
            cJSON_Delete(root);
            ReplyMsg(cs, 404, "案件不存在");
            return;
        }
    }

    /* 组装当前选中案件/文件的后端真实上下文，供多案多文件细致分析 */
    char ctx[65536];
    _snprintf(ctx, sizeof(ctx), "以下是犀照后端真实数据，仅用于回答用户问题，不得编造：\n");
    {
        /* 前端实时界面状态：让模型理解用户正在做什么、界面停在哪一步 */
        const char* ui_ctx = JStr(root, "ui_context");
        if (ui_ctx[0]) {
            size_t cl = strlen(ctx);
            if (cl + 64 < sizeof(ctx)) {
                _snprintf(ctx + cl, sizeof(ctx) - cl,
                    "\n\n以下是用户当前犀照界面状态（实时，供你理解用户正在做什么、接下来要做什么）：\n%s", ui_ctx);
                ctx[sizeof(ctx) - 1] = 0;
            }
        }
    }
    {
        const char* cid = resolved_cid ? resolved_cid : "";
        cJSON* fids = cJSON_GetObjectItemCaseSensitive(root, "file_ids");
        cJSON* cids = cJSON_GetObjectItemCaseSensitive(root, "case_ids");
        DbLock();
        if (g_db) {
            EnsureTables();
            if (cid[0]) {
                sqlite3_stmt* st = NULL;
                if (S.prepare_v2(g_db, "SELECT case_no,title,status,COALESCE(summary,''),COALESCE(owner,''),COALESCE(severity,'') FROM cases WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                    S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                    if (S.step(st) == SQLITE_ROW) {
                        char line[1400];
                        _snprintf(line, sizeof(line), "【当前案件】ID:%s 案号:%s %s（%s）承办:%s 等级:%s 摘要：%.800s\n",
                                  cid, Txt(st,0), Txt(st,1), Txt(st,2), Txt(st,4), Txt(st,5), Txt(st,3));
                        strncat(ctx, line, sizeof(ctx) - strlen(ctx) - 1);
                    }
                    S.finalize(st);
                }
                /* 期限 / 文书 / 人员 / 财物真实摘要 */
                {
                    sqlite3_stmt* st2 = NULL;
                    strncat(ctx, "【期限】\n", sizeof(ctx) - strlen(ctx) - 1);
                    if (S.prepare_v2(g_db, "SELECT node_type,status,due_at,CASE WHEN status<>'DONE' AND due_at<datetime('now','localtime') THEN '超期' ELSE '' END FROM deadlines WHERE case_id=? ORDER BY due_at LIMIT 10", -1, &st2, NULL) == SQLITE_OK) {
                        S.bind_text(st2, 1, cid, -1, SQLITE_TRANSIENT);
                        while (S.step(st2) == SQLITE_ROW) {
                            char ln[260];
                            _snprintf(ln, sizeof(ln), "- %s | %s | %s %s\n", Txt(st2,0), Txt(st2,1), Txt(st2,2), Txt(st2,3));
                            strncat(ctx, ln, sizeof(ctx) - strlen(ctx) - 1);
                        }
                        S.finalize(st2);
                    }
                    strncat(ctx, "【文书】\n", sizeof(ctx) - strlen(ctx) - 1);
                    if (S.prepare_v2(g_db, "SELECT title,type,status FROM documents WHERE case_id=? ORDER BY created_at DESC LIMIT 10", -1, &st2, NULL) == SQLITE_OK) {
                        S.bind_text(st2, 1, cid, -1, SQLITE_TRANSIENT);
                        while (S.step(st2) == SQLITE_ROW) {
                            char ln[300];
                            _snprintf(ln, sizeof(ln), "- %s | %s | %s\n", Txt(st2,0), Txt(st2,1), Txt(st2,2));
                            strncat(ctx, ln, sizeof(ctx) - strlen(ctx) - 1);
                        }
                        S.finalize(st2);
                    }
                    strncat(ctx, "【涉案人员】\n", sizeof(ctx) - strlen(ctx) - 1);
                    if (S.prepare_v2(g_db, "SELECT COALESCE(p.name,''),COALESCE(cp.role,''),COALESCE(p.tags,'') FROM case_persons cp LEFT JOIN persons p ON p.id=cp.person_id WHERE cp.case_id=? LIMIT 15", -1, &st2, NULL) == SQLITE_OK) {
                        S.bind_text(st2, 1, cid, -1, SQLITE_TRANSIENT);
                        while (S.step(st2) == SQLITE_ROW) {
                            char ln[300];
                            _snprintf(ln, sizeof(ln), "- %s | %s | %s\n", Txt(st2,0), Txt(st2,1), Txt(st2,2));
                            strncat(ctx, ln, sizeof(ctx) - strlen(ctx) - 1);
                        }
                        S.finalize(st2);
                    }
                    strncat(ctx, "【涉案财物】\n", sizeof(ctx) - strlen(ctx) - 1);
                    if (S.prepare_v2(g_db, "SELECT code,name,status,COALESCE(CAST(value AS TEXT),'') FROM properties WHERE case_id=? ORDER BY created_at DESC LIMIT 10", -1, &st2, NULL) == SQLITE_OK) {
                        S.bind_text(st2, 1, cid, -1, SQLITE_TRANSIENT);
                        while (S.step(st2) == SQLITE_ROW) {
                            char ln[260];
                            _snprintf(ln, sizeof(ln), "- %s | %s | %s | ¥%s\n", Txt(st2,0), Txt(st2,1), Txt(st2,2), Txt(st2,3));
                            strncat(ctx, ln, sizeof(ctx) - strlen(ctx) - 1);
                        }
                        S.finalize(st2);
                    }
                    strncat(ctx, "【会议/审讯】\n", sizeof(ctx) - strlen(ctx) - 1);
                    if (S.prepare_v2(g_db, "SELECT title,kind,status FROM meetings WHERE case_id=? ORDER BY created_at DESC LIMIT 6", -1, &st2, NULL) == SQLITE_OK) {
                        S.bind_text(st2, 1, cid, -1, SQLITE_TRANSIENT);
                        while (S.step(st2) == SQLITE_ROW) {
                            char ln[260];
                            _snprintf(ln, sizeof(ln), "- %s | %s | %s\n", Txt(st2,0), Txt(st2,1), Txt(st2,2));
                            strncat(ctx, ln, sizeof(ctx) - strlen(ctx) - 1);
                        }
                        S.finalize(st2);
                    }
                }
                /* 共享黑板摘要 */
                {
                    char* bb = AgentBlackboardSummary(cid, 1800);
                    if (bb && bb[0]) {
                        strncat(ctx, "【Agent 共享黑板摘要】\n", sizeof(ctx) - strlen(ctx) - 1);
                        strncat(ctx, bb, sizeof(ctx) - strlen(ctx) - 1);
                    }
                    free(bb);
                }
                /* 知识图谱与治理记忆摘要（事实/冲突/过期状态） */
                {
                    char* kgs = KgSummaryForContext(cid, 1600);
                    if (kgs && kgs[0]) {
                        strncat(ctx, kgs, sizeof(ctx) - strlen(ctx) - 1);
                        strncat(ctx, "\n", sizeof(ctx) - strlen(ctx) - 1);
                    }
                    free(kgs);
                }
                /* 案件长期记忆快照（会议纪要/闻简动态/复核等自动积累，按重要度取 top 注入） */
                {
                    char* mctx = CareMemContextForCase(cid, 8, 1600);
                    if (mctx && mctx[0]) {
                        strncat(ctx, mctx, sizeof(ctx) - strlen(ctx) - 1);
                        strncat(ctx, "\n", sizeof(ctx) - strlen(ctx) - 1);
                    }
                    free(mctx);
                }
            }
            if (cids && cJSON_IsArray(cids)) {
                int cn = cJSON_GetArraySize(cids);
                for (int i = 0; i < cn && i < 5; i++) {
                    cJSON* it = cJSON_GetArrayItem(cids, i);
                    if (!it || !cJSON_IsString(it) || !it->valuestring) continue;
                    sqlite3_stmt* st = NULL;
                    if (S.prepare_v2(g_db, "SELECT case_no,title,status FROM cases WHERE id=? OR case_no=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                        S.bind_text(st, 1, it->valuestring, -1, SQLITE_TRANSIENT);
                        S.bind_text(st, 2, it->valuestring, -1, SQLITE_TRANSIENT);
                        if (S.step(st) == SQLITE_ROW) {
                            char line[700];
                            _snprintf(line, sizeof(line), "【多案之一】%s %s（%s）\n", Txt(st,0), Txt(st,1), Txt(st,2));
                            strncat(ctx, line, sizeof(ctx) - strlen(ctx) - 1);
                        }
                        S.finalize(st);
                    }
                }
            }
            if (fids && cJSON_IsArray(fids)) {
                int fn = cJSON_GetArraySize(fids);
                for (int i = 0; i < fn && i < 6; i++) {
                    cJSON* it = cJSON_GetArrayItem(fids, i);
                    if (!it || !cJSON_IsString(it) || !it->valuestring) continue;
                    sqlite3_stmt* st = NULL;
                    if (S.prepare_v2(g_db,
                        "SELECT name,kind,title,COALESCE(summary,''),COALESCE(linked_module,''),COALESCE(linked_id,''),substr(COALESCE(extracted_text,''),1,2500) FROM ingested_files WHERE id=?",
                        -1, &st, NULL) == SQLITE_OK) {
                        S.bind_text(st, 1, it->valuestring, -1, SQLITE_TRANSIENT);
                        if (S.step(st) == SQLITE_ROW) {
                            char line[4096];
                            _snprintf(line, sizeof(line), "【选中文件】%s | 类型:%s | 标题:%s | 摘要:%.600s | 关联:%s/%s\n正文片段:%.2200s\n",
                                      Txt(st,0), Txt(st,1), Txt(st,2), Txt(st,3), Txt(st,4), Txt(st,5), Txt(st,6));
                            strncat(ctx, line, sizeof(ctx) - strlen(ctx) - 1);
                        }
                        S.finalize(st);
                    }
                }
            } else if (cid[0]) {
                sqlite3_stmt* st = NULL;
                if (S.prepare_v2(g_db, "SELECT name,kind,title,COALESCE(summary,''),linked_module,linked_id FROM ingested_files WHERE case_id=? ORDER BY created_at DESC LIMIT 5", -1, &st, NULL) == SQLITE_OK) {
                    S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                    while (S.step(st) == SQLITE_ROW) {
                        char line[1200];
                        _snprintf(line, sizeof(line), "【本案入库文件】%s | %s | %s | %.400s | 关联:%s/%s\n",
                                  Txt(st,0), Txt(st,1), Txt(st,2), Txt(st,3), Txt(st,4), Txt(st,5));
                        strncat(ctx, line, sizeof(ctx) - strlen(ctx) - 1);
                    }
                    S.finalize(st);
                }
            }
        }
        if (cid[0] && g_db) {
            sqlite3_stmt* st2 = NULL;
            if (S.prepare_v2(g_db, "SELECT kind,label,COALESCE(note,''),COALESCE(observed_at,'') FROM scene_annotations WHERE case_id=? ORDER BY created_at DESC LIMIT 30", -1, &st2, NULL) == SQLITE_OK) {
                S.bind_text(st2, 1, cid, -1, SQLITE_TRANSIENT);
                strncat(ctx, "【现场标注】\n", sizeof(ctx) - strlen(ctx) - 1);
                while (S.step(st2) == SQLITE_ROW) {
                    char line2[600];
                    _snprintf(line2, sizeof(line2), "- %s | %s | %.300s | %s\n", Txt(st2,0), Txt(st2,1), Txt(st2,2), Txt(st2,3));
                    strncat(ctx, line2, sizeof(ctx) - strlen(ctx) - 1);
                }
                S.finalize(st2);
            }
            if (S.prepare_v2(g_db, "SELECT COALESCE(result_json,'') FROM voice_analyses WHERE case_id=? ORDER BY created_at DESC LIMIT 3", -1, &st2, NULL) == SQLITE_OK) {
                S.bind_text(st2, 1, cid, -1, SQLITE_TRANSIENT);
                strncat(ctx, "【声纹分析】\n", sizeof(ctx) - strlen(ctx) - 1);
                while (S.step(st2) == SQLITE_ROW) {
                    char line2[2600];
                    _snprintf(line2, sizeof(line2), "- %.2400s\n", Txt(st2,0));
                    strncat(ctx, line2, sizeof(ctx) - strlen(ctx) - 1);
                }
                S.finalize(st2);
            }
            if (S.prepare_v2(g_db, "SELECT COALESCE(details_json,''),COALESCE(CAST(score AS TEXT),'') FROM identity_hypotheses WHERE case_id=? ORDER BY created_at DESC LIMIT 3", -1, &st2, NULL) == SQLITE_OK) {
                S.bind_text(st2, 1, cid, -1, SQLITE_TRANSIENT);
                strncat(ctx, "【身份候选】\n", sizeof(ctx) - strlen(ctx) - 1);
                while (S.step(st2) == SQLITE_ROW) {
                    char line2[2600];
                    _snprintf(line2, sizeof(line2), "- score=%s | %.2400s\n", Txt(st2,1), Txt(st2,0));
                    strncat(ctx, line2, sizeof(ctx) - strlen(ctx) - 1);
                }
                S.finalize(st2);
            }
        }
        DbUnlock();
    }
    {
        extern char* XzMemoryContextText(const char* case_id, const char* query, int max_chars);
        size_t clm = strlen(ctx);
        if (clm + 128 < sizeof(ctx)) {
            char* mctx = XzMemoryContextText(resolved_cid ? resolved_cid : "", text, 2200);
            if (mctx && mctx[0]) {
                _snprintf(ctx + clm, sizeof(ctx) - clm, "\n\n%s", mctx);
                ctx[sizeof(ctx) - 1] = 0;
            }
            free(mctx);
        }
    }

    Utf8Sanitize(ctx);

    reply[0] = 0;
    if (!AiTurnCase(text, ctx, resolved_cid ? resolved_cid : "", "wenjian", session,
                    reply, (int)sizeof(reply), errbuf, (int)sizeof(errbuf))
        || !reply[0]) {
        /* 手机请求失败时返回真实错误，绝不返回空回复 */
        ReplyMsg(cs, 500, errbuf[0] ? errbuf : "Agent 对话失败（未获得模型回复）");
        free(resolved_cid);
        cJSON_Delete(root);
        return;
    }

    /* 引用校验包装：回复含 [ref: / EV- 等引用格式或配置 cite_strict=1 时调用；
     * strict 模式下只要校验未通过（无有效引用或含无效引用）一律采用 reply_with_notice 并附加 citation */
    cJSON* citation_obj = NULL;
    cJSON* guard_obj = NULL;
    {
        char strict_v[32] = {0};
        AiGetSetting("cite_strict", strict_v, sizeof(strict_v));
        int strict_cfg = (strcmp(strict_v, "1") == 0 || _stricmp(strict_v, "true") == 0);
        int has_ref_fmt = HasRefMarker(reply);
        if (has_ref_fmt || strict_cfg) {
            char* idx = BuildCiteIndexForCase(resolved_cid ? resolved_cid : "");
            if (idx) {
                char* san = CiteSanitizeReply(idx, reply, 1);
                free(idx);
                if (san) {
                    cJSON* sj = cJSON_Parse(san);
                    free(san);
                    if (sj) {
                        cJSON* vj = cJSON_GetObjectItemCaseSensitive(sj, "verified");
                        int is_ver = (vj && cJSON_IsTrue(vj)) ? 1 : 0;
                        citation_obj = cJSON_CreateObject();
                        if (citation_obj) {
                            cJSON_AddBoolToObject(citation_obj, "verified", is_ver ? 1 : 0);
                            cJSON* vr = cJSON_GetObjectItemCaseSensitive(sj, "valid_refs");
                            cJSON_AddItemToObject(citation_obj, "valid_refs",
                                vr ? cJSON_Duplicate(vr, 1) : cJSON_CreateArray());
                            cJSON* wn = cJSON_GetObjectItemCaseSensitive(sj, "warnings");
                            cJSON_AddItemToObject(citation_obj, "warnings",
                                wn ? cJSON_Duplicate(wn, 1) : cJSON_CreateArray());
                            cJSON* ir = cJSON_GetObjectItemCaseSensitive(sj, "invalid_refs");
                            if (ir) cJSON_AddItemToObject(citation_obj, "invalid_refs", cJSON_Duplicate(ir, 1));
                        }
                        if ((has_ref_fmt || strict_cfg) && !is_ver) {
                            cJSON* rwn = cJSON_GetObjectItemCaseSensitive(sj, "reply_with_notice");
                            if (rwn && cJSON_IsString(rwn) && rwn->valuestring && rwn->valuestring[0]) {
                                _snprintf(reply, sizeof(reply), "%s", rwn->valuestring);
                                reply[sizeof(reply) - 1] = 0;
                            }
                        }
                        cJSON_Delete(sj);
                    }
                }
            }
        }
    }

    /* 办案护栏（LLM 输出路径）：block 拦截并替换为安全提示，flag 保留但提醒人工复核；均写审计 */
    {
        int gact = 0;
        char* gj = CareGuardEvaluateJson(reply, "output", 0, &gact);
        if (gj && gact >= 1) {
            cJSON* gp = cJSON_Parse(gj);
            if (gp) {
                cJSON* farr = cJSON_GetObjectItemCaseSensitive(gp, "findings");
                char rules[200] = "";
                if (farr && cJSON_IsArray(farr)) {
                    cJSON* it;
                    cJSON_ArrayForEach(it, farr) {
                        cJSON* rv = it ? cJSON_GetObjectItemCaseSensitive(it, "rule") : NULL;
                        if (rv && cJSON_IsString(rv) && rv->valuestring) {
                            if (rules[0]) strncat(rules, ",", sizeof(rules) - strlen(rules) - 1);
                            strncat(rules, rv->valuestring, sizeof(rules) - strlen(rules) - 1);
                        }
                    }
                }
                Audit("agent", gact >= 2 ? "GUARD_BLOCK" : "GUARD_FLAG", "chat_output",
                      resolved_cid ? resolved_cid : "", rules[0] ? rules : "guard");
                guard_obj = cJSON_CreateObject();
                if (guard_obj) {
                    cJSON_AddStringToObject(guard_obj, "action", gact >= 2 ? "block" : "flag");
                    if (farr) cJSON_AddItemToObject(guard_obj, "findings", cJSON_Duplicate(farr, 1));
                    else cJSON_AddItemToObject(guard_obj, "findings", cJSON_CreateArray());
                }
                if (gact >= 2) {
                    _snprintf(reply, sizeof(reply),
                              "（模型输出已被办案安全护栏拦截，触发规则：%s；请人工复核证据与表述后重新提问）",
                              rules[0] ? rules : "guard");
                    reply[sizeof(reply) - 1] = 0;
                }
                cJSON_Delete(gp);
            } else if (gact >= 2) {
                Audit("agent", "GUARD_BLOCK", "chat_output", resolved_cid ? resolved_cid : "", "guard");
                _snprintf(reply, sizeof(reply), "（模型输出已被办案安全护栏拦截，请人工复核）");
                reply[sizeof(reply) - 1] = 0;
            }
        }
        if (gj) free(gj);
    }

    /* 写入会话记忆：用户问题 + 案件上下文 + 回复，按 case_id+channel+session 隔离 */
    AiChatLogScoped("user", text, "wenjian", resolved_cid ? resolved_cid : "", session);
    if (strlen(ctx) > 20) {
        AiChatLogScoped("context", ctx, "wenjian", resolved_cid ? resolved_cid : "", session);
    }
    AiChatLogScoped("assistant", reply, "wenjian", resolved_cid ? resolved_cid : "", session);
    /* 可选：把本轮对话推送到事件流 */
    {
        cJSON* p = cJSON_CreateObject();
        char* pj = NULL;
        if (p) {
            cJSON_AddStringToObject(p, "text", text);
            cJSON_AddStringToObject(p, "reply", reply);
            if (resolved_cid) cJSON_AddStringToObject(p, "case_id", resolved_cid);
            pj = cJSON_PrintUnformatted(p);
            cJSON_Delete(p);
        }
        if (pj) {
            AgentApiPushEvent("agent.reply", pj);
            free(pj);
        }
    }

    {
        cJSON* resp = cJSON_CreateObject();
        if (resp) {
            cJSON_AddBoolToObject(resp, "ok", 1);
            cJSON_AddStringToObject(resp, "reply", reply);
            if (resolved_cid) cJSON_AddStringToObject(resp, "case_id", resolved_cid);
            if (citation_obj) {
                cJSON_AddItemToObject(resp, "citation", citation_obj);
                citation_obj = NULL;
            }
            if (guard_obj) {
                cJSON_AddItemToObject(resp, "guard", guard_obj);
                guard_obj = NULL;
            }
        }
        SendJsonTake(cs, 200, resp);
    }
    if (citation_obj) cJSON_Delete(citation_obj);
    if (guard_obj) cJSON_Delete(guard_obj);
    free(resolved_cid);
    cJSON_Delete(root);
}

/* ---- GET /agent/events?since=N ------------------------------------------- */

static void HandleGetEvents(SOCKET cs, const char* query) {
    char sbuf[64];
    long long since = 0;
    cJSON* resp = NULL;
    int http = 500;
    char msg[128] = {0};

    if (QueryGet(query, "since", sbuf, (int)sizeof(sbuf)) && sbuf[0]) {
        char* endp = NULL;
        since = _strtoi64(sbuf, &endp, 10);
        if (!endp || endp == sbuf || since < 0) {
            ReplyMsg(cs, 400, "since 参数无效");
            return;
        }
        if (*endp) {
            ReplyMsg(cs, 400, "since 参数无效");
            return;
        }
    }

    DbLock();
    if (!g_db) {
        CopyS(msg, sizeof(msg), "数据库未就绪");
        goto unlock;
    }
    EnsureTables();
    {
        char since_s[32];
        _snprintf(since_s, sizeof(since_s), "%lld", since);
        since_s[sizeof(since_s) - 1] = 0;

        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT seq,type,payload,created_at FROM event_stream "
                "WHERE seq>? ORDER BY seq ASC LIMIT 100", -1, &st, NULL) != SQLITE_OK) {
            CopyS(msg, sizeof(msg), "事件查询失败");
            goto unlock;
        }
        S.bind_text(st, 1, since_s, -1, SQLITE_TRANSIENT);

        cJSON* arr = cJSON_CreateArray();
        if (!arr) {
            S.finalize(st);
            CopyS(msg, sizeof(msg), "内存不足");
            goto unlock;
        }
        while (S.step(st) == SQLITE_ROW) {
            int seq = S.column_int(st, 0);
            const char* type = Txt(st, 1);
            const char* payload = Txt(st, 2);
            const char* at = Txt(st, 3);
            cJSON* e = cJSON_CreateObject();
            if (!e) continue;
            cJSON_AddNumberToObject(e, "seq", (double)seq);
            cJSON_AddStringToObject(e, "type", type);
            {
                cJSON* pj = payload[0] ? cJSON_Parse(payload) : NULL;
                if (pj) cJSON_AddItemToObject(e, "payload", pj);
                else cJSON_AddStringToObject(e, "payload", payload);
            }
            cJSON_AddStringToObject(e, "created_at", at);
            cJSON_AddItemToArray(arr, e);
        }
        S.finalize(st);

        resp = cJSON_CreateObject();
        if (resp) {
            cJSON_AddBoolToObject(resp, "ok", 1);
            cJSON_AddItemToObject(resp, "events", arr);
        } else {
            cJSON_Delete(arr);
            CopyS(msg, sizeof(msg), "内存不足");
            goto unlock;
        }
        http = 200;
    }

unlock:
    DbUnlock();

    if (http == 200) SendJsonTake(cs, 200, resp);
    else ReplyMsg(cs, http, msg);
}

/* ---- POST /scene/annotation ---------------------------------------------- */

static void HandleSceneAnnotation(SOCKET cs, const char* body, int blen) {
    cJSON* root = NULL;
    cJSON* ann = NULL;
    char* ann_json = NULL;
    char* caseid = NULL;
    char msg[256] = {0};
    int http = 500, ok = 0;

    const char* case_in = "";
    const char* evid = "";
    const char* kind = "";
    const char* label = "";
    const char* note = "";
    const char* media_url = "";
    const char* media_type = "";
    const char* thumb = "";
    const char* observed = "";
    const char* source = "";
    const char* status = "";
    const char* meta_in = "";
    char* meta_json = NULL;
    double x = 0, y = 0, z = 0;
    int changed = 0;

    root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) {
        ReplyMsg(cs, 400, "请求体不是有效 JSON");
        return;
    }
    case_in = JStr(root, "case_id");
    evid    = JStr(root, "evidence_id");
    kind    = JStr(root, "kind");
    label   = JStr(root, "label");
    note    = JStr(root, "note");
    x = JNum(root, "x", 0);
    y = JNum(root, "y", 0);
    z = JNum(root, "z", 0);
    media_url  = JStr(root, "media_url");
    media_type = JStr(root, "media_type");
    thumb      = JStr(root, "thumbnail_url");
    observed   = JStr(root, "observed_at");
    source     = JStr(root, "source");
    status     = JStr(root, "status");
    {
        cJSON* mi = cJSON_GetObjectItemCaseSensitive(root, "metadata");
        if (mi) {
            if (cJSON_IsString(mi)) meta_in = mi->valuestring ? mi->valuestring : "";
            else { meta_json = cJSON_PrintUnformatted(mi); meta_in = meta_json ? meta_json : ""; }
        }
    }

    if (!case_in[0]) { ReplyMsg(cs, 400, "缺少 case_id"); goto cleanup; }
    if (!label[0])   { ReplyMsg(cs, 400, "缺少 label"); goto cleanup; }
    if (!kind[0]) kind = "other";
    if (!KindValid(kind)) {
        ReplyMsg(cs, 400, "kind 必须为现场对象类型（evidence/footprint/tool/body/camera/trace/vehicle/weapon/document/photo/video/audio/witness/measurement/trajectory/sensor/reconstruction/other）");
        goto cleanup;
    }

    DbLock();
    if (!g_db) {
        CopyS(msg, sizeof(msg), "数据库未就绪");
        goto unlock;
    }
    EnsureTables();

    caseid = ResolveCase(case_in);
    if (!caseid) {
        http = 404;
        CopyS(msg, sizeof(msg), "案件不存在");
        goto unlock;
    }

    {
        char id[128] = "";
        char at[32];
        char xs[64], ys[64], zs[64];
        char old_at[32] = "";
        const char* detail = label[0] ? label : kind;
        int ok1 = 0, ok2 = 0, ok3 = 0, committed = 0;
        int found = 0, same = 0;

        /* 客户端稳定 id（uid/client_id/id）：形如 ann_* 或已存在时按 id 幂等 UPSERT */
        {
            const char* id_in = JStr(root, "uid");
            if (!id_in[0]) id_in = JStr(root, "client_id");
            if (!id_in[0]) id_in = JStr(root, "id");
            if (id_in[0]) {
                int len = (int)strlen(id_in), chars_ok = (len > 0 && len < 96);
                for (int k = 0; k < len && chars_ok; k++) {
                    char c = id_in[k];
                    if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                          (c >= '0' && c <= '9') || c == '_' || c == '-')) chars_ok = 0;
                }
                if (chars_ok) {
                    int usable = (strncmp(id_in, "ann_", 4) == 0);
                    if (!usable) {
                        const char* cps[1] = { id_in };
                        if (DbInt("SELECT COUNT(*) FROM scene_annotations WHERE id=?", cps, 1) > 0) usable = 1;
                    }
                    if (usable) CopyS(id, sizeof(id), id_in);
                }
            }
        }
        if (!id[0]) NewId("ann", id, sizeof(id));
        NowStr(at, sizeof(at));
        _snprintf(xs, sizeof(xs), "%.6f", x); xs[sizeof(xs) - 1] = 0;
        _snprintf(ys, sizeof(ys), "%.6f", y); ys[sizeof(ys) - 1] = 0;
        _snprintf(zs, sizeof(zs), "%.6f", z); zs[sizeof(zs) - 1] = 0;

        /* 读取已有记录：重复请求保留原 created_at，内容一致时不重复写事件/触发编排 */
        {
            sqlite3_stmt* qs = NULL;
            if (S.prepare_v2(g_db,
                    "SELECT COALESCE(created_at,''),COALESCE(case_id,''),COALESCE(evidence_id,''),"
                    "COALESCE(kind,''),COALESCE(label,''),COALESCE(printf('%.6f',x),''),"
                    "COALESCE(printf('%.6f',y),''),COALESCE(printf('%.6f',z),''),COALESCE(note,''),"
                    "COALESCE(media_url,''),COALESCE(media_type,''),COALESCE(thumbnail_url,''),"
                    "COALESCE(observed_at,''),COALESCE(source,''),COALESCE(status,''),COALESCE(metadata,'') "
                    "FROM scene_annotations WHERE id=? LIMIT 1", -1, &qs, NULL) == SQLITE_OK) {
                S.bind_text(qs, 1, id, -1, SQLITE_TRANSIENT);
                if (S.step(qs) == SQLITE_ROW) {
                    found = 1;
                    CopyS(old_at, sizeof(old_at), Txt(qs, 0));
                    same = (strcmp(Txt(qs, 1), caseid ? caseid : "") == 0 &&
                            strcmp(Txt(qs, 2), evid) == 0 &&
                            strcmp(Txt(qs, 3), kind) == 0 &&
                            strcmp(Txt(qs, 4), label) == 0 &&
                            strcmp(Txt(qs, 5), xs) == 0 &&
                            strcmp(Txt(qs, 6), ys) == 0 &&
                            strcmp(Txt(qs, 7), zs) == 0 &&
                            strcmp(Txt(qs, 8), note) == 0 &&
                            strcmp(Txt(qs, 9), media_url) == 0 &&
                            strcmp(Txt(qs, 10), media_type) == 0 &&
                            strcmp(Txt(qs, 11), thumb) == 0 &&
                            strcmp(Txt(qs, 12), observed) == 0 &&
                            strcmp(Txt(qs, 13), source) == 0 &&
                            strcmp(Txt(qs, 14), status) == 0 &&
                            strcmp(Txt(qs, 15), meta_in) == 0);
                }
                S.finalize(qs);
            }
        }

        ann = AnnToJson(id, caseid, evid, kind, label, x, y, z, note,
                        (found && old_at[0]) ? old_at : at);
        if (!ann) {
            CopyS(msg, sizeof(msg), "内存不足");
            goto unlock;
        }
        cJSON_AddStringToObject(ann, "media_url", media_url);
        cJSON_AddStringToObject(ann, "media_type", media_type);
        cJSON_AddStringToObject(ann, "thumbnail_url", thumb);
        cJSON_AddStringToObject(ann, "observed_at", observed);
        cJSON_AddStringToObject(ann, "source", source);
        cJSON_AddStringToObject(ann, "status", status);
        {
            cJSON* mo = meta_in[0] ? cJSON_Parse(meta_in) : NULL;
            if (mo) cJSON_AddItemToObject(ann, "metadata", mo);
            else cJSON_AddStringToObject(ann, "metadata", meta_in);
        }
        ann_json = cJSON_PrintUnformatted(ann);
        if (!ann_json) {
            CopyS(msg, sizeof(msg), "内存不足");
            goto unlock;
        }

        if (found && same) {
            ok = 1;
            http = 200;
        } else {
            if (S.exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
                CopyS(msg, sizeof(msg), "数据库忙，请稍后重试");
                goto unlock;
            }
            {
                const char* aps[17] = {
                    id, caseid, evid, kind, label, xs, ys, zs, note, at,
                    media_url, media_type, thumb, observed, source, status, meta_in
                };
                ok1 = DbRun("INSERT INTO scene_annotations("
                            "id,case_id,evidence_id,kind,label,x,y,z,note,created_at,"
                            "media_url,media_type,thumbnail_url,observed_at,source,status,metadata) "
                            "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?) "
                            "ON CONFLICT(id) DO UPDATE SET case_id=excluded.case_id,"
                            "evidence_id=excluded.evidence_id,kind=excluded.kind,label=excluded.label,"
                            "x=excluded.x,y=excluded.y,z=excluded.z,note=excluded.note,"
                            "media_url=excluded.media_url,media_type=excluded.media_type,"
                            "thumbnail_url=excluded.thumbnail_url,observed_at=excluded.observed_at,"
                            "source=excluded.source,status=excluded.status,metadata=excluded.metadata",
                            aps, 17);
            }
            /* 案件时间线：按该案件上一条 hash 续接（与 sync_server.c 一致） */
            {
                const char* pps[1] = { caseid };
                char* prev = DbScalar(
                    "SELECT hash FROM case_events WHERE case_id=? ORDER BY seq DESC LIMIT 1",
                    pps, 1);
                char canon[1024], hash[65] = {0};
                if (!prev || !prev[0]) {
                    free(prev);
                    prev = _strdup("GENESIS");
                }
                _snprintf(canon, sizeof(canon), "%s|%s|%s|%s|%s",
                          prev ? prev : "", caseid, "现场标注", detail, at);
                canon[sizeof(canon) - 1] = 0;
                Sha256Hex(canon, hash);
                {
                    const char* ces[7] = { caseid, "闻简", "现场标注", detail, at,
                                           prev ? prev : "GENESIS", hash };
                    ok2 = DbRun("INSERT INTO case_events("
                                "case_id,actor,kind,detail,at,prev_hash,hash) "
                                "VALUES(?,?,?,?,?,?,?)", ces, 7);
                }
                free(prev);
            }
            /* 实时事件流 */
            ok3 = InsertEventLocked("scene.annotation", ann_json, at);
            if (ok1 && ok2 && ok3 && S.exec(g_db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK) {
                committed = 1;
            }
            if (!committed) {
                S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
                CopyS(msg, sizeof(msg), "标注入库失败");
                goto unlock;
            }
            Audit("闻简", "SCENE_ANNOTATION", "scene_annotation", id, label);
            ok = 1;
            http = 200;
            changed = 1;
        }
    }

unlock:
    DbUnlock();

    if (ok) {
        cJSON* resp = cJSON_CreateObject();
        if (resp) {
            cJSON_AddBoolToObject(resp, "ok", 1);
            cJSON_AddItemToObject(resp, "annotation", cJSON_Duplicate(ann, 1));
        }
        SendJsonTake(cs, 200, resp);
        /* 增量触发：仅新建或内容变化时重建本案知识图谱并执行自动编排 */
        if (changed && caseid && caseid[0]) {
            char* kgjs = NULL;
            KgRebuildCase(caseid, &kgjs);
            if (kgjs) free(kgjs);
            AgentApiAutoOrchestrateCase(caseid, "现场标注保存");
        }
    } else {
        ReplyMsg(cs, http, msg);
    }

cleanup:
    if (ann) cJSON_Delete(ann);
    free(ann_json);
    free(meta_json);
    free(caseid);
    cJSON_Delete(root);
}

/* ---- GET /scene/annotations?case_id=... ---------------------------------- */

static void HandleSceneAnnotations(SOCKET cs, const char* query) {
    char cbuf[256] = {0};
    char* caseid = NULL;
    cJSON* resp = NULL;
    int http = 500;
    char msg[128] = {0};

    if (!QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf)) || !cbuf[0]) {
        ReplyMsg(cs, 400, "缺少 case_id");
        return;
    }

    DbLock();
    if (!g_db) {
        CopyS(msg, sizeof(msg), "数据库未就绪");
        goto unlock;
    }
    EnsureTables();

    caseid = ResolveCase(cbuf);
    if (!caseid) {
        http = 404;
        CopyS(msg, sizeof(msg), "案件不存在");
        goto unlock;
    }
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id,case_id,evidence_id,kind,label,x,y,z,note,created_at,"
                "COALESCE(media_url,''),COALESCE(media_type,''),COALESCE(thumbnail_url,''),"
                "COALESCE(observed_at,''),COALESCE(source,''),COALESCE(status,''),COALESCE(metadata,'') "
                "FROM scene_annotations WHERE case_id=? "
                "ORDER BY created_at ASC, rowid ASC LIMIT 1000",
                -1, &st, NULL) != SQLITE_OK) {
            CopyS(msg, sizeof(msg), "标注查询失败");
            goto unlock;
        }
        S.bind_text(st, 1, caseid, -1, SQLITE_TRANSIENT);

        cJSON* arr = cJSON_CreateArray();
        if (!arr) {
            S.finalize(st);
            CopyS(msg, sizeof(msg), "内存不足");
            goto unlock;
        }
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = AnnToJson(
                Txt(st, 0), Txt(st, 1), Txt(st, 2), Txt(st, 3), Txt(st, 4),
                atof(Txt(st, 5)), atof(Txt(st, 6)), atof(Txt(st, 7)),
                Txt(st, 8), Txt(st, 9));
            if (o) {
                cJSON_AddStringToObject(o, "media_url", Txt(st, 10));
                cJSON_AddStringToObject(o, "media_type", Txt(st, 11));
                cJSON_AddStringToObject(o, "thumbnail_url", Txt(st, 12));
                cJSON_AddStringToObject(o, "observed_at", Txt(st, 13));
                cJSON_AddStringToObject(o, "source", Txt(st, 14));
                cJSON_AddStringToObject(o, "status", Txt(st, 15));
                {
                    const char* mj = Txt(st, 16);
                    cJSON* mo = (mj && mj[0]) ? cJSON_Parse(mj) : NULL;
                    if (mo) cJSON_AddItemToObject(o, "metadata", mo);
                    else cJSON_AddStringToObject(o, "metadata", mj ? mj : "");
                }
                cJSON_AddItemToArray(arr, o);
            }
        }
        S.finalize(st);

        resp = cJSON_CreateObject();
        if (resp) {
            cJSON_AddBoolToObject(resp, "ok", 1);
            cJSON_AddItemToObject(resp, "annotations", arr);
        } else {
            cJSON_Delete(arr);
            CopyS(msg, sizeof(msg), "内存不足");
            goto unlock;
        }
        http = 200;
    }

unlock:
    DbUnlock();

    if (http == 200) SendJsonTake(cs, 200, resp);
    else ReplyMsg(cs, http, msg);

    free(caseid);
}

/* ---- 现场户型图与区域匹配 -------------------------------------------------
 * scene_floorplans.data：户型 JSON（墙/房间/底图/比例尺），单位米
 * scene_floorplan_matches.data：户型↔3DGS 模型的对齐变换与房间匹配结果
 */

static int FpIdSafe(const char* id_in, int len) {
    if (len <= 0 || len >= 96) return 0;
    for (int k = 0; k < len; k++) {
        char c = id_in[k];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-')) return 0;
    }
    return 1;
}

/* POST /scene/floorplan：保存/更新户型图
 * body: {case_id, id?, name?, source_type?, data}（data 为 JSON 对象或字符串） */
static void HandleSceneFloorplanSave(SOCKET cs, const char* body, int blen) {
    cJSON* root = NULL;
    cJSON* resp = NULL;
    char id[128] = "";
    char* caseid = NULL;
    char* data_json = NULL;
    char msg[256] = {0};
    int http = 500, ok = 0;

    root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    const char* case_in = JStr(root, "case_id");
    const char* name = JStr(root, "name");
    const char* stype = JStr(root, "source_type");
    if (!case_in[0]) { CopyS(msg, sizeof(msg), "缺少 case_id"); http = 400; goto cleanup; }
    if (!name[0]) name = "未命名户型";
    if (!stype[0]) stype = "image";
    {
        cJSON* dj = cJSON_GetObjectItemCaseSensitive(root, "data");
        if (!dj) { CopyS(msg, sizeof(msg), "缺少 data（户型数据）"); http = 400; goto cleanup; }
        if (cJSON_IsString(dj)) {
            const char* s0 = dj->valuestring ? dj->valuestring : "";
            cJSON* chk = cJSON_Parse(s0);
            if (!chk) { CopyS(msg, sizeof(msg), "data 不是有效 JSON"); http = 400; goto cleanup; }
            cJSON_Delete(chk);
            data_json = _strdup(s0);
        } else {
            data_json = cJSON_PrintUnformatted(dj);
        }
        if (!data_json) { CopyS(msg, sizeof(msg), "内存不足"); http = 500; goto cleanup; }
    }
    {
        const char* id_in = JStr(root, "id");
        if (FpIdSafe(id_in, (int)strlen(id_in))) CopyS(id, sizeof(id), id_in);
    }

    DbLock();
    if (!g_db) { CopyS(msg, sizeof(msg), "数据库未就绪"); goto unlock; }
    EnsureTables();
    caseid = ResolveCase(case_in);
    if (!caseid) { http = 404; CopyS(msg, sizeof(msg), "案件不存在"); goto unlock; }
    if (!id[0]) NewId("fp", id, sizeof(id));
    {
        char at[32];
        NowStr(at, sizeof(at));
        const char* ps[7] = { id, caseid, name, stype, data_json, at, at };
        ok = DbRun("INSERT INTO scene_floorplans(id,case_id,name,source_type,data,created_at,updated_at) "
                   "VALUES(?,?,?,?,?,?,?) "
                   "ON CONFLICT(id) DO UPDATE SET case_id=excluded.case_id,name=excluded.name,"
                   "source_type=excluded.source_type,data=excluded.data,updated_at=excluded.updated_at",
                   ps, 7);
        if (ok) {
            Audit("闻简", "SCENE_FLOORPLAN", "scene_floorplan", id, name);
            http = 200;
        } else {
            CopyS(msg, sizeof(msg), "户型保存失败");
        }
    }

unlock:
    DbUnlock();
    if (http == 200) {
        resp = cJSON_CreateObject();
        if (resp) {
            cJSON_AddBoolToObject(resp, "ok", 1);
            cJSON_AddStringToObject(resp, "id", id);
            SendJsonTake(cs, 200, resp);
            resp = NULL;
        } else ReplyMsg(cs, 500, "内存不足");
    } else {
        ReplyMsg(cs, http, msg);
    }

cleanup:
    if (resp) cJSON_Delete(resp);
    free(caseid);
    free(data_json);
    cJSON_Delete(root);
}

/* GET /scene/floorplans?case_id=：户型列表（不含 data） */
static void HandleSceneFloorplans(SOCKET cs, const char* query) {
    char cbuf[256] = {0};
    char* caseid = NULL;
    cJSON* resp = NULL;
    int http = 500;
    char msg[128] = {0};

    if (!QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf)) || !cbuf[0]) {
        ReplyMsg(cs, 400, "缺少 case_id");
        return;
    }
    DbLock();
    if (!g_db) { CopyS(msg, sizeof(msg), "数据库未就绪"); goto unlock; }
    EnsureTables();
    caseid = ResolveCase(cbuf);
    if (!caseid) { http = 404; CopyS(msg, sizeof(msg), "案件不存在"); goto unlock; }
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(name,''),COALESCE(source_type,''),"
                "COALESCE(created_at,''),COALESCE(updated_at,'') "
                "FROM scene_floorplans WHERE case_id=? "
                "ORDER BY updated_at DESC, rowid DESC LIMIT 200",
                -1, &st, NULL) != SQLITE_OK) {
            CopyS(msg, sizeof(msg), "户型查询失败");
            goto unlock;
        }
        S.bind_text(st, 1, caseid, -1, SQLITE_TRANSIENT);
        cJSON* arr = cJSON_CreateArray();
        if (!arr) { S.finalize(st); CopyS(msg, sizeof(msg), "内存不足"); goto unlock; }
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            if (!o) continue;
            cJSON_AddStringToObject(o, "id", Txt(st, 0));
            cJSON_AddStringToObject(o, "name", Txt(st, 1));
            cJSON_AddStringToObject(o, "source_type", Txt(st, 2));
            cJSON_AddStringToObject(o, "created_at", Txt(st, 3));
            cJSON_AddStringToObject(o, "updated_at", Txt(st, 4));
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
        resp = cJSON_CreateObject();
        if (!resp) { cJSON_Delete(arr); CopyS(msg, sizeof(msg), "内存不足"); goto unlock; }
        cJSON_AddBoolToObject(resp, "ok", 1);
        cJSON_AddItemToObject(resp, "floorplans", arr);
        http = 200;
    }

unlock:
    DbUnlock();
    if (http == 200 && resp) SendJsonTake(cs, 200, resp);
    else { if (resp) cJSON_Delete(resp); ReplyMsg(cs, http, msg); }
    free(caseid);
}

/* GET /scene/floorplan?id=：单个户型完整数据（data 解析为对象） */
static void HandleSceneFloorplanGet(SOCKET cs, const char* query) {
    char ibuf[128] = {0};
    cJSON* resp = NULL;
    int http = 500;
    char msg[128] = {0};

    if (!QueryGet(query, "id", ibuf, (int)sizeof(ibuf)) || !ibuf[0]) {
        ReplyMsg(cs, 400, "缺少 id");
        return;
    }
    DbLock();
    if (!g_db) { CopyS(msg, sizeof(msg), "数据库未就绪"); goto unlock; }
    EnsureTables();
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(case_id,''),COALESCE(name,''),COALESCE(source_type,''),"
                "COALESCE(data,''),COALESCE(created_at,''),COALESCE(updated_at,'') "
                "FROM scene_floorplans WHERE id=? LIMIT 1",
                -1, &st, NULL) != SQLITE_OK) {
            CopyS(msg, sizeof(msg), "户型查询失败");
            goto unlock;
        }
        S.bind_text(st, 1, ibuf, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            resp = cJSON_CreateObject();
            if (!resp) { S.finalize(st); CopyS(msg, sizeof(msg), "内存不足"); goto unlock; }
            cJSON_AddBoolToObject(resp, "ok", 1);
            cJSON_AddStringToObject(resp, "id", Txt(st, 0));
            cJSON_AddStringToObject(resp, "case_id", Txt(st, 1));
            cJSON_AddStringToObject(resp, "name", Txt(st, 2));
            cJSON_AddStringToObject(resp, "source_type", Txt(st, 3));
            cJSON_AddStringToObject(resp, "created_at", Txt(st, 5));
            cJSON_AddStringToObject(resp, "updated_at", Txt(st, 6));
            {
                const char* dj = Txt(st, 4);
                cJSON* dobj = dj && dj[0] ? cJSON_Parse(dj) : NULL;
                if (dobj) cJSON_AddItemToObject(resp, "data", dobj);
                else cJSON_AddItemToObject(resp, "data", cJSON_CreateObject());
            }
            http = 200;
        } else {
            http = 404;
            CopyS(msg, sizeof(msg), "户型不存在");
        }
        S.finalize(st);
    }

unlock:
    DbUnlock();
    if (http == 200 && resp) SendJsonTake(cs, 200, resp);
    else { if (resp) cJSON_Delete(resp); ReplyMsg(cs, http, msg); }
}

/* POST /scene/floorplan/delete：删除户型图及其匹配记录 {id} */
static void HandleSceneFloorplanDelete(SOCKET cs, const char* body, int blen) {
    cJSON* root = NULL;
    int ok = 0;
    char msg[128] = {0};
    root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    const char* id = JStr(root, "id");
    if (!id[0]) { ReplyMsg(cs, 400, "缺少 id"); cJSON_Delete(root); return; }
    DbLock();
    if (!g_db) { CopyS(msg, sizeof(msg), "数据库未就绪"); goto unlock; }
    EnsureTables();
    {
        const char* ps[1] = { id };
        ok = DbRun("DELETE FROM scene_floorplans WHERE id=?", ps, 1);
        DbRun("DELETE FROM scene_floorplan_matches WHERE floorplan_id=?", ps, 1);
    }

unlock:
    DbUnlock();
    if (ok) {
        cJSON* r = cJSON_CreateObject();
        if (r) {
            cJSON_AddBoolToObject(r, "ok", 1);
            SendJsonTake(cs, 200, r);
        } else ReplyMsg(cs, 500, "内存不足");
    } else if (msg[0]) ReplyMsg(cs, 500, msg);
    else ReplyMsg(cs, 500, "户型删除失败");
    cJSON_Delete(root);
}

/* POST /scene/match：保存户型和 3DGS 模型的对齐与区域匹配结果
 * body: {case_id, floorplan_id, model_id, data}，按 (floorplan_id, model_id) 幂等更新 */
static void HandleSceneMatchSave(SOCKET cs, const char* body, int blen) {
    cJSON* root = NULL;
    cJSON* resp = NULL;
    char id[128] = "";
    char* caseid = NULL;
    char* data_json = NULL;
    char msg[256] = {0};
    int http = 500, ok = 0;

    root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    const char* case_in = JStr(root, "case_id");
    const char* fp_id = JStr(root, "floorplan_id");
    const char* model_id = JStr(root, "model_id");
    if (!case_in[0]) { CopyS(msg, sizeof(msg), "缺少 case_id"); http = 400; goto cleanup; }
    if (!fp_id[0]) { CopyS(msg, sizeof(msg), "缺少 floorplan_id"); http = 400; goto cleanup; }
    if (!model_id[0]) model_id = "";
    {
        cJSON* dj = cJSON_GetObjectItemCaseSensitive(root, "data");
        if (!dj) { CopyS(msg, sizeof(msg), "缺少 data（匹配数据）"); http = 400; goto cleanup; }
        if (cJSON_IsString(dj)) {
            const char* s0 = dj->valuestring ? dj->valuestring : "";
            cJSON* chk = cJSON_Parse(s0);
            if (!chk) { CopyS(msg, sizeof(msg), "data 不是有效 JSON"); http = 400; goto cleanup; }
            cJSON_Delete(chk);
            data_json = _strdup(s0);
        } else {
            data_json = cJSON_PrintUnformatted(dj);
        }
        if (!data_json) { CopyS(msg, sizeof(msg), "内存不足"); http = 500; goto cleanup; }
    }

    DbLock();
    if (!g_db) { CopyS(msg, sizeof(msg), "数据库未就绪"); goto unlock; }
    EnsureTables();
    caseid = ResolveCase(case_in);
    if (!caseid) { http = 404; CopyS(msg, sizeof(msg), "案件不存在"); goto unlock; }
    {
        const char* qps[2] = { fp_id, model_id };
        char* exist = DbScalar("SELECT id FROM scene_floorplan_matches "
                               "WHERE floorplan_id=? AND model_id=? LIMIT 1", qps, 2);
        if (exist && exist[0]) CopyS(id, sizeof(id), exist);
        free(exist);
    }
    {
        char at[32];
        NowStr(at, sizeof(at));
        if (id[0]) {
            const char* ups[5] = { caseid, data_json, at, model_id, id };
            ok = DbRun("UPDATE scene_floorplan_matches SET case_id=?,data=?,updated_at=?,model_id=? "
                       "WHERE id=?", ups, 5);
        }
        if (!ok) {
            if (!id[0]) NewId("fpm", id, sizeof(id));
            const char* ps[7] = { id, caseid, fp_id, model_id, data_json, at, at };
            ok = DbRun("INSERT INTO scene_floorplan_matches"
                       "(id,case_id,floorplan_id,model_id,data,created_at,updated_at) "
                       "VALUES(?,?,?,?,?,?,?) "
                       "ON CONFLICT(id) DO UPDATE SET case_id=excluded.case_id,"
                       "floorplan_id=excluded.floorplan_id,model_id=excluded.model_id,"
                       "data=excluded.data,updated_at=excluded.updated_at",
                       ps, 7);
        }
        if (ok) {
            Audit("闻简", "SCENE_FP_MATCH", "scene_floorplan_match", id, fp_id);
            http = 200;
        } else {
            CopyS(msg, sizeof(msg), "匹配保存失败");
        }
    }

unlock:
    DbUnlock();
    if (http == 200) {
        resp = cJSON_CreateObject();
        if (resp) {
            cJSON_AddBoolToObject(resp, "ok", 1);
            cJSON_AddStringToObject(resp, "id", id);
            SendJsonTake(cs, 200, resp);
            resp = NULL;
        } else ReplyMsg(cs, 500, "内存不足");
    } else {
        ReplyMsg(cs, http, msg);
    }

cleanup:
    if (resp) cJSON_Delete(resp);
    free(caseid);
    free(data_json);
    cJSON_Delete(root);
}

/* GET /scene/matches?case_id=[&floorplan_id=][&model_id=]：匹配记录列表 */
static void HandleSceneMatches(SOCKET cs, const char* query) {
    char cbuf[256] = {0};
    char fbuf[128] = {0};
    char mbuf[128] = {0};
    char* caseid = NULL;
    cJSON* resp = NULL;
    int http = 500;
    char msg[128] = {0};
    int hasFp = 0, hasModel = 0;

    if (!QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf)) || !cbuf[0]) {
        ReplyMsg(cs, 400, "缺少 case_id");
        return;
    }
    hasFp = QueryGet(query, "floorplan_id", fbuf, (int)sizeof(fbuf)) && fbuf[0];
    hasModel = QueryGet(query, "model_id", mbuf, (int)sizeof(mbuf)) && mbuf[0];
    DbLock();
    if (!g_db) { CopyS(msg, sizeof(msg), "数据库未就绪"); goto unlock; }
    EnsureTables();
    caseid = ResolveCase(cbuf);
    if (!caseid) { http = 404; CopyS(msg, sizeof(msg), "案件不存在"); goto unlock; }
    {
        sqlite3_stmt* st = NULL;
        char sql[512];
        _snprintf(sql, sizeof(sql),
                  "SELECT id,COALESCE(floorplan_id,''),COALESCE(model_id,''),COALESCE(data,''),"
                  "COALESCE(created_at,''),COALESCE(updated_at,'') "
                  "FROM scene_floorplan_matches WHERE case_id=?%s%s "
                  "ORDER BY updated_at DESC, rowid DESC LIMIT 100",
                  hasFp ? " AND floorplan_id=?" : "",
                  hasModel ? " AND model_id=?" : "");
        sql[sizeof(sql) - 1] = 0;
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) {
            CopyS(msg, sizeof(msg), "匹配查询失败");
            goto unlock;
        }
        S.bind_text(st, 1, caseid, -1, SQLITE_TRANSIENT);
        int bi = 2;
        if (hasFp) S.bind_text(st, bi++, fbuf, -1, SQLITE_TRANSIENT);
        if (hasModel) S.bind_text(st, bi++, mbuf, -1, SQLITE_TRANSIENT);
        cJSON* arr = cJSON_CreateArray();
        if (!arr) { S.finalize(st); CopyS(msg, sizeof(msg), "内存不足"); goto unlock; }
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            if (!o) continue;
            cJSON_AddStringToObject(o, "id", Txt(st, 0));
            cJSON_AddStringToObject(o, "floorplan_id", Txt(st, 1));
            cJSON_AddStringToObject(o, "model_id", Txt(st, 2));
            {
                const char* dj = Txt(st, 3);
                cJSON* dobj = dj && dj[0] ? cJSON_Parse(dj) : NULL;
                if (dobj) cJSON_AddItemToObject(o, "data", dobj);
                else cJSON_AddItemToObject(o, "data", cJSON_CreateObject());
            }
            cJSON_AddStringToObject(o, "created_at", Txt(st, 4));
            cJSON_AddStringToObject(o, "updated_at", Txt(st, 5));
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
        resp = cJSON_CreateObject();
        if (!resp) { cJSON_Delete(arr); CopyS(msg, sizeof(msg), "内存不足"); goto unlock; }
        cJSON_AddBoolToObject(resp, "ok", 1);
        cJSON_AddItemToObject(resp, "matches", arr);
        http = 200;
    }

unlock:
    DbUnlock();
    if (http == 200 && resp) SendJsonTake(cs, 200, resp);
    else { if (resp) cJSON_Delete(resp); ReplyMsg(cs, http, msg); }
    free(caseid);
}

/* ---- 语义界面命令队列：/agent/ui/emit | /agent/ui/pending | /agent/ui/ack --
 * AI 工具（ui_scene_action）把界面动作写入队列，前端轮询执行并回执结果。 */

int AgentUiEmit(const char* case_id, const char* action, const char* params_json, char* out, int cap) {
    char id[128] = "";
    int ok = 0;
    if (out && cap) out[0] = 0;
    if (!action || !action[0]) { if (out) _snprintf(out, cap, "缺少 action"); return 0; }
    DbLock();
    if (!g_db) { DbUnlock(); if (out) _snprintf(out, cap, "数据库未就绪"); return 0; }
    EnsureTables();
    NewId("uic", id, sizeof(id));
    {
        char at[32];
        NowStr(at, sizeof(at));
        const char* ps[6] = { id, case_id ? case_id : "", action, params_json ? params_json : "{}", "pending", at };
        ok = DbRun("INSERT INTO agent_ui_commands(id,case_id,action,params,status,created_at) VALUES(?,?,?,?,?,?)", ps, 6);
    }
    DbUnlock();
    if (ok) {
        if (out) _snprintf(out, cap, "已下发界面执行指令 %s（action=%s），犀照界面会自动执行并回执", id, action);
        return 1;
    }
    if (out) _snprintf(out, cap, "界面指令写入失败");
    return 0;
}

static void HandleUiEmit(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    const char* action = JStr(root, "action");
    const char* caseid = JStr(root, "case_id");
    char pbuf[3072] = "{}";
    {
        cJSON* pj = cJSON_GetObjectItemCaseSensitive(root, "params");
        if (pj) {
            if (cJSON_IsString(pj) && pj->valuestring && pj->valuestring[0]) CopyS(pbuf, (int)sizeof(pbuf), pj->valuestring);
            else if (cJSON_IsObject(pj) || cJSON_IsArray(pj)) {
                char* s = cJSON_PrintUnformatted(pj);
                if (s) { CopyS(pbuf, (int)sizeof(pbuf), s); free(s); }
            }
        }
    }
    {
        char out[300] = {0};
        if (!AgentUiEmit(caseid, action, pbuf, out, (int)sizeof(out))) {
            cJSON_Delete(root);
            ReplyMsg(cs, 400, out[0] ? out : "界面指令下发失败");
            return;
        }
        cJSON* resp = cJSON_CreateObject();
        if (resp) {
            cJSON_AddBoolToObject(resp, "ok", 1);
            cJSON_AddStringToObject(resp, "message", out);
            SendJsonTake(cs, 200, resp);
        } else ReplyMsg(cs, 500, "内存不足");
    }
    cJSON_Delete(root);
}

static void HandleUiPending(SOCKET cs, const char* query) {
    char cbuf[160] = {0}, abuf[32] = {0};
    long long after = 0;
    char ids[50][128];
    int nid = 0, i;
    cJSON* resp = NULL;

    QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf));
    if (QueryGet(query, "after_seq", abuf, (int)sizeof(abuf)) && abuf[0]) after = atoll(abuf);

    DbLock();
    if (!g_db) { DbUnlock(); ReplyMsg(cs, 500, "数据库未就绪"); return; }
    EnsureTables();
    {
        sqlite3_stmt* st = NULL;
        char sql[512];
        cJSON* arr = cJSON_CreateArray();
        _snprintf(sql, sizeof(sql),
            "SELECT seq,id,COALESCE(case_id,''),action,COALESCE(params,'{}') FROM agent_ui_commands "
            "WHERE status='pending' AND seq>%lld AND (case_id='' OR case_id=? OR ?='') "
            "ORDER BY seq ASC LIMIT 50", after);
        sql[sizeof(sql) - 1] = 0;
        if (arr && S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cbuf, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, cbuf, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                if (!o) break;
                cJSON_AddNumberToObject(o, "seq", (double)S.column_int64(st, 0));
                cJSON_AddStringToObject(o, "id", Txt(st, 1));
                cJSON_AddStringToObject(o, "case_id", Txt(st, 2));
                cJSON_AddStringToObject(o, "action", Txt(st, 3));
                {
                    const char* pj = Txt(st, 4);
                    cJSON* po = pj && pj[0] ? cJSON_Parse(pj) : NULL;
                    if (po) cJSON_AddItemToObject(o, "params", po);
                    else cJSON_AddStringToObject(o, "params", pj ? pj : "{}");
                }
                cJSON_AddItemToArray(arr, o);
                if (nid < 50) CopyS(ids[nid++], 128, Txt(st, 1));
            }
        } else if (arr) {
            cJSON_Delete(arr);
            arr = NULL;
        }
        S.finalize(st);
        for (i = 0; i < nid; i++) {
            const char* ps[1] = { ids[i] };
            DbRun("UPDATE agent_ui_commands SET status='delivered' WHERE id=? AND status='pending'", ps, 1);
        }
        if (arr) {
            resp = cJSON_CreateObject();
            if (resp) {
                cJSON_AddBoolToObject(resp, "ok", 1);
                cJSON_AddItemToObject(resp, "commands", arr);
            } else cJSON_Delete(arr);
        }
    }
    DbUnlock();
    if (resp) SendJsonTake(cs, 200, resp);
    else ReplyMsg(cs, 500, "内存不足");
}

static void HandleUiAck(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    const char* id = JStr(root, "id");
    cJSON* okj = cJSON_GetObjectItemCaseSensitive(root, "ok");
    int aok = !(okj && cJSON_IsFalse(okj));
    const char* result = JStr(root, "result");
    if (!id[0]) { ReplyMsg(cs, 400, "缺少 id"); cJSON_Delete(root); return; }
    {
        char at[32];
        int ok = 0;
        char msg[128] = {0};
        DbLock();
        if (!g_db) { CopyS(msg, sizeof(msg), "数据库未就绪"); goto ack_done; }
        EnsureTables();
        NowStr(at, sizeof(at));
        {
            const char* ps[4] = { aok ? "done" : "failed", result[0] ? result : "", at, id };
            ok = DbRun("UPDATE agent_ui_commands SET status=?,result=?,acked_at=? WHERE id=?", ps, 4);
        }
        if (!ok) CopyS(msg, sizeof(msg), "回执写入失败");
    ack_done:
        DbUnlock();
        if (ok) {
            cJSON* r = cJSON_CreateObject();
            if (r) { cJSON_AddBoolToObject(r, "ok", 1); SendJsonTake(cs, 200, r); }
            else ReplyMsg(cs, 500, "内存不足");
        } else ReplyMsg(cs, 500, msg[0] ? msg : "回执失败");
    }
    cJSON_Delete(root);
}

/* POST /agent/assist/context：根据前端实时界面状态给出主动建议（规则兜底 + 大模型增强） */
static void HandleAssistContext(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    cJSON* resp = NULL;
    char fallback[512] = "";
    char ctxjson[4096] = "{}";
    char hint[1024] = "";
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    {
        cJSON* ctx = cJSON_GetObjectItemCaseSensitive(root, "context");
        const char* event = ctx ? JStr(ctx, "event") : "";
        const char* panel = ctx ? JStr(ctx, "panel") : "";
        int hasModel = ctx ? (JNum(ctx, "has_model", 0) > 0) : 0;
        int caseHasModel = ctx ? (JNum(ctx, "case_has_model", 0) > 0) : 0;
        int walls = ctx ? (int)JNum(ctx, "walls", 0) : 0;
        int rooms = ctx ? (int)JNum(ctx, "rooms", 0) : 0;
        int aligned = ctx ? (JNum(ctx, "aligned", 0) > 0) : 0;
        int savedMatch = ctx ? (JNum(ctx, "match_saved", 0) > 0) : 0;
        int savedFp = ctx ? (JNum(ctx, "floorplan_saved", 0) > 0) : 0;
        int hasFp = ctx ? (JNum(ctx, "has_floorplan", 0) > 0) : 0;
        int anns = ctx ? (int)JNum(ctx, "annotations", 0) : 0;

        if (!strcmp(event, "open_3d") || (!strcmp(panel, "scene3d") && !event[0])) {
            if (!caseHasModel)
                _snprintf(fallback, sizeof(fallback), "该案件还没有现场3D模型：先在闻简完成3DGS扫描并上传，再回来做户型匹配与标注。");
            else if (!hasFp)
                _snprintf(fallback, sizeof(fallback), "已有3D模型但还没有户型图：打开『户型图』上传图纸并标定比例，或用『自动制图』由扫描生成平面图。");
            else if (!savedFp)
                _snprintf(fallback, sizeof(fallback), "户型尚未保存：编辑完成后先点『保存户型』，再进入区域匹配。");
        } else if (!strcmp(event, "floorplan_open")) {
            if (walls == 0 && rooms == 0)
                _snprintf(fallback, sizeof(fallback), "户型为空：先上传户型图并用『两点标定』标定比例，然后画墙/画房间，或导入DXF、从扫描平面图导入房间。");
            else if (rooms == 0)
                _snprintf(fallback, sizeof(fallback), "已有墙体但还没有房间：用『画矩形房间』圈出各房间并命名，匹配与照片归属都按房间进行。");
            else if (!aligned)
                _snprintf(fallback, sizeof(fallback), "户型已就绪：切到『区域匹配』点『自动对齐』，把户型贴合到3DGS扫描上。");
        } else if (!strcmp(event, "auto_aligned")) {
            if (!savedMatch)
                _snprintf(fallback, sizeof(fallback), "自动对齐已完成但尚未保存：检查贴合情况后可继续手动微调，满意后点『保存匹配』。");
            else
                _snprintf(fallback, sizeof(fallback), "对齐已保存：点击房间可查看扫描覆盖、自动归属标注并关联照片。");
        } else if (!strcmp(event, "match_saved")) {
            _snprintf(fallback, sizeof(fallback), "区域匹配已保存：可在现场3D中叠加户型白模并说『把客厅墙体调透明』来查看内部。");
        } else if (!strcmp(event, "annotation_saved")) {
            _snprintf(fallback, sizeof(fallback), "标注已保存：在『区域匹配』中会按坐标自动归到所在房间，也可以语音指定把某条标注关联到某个房间。");
        } else if (anns == 0 && hasModel) {
            _snprintf(fallback, sizeof(fallback), "现场还没有标注：在画面中点选位置即可添加证物、痕迹、出入口等标注。");
        }
        if (ctx) {
            char* s = cJSON_PrintUnformatted(ctx);
            if (s) { CopyS(ctxjson, (int)sizeof(ctxjson), s); free(s); }
        }
    }
    cJSON_Delete(root);
    AiAssistHint(ctxjson, fallback, hint, (int)sizeof(hint));
    resp = cJSON_CreateObject();
    if (!resp) { ReplyMsg(cs, 500, "内存不足"); return; }
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "hint", hint);
    SendJsonTake(cs, 200, resp);
}

/* ---- GET /cases?limit=20 ------------------------------------------------- */

static void HandleCases(SOCKET cs, const char* query) {
    char lb[32];
    int limit = 20;
    cJSON* resp = NULL;
    int http = 500;
    char msg[128] = {0};

    if (QueryGet(query, "limit", lb, (int)sizeof(lb)) && lb[0]) {
        int v = atoi(lb);
        if (v > 0) limit = v;
    }
    if (limit < 1) limit = 1;
    if (limit > 200) limit = 200;

    DbLock();
    if (!g_db) {
        CopyS(msg, sizeof(msg), "数据库未就绪");
        goto unlock;
    }
    {
        char sql[256];
        sqlite3_stmt* st = NULL;
        _snprintf(sql, sizeof(sql),
                  "SELECT id,COALESCE(case_no,''),COALESCE(title,''),COALESCE(status,'') "
                  "FROM cases ORDER BY created_at DESC LIMIT %d", limit);
        sql[sizeof(sql) - 1] = 0;
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) {
            CopyS(msg, sizeof(msg), "案件查询失败");
            goto unlock;
        }
        cJSON* arr = cJSON_CreateArray();
        if (!arr) {
            S.finalize(st);
            CopyS(msg, sizeof(msg), "内存不足");
            goto unlock;
        }
        while (S.step(st) == SQLITE_ROW) {
            cJSON* c = cJSON_CreateObject();
            if (!c) continue;
            cJSON_AddStringToObject(c, "id", Txt(st, 0));
            cJSON_AddStringToObject(c, "case_no", Txt(st, 1));
            cJSON_AddStringToObject(c, "title", Txt(st, 2));
            cJSON_AddStringToObject(c, "status", Txt(st, 3));
            cJSON_AddItemToArray(arr, c);
        }
        S.finalize(st);

        resp = cJSON_CreateObject();
        if (resp) {
            cJSON_AddBoolToObject(resp, "ok", 1);
            cJSON_AddItemToObject(resp, "cases", arr);
        } else {
            cJSON_Delete(arr);
            CopyS(msg, sizeof(msg), "内存不足");
            goto unlock;
        }
        http = 200;
    }

unlock:
    DbUnlock();

    if (http == 200) SendJsonTake(cs, 200, resp);
    else ReplyMsg(cs, http, msg);
}

/* ---- GET /case/overview?case_id=... -------------------------------------- */

static void HandleCaseOverview(SOCKET cs, const char* query) {
    char cbuf[256] = {0};
    char* caseid = NULL;
    cJSON* resp = NULL;
    int http = 500;
    char msg[128] = {0};

    if (!QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf)) || !cbuf[0]) {
        ReplyMsg(cs, 400, "缺少 case_id");
        return;
    }

    DbLock();
    if (!g_db) {
        CopyS(msg, sizeof(msg), "数据库未就绪");
        goto unlock;
    }
    EnsureTables();

    caseid = ResolveCase(cbuf);
    if (!caseid) {
        http = 404;
        CopyS(msg, sizeof(msg), "案件不存在");
        goto unlock;
    }

    {
        cJSON* base = NULL;
        cJSON* counts = NULL;
        cJSON* events = NULL;
        sqlite3_stmt* st = NULL;

        resp = cJSON_CreateObject();
        if (!resp) {
            CopyS(msg, sizeof(msg), "内存不足");
            goto unlock;
        }

        /* 案件基础信息 */
        if (S.prepare_v2(g_db,
                "SELECT COALESCE(id,''),COALESCE(case_no,''),COALESCE(type,''),"
                "COALESCE(title,''),COALESCE(status,''),COALESCE(severity,''),"
                "COALESCE(owner,''),COALESCE(summary,''),COALESCE(occurred_at,''),"
                "COALESCE(created_at,'') FROM cases WHERE id=? LIMIT 1",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, caseid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                base = cJSON_CreateObject();
                if (base) {
                    cJSON_AddStringToObject(base, "id", Txt(st, 0));
                    cJSON_AddStringToObject(base, "case_no", Txt(st, 1));
                    cJSON_AddStringToObject(base, "type", Txt(st, 2));
                    cJSON_AddStringToObject(base, "title", Txt(st, 3));
                    cJSON_AddStringToObject(base, "status", Txt(st, 4));
                    cJSON_AddStringToObject(base, "severity", Txt(st, 5));
                    cJSON_AddStringToObject(base, "owner", Txt(st, 6));
                    cJSON_AddStringToObject(base, "summary", Txt(st, 7));
                    cJSON_AddStringToObject(base, "occurred_at", Txt(st, 8));
                    cJSON_AddStringToObject(base, "created_at", Txt(st, 9));
                }
            }
            S.finalize(st);
            st = NULL;
        }
        if (!base) {
            cJSON_Delete(resp);
            resp = NULL;
            CopyS(msg, sizeof(msg), "案件查询失败");
            goto unlock;
        }

        /* 关联计数 */
        {
            const char* p1[1] = { caseid };
            counts = cJSON_CreateObject();
            if (counts) {
                cJSON_AddNumberToObject(counts, "evidence",
                    (double)DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=?", p1, 1));
                cJSON_AddNumberToObject(counts, "documents",
                    (double)DbInt("SELECT COUNT(*) FROM documents WHERE case_id=?", p1, 1));
                cJSON_AddNumberToObject(counts, "persons",
                    (double)DbInt("SELECT COUNT(*) FROM case_persons WHERE case_id=?", p1, 1));
                cJSON_AddNumberToObject(counts, "deadlines",
                    (double)DbInt("SELECT COUNT(*) FROM deadlines WHERE case_id=?", p1, 1));
            }
        }

        /* 最近 10 条案件时间线 */
        events = cJSON_CreateArray();
        if (events &&
            S.prepare_v2(g_db,
                "SELECT seq,COALESCE(actor,''),COALESCE(kind,''),COALESCE(detail,''),"
                "COALESCE(at,'') FROM case_events WHERE case_id=? "
                "ORDER BY seq DESC LIMIT 10", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, caseid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* e = cJSON_CreateObject();
                if (!e) continue;
                cJSON_AddNumberToObject(e, "seq", (double)S.column_int(st, 0));
                cJSON_AddStringToObject(e, "actor", Txt(st, 1));
                cJSON_AddStringToObject(e, "kind", Txt(st, 2));
                cJSON_AddStringToObject(e, "detail", Txt(st, 3));
                cJSON_AddStringToObject(e, "at", Txt(st, 4));
                cJSON_AddItemToArray(events, e);
            }
            S.finalize(st);
            st = NULL;
        }

        /* 证据列表 + 摊平字段（兼容鸿蒙 /case/overview 解析与证据下拉） */
        cJSON* evidences = cJSON_CreateArray();
        if (evidences &&
            S.prepare_v2(g_db,
                "SELECT id,COALESCE(code,''),COALESCE(type,''),COALESCE(status,''),"
                "COALESCE(description,''),COALESCE(collected_at,'') FROM evidence WHERE case_id=? "
                "ORDER BY collected_at DESC LIMIT 200", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, caseid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* e = cJSON_CreateObject();
                if (!e) continue;
                cJSON_AddStringToObject(e, "id", Txt(st, 0));
                cJSON_AddStringToObject(e, "code", Txt(st, 1));
                cJSON_AddStringToObject(e, "type", Txt(st, 2));
                cJSON_AddStringToObject(e, "status", Txt(st, 3));
                cJSON_AddStringToObject(e, "description", Txt(st, 4));
                cJSON_AddStringToObject(e, "collected_at", Txt(st, 5));
                cJSON_AddItemToArray(evidences, e);
            }
            S.finalize(st);
            st = NULL;
        }

        cJSON_AddBoolToObject(resp, "ok", 1);
        cJSON_AddItemToObject(resp, "case", base);
        if (counts) cJSON_AddItemToObject(resp, "counts", counts);
        if (events) cJSON_AddItemToObject(resp, "events", events);
        if (evidences) cJSON_AddItemToObject(resp, "evidences", evidences);
        /* 同时提供顶层摊平字段，兼容旧客户端 */
        cJSON_AddStringToObject(resp, "case_no", cJSON_GetObjectItem(base, "case_no") && cJSON_GetObjectItem(base, "case_no")->valuestring ? cJSON_GetObjectItem(base, "case_no")->valuestring : "");
        cJSON_AddStringToObject(resp, "title", cJSON_GetObjectItem(base, "title") && cJSON_GetObjectItem(base, "title")->valuestring ? cJSON_GetObjectItem(base, "title")->valuestring : "");
        cJSON_AddStringToObject(resp, "status", cJSON_GetObjectItem(base, "status") && cJSON_GetObjectItem(base, "status")->valuestring ? cJSON_GetObjectItem(base, "status")->valuestring : "");
        cJSON_AddStringToObject(resp, "case_id", cJSON_GetObjectItem(base, "id") && cJSON_GetObjectItem(base, "id")->valuestring ? cJSON_GetObjectItem(base, "id")->valuestring : "");
        cJSON_AddStringToObject(resp, "created_at", cJSON_GetObjectItem(base, "created_at") && cJSON_GetObjectItem(base, "created_at")->valuestring ? cJSON_GetObjectItem(base, "created_at")->valuestring : "");
        cJSON_AddNumberToObject(resp, "evidence_count", (double)DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=?", &caseid, 1));
        cJSON_AddNumberToObject(resp, "person_count", (double)DbInt("SELECT COUNT(*) FROM case_persons WHERE case_id=?", &caseid, 1));
        cJSON_AddNumberToObject(resp, "annotation_count", (double)DbInt("SELECT COUNT(*) FROM scene_annotations WHERE case_id=?", &caseid, 1));
        http = 200;
    }

unlock:
    DbUnlock();

    if (http == 200) SendJsonTake(cs, 200, resp);
    else ReplyMsg(cs, http, msg);

    free(caseid);
}

/* ---- POST /vision/analyze ------------------------------------------------ */

static void HandleVisionAnalyze(SOCKET cs, const char* body, int blen) {
    cJSON* root = NULL;
    const char* image = "";
    const char* mime = "";
    const char* mode = "";
    const char* evid = "";
    const char* case_in = "";
    char* resolved_cid = NULL;
    char outbuf[65536];
    char errbuf[512] = {0};
    int configured = 0;

    root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) {
        ReplyMsg(cs, 400, "请求体不是有效 JSON");
        return;
    }
    image = JStr(root, "image");
    mime  = JStr(root, "mime");
    mode  = JStr(root, "mode");
    evid  = JStr(root, "evidence_id");
    case_in = JStr(root, "case_id");

    if (!image[0]) {
        ReplyMsg(cs, 400, "缺少 image（base64）");
        goto done;
    }
    if (!mime[0]) mime = "image/jpeg";
    if (!mode[0]) mode = "scene";
    if (_stricmp(mode, "scene") != 0 && _stricmp(mode, "ocr") != 0 &&
        _stricmp(mode, "face") != 0 && _stricmp(mode, "document") != 0 &&
        _stricmp(mode, "suspect") != 0) {
        ReplyMsg(cs, 400, "mode 必须为 scene|ocr|face|document|suspect");
        goto done;
    }

    /* 未配置视觉服务时诚实 503，不降级为文本模型 */
    DbLock();
    if (!g_db) {
        DbUnlock();
        ReplyMsg(cs, 500, "数据库未就绪");
        goto done;
    }
    EnsureTables();
    configured = VisionConfigured();
    if (case_in[0]) resolved_cid = ResolveCase(case_in);
    DbUnlock();
    if (case_in[0] && !resolved_cid) {
        ReplyMsg(cs, 404, "案件不存在");
        goto done;
    }
    if (!configured) {
        ReplyMsg(cs, 503, "未配置视觉服务（vision_base/vision_key）");
        goto done;
    }

    outbuf[0] = 0;
    if (!VisionAnalyze(image, mime, mode, outbuf, (int)sizeof(outbuf),
                       errbuf, (int)sizeof(errbuf))) {
        ReplyMsg(cs, 500, errbuf[0] ? errbuf : "视觉分析失败");
        goto done;
    }

    /* 指定证据时写入 evidence_analysis；写入失败也诚实报错 */
    if (evid[0]) {
        int stored = 0;
        DbLock();
        if (!g_db) {
            DbUnlock();
            ReplyMsg(cs, 500, "数据库未就绪");
            goto done;
        }
        errbuf[0] = 0;
        stored = VisionStoreAnalysis(evid, mode, outbuf, errbuf, (int)sizeof(errbuf));
        DbUnlock();
        if (!stored) {
            ReplyMsg(cs, 500, errbuf[0] ? errbuf : "分析结果入库失败");
            goto done;
        }
    }

    /* 指定案件时写入案件时间线（哈希链），把视觉分析结论关联到案件 */
    if (resolved_cid && resolved_cid[0]) {
        int evok = 0;
        char at[32];
        char detail[1800];
        char clip[1200];
        NowStr(at, sizeof(at));
        ClipText(outbuf, clip, (int)sizeof(clip));
        if (evid[0])
            _snprintf(detail, sizeof(detail), "视觉分析(%s) 证据 %s：%s", mode, evid, clip);
        else
            _snprintf(detail, sizeof(detail), "视觉分析(%s)：%s", mode, clip);
        detail[sizeof(detail) - 1] = 0;
        DbLock();
        if (g_db) {
            const char* pps[1] = { resolved_cid };
            char* prev = DbScalar("SELECT hash FROM case_events WHERE case_id=? ORDER BY seq DESC LIMIT 1", pps, 1);
            char canon[2400], hash[65] = {0};
            if (!prev || !prev[0]) { free(prev); prev = _strdup("GENESIS"); }
            _snprintf(canon, sizeof(canon), "%s|%s|%s|%s|%s", prev ? prev : "", resolved_cid, "视觉分析", detail, at);
            canon[sizeof(canon) - 1] = 0;
            Sha256Hex(canon, hash);
            evok = DbRun("INSERT INTO case_events(case_id,actor,kind,detail,at,prev_hash,hash) VALUES(?,?,?,?,?,?,?)",
                         (const char*[]){ resolved_cid, "闻简", "视觉分析", detail, at, prev ? prev : "GENESIS", hash }, 7);
            free(prev);
        }
        DbUnlock();
        if (!evok) {
            ReplyMsg(cs, 500, "视觉分析结果关联案件失败");
            goto done;
        }
    }

    Audit("闻简", "VISION_ANALYZE", "evidence", evid, mode);
    {
        cJSON* resp = cJSON_CreateObject();
        if (resp) {
            cJSON_AddBoolToObject(resp, "ok", 1);
            cJSON_AddStringToObject(resp, "text", outbuf);
            if (evid[0]) cJSON_AddStringToObject(resp, "evidence_id", evid);
            if (resolved_cid) cJSON_AddStringToObject(resp, "case_id", resolved_cid);
        }
        SendJsonTake(cs, 200, resp);
    }

done:
    free(resolved_cid);
    cJSON_Delete(root);
}

/* ---- POST /face/analyze -------------------------------------------------- */

static void HandleFaceAnalyze(SOCKET cs, const char* body, int blen) {
    cJSON* root = NULL;
    char outbuf[65536];
    char errbuf[512] = {0};
    int configured = 0;

    /* 请求体必须是合法 JSON；解析仅为校验，随后原样转发 */
    root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) {
        ReplyMsg(cs, 400, "请求体不是有效 JSON");
        return;
    }
    cJSON_Delete(root);
    root = NULL;

    DbLock();
    if (!g_db) {
        DbUnlock();
        ReplyMsg(cs, 500, "数据库未就绪");
        return;
    }
    EnsureTables();
    configured = FaceConfigured();
    DbUnlock();
    if (!configured) {
        ReplyMsg(cs, 503, "未配置人脸服务（face_base/face_key）");
        return;
    }

    outbuf[0] = 0;
    if (!FaceServiceCall(body, outbuf, (int)sizeof(outbuf), errbuf, (int)sizeof(errbuf))) {
        ReplyMsg(cs, 500, errbuf[0] ? errbuf : "人脸服务调用失败");
        return;
    }

    {
        cJSON* resp = cJSON_CreateObject();
        if (resp) {
            cJSON_AddBoolToObject(resp, "ok", 1);
            {
                cJSON* rj = outbuf[0] ? cJSON_Parse(outbuf) : NULL;
                if (rj) cJSON_AddItemToObject(resp, "result", rj);
                else cJSON_AddStringToObject(resp, "result", outbuf);
            }
        }
        SendJsonTake(cs, 200, resp);
    }
}

/* ---- POST /scene/annotation/update：把自动对象落到 3D 点选位置 ---- */
static void HandleSceneAnnotationUpdate(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    const char* id = JStr(root, "id");
    if (!id[0]) { cJSON_Delete(root); ReplyMsg(cs, 400, "缺少 id"); return; }
    const char* label = JStr(root, "label");
    const char* note = JStr(root, "note");
    const char* evid = JStr(root, "evidence_id");
    const char* status = JStr(root, "status");
    const char* kind = JStr(root, "kind");
    int hasLabel = cJSON_GetObjectItemCaseSensitive(root, "label") != NULL;
    int hasNote = cJSON_GetObjectItemCaseSensitive(root, "note") != NULL;
    int hasEvid = cJSON_GetObjectItemCaseSensitive(root, "evidence_id") != NULL;
    int hasStatus = cJSON_GetObjectItemCaseSensitive(root, "status") != NULL;
    int hasKind = cJSON_GetObjectItemCaseSensitive(root, "kind") != NULL;
    int hasX = cJSON_GetObjectItemCaseSensitive(root, "x") != NULL;
    int hasY = cJSON_GetObjectItemCaseSensitive(root, "y") != NULL;
    int hasZ = cJSON_GetObjectItemCaseSensitive(root, "z") != NULL;
    char sql[768];
    char xs[64] = "", ys[64] = "", zs[64] = "";
    const char* ps[12];
    int np = 0;
    int ok = 0, notfound = 0;

    if (hasX) { _snprintf(xs, sizeof(xs), "%.6f", JNum(root, "x", 0.5)); xs[sizeof(xs) - 1] = 0; }
    if (hasY) { _snprintf(ys, sizeof(ys), "%.6f", JNum(root, "y", 0.5)); ys[sizeof(ys) - 1] = 0; }
    if (hasZ) { _snprintf(zs, sizeof(zs), "%.6f", JNum(root, "z", 0.5)); zs[sizeof(zs) - 1] = 0; }
    if (!hasLabel && !hasNote && !hasEvid && !hasStatus && !hasKind && !hasX && !hasY && !hasZ) {
        cJSON_Delete(root);
        ReplyMsg(cs, 400, "没有可更新的字段");
        return;
    }
    sql[0] = 0;
    strcat(sql, "UPDATE scene_annotations SET ");
    {
        int first = 1;
        if (hasX) { if (!first) strcat(sql, ","); strcat(sql, "x=?"); ps[np++] = xs; first = 0; }
        if (hasY) { if (!first) strcat(sql, ","); strcat(sql, "y=?"); ps[np++] = ys; first = 0; }
        if (hasZ) { if (!first) strcat(sql, ","); strcat(sql, "z=?"); ps[np++] = zs; first = 0; }
        if (hasStatus) { if (!first) strcat(sql, ","); strcat(sql, "status=?"); ps[np++] = status[0] ? status : "placed"; first = 0; }
        if (hasLabel) { if (!first) strcat(sql, ","); strcat(sql, "label=?"); ps[np++] = label; first = 0; }
        if (hasNote) { if (!first) strcat(sql, ","); strcat(sql, "note=?"); ps[np++] = note; first = 0; }
        if (hasEvid) { if (!first) strcat(sql, ","); strcat(sql, "evidence_id=?"); ps[np++] = evid; first = 0; }
        if (hasKind) { if (!first) strcat(sql, ","); strcat(sql, "kind=?"); ps[np++] = kind; first = 0; }
        if (hasLabel || hasNote || hasStatus || hasX || hasY || hasZ) {
            /* 未显式给 status 时，更新字段意味着已落位 */
            if (!hasStatus) { strcat(sql, ",status=?"); ps[np++] = "placed"; }
        }
        strcat(sql, " WHERE id=?");
        ps[np++] = id;
    }
    DbLock();
    if (!g_db) { DbUnlock(); cJSON_Delete(root); ReplyMsg(cs, 500, "数据库未就绪"); return; }
    EnsureTables();
    {
        int ch_ann = 0;
        ok = DbRunEx(sql, ps, np, &ch_ann) ? 1 : 0;
        if (ok && ch_ann == 0) { ok = 0; notfound = 1; }
    }
    DbUnlock();
    cJSON_Delete(root);
    if (notfound) { ReplyMsg(cs, 404, "标注不存在"); return; }
    if (!ok) { ReplyMsg(cs, 500, "标注更新失败"); return; }
    {
        cJSON* resp = cJSON_CreateObject();
        if (resp) { cJSON_AddBoolToObject(resp, "ok", 1); cJSON_AddStringToObject(resp, "message", "标注已更新"); }
        SendJsonTake(cs, 200, resp);
    }
}

/* ---- 语音接口：鸿蒙不单独配置 Key，统一用后端豆包 ---- */

static void HandleVoiceAsr(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    const char* audio = JStr(root, "audio");
    if (!audio[0]) { cJSON_Delete(root); ReplyMsg(cs, 400, "缺少 audio（WAV base64）"); return; }
    char* out = (char*)malloc(65536);
    char errbuf[512] = {0};
    int ok = out ? AiAsr(audio, out, 65536, errbuf, sizeof(errbuf)) : 0;
    cJSON* resp = cJSON_CreateObject();
    if (resp) {
        cJSON_AddBoolToObject(resp, "ok", ok ? 1 : 0);
        if (ok) cJSON_AddStringToObject(resp, "text", out ? out : "");
        else cJSON_AddStringToObject(resp, "message", errbuf[0] ? errbuf : "ASR 失败");
    }
    free(out);
    cJSON_Delete(root);
    SendJsonTake(cs, ok ? 200 : 503, resp);
}

static void HandleVoiceTts(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    const char* text = JStr(root, "text");
    if (!text[0]) { cJSON_Delete(root); ReplyMsg(cs, 400, "缺少 text"); return; }
    int cap = 4 * 1024 * 1024;
    char* audio = (char*)malloc(cap);
    char errbuf[512] = {0};
    int ok = audio ? AiTts(text, audio, cap, errbuf, sizeof(errbuf)) : 0;
    int isWav = ok && audio && strncmp(audio, "WAV:", 4) == 0;
    cJSON* resp = cJSON_CreateObject();
    if (resp) {
        cJSON_AddBoolToObject(resp, "ok", ok ? 1 : 0);
        if (ok) {
            cJSON_AddStringToObject(resp, "audio", isWav ? audio + 4 : audio);
            cJSON_AddStringToObject(resp, "format", isWav ? "wav" : "mp3");
        } else cJSON_AddStringToObject(resp, "message", errbuf[0] ? errbuf : "TTS 失败");
    }
    free(audio);
    cJSON_Delete(root);
    SendJsonTake(cs, ok ? 200 : 503, resp);
}

static void HandleVoiceTurn(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    const char* audio = JStr(root, "audio");
    if (!audio[0]) { cJSON_Delete(root); ReplyMsg(cs, 400, "缺少 audio（WAV base64）"); return; }
    char* tr = (char*)malloc(8192);
    char* rp = (char*)malloc(65536);
    char* au = (char*)malloc(3 * 1024 * 1024);
    char errbuf[512] = {0};
    int ok = (tr && rp && au) ? AiVoiceTurn(audio, tr, 8192, rp, 65536, au, 3 * 1024 * 1024, errbuf, sizeof(errbuf)) : 0;
    int isWav = ok && au && strncmp(au, "WAV:", 4) == 0;
    cJSON* resp = cJSON_CreateObject();
    if (resp) {
        cJSON_AddBoolToObject(resp, "ok", ok ? 1 : 0);
        if (ok) {
            cJSON_AddStringToObject(resp, "text", tr ? tr : "");
            cJSON_AddStringToObject(resp, "reply", rp ? rp : "");
            /* 不返回合成音频：实时语音由全双工负责 */
            cJSON_AddBoolToObject(resp, "tts", 0);
        } else cJSON_AddStringToObject(resp, "message", errbuf[0] ? errbuf : "语音处理失败");
    }
    free(tr); free(rp); free(au);
    cJSON_Delete(root);
    SendJsonTake(cs, ok ? 200 : 503, resp);
}

/* ---- GET /config/ai：向已连接的闻简下发直连 API 配置 ---------------------
 * 闻简只连接本后端即可自动获得 DeepSeek / 豆包（ASR/TTS）/ 视觉服务的
 * 端点与凭据，然后在手机上直连官方 API（不经本机中转）。
 * 必须携带有效 X-Sync-Token（回环也不豁免）；且明文密钥仅对无 Origin 头的
 * 非浏览器客户端（鸿蒙 App）下发，桌面 WebView（Origin: https://app.local）
 * 即使带令牌也只返回掩码与 *_set 标志。 */
static void HandleConfigAi(SOCKET cs, int sensitive) {
    cJSON* r = cJSON_CreateObject();
    if (!r) { ReplyMsg(cs, 500, "内存不足"); return; }
    char v[2048] = {0};
    char ds_key[2048] = {0}, db_token[2048] = {0}, db_apikey[2048] = {0};
    char vis_key[2048] = {0}, face_key[2048] = {0};
    char mask[64] = {0};
    AiGetSecret("ds_key", ds_key, sizeof(ds_key));
    AiGetSecret("doubao_token", db_token, sizeof(db_token));
    AiGetSecret("doubao_api_key", db_apikey, sizeof(db_apikey));
    AiGetSecret("vision_key", vis_key, sizeof(vis_key));
    AiGetSecret("face_key", face_key, sizeof(face_key));

    cJSON_AddBoolToObject(r, "ok", 1);
    cJSON_AddStringToObject(r, "source", "xizhao");
    /* 明文下发仅限：携带有效令牌且无 Origin 头的非浏览器客户端 */
    cJSON_AddBoolToObject(r, "sensitive", sensitive ? 1 : 0);

    MaskSecret(ds_key, mask, sizeof(mask));
    cJSON_AddBoolToObject(r, "ds_key_set", ds_key[0] ? 1 : 0);
    cJSON_AddStringToObject(r, "ds_key_mask", mask);
    cJSON_AddBoolToObject(r, "has_ds_key", ds_key[0] ? 1 : 0);
    MaskSecret(db_token, mask, sizeof(mask));
    cJSON_AddBoolToObject(r, "doubao_token_set", db_token[0] ? 1 : 0);
    cJSON_AddStringToObject(r, "doubao_token_mask", mask);
    cJSON_AddBoolToObject(r, "has_doubao_token", db_token[0] ? 1 : 0);
    MaskSecret(db_apikey, mask, sizeof(mask));
    cJSON_AddBoolToObject(r, "doubao_api_key_set", db_apikey[0] ? 1 : 0);
    cJSON_AddStringToObject(r, "doubao_api_key_mask", mask);
    cJSON_AddBoolToObject(r, "has_doubao_api_key", db_apikey[0] ? 1 : 0);
    MaskSecret(vis_key, mask, sizeof(mask));
    cJSON_AddBoolToObject(r, "vision_key_set", vis_key[0] ? 1 : 0);
    cJSON_AddStringToObject(r, "vision_key_mask", mask);
    cJSON_AddBoolToObject(r, "has_vision_key", vis_key[0] ? 1 : 0);
    MaskSecret(face_key, mask, sizeof(mask));
    cJSON_AddBoolToObject(r, "face_key_set", face_key[0] ? 1 : 0);
    cJSON_AddStringToObject(r, "face_key_mask", mask);
    cJSON_AddBoolToObject(r, "has_face_key", face_key[0] ? 1 : 0);

    cJSON* ds = cJSON_CreateObject();
    if (ds) {
        AiGetSetting("ds_base", v, sizeof(v));
        cJSON_AddStringToObject(ds, "base", v[0] ? v : "https://api.deepseek.com");
        AiGetSetting("ds_model", v, sizeof(v));
        cJSON_AddStringToObject(ds, "model", v[0] ? v : "deepseek-flash");
        cJSON_AddBoolToObject(ds, "key_set", ds_key[0] ? 1 : 0);
        MaskSecret(ds_key, mask, sizeof(mask));
        cJSON_AddStringToObject(ds, "key_mask", mask);
        cJSON_AddStringToObject(ds, "key", sensitive ? ds_key : "");
        cJSON_AddItemToObject(r, "deepseek", ds);
    }

    cJSON* db = cJSON_CreateObject();
    if (db) {
        AiGetSetting("doubao_appid", v, sizeof(v));
        cJSON_AddStringToObject(db, "appid", v);
        cJSON_AddBoolToObject(db, "token_set", db_token[0] ? 1 : 0);
        MaskSecret(db_token, mask, sizeof(mask));
        cJSON_AddStringToObject(db, "token_mask", mask);
        cJSON_AddStringToObject(db, "token", sensitive ? db_token : "");
        cJSON_AddBoolToObject(db, "api_key_set", db_apikey[0] ? 1 : 0);
        MaskSecret(db_apikey, mask, sizeof(mask));
        cJSON_AddStringToObject(db, "api_key_mask", mask);
        cJSON_AddStringToObject(db, "api_key", sensitive ? db_apikey : "");
        AiGetSetting("asr_url", v, sizeof(v));
        cJSON_AddStringToObject(db, "asr_url", v[0] ? v :
            "https://openspeech.bytedance.com/api/v3/auc/bigmodel/recognize/flash");
        AiGetSetting("asr_resource", v, sizeof(v));
        cJSON_AddStringToObject(db, "asr_resource", v[0] ? v : "volc.bigasr.auc_turbo");
        AiGetSetting("tts_url", v, sizeof(v));
        cJSON_AddStringToObject(db, "tts_url", v[0] ? v :
            "https://openspeech.bytedance.com/api/v1/tts");
        AiGetSetting("tts_resource", v, sizeof(v));
        cJSON_AddStringToObject(db, "tts_resource", v[0] ? v : "seed-tts-2.0");
        AiGetSetting("tts_cluster", v, sizeof(v));
        cJSON_AddStringToObject(db, "tts_cluster", v[0] ? v : "volcano_tts");
        AiGetSetting("tts_voice", v, sizeof(v));
        cJSON_AddStringToObject(db, "tts_voice", v[0] ? v : "zh_female_zhixingnvsheng_mars_bigtts");
        AiGetSetting("tts3_voice", v, sizeof(v));
        cJSON_AddStringToObject(db, "tts3_voice", v[0] ? v : "multi_female_wenroushunv_v3_uranus_bigtts");
        AiGetSetting("tts3_model", v, sizeof(v));
        cJSON_AddStringToObject(db, "tts3_model", v[0] ? v : "doubao-seed-tts-3.0");
        AiGetSetting("tts2_voice", v, sizeof(v));
        cJSON_AddStringToObject(db, "tts2_voice", v[0] ? v : "zh_female_wenroushunv_uranus_bigtts");
        cJSON_AddItemToObject(r, "doubao", db);
    }

    /* 长期记忆 / 知识库语义嵌入（OpenAI 兼容 /embeddings，可选；未配置时用本地 BM25 + 本地向量） */
    {
        cJSON* em = cJSON_CreateObject();
        if (em) {
            char emb_key[2048] = {0};
            AiGetSecret("memory_embed_key", emb_key, sizeof(emb_key));
            if (!emb_key[0]) AiGetSecret("embed_key", emb_key, sizeof(emb_key));
            AiGetSetting("memory_embed_base", v, sizeof(v));
            if (!v[0]) AiGetSetting("embed_base", v, sizeof(v));
            cJSON_AddStringToObject(em, "base", v);
            AiGetSetting("memory_embed_model", v, sizeof(v));
            if (!v[0]) AiGetSetting("embed_model", v, sizeof(v));
            cJSON_AddStringToObject(em, "model", v);
            cJSON_AddBoolToObject(em, "key_set", emb_key[0] ? 1 : 0);
            MaskSecret(emb_key, mask, sizeof(mask));
            cJSON_AddStringToObject(em, "key_mask", mask);
            cJSON_AddStringToObject(em, "key", sensitive ? emb_key : "");
            cJSON_AddItemToObject(r, "embed", em);
            if (emb_key[0]) { memset(emb_key, 0, sizeof(emb_key)); }
        }
    }

    cJSON* vi = cJSON_CreateObject();
    if (vi) {
        AiGetSetting("vision_base", v, sizeof(v));
        cJSON_AddStringToObject(vi, "base", v);
        cJSON_AddBoolToObject(vi, "key_set", vis_key[0] ? 1 : 0);
        MaskSecret(vis_key, mask, sizeof(mask));
        cJSON_AddStringToObject(vi, "key_mask", mask);
        cJSON_AddStringToObject(vi, "key", sensitive ? vis_key : "");
        AiGetSetting("vision_model", v, sizeof(v));
        cJSON_AddStringToObject(vi, "model", v);
        cJSON_AddItemToObject(r, "vision", vi);
    }

    cJSON* fc = cJSON_CreateObject();
    if (fc) {
        AiGetSetting("face_base", v, sizeof(v));
        cJSON_AddStringToObject(fc, "base", v);
        cJSON_AddBoolToObject(fc, "key_set", face_key[0] ? 1 : 0);
        MaskSecret(face_key, mask, sizeof(mask));
        cJSON_AddStringToObject(fc, "key_mask", mask);
        cJSON_AddStringToObject(fc, "key", sensitive ? face_key : "");
        cJSON_AddItemToObject(r, "face", fc);
    }
    {
        /* 模型角色路由配置：default 与 chat/vision/extract/summary/embedding 解析结果及覆写 */
        char* rm = AiRoleModelsJson();
        if (rm) {
            cJSON* rj = cJSON_Parse(rm);
            if (rj) cJSON_AddItemToObject(r, "models", rj);
            free(rm);
        }
    }

    SendJsonTake(cs, 200, r);
}

/* POST /config/ai：按角色配置模型（保持向后兼容；不返回明文密钥）
 * 支持 {"roles":{"chat":"...","vision":"..."}} / {"models":{...}} / 顶层角色键 /
 * flat "ai_model_chat" 键 / "default_model"|"ds_model"；空字符串清除角色覆写。 */
static void HandleConfigAiPost(SOCKET cs, const char* body, int blen) {
    cJSON* root = (blen > 0 && body) ? cJSON_ParseWithLength(body, (size_t)blen) : NULL;
    static const char* roles[] = { "chat", "vision", "extract", "summary", "embedding" };
    char updated[512] = "";
    int n = 0;
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        ReplyMsg(cs, 400, "请求体不是有效 JSON 对象");
        return;
    }
    {
        cJSON* rolesObj = cJSON_GetObjectItemCaseSensitive(root, "roles");
        if (!rolesObj || !cJSON_IsObject(rolesObj)) rolesObj = cJSON_GetObjectItemCaseSensitive(root, "models");
        for (int i = 0; i < (int)(sizeof(roles) / sizeof(roles[0])); i++) {
            cJSON* v = NULL;
            char key[64], flat[64];
            if (rolesObj && cJSON_IsObject(rolesObj)) v = cJSON_GetObjectItemCaseSensitive(rolesObj, roles[i]);
            if (!v) v = cJSON_GetObjectItemCaseSensitive(root, roles[i]);
            snprintf(flat, sizeof(flat), "ai_model_%s", roles[i]);
            if (!v) v = cJSON_GetObjectItemCaseSensitive(root, flat);
            if (v && cJSON_IsString(v) && v->valuestring) {
                const char* val = v->valuestring;
                int bad = 0;
                if (strlen(val) > 120) {
                    cJSON_Delete(root);
                    ReplyMsg(cs, 400, "模型名过长（最多 120 字符）");
                    return;
                }
                for (const char* p = val; *p; p++) {
                    if ((unsigned char)*p < 0x20) { bad = 1; break; }
                }
                if (bad) {
                    cJSON_Delete(root);
                    ReplyMsg(cs, 400, "模型名包含非法控制字符");
                    return;
                }
                snprintf(key, sizeof(key), "ai_model_%s", roles[i]);
                if (!AiSetSetting(key, val)) {
                    cJSON_Delete(root);
                    ReplyMsg(cs, 500, "保存模型角色配置失败");
                    return;
                }
                if (updated[0]) strncat(updated, ",", sizeof(updated) - strlen(updated) - 2);
                strncat(updated, roles[i], sizeof(updated) - strlen(updated) - 2);
                n++;
            }
        }
        {
            cJSON* v = cJSON_GetObjectItemCaseSensitive(root, "default_model");
            const char* key = "ds_model";
            if (!v) {
                v = cJSON_GetObjectItemCaseSensitive(root, "ds_model");
            }
            if (!v) {
                v = cJSON_GetObjectItemCaseSensitive(root, "ai_model_default");
                key = "ds_model";
            }
            if (v && cJSON_IsString(v) && v->valuestring && v->valuestring[0]) {
                if (strlen(v->valuestring) > 120) {
                    cJSON_Delete(root);
                    ReplyMsg(cs, 400, "模型名过长（最多 120 字符）");
                    return;
                }
                if (!AiSetSetting(key, v->valuestring)) {
                    cJSON_Delete(root);
                    ReplyMsg(cs, 500, "保存默认模型失败");
                    return;
                }
                if (updated[0]) strncat(updated, ",", sizeof(updated) - strlen(updated) - 2);
                strncat(updated, "default", sizeof(updated) - strlen(updated) - 2);
                n++;
            }
        }
    }
    cJSON_Delete(root);
    if (n == 0) { ReplyMsg(cs, 400, "没有可更新的模型配置"); return; }
    Audit("api", "AI_ROLE_MODELS_UPDATED", "app_settings", "ai_models", updated);
    {
        cJSON* out = cJSON_CreateObject();
        char* rm = AiRoleModelsJson();
        if (!out) { free(rm); ReplyMsg(cs, 500, "内存不足"); return; }
        cJSON_AddBoolToObject(out, "ok", 1);
        cJSON_AddNumberToObject(out, "updated", n);
        cJSON_AddStringToObject(out, "keys", updated);
        if (rm) {
            cJSON* rj = cJSON_Parse(rm);
            if (rj) cJSON_AddItemToObject(out, "models", rj);
            free(rm);
        }
        SendJsonTake(cs, 200, out);
    }
}

/* ---- HTTP 连接处理 ------------------------------------------------------- */

enum {
    R_UNKNOWN = 0,
    R_PING,
    R_CHAT,
    R_EVENTS,
    R_SCENE_ANN,
    R_SCENE_ANN_UPDATE,
    R_SCENE_ANNS,
    R_SCENE_FP_SAVE,
    R_SCENE_FP_LIST,
    R_SCENE_FP_GET,
    R_SCENE_FP_DEL,
    R_SCENE_MATCH_SAVE,
    R_SCENE_MATCH_LIST,
    R_UI_EMIT,
    R_UI_PENDING,
    R_UI_ACK,
    R_ASSIST_CTX,
    R_CASES,
    R_OVERVIEW,
    R_VISION,
    R_DEVICE,
    R_FACE,
    R_VOICE_ASR,
    R_VOICE_TTS,
    R_VOICE_TURN,
    R_ORCH,
    R_TICK,
    R_EVID_ITEM,
    R_EVID_ITEMS,
    R_EVID_DETAIL,
    R_SCENE_MODELS,
    R_SCENE_MODEL_UPLOAD,
    R_SCENE_MODEL_FILE,
    R_SCENE_MODEL_BEGIN,
    R_SCENE_MODEL_CHUNK,
    R_SCENE_MODEL_FINISH,
    R_CONFIG_AI,
    R_MEETING_SYNC,
    R_MEETINGS,
    R_EVIDENCE_LIST,
    R_PROPOSALS,
    R_PROPOSAL_CONFIRM,
    R_KG_GRAPH,
    R_KG_SEARCH,
    R_KG_REBUILD,
    R_KG_FACT,
    R_KG_FACTS,
    R_KG_CONFLICTS,
    R_KG_REVALIDATE,
    R_KG_CONFLICT_RESOLVE,
    R_AGENT_TASKS,
    R_AGENT_SUGGESTIONS,
    R_AGENT_BLACKBOARD,
    R_QC_ALERTS,
    R_QC_REEVAL,
    R_CAPABILITIES,
    R_INTENT_RESOLVE,
    R_AGENT_RUNS,
    R_AGENT_RUN,
    R_AGENT_RUN_CANCEL,
    R_CAPTURE_SAVE,
    R_CAPTURES,
    R_CAPTURE_IMAGE,
    R_AGENT_HEALTH,
    R_AGENT_PATROLS,
    R_AGENT_EVENTS_OFFSET,
    R_PRESENCE_UPDATE,
    R_DEVICES_PRESENCE,
    R_PRESENCE_PUSH,
    R_PRESENCE_PUSH_ACK,
    R_PRESENCE_PUSHES,
    R_PUSH_SEND,
    R_WENJIAN_STEPS,
    R_WENJIAN_SUMMARY,
    R_WENJIAN_STEPS_LINK,
    R_TIME,
    R_CAPTURE_SESSION_CREATE,
    R_CAPTURE_SESSIONS,
    R_CAPTURE_SESSION,
    R_CAPTURE_SESSION_CLOSE,
    R_CAPTURE_TIMELINE,
    R_CAPTURE_TEMPLATES,
    R_CAPTURE_TEMPLATE_SAVE,
    R_CAPTURE_REVIEW,
    R_CAPTURE_REVIEW_CONFIRM,
    R_CAPTURE_SEAL_VERIFY,
    R_CAPTURE_SEAL_CHECKS,
    R_CAPTURE_TASKS,
    R_CAPTURE_TASK_SAVE,
    R_CAPTURE_TASK_STATUS,
    R_CAPTURE_TASK_DELETE,
    R_CAPTURE_DOSSIER,
    R_CAPTURE_EXPORT_PACKAGE,
    R_CAPTURE_PACKAGE_VERIFY,
    R_LINKAGE_ANALYZE,
    R_LINKAGE_SUMMARY,
    R_SYSTEM_INFO,
    R_SYSTEM_HEALTH,
    R_SYSTEM_BACKUP,
    R_SYSTEM_RESTORE,
    R_SYSTEM_BACKUPS,
    R_SYSTEM_AUDIT_REPAIR,
    R_AGENT_CHECKPOINTS,
    R_AGENT_ROLLBACK,
    R_AGENT_TODOS,
    R_AGENT_USAGE,
    R_AGENT_BUDGETS,
    R_AGENT_EVENTS_STREAM,
    R_AGENT_RUN_RESUME,
    R_SYSTEM_TOKEN_ROTATE,
    R_SYSTEM_HMAC,
    R_AUTH_LOGIN,
    R_AUTH_LOGOUT,
    R_AUTH_ME,
    R_AUTH_PASSWORD,
    R_AUTH_USERS,
    R_AUTH_USERS_SAVE,
    R_AUTH_USERS_DELETE,
    R_AUTH_APPROVALS,
    R_AGENT_MEMORY,
    R_AGENT_REFLECT,
    R_AGENT_REFLECTIONS,
    R_AGENT_GUARD_CHECK,
    R_AGENT_GUARD_RULES,
    R_WENJIAN_TIMELINE,
    R_DATA_ACTION,
    R_HOST_ACTION,
    R_TESTIMONY,
    R_NLU_PARSE,
    R_MULTIMODAL,
    R_CLUES_ADD,
    R_CLUES_LIST,
    R_CLUES_CLEAR,
    R_INTERVIEW_OUTLINE,
    R_SEARCH_SMART,
    R_ASK_CASE,
    R_AUDIT_PILOT,
    R_DOCGEN_DRAFT,
    R_TIMELINE_BUILD,
    R_CUSTODY_AUDIT,
    R_QTREE_BUILD,
    R_TRANSCRIPT_ACTION,
    R_FILE_ROUTE,
    R_PATTERN_LINK,
    R_ACTION_SUGGEST,
    R_RECON_REGISTER,
    R_SPACETIME_CHECK,
    R_DEADLINE_WATCH,
    R_EVENTS_INGEST,
    R_BRIEF_GENERATE,
    R_SWARM_DEBATE,
    R_INTERROG_GUARD,
    R_TESTIMONY_CONTRADICT,
    R_EVIDENCE_GAPS,
    R_EDATA_ANALYZE,
    R_CROSSCAM_LINK,
    R_GRAPH_REASON,
    R_MOCKTRIAL_RUN,
    R_SIGN_LANG,
    R_SYNC_CONFLICTS,
    R_SYNC_RESOLVE,
    R_CASEFILE_BUILD,
    R_CASEFILE_AUDIT,
    R_PROACTIVE_SCAN,
    R_PROACTIVE_ACK,
    R_RECON_QA,
    R_MEM_INGEST,
    R_MEM_SEARCH,
    R_AUTOPILOT_PLAN,
    R_AUTOPILOT_RUN,
    R_DOC_CHECK,
    R_SIGLOC_INGEST,
    R_SIGLOC_SCANS,
    R_SIGLOC_ANCHOR,
    R_SIGLOC_ANCHORS,
    R_SIGLOC_FP,
    R_SIGLOC_FPS,
    R_SIGLOC_BARRIER,
    R_SIGLOC_BARRIERS,
    R_SIGLOC_SOLVE,
    R_SIGLOC_ESTS,
    R_SIGLOC_NL,
    R_EQUIP,
    R_ASSIST_TURN,
    R_ASSIST_VOICE_TURN,
    R_ASSIST_CONTEXT,
    R_ASSIST_CONTEXT_REPORT,
    R_ASSIST_PLAN,
    R_ASSIST_PLAN_CONFIRM,
    R_ASSIST_PLAN_UPDATE,
    R_ASSIST_PLAN_CANCEL,
    R_ASSIST_PLAN_RETRY,
    R_ASSIST_PLAN_UNDO,
    R_ASSIST_PLAN_REUSE,
    R_ASSIST_PLANS,
    R_ASSIST_ACTIONS,
    R_ASSIST_SESSIONS,
    R_ASSIST_SESSION_NEW,
    R_ASSIST_SUGGEST,
    R_ASSIST_SUGGEST_DISMISS,
    R_ASSIST_SUGGEST_ACCEPT,
    R_ASSIST_SUGGEST_STATS
};

/* ---- GET /agent/proposals?case_id=&status= ：写操作提案列表 ---- */
static void HandleProposals(SOCKET cs, const char* query) {
    char cbuf[256] = {0};
    char sbuf[64] = {0};
    char* cid = NULL;
    char* js;
    QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf));
    QueryGet(query, "status", sbuf, (int)sizeof(sbuf));
    if (cbuf[0]) {
        DbLock();
        if (g_db) { EnsureTables(); cid = ResolveCase(cbuf); }
        DbUnlock();
    }
    js = AgentProposalsJson(cid ? cid : cbuf, sbuf);
    free(cid);
    if (!js) { ReplyMsg(cs, 500, "读取提案失败"); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

/* ---- POST /agent/proposal/confirm：人工确认/拒绝写操作提案 ---- */
static void HandleProposalConfirm(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    const char* id;
    const char* actor;
    int approve = 0;
    char* js;
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    id = JStr(root, "id");
    if (!id[0]) { ReplyMsg(cs, 400, "缺少提案 id"); cJSON_Delete(root); return; }
    {
        cJSON* a = cJSON_GetObjectItemCaseSensitive(root, "approve");
        if (a) {
            if (cJSON_IsBool(a)) approve = cJSON_IsTrue(a) ? 1 : 0;
            else if (cJSON_IsNumber(a)) approve = a->valuedouble != 0 ? 1 : 0;
            else if (cJSON_IsString(a) && a->valuestring &&
                     (_stricmp(a->valuestring, "true") == 0 || !strcmp(a->valuestring, "1") ||
                      _stricmp(a->valuestring, "yes") == 0 || strcmp(a->valuestring, "批准") == 0)) approve = 1;
        }
    }
    actor = JStr(root, "actor");
    if (!actor[0]) actor = XzCurrentUser();
    js = AgentProposalDecideJson(id, approve, actor[0] ? actor : "admin");
    cJSON_Delete(root);
    if (!js) { ReplyMsg(cs, 500, "提案处理失败"); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

/* 组装单个 Agent 的输入：共享黑板摘要 + 上游 Agent 结论（真实落库内容） */
static void BuildAgentInput(char* dst, int cap, const char* blackboard, const char* upstream, const char* reason) {
    if (!dst || cap <= 0) return;
    dst[0] = 0;
    if (reason && reason[0]) {
        _snprintf(dst, cap, "触发原因：%s\n", reason);
        dst[cap - 1] = 0;
    }
    if (blackboard && blackboard[0]) {
        strncat(dst, "【共享黑板】\n", (size_t)cap - strlen(dst) - 1);
        strncat(dst, blackboard, (size_t)cap - strlen(dst) - 1);
    }
    if (upstream && upstream[0]) {
        strncat(dst, "【上游 Agent 结论】\n", (size_t)cap - strlen(dst) - 1);
        strncat(dst, upstream, (size_t)cap - strlen(dst) - 1);
    }
}

static void TaskUpdateFallback(const char* taskId, int ok, const char* out);
static int PickChainByType(const char* type, const char** out, int max);

/* 对单个案件按链顺序运行 Agent：每个 Agent 的 input 由黑板+上游输出组装，
 * 结果由 RunAgent 写入 agent_tasks/agent_suggestions/agent_blackboard。返回成功数。 */
static int RunChainForCase(const char* cid, const char* type, const char* reason) {
    const char* defs[16];
    int nd = PickChainByType(type, defs, 16);
    char* bb;
    char upstream[2400];
    int okN = 0;
    DbLock();
    EnsureTables();
    AgentEnsureTables();
    bb = AgentBlackboardSummary(cid, 900);
    upstream[0] = 0;
    for (int i = 0; i < nd; i++) {
        char input[4096];
        char taskId[64], at[32], out[4096];
        int ok;
        const char* ps[7];
        char* st;
        BuildAgentInput(input, (int)sizeof(input), bb, upstream, i == 0 ? reason : NULL);
        NewId("task", taskId, sizeof(taskId));
        NowStr(at, sizeof(at));
        ps[0] = taskId; ps[1] = defs[i]; ps[2] = cid; ps[3] = input;
        ps[4] = "QUEUED"; ps[5] = "P2"; ps[6] = at;
        DbRun("INSERT INTO agent_tasks(id,agent_code,case_id,input,status,priority,created_at) VALUES(?,?,?,?,?,?,?)", ps, 7);
        out[0] = 0;
        ok = RunAgent(defs[i], input, cid, taskId, out, (int)sizeof(out));
        /* 校验任务状态已由 RunAgent 正确落库；若未更新则兜底更新 */
        st = Q1("SELECT status FROM agent_tasks WHERE id=?", taskId);
        if (st && strcmp(st, ok ? "SUCCEEDED" : "FAILED") != 0) {
            TaskUpdateFallback(taskId, ok, out);
        }
        free(st);
        if (ok) okN++;
        /* 追加本轮结果摘要供下游 Agent 作为上游输入 */
        if (out[0]) {
            char clip[520];
            ClipText(out, clip, (int)sizeof(clip));
            strncat(upstream, "\n[", sizeof(upstream) - strlen(upstream) - 1);
            strncat(upstream, defs[i], sizeof(upstream) - strlen(upstream) - 1);
            strncat(upstream, "] ", sizeof(upstream) - strlen(upstream) - 1);
            strncat(upstream, clip, sizeof(upstream) - strlen(upstream) - 1);
        }
        if (strlen(upstream) > 1900) {
            size_t ul = strlen(upstream);
            size_t cut = ul - 1800;
            while (cut < ul && ((unsigned char)upstream[cut] & 0xC0) == 0x80) cut++;
            memmove(upstream, upstream + cut, ul - cut + 1);
        }
    }
    free(bb);
    {
        char at[32];
        NowStr(at, sizeof(at));
        DbRun("INSERT OR REPLACE INTO orch_state(case_id,last_at) VALUES(?,?)", (const char*[]){ cid, at }, 2);
    }
    DbUnlock();
    {
        char* kgjs = NULL;
        KgRebuildCase(cid, &kgjs);
        if (kgjs) free(kgjs);
    }
    return okN;
}

static void TaskUpdateFallback(const char* taskId, int ok, const char* out) {
    const char* ps[3];
    if (ok) {
        ps[0] = "SUCCEEDED"; ps[1] = out ? out : ""; ps[2] = taskId;
        DbRun("UPDATE agent_tasks SET status=?, output=? WHERE id=?", ps, 3);
    } else {
        ps[0] = "FAILED"; ps[1] = out ? out : "Agent 执行失败"; ps[2] = taskId;
        DbRun("UPDATE agent_tasks SET status=?, error=? WHERE id=?", ps, 3);
    }
}

/* ---- POST /agent/orchestrate：按案件调度多个 Agent（共享 DB 黑板，同步链式） ---- */
static void HandleOrchestrate(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    const char* case_in = JStr(root, "case_id");
    DbLock();
    EnsureTables();
    char* cid = ResolveCase(case_in ? case_in : "");
    DbUnlock();
    if (!cid) { ReplyMsg(cs, 400, "案件不存在"); cJSON_Delete(root); return; }

    char codes[32][24];
    int nc = 0;
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(root, "agents");
    if (arr && cJSON_IsArray(arr)) {
        cJSON* it = NULL;
        cJSON_ArrayForEach(it, arr) {
            if (cJSON_IsString(it) && it->valuestring && nc < 32) {
                _snprintf(codes[nc], sizeof(codes[nc]), "%s", it->valuestring);
                nc++;
            }
        }
    }
    if (nc == 0) {
        const char* prof = JStr(root, "profile");
        int jz = (prof && (strstr(prof, "jingzhen") || strstr(prof, "经侦") || strstr(prof, "economic"))) ? 1 : 0;
        int xz = (prof && (strstr(prof, "xingzhen") || strstr(prof, "刑侦") || strstr(prof, "criminal"))) ? 1 : 0;
        int mode = 2; /* 0=经侦 1=刑侦 2=整合全流程 */
        if (jz && !xz) mode = 0;
        else if (xz && !jz) mode = 1;
        if (mode == 0) {
            const char* d[] = { "intake", "filing", "finance", "evidence", "document", "dossier", "property", "supervision" };
            for (int i = 0; i < 8 && nc < 32; i++) { _snprintf(codes[nc], sizeof(codes[nc]), "%s", d[i]); nc++; }
        } else if (mode == 1) {
            const char* d[] = { "intake", "filing", "intelligence", "interrogation", "evidence", "deadline", "document", "dossier", "supervision" };
            for (int i = 0; i < 9 && nc < 32; i++) { _snprintf(codes[nc], sizeof(codes[nc]), "%s", d[i]); nc++; }
        } else {
            const char* d[] = { "intake", "filing", "intelligence", "finance", "interrogation", "evidence", "document", "dossier", "property", "supervision" };
            for (int i = 0; i < 10 && nc < 32; i++) { _snprintf(codes[nc], sizeof(codes[nc]), "%s", d[i]); nc++; }
        }
    }

    DbLock();
    EnsureTables();
    AgentEnsureTables();
    cJSON* results = cJSON_CreateArray();
    int executed = 0;
    char* bb = AgentBlackboardSummary(cid, 900);
    char upstream[2400];
    upstream[0] = 0;
    for (int i = 0; i < nc; i++) {
        char taskId[64], at[32], input[4096], out[4096];
        int ok;
        BuildAgentInput(input, (int)sizeof(input), bb, upstream, NULL);
        NewId("task", taskId, sizeof(taskId));
        NowStr(at, sizeof(at));
        {
            const char* ps[7] = { taskId, codes[i], cid, input, "QUEUED", "P1", at };
            DbRun("INSERT INTO agent_tasks(id,agent_code,case_id,input,status,priority,created_at) VALUES(?,?,?,?,?,?,?)", ps, 7);
        }
        out[0] = 0;
        ok = RunAgent(codes[i], input, cid, taskId, out, sizeof(out));
        {
            char* st = Q1("SELECT status FROM agent_tasks WHERE id=?", taskId);
            if (st && strcmp(st, ok ? "SUCCEEDED" : "FAILED") != 0) TaskUpdateFallback(taskId, ok, out);
            free(st);
        }
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "agent", codes[i]);
        cJSON_AddBoolToObject(item, "ok", ok ? 1 : 0);
        cJSON_AddStringToObject(item, "status", ok ? "SUCCEEDED" : "FAILED");
        cJSON_AddStringToObject(item, "output", out);
        cJSON_AddItemToArray(results, item);
        if (ok) executed++;
        if (out[0]) {
            char clip[520];
            ClipText(out, clip, (int)sizeof(clip));
            strncat(upstream, "\n[", sizeof(upstream) - strlen(upstream) - 1);
            strncat(upstream, codes[i], sizeof(upstream) - strlen(upstream) - 1);
            strncat(upstream, "] ", sizeof(upstream) - strlen(upstream) - 1);
            strncat(upstream, clip, sizeof(upstream) - strlen(upstream) - 1);
            if (strlen(upstream) > 1900) {
                size_t ul = strlen(upstream);
                size_t cut = ul - 1800;
                while (cut < ul && ((unsigned char)upstream[cut] & 0xC0) == 0x80) cut++;
                memmove(upstream, upstream + cut, ul - cut + 1);
            }
        }
    }
    {
        char at[32];
        NowStr(at, sizeof(at));
        DbRun("INSERT OR REPLACE INTO orch_state(case_id,last_at) VALUES(?,?)", (const char*[]){ cid, at }, 2);
    }
    free(bb);
    DbUnlock();
    {
        char* kgjs = NULL;
        KgRebuildCase(cid, &kgjs);
        if (kgjs) free(kgjs);
    }

    cJSON* resp = cJSON_CreateObject();
    cJSON_AddStringToObject(resp, "case_id", cid);
    cJSON_AddNumberToObject(resp, "executed", executed);
    cJSON_AddNumberToObject(resp, "requested", nc);
    cJSON_AddItemToObject(resp, "results", results);
    SendJsonTake(cs, 200, resp);
    free(cid);
    cJSON_Delete(root);
}

/* 按案件类型选择 Agent 链：
 *   含 经济/ECON/FRAUD/集资/传销/合同      -> 经侦链（8）
 *   否则含 刑/盗/THEFT/伤/HOMICIDE/命案     -> 刑侦链（9）
 *   否则                                    -> 整合链（10）
 * 返回链长；out 依次写入 Agent code 指针。 */
static int PickChainByType(const char* type, const char** out, int max) {
    static const char* econ[] = {
        "intake", "filing", "finance", "evidence",
        "document", "dossier", "property", "supervision"
    };
    static const char* crim[] = {
        "intake", "filing", "intelligence", "interrogation", "evidence",
        "deadline", "document", "dossier", "supervision"
    };
    static const char* full[] = {
        "intake", "filing", "intelligence", "finance", "interrogation",
        "evidence", "document", "dossier", "property", "supervision"
    };
    char low[256];
    int i = 0;
    if (type) {
        for (; type[i] && i < (int)sizeof(low) - 1; i++) {
            char c = type[i];
            if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
            low[i] = c;
        }
    }
    low[i] = 0;

    int isEcon = (strstr(low, "经济") || strstr(low, "econ") || strstr(low, "fraud") ||
                  strstr(low, "集资") || strstr(low, "传销") || strstr(low, "合同")) ? 1 : 0;
    int isCrim = (strstr(low, "刑") || strstr(low, "盗") || strstr(low, "theft") ||
                  strstr(low, "伤") || strstr(low, "homicide") || strstr(low, "命案")) ? 1 : 0;

    const char** src;
    int n;
    if (isEcon) { src = econ; n = 8; }
    else if (isCrim) { src = crim; n = 9; }
    else { src = full; n = 10; }

    if (n > max) n = max;
    for (int k = 0; k < n; k++) out[k] = src[k];
    return n;
}

/* 事件驱动：对指定案件立即执行一次真实自动编排（带 case_id 与真实触发原因/黑板输入）。
 * 返回 1 表示已执行（至少一个 Agent 成功落库），0 表示案件不存在或全部失败。 */
int AgentApiAutoOrchestrateCase(const char* case_in, const char* reason) {
    char* cid = NULL;
    char type[256] = "";
    int agents;
    if (!case_in || !case_in[0] || !g_db) return 0;
    DbLock();
    EnsureTables();
    cid = ResolveCase(case_in);
    if (cid) {
        char* t = Q1("SELECT COALESCE(type,'') FROM cases WHERE id=?", cid);
        if (t) { ClipText(t, type, (int)sizeof(type)); free(t); }
    }
    DbUnlock();
    if (!cid) return 0;
    agents = RunChainForCase(cid, type, (reason && reason[0]) ? reason : "事件触发自动编排");
    free(cid);
    return agents > 0 ? 1 : 0;
}

/* 自动编排：扫描近期有变动（新标注/新入库文件/新会议）且有证据的案件，主动跑一遍相关 Agent。
   按案件 type 自动选择经侦/刑侦/整合链。返回处理的案件数；无变动返回 0。 */
int AgentApiAutoOrchestrate(void) {
    int doneC = 0;
    char ids[5][128];
    char types[5][256];
    int n = 0;
    if (!AgentApiRunning()) return 0;
    DbLock();
    EnsureTables();
    DbRun("CREATE TABLE IF NOT EXISTS orch_state(case_id TEXT PRIMARY KEY,last_at TEXT)", NULL, 0);
    DbRun("DELETE FROM orch_state WHERE case_id NOT IN (SELECT id FROM cases)", NULL, 0);
    sqlite3_stmt* st = NULL;
    const char* sql =
        "SELECT c.id, COALESCE(c.type,'') FROM cases c LEFT JOIN orch_state o ON o.case_id=c.id "
        "WHERE EXISTS(SELECT 1 FROM evidence WHERE case_id=c.id) AND ("
        " o.last_at IS NULL "
        " OR (SELECT MAX(created_at) FROM scene_annotations WHERE case_id=c.id) > o.last_at "
        " OR (SELECT MAX(created_at) FROM ingested_files WHERE case_id=c.id) > o.last_at"
        " OR (SELECT MAX(created_at) FROM meetings WHERE case_id=c.id) > o.last_at) "
        "LIMIT 5";
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        while (S.step(st) == SQLITE_ROW && n < 5) {
            const char* c = (const char*)S.column_text(st, 0);
            const char* t = (const char*)S.column_text(st, 1);
            if (c && c[0]) {
                ClipText(c, ids[n], (int)sizeof(ids[n]));
                ClipText(t ? t : "", types[n], (int)sizeof(types[n]));
                n++;
            }
        }
        S.finalize(st);
    }
    DbUnlock();
    for (int k = 0; k < n; k++) {
        int okN = RunChainForCase(ids[k], types[k], "数据变动自动编排（新证据/标注/入库/会议）");
        if (okN > 0) doneC++;
    }
    return doneC;
}

/* ===================== 主动蜂群后台调度 / DAG / 巡检（第一阶段） ===================== */

#define DAG_MAX_STEPS                 32
#define AGENT_CIRCUIT_FAILS           3
#define AGENT_CIRCUIT_MINUTES         10
#define AGENT_DAILY_BUDGET_DEFAULT    200
#define PATROL_DEDUPE_HOURS           12

static int EnvIntDef(const char* name, int def) {
    char buf[64];
    DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));
    if (n > 0 && n < (DWORD)sizeof(buf)) return atoi(buf);
    return def;
}

static int DagStepDelayMs(void) {
    static int v = -1;
    if (v < 0) { v = EnvIntDef("XIZHAO_DAG_STEP_DELAY_MS", 0); if (v < 0) v = 0; }
    return v;
}

static int DailyBudgetLimit(void) {
    int v = EnvIntDef("XIZHAO_AGENT_DAILY_BUDGET", AGENT_DAILY_BUDGET_DEFAULT);
    if (v <= 0) v = AGENT_DAILY_BUDGET_DEFAULT;
    return v;
}

static void NowPlusMs(int ms, char* out, int cap) {
    time_t t;
    struct tm tmv;
    if (ms < 0) ms = 0;
    t = time(NULL) + (time_t)((ms + 999) / 1000);
    localtime_s(&tmv, &t);
    strftime(out, (size_t)cap, "%Y-%m-%d %H:%M:%S", &tmv);
}

static void TodayLocal(char* out, int cap) {
    time_t t = time(NULL);
    struct tm tmv;
    localtime_s(&tmv, &t);
    strftime(out, (size_t)cap, "%Y-%m-%d", &tmv);
}

/* ---- 熔断 / 预算 ---------------------------------------------------------- */

static void HealthRecord(const char* code, int ok, const char* err) {
    char at[32];
    char er[300];
    if (!code || !code[0] || !g_db) return;
    NowStr(at, sizeof(at));
    ClipText(err ? err : "", er, (int)sizeof(er));
    DbLock();
    EnsureTables();
    if (ok) {
        const char* ps[2] = { code, at };
        DbRun("INSERT INTO agent_health(agent_code,fails,open_until,last_error,updated_at) "
              "VALUES(?,0,'','',?) ON CONFLICT(agent_code) DO UPDATE SET "
              "fails=0,open_until='',last_error='',updated_at=excluded.updated_at", ps, 2);
    } else {
        int fails = DbInt("SELECT COALESCE(fails,0) FROM agent_health WHERE agent_code=?",
                          (const char*[]){ code }, 1) + 1;
        char open_until[32] = "";
        if (fails >= AGENT_CIRCUIT_FAILS) {
            char* o = DbScalar("SELECT datetime('now','localtime','+10 minutes')", NULL, 0);
            if (o) { CopyS(open_until, (int)sizeof(open_until), o); free(o); }
        }
        const char* ps[5] = { code, fails > 9999 ? "9999" : "", open_until, er, at };
        char fb[16];
        _snprintf(fb, sizeof(fb), "%d", fails);
        fb[sizeof(fb) - 1] = 0;
        ps[1] = fb;
        DbRun("INSERT INTO agent_health(agent_code,fails,open_until,last_error,updated_at) "
              "VALUES(?,?,?,?,?) ON CONFLICT(agent_code) DO UPDATE SET "
              "fails=excluded.fails,open_until=excluded.open_until,last_error=excluded.last_error,updated_at=excluded.updated_at",
              ps, 5);
    }
    DbUnlock();
}

/* 步骤准入：检查熔断与单案每日预算；通过时预算 +1。允许返回 1。 */
static int StepAdmission(const char* cid, const char* code, char* reason, int cap) {
    int allow = 0;
    if (reason && cap > 0) reason[0] = 0;
    DbLock();
    EnsureTables();
    {
        char* open = DbScalar("SELECT COALESCE(open_until,'') FROM agent_health WHERE agent_code=?",
                              (const char*[]){ code }, 1);
        char* now = DbScalar("SELECT datetime('now','localtime')", NULL, 0);
        if (open && open[0] && now && strcmp(open, now) > 0) {
            _snprintf(reason, (size_t)cap, "circuit_open_until:%s", open);
        } else {
            char win[16];
            TodayLocal(win, (int)sizeof(win));
            const char* qps[3] = { cid, code, win };
            int used = DbInt("SELECT COALESCE(used,0) FROM agent_budget WHERE case_id=? AND agent_code=? AND window=?", qps, 3);
            int limit = DailyBudgetLimit();
            if (used >= limit) {
                _snprintf(reason, (size_t)cap, "budget_exceeded:%d/%d@%s", used, limit, win);
            } else {
                const char* ups[3] = { cid, code, win };
                DbRun("INSERT INTO agent_budget(case_id,agent_code,window,used) VALUES(?,?,?,1) "
                      "ON CONFLICT(case_id,agent_code,window) DO UPDATE SET used=COALESCE(agent_budget.used,0)+1",
                      ups, 3);
                allow = 1;
            }
        }
        free(open);
        free(now);
    }
    DbUnlock();
    return allow;
}

/* ---- 步骤记录 ------------------------------------------------------------ */

static void StepMarkRunning(const char* run_id, const char* step_key, const char* code,
                            const char* input, const char* at) {
    char inSum[240], chk[64];
    ClipText(input ? input : "", inSum, (int)sizeof(inSum));
    ClipText("started", chk, (int)sizeof(chk));
    const char* ps[7] = { run_id, step_key, code, chk, inSum, at, "" };
    DbRun("INSERT INTO agent_run_steps(run_id,step_key,agent_code,status,attempt,checkpoint,"
          "input_summary,output_summary,error,started_at,finished_at) VALUES(?,?,?,'running',1,?,?,'','',?,?) "
          "ON CONFLICT(run_id,step_key) DO UPDATE SET agent_code=excluded.agent_code,status='running',"
          "attempt=COALESCE(agent_run_steps.attempt,1)+1,checkpoint=excluded.checkpoint,"
          "input_summary=excluded.input_summary,output_summary='',error='',"
          "started_at=excluded.started_at,finished_at=''",
          ps, 7);
}

static void StepFinish(const char* run_id, const char* step_key, const char* status,
                       const char* checkpoint, const char* output, const char* error, const char* at) {
    char oSum[420], eSum[300], chk[120];
    ClipText(output ? output : "", oSum, (int)sizeof(oSum));
    ClipText(error ? error : "", eSum, (int)sizeof(eSum));
    ClipText(checkpoint ? checkpoint : "", chk, (int)sizeof(chk));
    const char* ps[7] = { status, chk, oSum, eSum, at, run_id, step_key };
    DbRun("UPDATE agent_run_steps SET status=?, checkpoint=?, output_summary=?, error=?, finished_at=? "
          "WHERE run_id=? AND step_key=?", ps, 7);
}

static void StepMarkSkipped(const char* run_id, const char* step_key, const char* code,
                            const char* reason, const char* at) {
    const char* ps[6] = { run_id, step_key, code, reason ? reason : "skipped", at, at };
    DbRun("INSERT OR REPLACE INTO agent_run_steps(run_id,step_key,agent_code,status,attempt,checkpoint,"
          "input_summary,output_summary,error,started_at,finished_at) VALUES(?,?,?,'skipped',1,'skipped','','',?,?,?)",
          ps, 6);
}

/* ---- DAG 执行 ------------------------------------------------------------ */

typedef struct {
    const char* run_id;
    const char* case_id;
    const char* agent_code;
    char task_id[64];
    char input[4096];
    char out[4096];
    int ok;
} DagStepJob;

static DWORD WINAPI DagStepWorkerProc(LPVOID param) {
    DagStepJob* j = (DagStepJob*)param;
    if (!j) return 0;
    j->out[0] = 0;
    j->ok = RunAgent(j->agent_code, j->input, j->case_id, j->task_id, j->out, (int)sizeof(j->out));
    return 0;
}

static int IsPerceptionAgent(const char* code) {
    static const char* names[] = {
        "intake", "filing", "scene", "portrait", "video", "reconstruction", "evidence", "cyber"
    };
    if (!code) return 0;
    for (int i = 0; i < (int)(sizeof(names) / sizeof(names[0])); i++) {
        if (_stricmp(code, names[i]) == 0) return 1;
    }
    return 0;
}

/* 返回 1 表示应停止（主线程需判断 *timedOut 区分取消/超时/清理） */
static int RunControlStop(const char* run_id, const char* deadline_at, int* timedOut) {
    int stop = 0, to = 0;
    if (timedOut) *timedOut = 0;
    DbLock();
    {
        char* st = DbScalar("SELECT COALESCE(status,'') FROM agent_runs WHERE run_id=?",
                            (const char*[]){ run_id }, 1);
        if (!st || strcmp(st, "running") != 0) stop = 1;
        free(st);
    }
    if (deadline_at && deadline_at[0]) {
        char* now = DbScalar("SELECT datetime('now','localtime')", NULL, 0);
        if (now && strcmp(now, deadline_at) > 0) { stop = 1; to = 1; }
        free(now);
    }
    DbUnlock();
    if (timedOut) *timedOut = to;
    return stop;
}

static int StepDelayCancellable(const char* run_id, int ms) {
    ULONGLONG end;
    if (ms <= 0) return 0;
    end = GetTickCount64() + (ULONGLONG)ms;
    while (GetTickCount64() < end) {
        if (g_stop) return 1;
        Sleep(50);
        if (RunControlStop(run_id, "", NULL)) return 1;
    }
    return 0;
}

static void AppendUpstream(char* upstream, int cap, const char* code, const char* out) {
    char clip[520];
    if (!upstream || cap <= 0 || !out || !out[0]) return;
    ClipText(out, clip, (int)sizeof(clip));
    strncat(upstream, "\n[", (size_t)cap - strlen(upstream) - 1);
    strncat(upstream, code ? code : "", (size_t)cap - strlen(upstream) - 1);
    strncat(upstream, "] ", (size_t)cap - strlen(upstream) - 1);
    strncat(upstream, clip, (size_t)cap - strlen(upstream) - 1);
    if (strlen(upstream) > 1900) {
        size_t ul = strlen(upstream);
        size_t cut = ul - 1800;
        while (cut < ul && ((unsigned char)upstream[cut] & 0xC0) == 0x80) cut++;
        memmove(upstream, upstream + cut, ul - cut + 1);
    }
}

static cJSON* BuildRunJsonLocked(const char* run_id) {
    cJSON* o = cJSON_CreateObject();
    sqlite3_stmt* st = NULL;
    if (!o) return NULL;
    if (S.prepare_v2(g_db,
            "SELECT run_id,COALESCE(case_id,''),COALESCE(trigger,''),COALESCE(trigger_key,''),"
            "COALESCE(status,''),COALESCE(budget_ms,0),COALESCE(deadline_at,''),COALESCE(error,''),"
            "COALESCE(created_at,''),COALESCE(started_at,''),COALESCE(finished_at,''),"
            "COALESCE(agent_codes,''),COALESCE(reason,'') FROM agent_runs WHERE run_id=?",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, run_id ? run_id : "", -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            cJSON_AddStringToObject(o, "run_id", Txt(st, 0));
            cJSON_AddStringToObject(o, "case_id", Txt(st, 1));
            cJSON_AddStringToObject(o, "trigger", Txt(st, 2));
            cJSON_AddStringToObject(o, "trigger_key", Txt(st, 3));
            cJSON_AddStringToObject(o, "status", Txt(st, 4));
            cJSON_AddNumberToObject(o, "budget_ms", (double)S.column_int(st, 5));
            cJSON_AddStringToObject(o, "deadline_at", Txt(st, 6));
            cJSON_AddStringToObject(o, "error", Txt(st, 7));
            cJSON_AddStringToObject(o, "created_at", Txt(st, 8));
            cJSON_AddStringToObject(o, "started_at", Txt(st, 9));
            cJSON_AddStringToObject(o, "finished_at", Txt(st, 10));
            cJSON_AddStringToObject(o, "agent_codes", Txt(st, 11));
            cJSON_AddStringToObject(o, "reason", Txt(st, 12));
        }
        S.finalize(st);
    }
    {
        cJSON* steps = cJSON_CreateArray();
        sqlite3_stmt* ss = NULL;
        if (steps && S.prepare_v2(g_db,
                "SELECT step_key,COALESCE(agent_code,''),COALESCE(status,''),COALESCE(attempt,1),"
                "COALESCE(checkpoint,''),COALESCE(input_summary,''),COALESCE(output_summary,''),"
                "COALESCE(error,''),COALESCE(started_at,''),COALESCE(finished_at,'') "
                "FROM agent_run_steps WHERE run_id=? ORDER BY step_key LIMIT 64",
                -1, &ss, NULL) == SQLITE_OK) {
            S.bind_text(ss, 1, run_id ? run_id : "", -1, SQLITE_TRANSIENT);
            while (S.step(ss) == SQLITE_ROW) {
                cJSON* so = cJSON_CreateObject();
                if (!so) continue;
                cJSON_AddStringToObject(so, "step_key", Txt(ss, 0));
                cJSON_AddStringToObject(so, "agent_code", Txt(ss, 1));
                cJSON_AddStringToObject(so, "status", Txt(ss, 2));
                cJSON_AddNumberToObject(so, "attempt", (double)S.column_int(ss, 3));
                cJSON_AddStringToObject(so, "checkpoint", Txt(ss, 4));
                cJSON_AddStringToObject(so, "input_summary", Txt(ss, 5));
                cJSON_AddStringToObject(so, "output_summary", Txt(ss, 6));
                cJSON_AddStringToObject(so, "error", Txt(ss, 7));
                cJSON_AddStringToObject(so, "started_at", Txt(ss, 8));
                cJSON_AddStringToObject(so, "finished_at", Txt(ss, 9));
                cJSON_AddItemToArray(steps, so);
            }
            S.finalize(ss);
        }
        if (steps) cJSON_AddItemToObject(o, "steps", steps);
    }
    return o;
}

/* 执行一个已 claim 为 running 的 DAG run（每步短锁；不持 DbLock 跨越 RunAgent） */
static void ExecuteDagRun(const char* run_id, const char* cid, char codes[][32], int nc,
                          const char* reason, const char* deadline_at, int resume) {
    int okN = 0, failN = 0, skipN = 0;
    int timedout = 0, stopped = 0;
    char stageUpstream[2400];
    char firstErr[300] = "";
    stageUpstream[0] = 0;

    for (int stage = 0; stage < 2 && !stopped; stage++) {
        int idxs[DAG_MAX_STEPS];
        int n = 0;
        for (int i = 0; i < nc && i < DAG_MAX_STEPS; i++) {
            int perc = IsPerceptionAgent(codes[i]);
            if ((stage == 0 && perc) || (stage == 1 && !perc)) idxs[n++] = i;
        }
        int p = 0;
        while (p < n && !stopped) {
            int to = 0;
            if (RunControlStop(run_id, deadline_at, &to)) { stopped = 1; if (to) timedout = 1; break; }
            {
                DagStepJob jobs[2];
                char stepKeys[2][96];
                int jn = 0;
                char* bb = NULL;

                while (jn < 2 && p < n) {
                    int ci = idxs[p++];
                    char admit[200];
                    char sk[96];
                    _snprintf(sk, sizeof(sk), "s%02d_%s", ci + 1, codes[ci]);
                    sk[sizeof(sk) - 1] = 0;
                    if (resume) {
                        /* 断点恢复：已完成 step 直接沿用其检查点产物，不重复执行 */
                        char* pst = DbScalar("SELECT COALESCE(status,'') FROM agent_run_steps WHERE run_id=? AND step_key=?",
                                             (const char*[]){ run_id, sk }, 2);
                        int wasDone = (pst && strcmp(pst, "done") == 0);
                        free(pst);
                        if (wasDone) {
                            char* pout = DbScalar("SELECT COALESCE(output_summary,'') FROM agent_run_steps WHERE run_id=? AND step_key=?",
                                                  (const char*[]){ run_id, sk }, 2);
                            okN++;
                            if (pout && pout[0])
                                AppendUpstream(stageUpstream, (int)sizeof(stageUpstream), codes[ci], pout);
                            free(pout);
                            continue;
                        }
                    }
                    if (!StepAdmission(cid, codes[ci], admit, (int)sizeof(admit))) {
                        char at[32];
                        NowStr(at, sizeof(at));
                        DbLock();
                        StepMarkSkipped(run_id, sk, codes[ci], admit, at);
                        DbUnlock();
                        skipN++;
                        if (!firstErr[0]) CopyS(firstErr, (int)sizeof(firstErr), admit);
                        Audit("orchestrator", "AGENT_STEP_SKIPPED", "agent_run", run_id, admit);
                        continue;
                    }
                    if (!bb) bb = AgentBlackboardSummary(cid, 900);
                    {
                        DagStepJob* j = &jobs[jn];
                        memset(j, 0, sizeof(*j));
                        j->run_id = run_id;
                        j->case_id = cid;
                        j->agent_code = codes[ci];
                        NewId("task", j->task_id, (int)sizeof(j->task_id));
                        BuildAgentInput(j->input, (int)sizeof(j->input), bb ? bb : "", stageUpstream, reason);
                        _snprintf(stepKeys[jn], sizeof(stepKeys[jn]), "s%02d_%s", ci + 1, codes[ci]);
                        stepKeys[jn][sizeof(stepKeys[jn]) - 1] = 0;
                        {
                            char at[32];
                            NowStr(at, sizeof(at));
                            DbLock();
                            StepMarkRunning(run_id, stepKeys[jn], codes[ci], j->input, at);
                            DbUnlock();
                        }
                        jn++;
                    }
                }
                if (bb) free(bb);
                if (jn == 0) continue;

                {
                    HANDLE hs[2] = { NULL, NULL };
                    for (int k = 0; k < jn; k++) {
                        hs[k] = CreateThread(NULL, 0, DagStepWorkerProc, &jobs[k], 0, NULL);
                        if (!hs[k]) {
                            jobs[k].out[0] = 0;
                            jobs[k].ok = RunAgent(jobs[k].agent_code, jobs[k].input, jobs[k].case_id,
                                                  jobs[k].task_id, jobs[k].out, (int)sizeof(jobs[k].out));
                        }
                    }
                    for (int k = 0; k < jn; k++) {
                        if (hs[k]) { WaitForSingleObject(hs[k], INFINITE); CloseHandle(hs[k]); }
                    }
                    for (int k = 0; k < jn; k++) {
                        char at[32];
                        NowStr(at, sizeof(at));
                        DbLock();
                        if (jobs[k].ok) {
                            StepFinish(run_id, stepKeys[k], "done", "completed", jobs[k].out, "", at);
                        } else {
                            StepFinish(run_id, stepKeys[k], "failed", "failed",
                                       jobs[k].out, jobs[k].out[0] ? jobs[k].out : "Agent 执行失败", at);
                        }
                        DbUnlock();
                        if (jobs[k].ok) okN++;
                        else {
                            failN++;
                            if (!firstErr[0])
                                CopyS(firstErr, (int)sizeof(firstErr), jobs[k].out[0] ? jobs[k].out : "Agent 执行失败");
                        }
                        HealthRecord(jobs[k].agent_code, jobs[k].ok, jobs[k].out);
                        if (jobs[k].out[0]) AppendUpstream(stageUpstream, (int)sizeof(stageUpstream),
                                                           jobs[k].agent_code, jobs[k].out);
                    }
                }
                if (StepDelayCancellable(run_id, DagStepDelayMs())) { stopped = 1; break; }
            }
        }
        if (stopped) break;
    }

    /* 收尾：只更新仍为 running 的状态，避免覆盖取消/清理结果 */
    {
        char at[32];
        int wasCanceled = 0;
        char finalStatus[24] = "";
        char errbuf[340] = "";
        cJSON* detail = cJSON_CreateObject();
        NowStr(at, sizeof(at));
        DbLock();
        {
            char* cur = DbScalar("SELECT COALESCE(status,'') FROM agent_runs WHERE run_id=?",
                                 (const char*[]){ run_id }, 1);
            if (cur && strcmp(cur, "running") == 0) {
                const char* ns;
                if (timedout) {
                    ns = "failed";
                    CopyS(errbuf, (int)sizeof(errbuf), "deadline exceeded");
                } else if (stopped) {
                    ns = "canceled";
                    CopyS(errbuf, (int)sizeof(errbuf), "canceled");
                } else if (okN == 0) {
                    ns = "failed";
                    if (skipN > 0 && failN == 0)
                        CopyS(errbuf, (int)sizeof(errbuf), "all steps skipped (budget/circuit)");
                    else
                        CopyS(errbuf, (int)sizeof(errbuf), firstErr[0] ? firstErr : "all steps failed");
                } else {
                    ns = "done";
                }
                {
                    const char* ps[4] = { ns, errbuf, at, run_id };
                    DbRun("UPDATE agent_runs SET status=?, error=?, finished_at=? WHERE run_id=?", ps, 4);
                }
                CopyS(finalStatus, (int)sizeof(finalStatus), ns);
                if (strcmp(ns, "done") == 0) {
                    const char* ops[2] = { cid, at };
                    DbRun("INSERT OR REPLACE INTO orch_state(case_id,last_at) VALUES(?,?)", ops, 2);
                }
            } else if (cur && strcmp(cur, "canceled") == 0) {
                wasCanceled = 1;
                CopyS(finalStatus, (int)sizeof(finalStatus), "canceled");
            } else if (cur && cur[0]) {
                CopyS(finalStatus, (int)sizeof(finalStatus), cur);
            }
            free(cur);
        }
        DbUnlock();
        cJSON_AddNumberToObject(detail, "ok_steps", okN);
        cJSON_AddNumberToObject(detail, "failed_steps", failN);
        cJSON_AddNumberToObject(detail, "skipped_steps", skipN);
        cJSON_AddStringToObject(detail, "status", finalStatus);
        cJSON_AddBoolToObject(detail, "canceled", wasCanceled);
        cJSON_AddBoolToObject(detail, "timed_out", timedout);
        {
            char* dj = cJSON_PrintUnformatted(detail);
            Audit("orchestrator", "DAG_RUN_FINISHED", "agent_run", run_id, dj ? dj : finalStatus);
            free(dj);
        }
        cJSON_Delete(detail);
    }
}

static int ParseCodesCsv(const char* csv, char codes[][32], int max) {
    int n = 0;
    const char* p = csv ? csv : "";
    while (*p && n < max) {
        const char* c = strchr(p, ',');
        int len = c ? (int)(c - p) : (int)strlen(p);
        if (len > 31) len = 31;
        while (len > 0 && (*p == ' ' || *p == '\t')) { p++; len--; }
        if (len > 0) {
            memcpy(codes[n], p, (size_t)len);
            codes[n][len] = 0;
            while (len > 0 && (codes[n][len - 1] == ' ' || codes[n][len - 1] == '\t')) codes[n][--len] = 0;
            if (len > 0) n++;
        }
        if (!c) break;
        p = c + 1;
    }
    return n;
}

/* 后台队列处理：对 queued runs，按案件串行 claim 并执行 */
static void ProcessQueuedRuns(void) {
    char ids[5][80];
    int n = 0;
    if (!g_db || !g_locks_ready) return;
    DbLock();
    EnsureTables();
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT run_id FROM agent_runs WHERE status='queued' ORDER BY created_at, rowid LIMIT 5",
                         -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW && n < 5) {
                const char* id = Txt(st, 0);
                if (id && id[0]) { ClipText(id, ids[n], (int)sizeof(ids[n])); n++; }
            }
            S.finalize(st);
        }
    }
    DbUnlock();

    for (int k = 0; k < n && !g_stop; k++) {
        int claim = 0;
        char cid[160] = "", codes_csv[1024] = "", reason[300] = "", deadline[32] = "";
        int budget_ms = 120000;
        EnterCriticalSection(&g_dag_lock);
        DbLock();
        {
            char* stt = DbScalar("SELECT COALESCE(status,'') FROM agent_runs WHERE run_id=?",
                                 (const char*[]){ ids[k] }, 1);
            if (stt && strcmp(stt, "queued") == 0) {
                char* c1 = DbScalar("SELECT COALESCE(case_id,'') FROM agent_runs WHERE run_id=?",
                                    (const char*[]){ ids[k] }, 1);
                char* c2 = DbScalar("SELECT COALESCE(agent_codes,'') FROM agent_runs WHERE run_id=?",
                                    (const char*[]){ ids[k] }, 1);
                char* c3 = DbScalar("SELECT COALESCE(reason,'') FROM agent_runs WHERE run_id=?",
                                    (const char*[]){ ids[k] }, 1);
                int bm = DbInt("SELECT COALESCE(budget_ms,120000) FROM agent_runs WHERE run_id=?",
                               (const char*[]){ ids[k] }, 1);
                if (c1) ClipText(c1, cid, (int)sizeof(cid));
                if (c2) ClipText(c2, codes_csv, (int)sizeof(codes_csv));
                if (c3) ClipText(c3, reason, (int)sizeof(reason));
                if (bm > 0) budget_ms = bm;
                free(c1); free(c2); free(c3);
                if (cid[0] && codes_csv[0]) {
                    int busy = DbInt("SELECT COUNT(*) FROM agent_runs WHERE case_id=? AND status='running'",
                                     (const char*[]){ cid }, 1);
                    if (busy == 0) {
                        char at[32];
                        NowStr(at, sizeof(at));
                        NowPlusMs(budget_ms, deadline, (int)sizeof(deadline));
                        const char* ps[4] = { at, deadline, ids[k] };
                        int ch = 0;
                        DbRunEx("UPDATE agent_runs SET status='running', started_at=?, deadline_at=?, error='' "
                                "WHERE run_id=? AND status='queued'", ps, 3, &ch);
                        if (ch > 0) claim = 1;
                    }
                }
            }
            free(stt);
        }
        DbUnlock();
        LeaveCriticalSection(&g_dag_lock);
        if (!claim) continue;

        {
            char codes[DAG_MAX_STEPS][32];
            int nc = ParseCodesCsv(codes_csv, codes, DAG_MAX_STEPS);
            char det[256];
            _snprintf(det, sizeof(det), "{\"queued\":true,\"trigger\":\"%s\"}", "dispatch");
            det[sizeof(det) - 1] = 0;
            Audit("orchestrator", "DAG_RUN_STARTED", "agent_run", ids[k], det);
            if (nc > 0) ExecuteDagRun(ids[k], cid, codes, nc, reason, deadline, 0);
        }
    }
}

/* 创建/幂等获取 run 并执行或排队 */
char* RunOrchestrationDag(const char* case_in, const char* const* codes, int nc,
                          const char* reason, int budget_ms,
                          const char* trigger, const char* key_content, int* ok_out) {
    char cid[160] = "";
    char codes_local[DAG_MAX_STEPS][32];
    char codes_csv[1024] = "";
    int n_local = 0;
    int budget = budget_ms;
    char trigger_buf[96] = "";
    char reason_buf[300] = "";
    char created_at[32];
    char run_id[80] = "";
    char deadline_at[32] = "";
    char tkey[65] = "";
    int claim = 0, idempotent = 0;
    cJSON* outObj = NULL;

    if (ok_out) *ok_out = 0;
    if (!g_db || !case_in || !case_in[0])
        return _strdup("{\"ok\":false,\"message\":\"缺少案件\"}");
    if (!codes || nc <= 0)
        return _strdup("{\"ok\":false,\"message\":\"缺少 agents\"}");
    if (nc > DAG_MAX_STEPS) nc = DAG_MAX_STEPS;
    if (budget <= 0) budget = 120000;
    if (budget < 1000) budget = 1000;
    if (budget > 3600000) budget = 3600000;
    CopyS(trigger_buf, (int)sizeof(trigger_buf), (trigger && trigger[0]) ? trigger : "api");
    CopyS(reason_buf, (int)sizeof(reason_buf), (reason && reason[0]) ? reason : "DAG 编排");

    for (int i = 0; i < nc; i++) {
        char cb[32];
        ClipText(codes[i] ? codes[i] : "", cb, (int)sizeof(cb));
        if (!cb[0]) continue;
        CopyS(codes_local[n_local], (int)sizeof(codes_local[n_local]), cb);
        if (codes_csv[0]) strncat(codes_csv, ",", sizeof(codes_csv) - strlen(codes_csv) - 1);
        strncat(codes_csv, cb, sizeof(codes_csv) - strlen(codes_csv) - 1);
        n_local++;
    }
    if (n_local == 0)
        return _strdup("{\"ok\":false,\"message\":\"缺少有效 agents\"}");

    NowStr(created_at, sizeof(created_at));

    DbLock();
    EnsureTables();
    {
        char* rc = ResolveCase(case_in);
        if (rc && rc[0]) ClipText(rc, cid, (int)sizeof(cid));
        free(rc);
    }
    if (!cid[0]) {
        DbUnlock();
        return _strdup("{\"ok\":false,\"message\":\"案件不存在\"}");
    }
    DbUnlock();

    {
        char base[1024];
        _snprintf(base, sizeof(base), "%s|%s|%s", trigger_buf, cid, key_content ? key_content : "");
        base[sizeof(base) - 1] = 0;
        Sha256Hex(base, tkey);
    }

    EnterCriticalSection(&g_dag_lock);
    DbLock();
    EnsureTables();
    {
        char* exid = DbScalar("SELECT run_id FROM agent_runs WHERE trigger_key=?",
                              (const char*[]){ tkey }, 1);
        if (exid && exid[0]) {
            char* exst = DbScalar("SELECT COALESCE(status,'') FROM agent_runs WHERE run_id=?",
                                  (const char*[]){ exid }, 1);
            if (exst && (strcmp(exst, "queued") == 0 || strcmp(exst, "running") == 0 || strcmp(exst, "done") == 0)) {
                CopyS(run_id, (int)sizeof(run_id), exid);
                idempotent = 1;
            } else {
                /* failed/canceled：重置同一 run 行重试（trigger_key UNIQUE） */
                CopyS(run_id, (int)sizeof(run_id), exid);
                DbRun("DELETE FROM agent_run_steps WHERE run_id=?", (const char*[]){ run_id }, 1);
                {
                    char bms[16];
                    _snprintf(bms, sizeof(bms), "%d", budget);
                    bms[sizeof(bms) - 1] = 0;
                    const char* rps[6] = { trigger_buf, codes_csv, reason_buf, created_at, bms, run_id };
                    DbRun("UPDATE agent_runs SET trigger=?, agent_codes=?, reason=?, created_at=?, "
                          "status='queued', budget_ms=?, deadline_at='', error='', started_at='', finished_at='' "
                          "WHERE run_id=?", rps, 6);
                }
            }
            free(exst);
        }
        free(exid);
    }
    if (!idempotent) {
        if (!run_id[0]) {
            NewId("run", run_id, (int)sizeof(run_id));
            {
                char bms[16];
                _snprintf(bms, sizeof(bms), "%d", budget);
                bms[sizeof(bms) - 1] = 0;
                const char* ps[8] = { run_id, cid, trigger_buf, tkey, bms, created_at, codes_csv, reason_buf };
                DbRun("INSERT INTO agent_runs(run_id,case_id,trigger,trigger_key,status,budget_ms,deadline_at,"
                      "error,created_at,started_at,finished_at,agent_codes,reason) "
                      "VALUES(?,?,?,?,'queued',?,'','',?,'','',?,?)", ps, 8);
            }
        } else {
            /* 重试行补齐 budget */
            char bms[16];
            _snprintf(bms, sizeof(bms), "%d", budget);
            bms[sizeof(bms) - 1] = 0;
            const char* ps[2] = { bms, run_id };
            DbRun("UPDATE agent_runs SET budget_ms=? WHERE run_id=?", ps, 2);
        }
        {
            int busy = DbInt("SELECT COUNT(*) FROM agent_runs WHERE case_id=? AND status='running' AND run_id<>?",
                             (const char*[]){ cid, run_id }, 2);
            if (busy == 0) {
                char at[32];
                NowStr(at, sizeof(at));
                NowPlusMs(budget, deadline_at, (int)sizeof(deadline_at));
                const char* ps[3] = { at, deadline_at, run_id };
                int ch = 0;
                DbRunEx("UPDATE agent_runs SET status='running', started_at=?, deadline_at=?, error='' "
                        "WHERE run_id=? AND status='queued'", ps, 3, &ch);
                if (ch > 0) claim = 1;
            }
        }
    }
    if (idempotent || !claim) {
        outObj = BuildRunJsonLocked(run_id);
        DbUnlock();
        LeaveCriticalSection(&g_dag_lock);
        if (!outObj) return _strdup("{\"ok\":false,\"message\":\"序列化失败\"}");
        cJSON_AddBoolToObject(outObj, "ok", 1);
        cJSON_AddBoolToObject(outObj, "idempotent", idempotent ? 1 : 0);
        cJSON_AddBoolToObject(outObj, "queued", idempotent ? 0 : 1);
        {
            char* js = cJSON_PrintUnformatted(outObj);
            const char* st = JStr(outObj, "status");
            if (ok_out) *ok_out = (strcmp(st, "failed") == 0) ? 0 : 1;
            cJSON_Delete(outObj);
            return js ? js : _strdup("{\"ok\":false,\"message\":\"序列化失败\"}");
        }
    }
    DbUnlock();
    LeaveCriticalSection(&g_dag_lock);

    {
        char det[400];
        cJSON* dj = cJSON_CreateObject();
        cJSON_AddStringToObject(dj, "trigger", trigger_buf);
        cJSON_AddStringToObject(dj, "case_id", cid);
        cJSON_AddNumberToObject(dj, "steps", n_local);
        cJSON_AddNumberToObject(dj, "budget_ms", budget);
        {
            char* s = cJSON_PrintUnformatted(dj);
            _snprintf(det, sizeof(det), "%s", s ? s : "{}");
            det[sizeof(det) - 1] = 0;
            free(s);
        }
        cJSON_Delete(dj);
        Audit("orchestrator", "DAG_RUN_STARTED", "agent_run", run_id, det);
    }

    ExecuteDagRun(run_id, cid, codes_local, n_local, reason_buf, deadline_at, 0);

    DbLock();
    outObj = BuildRunJsonLocked(run_id);
    DbUnlock();
    if (!outObj) return _strdup("{\"ok\":false,\"message\":\"序列化失败\"}");
    {
        const char* st = JStr(outObj, "status");
        int ok = (strcmp(st, "done") == 0 || strcmp(st, "running") == 0 || strcmp(st, "queued") == 0) ? 1 : 0;
        if (ok_out) *ok_out = ok;
        cJSON_AddBoolToObject(outObj, "ok", ok ? 1 : 0);
        cJSON_AddBoolToObject(outObj, "idempotent", 0);
        cJSON_AddBoolToObject(outObj, "queued", 0);
    }
    {
        char* js = cJSON_PrintUnformatted(outObj);
        cJSON_Delete(outObj);
        return js ? js : _strdup("{\"ok\":false,\"message\":\"序列化失败\"}");
    }
}

char* AgentRunsJson(const char* case_id, int limit) {
    cJSON* root = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    char cid[160] = "";
    int has_case = (case_id && case_id[0]) ? 1 : 0;
    if (!root || !arr) { if (root) cJSON_Delete(root); if (arr) cJSON_Delete(arr); return _strdup("{\"ok\":0,\"message\":\"内存不足\"}"); }
    if (limit <= 0) limit = 20;
    if (limit > 100) limit = 100;
    DbLock();
    if (g_db) {
        EnsureTables();
        if (has_case) {
            char* r = ResolveCase(case_id);
            if (r && r[0]) ClipText(r, cid, (int)sizeof(cid));
            else ClipText(case_id, cid, (int)sizeof(cid));
            free(r);
        }
        {
            const char* sql = has_case
                ? "SELECT run_id FROM agent_runs WHERE case_id=? ORDER BY created_at DESC, rowid DESC LIMIT ?"
                : "SELECT run_id FROM agent_runs ORDER BY created_at DESC, rowid DESC LIMIT ?";
            sqlite3_stmt* st = NULL;
            if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
                if (has_case) S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                S.bind_int64(st, has_case ? 2 : 1, limit);
                while (S.step(st) == SQLITE_ROW) {
                    char rid[80];
                    ClipText(Txt(st, 0), rid, (int)sizeof(rid));
                    if (rid[0]) {
                        cJSON* ro = BuildRunJsonLocked(rid);
                        if (ro) cJSON_AddItemToArray(arr, ro);
                    }
                }
                S.finalize(st);
            }
        }
    }
    DbUnlock();
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddStringToObject(root, "case_id", has_case ? cid : "");
    cJSON_AddNumberToObject(root, "limit", limit);
    cJSON_AddNumberToObject(root, "count", cJSON_GetArraySize(arr));
    cJSON_AddItemToObject(root, "runs", arr);
    {
        char* out = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        return out ? out : _strdup("{\"ok\":false,\"message\":\"序列化失败\"}");
    }
}

char* AgentRunCancelJson(const char* run_id) {
    cJSON* resp = cJSON_CreateObject();
    int found = 0, canceled = 0;
    char status_after[32] = "";
    if (!resp) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    if (!run_id || !run_id[0]) {
        cJSON_AddBoolToObject(resp, "ok", 0);
        cJSON_AddStringToObject(resp, "message", "缺少 run_id");
        {
            char* js = cJSON_PrintUnformatted(resp);
            cJSON_Delete(resp);
            return js ? js : _strdup("{\"ok\":false}");
        }
    }
    if (g_locks_ready) EnterCriticalSection(&g_dag_lock);
    DbLock();
    if (g_db) {
        EnsureTables();
        char* st = DbScalar("SELECT COALESCE(status,'') FROM agent_runs WHERE run_id=?",
                            (const char*[]){ run_id }, 1);
        if (st) {
            found = 1;
            if (strcmp(st, "queued") == 0 || strcmp(st, "running") == 0) {
                char at[32];
                int ch = 0;
                NowStr(at, sizeof(at));
                DbRunEx("UPDATE agent_runs SET status='canceled', finished_at=?, error='canceled by user' "
                        "WHERE run_id=? AND status IN ('queued','running')",
                        (const char*[]){ at, run_id }, 2, &ch);
                canceled = ch > 0 ? 1 : 0;
            }
            free(st);
            {
                char* st2 = DbScalar("SELECT COALESCE(status,'') FROM agent_runs WHERE run_id=?",
                                     (const char*[]){ run_id }, 1);
                if (st2) ClipText(st2, status_after, (int)sizeof(status_after));
                free(st2);
            }
        }
    }
    DbUnlock();
    if (g_locks_ready) LeaveCriticalSection(&g_dag_lock);
    if (canceled) {
        char det[160];
        _snprintf(det, sizeof(det), "{\"run_id\":\"%s\",\"status\":\"%s\"}", run_id, status_after);
        det[sizeof(det) - 1] = 0;
        Audit("orchestrator", "DAG_RUN_CANCELED", "agent_run", run_id, det);
    }
    cJSON_AddBoolToObject(resp, "ok", found ? 1 : 0);
    cJSON_AddBoolToObject(resp, "found", found ? 1 : 0);
    cJSON_AddBoolToObject(resp, "canceled", canceled ? 1 : 0);
    cJSON_AddStringToObject(resp, "run_id", run_id);
    cJSON_AddStringToObject(resp, "status", status_after);
    cJSON_AddStringToObject(resp, "message", !found ? "run 不存在" : (canceled ? "已取消" : "run 不在可取消状态"));
    {
        char* js = cJSON_PrintUnformatted(resp);
        cJSON_Delete(resp);
        return js ? js : _strdup("{\"ok\":false}");
    }
}

/* POST /agent/run/resume：从 failed/canceled 状态恢复 DAG run，已完成 step 沿用检查点，
 * 仅重跑未完成/失败 step；done/running/queued 幂等返回当前状态；同案忙时转 queued。 */
char* AgentRunResumeJson(const char* run_id_in) {
    char run_id[96] = "";
    char cid[160] = "", codes_csv[1024] = "", reason[300] = "", deadline[32] = "";
    char bad_status[32] = "";
    int budget_ms = 120000;
    int found = 0, idempotent = 0, queued = 0, resumed = 0, nc = 0;
    char codes[DAG_MAX_STEPS][32];
    cJSON* outObj = NULL;
    if (!run_id_in || !run_id_in[0]) return _strdup("{\"ok\":false,\"message\":\"缺少 run_id\"}");
    ClipText(run_id_in, run_id, (int)sizeof(run_id));
    if (g_locks_ready) EnterCriticalSection(&g_dag_lock);
    DbLock();
    if (g_db) {
        EnsureTables();
        char* stt = DbScalar("SELECT COALESCE(status,'') FROM agent_runs WHERE run_id=?",
                             (const char*[]){ run_id }, 1);
        if (stt && stt[0]) {
            found = 1;
            if (!strcmp(stt, "done") || !strcmp(stt, "running") || !strcmp(stt, "queued")) {
                idempotent = 1;
                if (!strcmp(stt, "queued")) queued = 1;
            } else if (strcmp(stt, "failed") == 0 || strcmp(stt, "canceled") == 0) {
                char* c1 = DbScalar("SELECT COALESCE(case_id,'') FROM agent_runs WHERE run_id=?",
                                    (const char*[]){ run_id }, 1);
                char* c2 = DbScalar("SELECT COALESCE(agent_codes,'') FROM agent_runs WHERE run_id=?",
                                    (const char*[]){ run_id }, 1);
                char* c3 = DbScalar("SELECT COALESCE(reason,'') FROM agent_runs WHERE run_id=?",
                                    (const char*[]){ run_id }, 1);
                int bm = DbInt("SELECT COALESCE(budget_ms,120000) FROM agent_runs WHERE run_id=?",
                               (const char*[]){ run_id }, 1);
                if (c1) ClipText(c1, cid, (int)sizeof(cid));
                if (c2) ClipText(c2, codes_csv, (int)sizeof(codes_csv));
                if (c3) ClipText(c3, reason, (int)sizeof(reason));
                free(c1); free(c2); free(c3);
                if (bm > 0) budget_ms = bm;
                if (budget_ms < 1000) budget_ms = 1000;
                if (budget_ms > 3600000) budget_ms = 3600000;
                {
                    int busy = DbInt("SELECT COUNT(*) FROM agent_runs WHERE case_id=? AND status='running' AND run_id<>?",
                                     (const char*[]){ cid, run_id }, 2);
                    char at[32];
                    NowStr(at, (int)sizeof(at));
                    if (busy > 0) {
                        DbRun("UPDATE agent_runs SET status='queued', error='', deadline_at='', finished_at='', started_at='' WHERE run_id=?",
                              (const char*[]){ run_id }, 1);
                        queued = 1;
                        idempotent = 1;
                    } else {
                        NowPlusMs(budget_ms, deadline, (int)sizeof(deadline));
                        {
                            int ch = 0;
                            if (DbRunEx("UPDATE agent_runs SET status='running', started_at=?, deadline_at=?, "
                                        "error='', finished_at='' WHERE run_id=? AND status IN ('failed','canceled')",
                                        (const char*[]){ at, deadline, run_id }, 3, &ch) && ch > 0)
                                resumed = 1;
                            else
                                idempotent = 1;
                        }
                    }
                }
            } else {
                ClipText(stt, bad_status, (int)sizeof(bad_status));
            }
        }
        free(stt);
    }
    if (!resumed || idempotent) {
        if (found) outObj = BuildRunJsonLocked(run_id);
        DbUnlock();
        if (g_locks_ready) LeaveCriticalSection(&g_dag_lock);
        if (!found) return _strdup("{\"ok\":false,\"found\":false,\"message\":\"run 不存在\"}");
        if (bad_status[0] && !idempotent) {
            cJSON* o;
            char msg[160], *js;
            if (outObj) cJSON_Delete(outObj);
            o = cJSON_CreateObject();
            if (!o) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
            _snprintf(msg, sizeof(msg), "run 不在可恢复状态：%s", bad_status);
            msg[sizeof(msg) - 1] = 0;
            cJSON_AddBoolToObject(o, "ok", 0);
            cJSON_AddBoolToObject(o, "found", 1);
            cJSON_AddBoolToObject(o, "resumed", 0);
            cJSON_AddStringToObject(o, "status", bad_status);
            cJSON_AddStringToObject(o, "message", msg);
            js = cJSON_PrintUnformatted(o);
            cJSON_Delete(o);
            return js ? js : _strdup("{\"ok\":false,\"message\":\"序列化失败\"}");
        }
        if (!outObj) return _strdup("{\"ok\":false,\"message\":\"序列化失败\"}");
        cJSON_AddBoolToObject(outObj, "ok", 1);
        cJSON_AddBoolToObject(outObj, "found", 1);
        cJSON_AddBoolToObject(outObj, "resumed", 0);
        cJSON_AddBoolToObject(outObj, "idempotent", 1);
        cJSON_AddBoolToObject(outObj, "queued", queued ? 1 : 0);
        {
            char* js = cJSON_PrintUnformatted(outObj);
            cJSON_Delete(outObj);
            return js ? js : _strdup("{\"ok\":false}");
        }
    }
    DbUnlock();
    if (g_locks_ready) LeaveCriticalSection(&g_dag_lock);

    Audit("orchestrator", "DAG_RUN_RESUMED", "agent_run", run_id, "{\"resumed\":true}");
    nc = ParseCodesCsv(codes_csv, codes, DAG_MAX_STEPS);
    if (nc > 0 && cid[0]) ExecuteDagRun(run_id, cid, codes, nc, reason, deadline, 1);
    DbLock();
    outObj = BuildRunJsonLocked(run_id);
    DbUnlock();
    if (!outObj) return _strdup("{\"ok\":false,\"message\":\"序列化失败\"}");
    {
        const char* st = JStr(outObj, "status");
        int ok = (strcmp(st, "done") == 0 || strcmp(st, "running") == 0 || strcmp(st, "queued") == 0) ? 1 : 0;
        cJSON_AddBoolToObject(outObj, "ok", ok ? 1 : 0);
        cJSON_AddBoolToObject(outObj, "found", 1);
        cJSON_AddBoolToObject(outObj, "resumed", 1);
        cJSON_AddBoolToObject(outObj, "idempotent", 0);
        cJSON_AddBoolToObject(outObj, "queued", 0);
        {
            char* js = cJSON_PrintUnformatted(outObj);
            cJSON_Delete(outObj);
            return js ? js : _strdup("{\"ok\":false}");
        }
    }
}

char* AgentHealthJson(void) {
    cJSON* root = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    int openN = 0;
    if (!root || !arr) { if (root) cJSON_Delete(root); if (arr) cJSON_Delete(arr); return _strdup("{\"ok\":false,\"message\":\"内存不足\"}"); }
    DbLock();
    if (g_db) {
        EnsureTables();
        char* now = DbScalar("SELECT datetime('now','localtime')", NULL, 0);
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT agent_code,COALESCE(fails,0),COALESCE(open_until,''),COALESCE(last_error,''),"
                "COALESCE(updated_at,'') FROM agent_health ORDER BY agent_code", -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                const char* code = Txt(st, 0);
                const char* open = Txt(st, 2);
                int openNow = (open[0] && now && strcmp(open, now) > 0) ? 1 : 0;
                if (openNow) openN++;
                cJSON_AddStringToObject(o, "agent_code", code);
                cJSON_AddNumberToObject(o, "fails", (double)S.column_int(st, 1));
                cJSON_AddStringToObject(o, "open_until", open);
                cJSON_AddBoolToObject(o, "circuit_open", openNow);
                cJSON_AddStringToObject(o, "last_error", Txt(st, 3));
                cJSON_AddStringToObject(o, "updated_at", Txt(st, 4));
                cJSON_AddItemToArray(arr, o);
            }
            S.finalize(st);
        }
        free(now);
    }
    DbUnlock();
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddNumberToObject(root, "circuit_threshold", AGENT_CIRCUIT_FAILS);
    cJSON_AddNumberToObject(root, "circuit_minutes", AGENT_CIRCUIT_MINUTES);
    cJSON_AddNumberToObject(root, "daily_budget", DailyBudgetLimit());
    cJSON_AddNumberToObject(root, "circuit_open_count", openN);
    cJSON_AddItemToObject(root, "health", arr);
    {
        char* out = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        return out ? out : _strdup("{\"ok\":false}");
    }
}

char* AgentPatrolsJson(const char* case_id, int limit) {
    cJSON* root = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    char cid[160] = "";
    int has_case = (case_id && case_id[0]) ? 1 : 0;
    if (!root || !arr) { if (root) cJSON_Delete(root); if (arr) cJSON_Delete(arr); return _strdup("{\"ok\":false,\"message\":\"内存不足\"}"); }
    if (limit <= 0) limit = 50;
    if (limit > 200) limit = 200;
    DbLock();
    if (g_db) {
        EnsureTables();
        if (has_case) {
            char* r = ResolveCase(case_id);
            if (r && r[0]) ClipText(r, cid, (int)sizeof(cid));
            else ClipText(case_id, cid, (int)sizeof(cid));
            free(r);
        }
        {
            const char* sql = has_case
                ? "SELECT patrol_type,case_id,dedupe_key,COALESCE(due_at,''),COALESCE(status,''),COALESCE(last_run_at,'') "
                  "FROM patrol_state WHERE case_id=? ORDER BY last_run_at DESC, rowid DESC LIMIT ?"
                : "SELECT patrol_type,case_id,dedupe_key,COALESCE(due_at,''),COALESCE(status,''),COALESCE(last_run_at,'') "
                  "FROM patrol_state ORDER BY last_run_at DESC, rowid DESC LIMIT ?";
            sqlite3_stmt* st = NULL;
            if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
                if (has_case) S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                S.bind_int64(st, has_case ? 2 : 1, limit);
                while (S.step(st) == SQLITE_ROW) {
                    cJSON* o = cJSON_CreateObject();
                    cJSON_AddStringToObject(o, "patrol_type", Txt(st, 0));
                    cJSON_AddStringToObject(o, "case_id", Txt(st, 1));
                    cJSON_AddStringToObject(o, "dedupe_key", Txt(st, 2));
                    cJSON_AddStringToObject(o, "due_at", Txt(st, 3));
                    cJSON_AddStringToObject(o, "status", Txt(st, 4));
                    cJSON_AddStringToObject(o, "last_run_at", Txt(st, 5));
                    cJSON_AddItemToArray(arr, o);
                }
                S.finalize(st);
            }
        }
    }
    DbUnlock();
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddStringToObject(root, "case_id", has_case ? cid : "");
    cJSON_AddNumberToObject(root, "count", cJSON_GetArraySize(arr));
    cJSON_AddItemToObject(root, "patrols", arr);
    {
        char* out = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        return out ? out : _strdup("{\"ok\":false}");
    }
}

static int GetEventOffset(const char* consumer, int create_if_missing) {
    int off = 0;
    char at[32];
    NowStr(at, sizeof(at));
    DbLock();
    if (g_db) {
        EnsureTables();
        char* s = DbScalar("SELECT COALESCE(seq,0) FROM agent_event_offsets WHERE consumer=?",
                           (const char*[]){ consumer }, 1);
        if (s) off = atoi(s);
        else if (create_if_missing) {
            char* mx = DbScalar("SELECT COALESCE(MAX(seq),0) FROM event_stream", NULL, 0);
            off = mx ? atoi(mx) : 0;
            free(mx);
            {
                char ob[32];
                _snprintf(ob, sizeof(ob), "%d", off);
                ob[sizeof(ob) - 1] = 0;
                DbRun("INSERT OR REPLACE INTO agent_event_offsets(consumer,seq,updated_at) VALUES(?,?,?)",
                      (const char*[]){ consumer, ob, at }, 3);
            }
        }
        free(s);
    }
    DbUnlock();
    return off;
}

static void SetEventOffset(const char* consumer, int seq) {
    char at[32], sb[32];
    NowStr(at, sizeof(at));
    _snprintf(sb, sizeof(sb), "%d", seq);
    sb[sizeof(sb) - 1] = 0;
    const char* ps[3] = { sb, at, consumer };
    DbRun("UPDATE agent_event_offsets SET seq=?, updated_at=? WHERE consumer=?", ps, 3);
}

char* AgentEventOffsetJson(const char* consumer) {
    char cons[64] = "orchestrator";
    cJSON* root = cJSON_CreateObject();
    if (!root) return _strdup("{\"ok\":false}");
    if (consumer && consumer[0]) ClipText(consumer, cons, (int)sizeof(cons));
    int seq = 0, maxseq = 0;
    char updated[32] = "";
    DbLock();
    if (g_db) {
        EnsureTables();
        char* s = DbScalar("SELECT COALESCE(seq,0) FROM agent_event_offsets WHERE consumer=?",
                           (const char*[]){ cons }, 1);
        if (s) seq = atoi(s);
        free(s);
        char* u = DbScalar("SELECT COALESCE(updated_at,'') FROM agent_event_offsets WHERE consumer=?",
                           (const char*[]){ cons }, 1);
        if (u) ClipText(u, updated, (int)sizeof(updated));
        free(u);
        char* mx = DbScalar("SELECT COALESCE(MAX(seq),0) FROM event_stream", NULL, 0);
        if (mx) maxseq = atoi(mx);
        free(mx);
    }
    DbUnlock();
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddStringToObject(root, "consumer", cons);
    cJSON_AddNumberToObject(root, "seq", seq);
    cJSON_AddStringToObject(root, "updated_at", updated);
    cJSON_AddNumberToObject(root, "max_seq", maxseq);
    cJSON_AddNumberToObject(root, "pending", maxseq > seq ? maxseq - seq : 0);
    {
        char* out = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        return out ? out : _strdup("{\"ok\":false}");
    }
}

/* ---- 巡检 ---------------------------------------------------------------- */

static int PatrolRecent(const char* ptype, const char* cid, const char* dedupe) {
    const char* ps[3] = { ptype, cid, dedupe };
    return DbInt("SELECT COUNT(*) FROM patrol_state WHERE patrol_type=? AND case_id=? AND dedupe_key=? "
                 "AND COALESCE(last_run_at,'') >= datetime('now','localtime','-12 hours')", ps, 3) > 0;
}

static void PutPatrol(const char* ptype, const char* cid, const char* dedupe,
                      const char* due, const char* sugtype, const char* content_json, const char* conf) {
    char now[32], sid[64];
    NowStr(now, sizeof(now));
    {
        const char* ps[6] = { ptype, cid, dedupe, due ? due : "", "alerted", now };
        DbRun("INSERT INTO patrol_state(patrol_type,case_id,dedupe_key,due_at,status,last_run_at) "
              "VALUES(?,?,?,?,?,?) ON CONFLICT(patrol_type,case_id,dedupe_key) DO UPDATE SET "
              "due_at=excluded.due_at,status=excluded.status,last_run_at=excluded.last_run_at", ps, 6);
    }
    NewId("sug", sid, (int)sizeof(sid));
    {
        const char* sp[7] = { sid, "", sugtype, content_json ? content_json : "{}", conf, cid, now };
        DbRun("INSERT INTO agent_suggestions(id,task_id,type,content,confidence,case_id,created_at) "
              "VALUES(?,?,?,?,?,?,?)", sp, 7);
    }
}

static int PatrolDeadlines(void) {
    typedef struct { char id[64], cid[160], node[120], due[32], basis[200]; } Row;
    Row rows[64];
    int n = 0, created = 0;
    char now[32];
    DbLock();
    EnsureTables();
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(case_id,''),COALESCE(node_type,''),COALESCE(due_at,''),COALESCE(status,''),COALESCE(legal_basis,'') "
                "FROM deadlines WHERE COALESCE(status,'')<>'DONE' AND COALESCE(due_at,'')<>'' "
                "AND due_at <= datetime('now','localtime','+2 hours') ORDER BY due_at LIMIT 64",
                -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW && n < 64) {
                ClipText(Txt(st, 0), rows[n].id, (int)sizeof(rows[n].id));
                ClipText(Txt(st, 1), rows[n].cid, (int)sizeof(rows[n].cid));
                ClipText(Txt(st, 2), rows[n].node, (int)sizeof(rows[n].node));
                ClipText(Txt(st, 3), rows[n].due, (int)sizeof(rows[n].due));
                ClipText(Txt(st, 5), rows[n].basis, (int)sizeof(rows[n].basis));
                if (rows[n].id[0]) n++;
            }
            S.finalize(st);
        }
    }
    {
        char* nw = DbScalar("SELECT datetime('now','localtime')", NULL, 0);
        if (nw) CopyS(now, (int)sizeof(now), nw);
        else now[0] = 0;
        free(nw);
    }
    for (int i = 0; i < n; i++) {
        char dedupe[320];
        _snprintf(dedupe, sizeof(dedupe), "deadline:%s:%s", rows[i].id, rows[i].due);
        dedupe[sizeof(dedupe) - 1] = 0;
        if (PatrolRecent("deadline", rows[i].cid, dedupe)) continue;
        {
            int overdue = (now[0] && strcmp(rows[i].due, now) <= 0) ? 1 : 0;
            cJSON* c = cJSON_CreateObject();
            char text[420];
            _snprintf(text, sizeof(text), "期限节点「%s」%s（到期 %s）", rows[i].node, overdue ? "已超期" : "将在 2 小时内到期", rows[i].due);
            text[sizeof(text) - 1] = 0;
            cJSON_AddStringToObject(c, "dedupe_key", dedupe);
            cJSON_AddStringToObject(c, "case_id", rows[i].cid);
            cJSON_AddStringToObject(c, "deadline_id", rows[i].id);
            cJSON_AddStringToObject(c, "node_type", rows[i].node);
            cJSON_AddStringToObject(c, "due_at", rows[i].due);
            cJSON_AddBoolToObject(c, "overdue", overdue);
            cJSON_AddStringToObject(c, "legal_basis", rows[i].basis);
            cJSON_AddStringToObject(c, "text", text);
            {
                char* js = cJSON_PrintUnformatted(c);
                cJSON_Delete(c);
                if (js) { PutPatrol("deadline", rows[i].cid, dedupe, rows[i].due, "deadline_near", js, "0.95"); created++; }
                free(js);
            }
        }
    }
    DbUnlock();
    return created;
}

static int PatrolKgConflicts(void) {
    typedef struct { char id[64], cid[160], subj[160], pred[160], oldv[200], newv[200], at[32]; } Row;
    Row rows[64];
    int n = 0, created = 0;
    DbLock();
    EnsureTables();
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(case_id,''),COALESCE(subject,''),COALESCE(predicate,''),"
                "COALESCE(old_object,''),COALESCE(new_object,''),COALESCE(created_at,'') "
                "FROM kg_conflicts WHERE status='pending' ORDER BY created_at DESC LIMIT 64",
                -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW && n < 64) {
                ClipText(Txt(st, 0), rows[n].id, (int)sizeof(rows[n].id));
                ClipText(Txt(st, 1), rows[n].cid, (int)sizeof(rows[n].cid));
                ClipText(Txt(st, 2), rows[n].subj, (int)sizeof(rows[n].subj));
                ClipText(Txt(st, 3), rows[n].pred, (int)sizeof(rows[n].pred));
                ClipText(Txt(st, 4), rows[n].oldv, (int)sizeof(rows[n].oldv));
                ClipText(Txt(st, 5), rows[n].newv, (int)sizeof(rows[n].newv));
                ClipText(Txt(st, 6), rows[n].at, (int)sizeof(rows[n].at));
                if (rows[n].id[0]) n++;
            }
            S.finalize(st);
        }
    }
    for (int i = 0; i < n; i++) {
        char dedupe[160];
        _snprintf(dedupe, sizeof(dedupe), "kg_conflict:%s", rows[i].id);
        dedupe[sizeof(dedupe) - 1] = 0;
        if (PatrolRecent("kg_conflict", rows[i].cid, dedupe)) continue;
        {
            cJSON* c = cJSON_CreateObject();
            char text[420];
            _snprintf(text, sizeof(text), "KG 冲突待处置：%s %s 存在不同取值（%s / %s）", rows[i].subj, rows[i].pred, rows[i].oldv, rows[i].newv);
            text[sizeof(text) - 1] = 0;
            cJSON_AddStringToObject(c, "dedupe_key", dedupe);
            cJSON_AddStringToObject(c, "case_id", rows[i].cid);
            cJSON_AddStringToObject(c, "conflict_id", rows[i].id);
            cJSON_AddStringToObject(c, "subject", rows[i].subj);
            cJSON_AddStringToObject(c, "predicate", rows[i].pred);
            cJSON_AddStringToObject(c, "old_object", rows[i].oldv);
            cJSON_AddStringToObject(c, "new_object", rows[i].newv);
            cJSON_AddStringToObject(c, "text", text);
            cJSON_AddStringToObject(c, "policy", "需人工确认，不自动覆盖");
            {
                char* js = cJSON_PrintUnformatted(c);
                cJSON_Delete(c);
                if (js) { PutPatrol("kg_conflict", rows[i].cid, dedupe, rows[i].at, "kg_conflict", js, "0.90"); created++; }
                free(js);
            }
        }
    }
    DbUnlock();
    return created;
}

static int PatrolCaseMissing(void) {
    char cids[32][160];
    char nos[32][64];
    char titles[32][200];
    int n = 0, created = 0;
    DbLock();
    EnsureTables();
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(case_no,''),COALESCE(title,'') FROM cases "
                "WHERE COALESCE(created_at,'') >= datetime('now','localtime','-48 hours') "
                "OR id IN (SELECT case_id FROM case_events WHERE COALESCE(at,'') >= datetime('now','localtime','-48 hours')) "
                "OR id IN (SELECT case_id FROM evidence WHERE COALESCE(collected_at,'') >= datetime('now','localtime','-48 hours')) "
                "ORDER BY created_at DESC LIMIT 32",
                -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW && n < 32) {
                ClipText(Txt(st, 0), cids[n], (int)sizeof(cids[n]));
                ClipText(Txt(st, 1), nos[n], (int)sizeof(nos[n]));
                ClipText(Txt(st, 2), titles[n], (int)sizeof(titles[n]));
                if (cids[n][0]) n++;
            }
            S.finalize(st);
        }
    }
    for (int i = 0; i < n; i++) {
        const char* cps[1] = { cids[i] };
        int ev = DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=?", cps, 1);
        int doc = DbInt("SELECT COUNT(*) FROM documents WHERE case_id=?", cps, 1);
        int per = DbInt("SELECT COUNT(*) FROM case_persons WHERE case_id=?", cps, 1);
        char mask[16] = "";
        cJSON* miss = cJSON_CreateArray();
        if (ev == 0) { strcat(mask, "E"); cJSON_AddItemToArray(miss, cJSON_CreateString("证据材料")); }
        if (doc == 0) { strcat(mask, "D"); cJSON_AddItemToArray(miss, cJSON_CreateString("法律文书")); }
        if (per == 0) { strcat(mask, "P"); cJSON_AddItemToArray(miss, cJSON_CreateString("涉案人员")); }
        if (!mask[0]) { cJSON_Delete(miss); continue; }
        {
            char dedupe[240];
            _snprintf(dedupe, sizeof(dedupe), "case_missing:%s:%s", cids[i], mask);
            dedupe[sizeof(dedupe) - 1] = 0;
            if (PatrolRecent("case_missing", cids[i], dedupe)) { cJSON_Delete(miss); continue; }
            cJSON* c = cJSON_CreateObject();
            char text[300];
            _snprintf(text, sizeof(text), "卷宗缺件提醒（%s %s）：证据 %d / 文书 %d / 人员 %d", nos[i], titles[i], ev, doc, per);
            text[sizeof(text) - 1] = 0;
            cJSON_AddStringToObject(c, "dedupe_key", dedupe);
            cJSON_AddStringToObject(c, "case_id", cids[i]);
            cJSON_AddStringToObject(c, "case_no", nos[i]);
            cJSON_AddItemToObject(c, "missing", miss);
            cJSON_AddNumberToObject(c, "evidence_count", ev);
            cJSON_AddNumberToObject(c, "document_count", doc);
            cJSON_AddNumberToObject(c, "person_count", per);
            cJSON_AddStringToObject(c, "text", text);
            {
                char* js = cJSON_PrintUnformatted(c);
                cJSON_Delete(c);
                if (js) { PutPatrol("case_missing", cids[i], dedupe, "", "case_missing", js, "0.80"); created++; }
                free(js);
            }
        }
    }
    DbUnlock();
    return created;
}

static int PatrolEvidenceUnanalyzed(void) {
    typedef struct { char id[64], cid[160], code[120], type[120], at[32]; } Row;
    Row rows[64];
    int n = 0, created = 0;
    DbLock();
    EnsureTables();
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT e.id,COALESCE(e.case_id,''),COALESCE(e.code,''),COALESCE(e.type,''),COALESCE(e.collected_at,'') "
                "FROM evidence e WHERE COALESCE(e.collected_at,'') >= datetime('now','localtime','-48 hours') "
                "AND NOT EXISTS(SELECT 1 FROM evidence_analysis a WHERE a.evidence_id=e.id) "
                "ORDER BY e.collected_at DESC LIMIT 64",
                -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW && n < 64) {
                ClipText(Txt(st, 0), rows[n].id, (int)sizeof(rows[n].id));
                ClipText(Txt(st, 1), rows[n].cid, (int)sizeof(rows[n].cid));
                ClipText(Txt(st, 2), rows[n].code, (int)sizeof(rows[n].code));
                ClipText(Txt(st, 3), rows[n].type, (int)sizeof(rows[n].type));
                ClipText(Txt(st, 4), rows[n].at, (int)sizeof(rows[n].at));
                if (rows[n].id[0]) n++;
            }
            S.finalize(st);
        }
    }
    for (int i = 0; i < n; i++) {
        char dedupe[200];
        _snprintf(dedupe, sizeof(dedupe), "evidence_unanalyzed:%s", rows[i].id);
        dedupe[sizeof(dedupe) - 1] = 0;
        if (PatrolRecent("evidence_unanalyzed", rows[i].cid, dedupe)) continue;
        {
            cJSON* c = cJSON_CreateObject();
            char text[300];
            _snprintf(text, sizeof(text), "新证据 %s（%s）尚未分析，请补做视觉/取证分析", rows[i].code, rows[i].type);
            text[sizeof(text) - 1] = 0;
            cJSON_AddStringToObject(c, "dedupe_key", dedupe);
            cJSON_AddStringToObject(c, "case_id", rows[i].cid);
            cJSON_AddStringToObject(c, "evidence_id", rows[i].id);
            cJSON_AddStringToObject(c, "code", rows[i].code);
            cJSON_AddStringToObject(c, "type", rows[i].type);
            cJSON_AddStringToObject(c, "collected_at", rows[i].at);
            cJSON_AddStringToObject(c, "text", text);
            {
                char* js = cJSON_PrintUnformatted(c);
                cJSON_Delete(c);
                if (js) { PutPatrol("evidence_unanalyzed", rows[i].cid, dedupe, rows[i].at, "evidence_unanalyzed", js, "0.85"); created++; }
                free(js);
            }
        }
    }
    DbUnlock();
    return created;
}

static void PatrolRunAll(void) {
    int a, b, c, d, total;
    if (!g_db || !g_locks_ready) return;
    a = PatrolDeadlines();
    b = PatrolKgConflicts();
    c = PatrolCaseMissing();
    d = PatrolEvidenceUnanalyzed();
    total = a + b + c + d;
    if (total > 0) {
        char det[200];
        _snprintf(det, sizeof(det), "{\"deadline\":%d,\"kg_conflict\":%d,\"case_missing\":%d,\"evidence_unanalyzed\":%d}",
                  a, b, c, d);
        det[sizeof(det) - 1] = 0;
        Audit("orchestrator", "PATROL_RUN", "patrol", "", det);
    }
}

static void CleanupRoutines(void) {
    int ch1 = 0, ch2 = 0, ch3 = 0, ch4 = 0, ch5 = 0;
    if (!g_db || !g_locks_ready) return;
    DbLock();
    EnsureTables();
    DbRunEx("UPDATE agent_run_steps SET status='failed', error='deadline exceeded (cleanup)', finished_at=datetime('now','localtime') "
            "WHERE status='running' AND run_id IN (SELECT run_id FROM agent_runs WHERE status='running' "
            "AND COALESCE(deadline_at,'')<>'' AND deadline_at < datetime('now','localtime'))", NULL, 0, &ch1);
    DbRunEx("UPDATE agent_runs SET status='failed', error='deadline exceeded (cleanup)', finished_at=datetime('now','localtime') "
            "WHERE status='running' AND COALESCE(deadline_at,'')<>'' AND deadline_at < datetime('now','localtime')", NULL, 0, &ch2);
    DbRunEx("UPDATE agent_runs SET status='canceled', error='queued expired', finished_at=datetime('now','localtime') "
            "WHERE status='queued' AND datetime(created_at) < datetime('now','localtime','-1 day')", NULL, 0, &ch3);
    DbRunEx("UPDATE agent_health SET fails=0, open_until='', updated_at=datetime('now','localtime') "
            "WHERE COALESCE(open_until,'')<>'' AND open_until <= datetime('now','localtime')", NULL, 0, &ch4);
    DbRunEx("DELETE FROM agent_budget WHERE window < date('now','localtime')", NULL, 0, &ch5);
    DbRun("DELETE FROM patrol_state WHERE COALESCE(last_run_at,'') < datetime('now','localtime','-7 days')", NULL, 0);
    DbUnlock();
    if (ch1 + ch2 + ch3 + ch4 + ch5 > 0) {
        char det[200];
        _snprintf(det, sizeof(det), "{\"steps\":%d,\"runs\":%d,\"queued\":%d,\"health\":%d,\"budget\":%d}",
                  ch1, ch2, ch3, ch4, ch5);
        det[sizeof(det) - 1] = 0;
        Audit("orchestrator", "CLEANUP_RUN", "clean", "", det);
    }
}

/* ---- 事件消费 ------------------------------------------------------------ */

static int IsBusinessEventType(const char* type) {
    static const char* wl[] = {
        "scene.annotation", "file.ingested", "recon.synced", "voice.analyzed",
        "identity.analyzed", "meeting.sync", "meeting.synced", "meeting.updated",
        "evidence.item", "evidence.created"
    };
    if (!type || !type[0]) return 0;
    for (int i = 0; i < (int)(sizeof(wl) / sizeof(wl[0])); i++) {
        if (_stricmp(type, wl[i]) == 0) return 1;
    }
    return 0;
}

/* 返回 1 表示有失败（调用方退避重试；offset 不推进） */
static int PollEventsOnce(void) {
    if (!g_db) return 0;
    for (int iter = 0; iter < 20 && !g_stop; iter++) {
        int off = GetEventOffset("orchestrator", iter == 0 ? 1 : 0);
        int seq = -1;
        char type[64] = "";
        char* payload = NULL;
        DbLock();
        EnsureTables();
        {
            sqlite3_stmt* st = NULL;
            if (S.prepare_v2(g_db, "SELECT seq,type,COALESCE(payload,'{}') FROM event_stream WHERE seq>? ORDER BY seq LIMIT 1",
                             -1, &st, NULL) == SQLITE_OK) {
                S.bind_int64(st, 1, off);
                if (S.step(st) == SQLITE_ROW) {
                    seq = S.column_int(st, 0);
                    ClipText(Txt(st, 1), type, (int)sizeof(type));
                    payload = _strdup(Txt(st, 2));
                }
                S.finalize(st);
            }
        }
        DbUnlock();
        if (seq < 0 || !payload) { free(payload); break; }
        if (!IsBusinessEventType(type)) {
            SetEventOffset("orchestrator", seq);
            free(payload);
            continue;
        }
        ProactiveBrainKick("case_event");
        {
            char cid_in[160] = "";
            cJSON* pj = cJSON_Parse(payload);
            if (pj) {
                const char* cs = JStr(pj, "case_id");
                if (!cs[0]) cs = JStr(pj, "caseId");
                if (cs[0]) ClipText(cs, cid_in, (int)sizeof(cid_in));
                cJSON_Delete(pj);
            }
            if (!cid_in[0]) { SetEventOffset("orchestrator", seq); free(payload); continue; }
            {
                char cid[160] = "", ctype[256] = "";
                DbLock();
                EnsureTables();
                {
                    char* rc = ResolveCase(cid_in);
                    if (rc && rc[0]) {
                        ClipText(rc, cid, (int)sizeof(cid));
                        char* tt = Q1("SELECT COALESCE(type,'') FROM cases WHERE id=?", cid);
                        if (tt) ClipText(tt, ctype, (int)sizeof(ctype));
                        free(tt);
                    }
                    free(rc);
                }
                DbUnlock();
                if (!cid[0]) { SetEventOffset("orchestrator", seq); free(payload); continue; }
                {
                    const char* defs[16];
                    int nd = PickChainByType(ctype, defs, 16);
                    char ph[65], keyc[512], trig[96], reason[160];
                    int ok = 0;
                    char* rj;
                    Sha256Hex(payload, ph);
                    _snprintf(keyc, sizeof(keyc), "%s|%s", type, ph);
                    keyc[sizeof(keyc) - 1] = 0;
                    _snprintf(trig, sizeof(trig), "event:%s", type);
                    trig[sizeof(trig) - 1] = 0;
                    _snprintf(reason, sizeof(reason), "事件触发：%s", type);
                    reason[sizeof(reason) - 1] = 0;
                    rj = RunOrchestrationDag(cid, defs, nd, reason, 120000, trig, keyc, &ok);
                    if (rj) free(rj);
                    free(payload);
                    if (ok) {
                        SetEventOffset("orchestrator", seq);
                        continue;
                    } else {
                        char det[200];
                        _snprintf(det, sizeof(det), "{\"seq\":%d,\"type\":\"%s\",\"case_id\":\"%s\"}", seq, type, cid);
                        det[sizeof(det) - 1] = 0;
                        Audit("orchestrator", "EVENT_CONSUME_FAILED", "event", "", det);
                        return 1;
                    }
                }
            }
        }
    }
    return 0;
}

static DWORD WINAPI SchedulerThreadProc(LPVOID param) {
    int patrolMs = EnvIntDef("XIZHAO_PATROL_INTERVAL_MS", 300000); /* 轻量巡检记录降频到 5 分钟；智能主动行为由 proactive_brain 按态势触发 */
    int pollMs = EnvIntDef("XIZHAO_ORCH_POLL_MS", 1000);
    ULONGLONG lastPatrol = 0, lastPoll = 0;
    int first = 1;
    (void)param;
    if (patrolMs < 500) patrolMs = 500;
    if (pollMs < 100) pollMs = 100;
    while (!g_stop) {
        ULONGLONG now = GetTickCount64();
        if (first || now - lastPatrol >= (ULONGLONG)patrolMs) {
            first = 0;
            lastPatrol = now;
            CleanupRoutines();
            PatrolRunAll();
            if (!g_stop) ProcessQueuedRuns();
        }
        now = GetTickCount64();
        if (now - lastPoll >= (ULONGLONG)pollMs) {
            int failed;
            lastPoll = now;
            failed = PollEventsOnce();
            if (failed) lastPoll = GetTickCount64() - (ULONGLONG)pollMs + 5000; /* 失败 5s 退避，不推进 offset */
            if (!g_stop) ProcessQueuedRuns();
        }
        for (int i = 0; i < 5 && !g_stop; i++) Sleep(50);
    }
    return 0;
}

/* ---- HTTP 路由处理 ------------------------------------------------------- */

static void HandleAgentRuns(SOCKET cs, const char* query) {
    char cbuf[256] = {0}, lbuf[32] = {0};
    int limit = 0;
    QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf));
    if (QueryGet(query, "limit", lbuf, (int)sizeof(lbuf)) && lbuf[0]) limit = atoi(lbuf);
    {
        char* js = AgentRunsJson(cbuf, limit);
        if (!js) { ReplyMsg(cs, 500, "读取 runs 失败"); return; }
        SendHttp(cs, 200, "application/json; charset=utf-8", js);
        free(js);
    }
}

static void HandleAgentHealth(SOCKET cs) {
    char* js = AgentHealthJson();
    if (!js) { ReplyMsg(cs, 500, "读取健康状态失败"); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleAgentPatrols(SOCKET cs, const char* query) {
    char cbuf[256] = {0}, lbuf[32] = {0};
    int limit = 0;
    QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf));
    if (QueryGet(query, "limit", lbuf, (int)sizeof(lbuf)) && lbuf[0]) limit = atoi(lbuf);
    {
        char* js = AgentPatrolsJson(cbuf, limit);
        if (!js) { ReplyMsg(cs, 500, "读取巡检记录失败"); return; }
        SendHttp(cs, 200, "application/json; charset=utf-8", js);
        free(js);
    }
}

static void HandleAgentEventsOffset(SOCKET cs, const char* query) {
    char cbuf[64] = {0};
    QueryGet(query, "consumer", cbuf, (int)sizeof(cbuf));
    {
        char* js = AgentEventOffsetJson(cbuf[0] ? cbuf : "orchestrator");
        if (!js) { ReplyMsg(cs, 500, "读取事件位点失败"); return; }
        SendHttp(cs, 200, "application/json; charset=utf-8", js);
        free(js);
    }
}

static void HandleAgentRunCancel(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    char* js;
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    {
        const char* rid = JStr(root, "run_id");
        if (!rid[0]) rid = JStr(root, "id");
        if (!rid[0]) { cJSON_Delete(root); ReplyMsg(cs, 400, "缺少 run_id"); return; }
        {
            char rid_copy[80];
            CopyS(rid_copy, (int)sizeof(rid_copy), rid);
            cJSON_Delete(root);
            js = AgentRunCancelJson(rid_copy);
            if (!js) { ReplyMsg(cs, 500, "取消失败"); return; }
            SendHttp(cs, 200, "application/json; charset=utf-8", js);
            free(js);
        }
    }
}

static void HandleAgentRun(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    const char* cin = JStr(root, "case_id");
    const char* reason = JStr(root, "reason");
    const char* trig = JStr(root, "trigger");
    const char* keyc = JStr(root, "key");
    if (!keyc[0]) keyc = JStr(root, "trigger_key");
    int budget = (int)JNum(root, "budget_ms", 120000);
    char codes[DAG_MAX_STEPS][32];
    const char* codeptrs[DAG_MAX_STEPS];
    int nc = 0;
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(root, "agents");
    if (!arr || !cJSON_IsArray(arr)) arr = cJSON_GetObjectItemCaseSensitive(root, "codes");
    if (arr && cJSON_IsArray(arr)) {
        cJSON* it = NULL;
        cJSON_ArrayForEach(it, arr) {
            if (cJSON_IsString(it) && it->valuestring && it->valuestring[0] && nc < DAG_MAX_STEPS) {
                ClipText(it->valuestring, codes[nc], (int)sizeof(codes[nc]));
                if (codes[nc][0]) { codeptrs[nc] = codes[nc]; nc++; }
            }
        }
    }
    char cid[160] = "";
    char ctype[256] = "";
    DbLock();
    EnsureTables();
    {
        char* rc = ResolveCase(cin);
        if (rc && rc[0]) {
            ClipText(rc, cid, (int)sizeof(cid));
            char* tt = Q1("SELECT COALESCE(type,'') FROM cases WHERE id=?", cid);
            if (tt) ClipText(tt, ctype, (int)sizeof(ctype));
            free(tt);
        }
        free(rc);
    }
    DbUnlock();
    if (!cid[0]) { cJSON_Delete(root); ReplyMsg(cs, 400, "案件不存在"); return; }
    if (nc == 0) {
        const char* defs[16];
        int nd = PickChainByType(ctype, defs, 16);
        for (int i = 0; i < nd && nc < DAG_MAX_STEPS; i++) {
            ClipText(defs[i], codes[nc], (int)sizeof(codes[nc]));
            codeptrs[nc] = codes[nc];
            nc++;
        }
    }
    {
        int ok = 0;
        char* js = RunOrchestrationDag(cid, codeptrs, nc, reason, budget,
                                       trig[0] ? trig : "api", keyc, &ok);
        cJSON_Delete(root);
        if (!js) { ReplyMsg(cs, 500, "DAG 执行失败"); return; }
        SendHttp(cs, 200, "application/json; charset=utf-8", js);
        free(js);
    }
}

/* ---- GET /agent/tick：手动触发一次 DAG 编排，返回 run_id 与状态 -------- */
static void HandleTick(SOCKET cs, const char* query) {
    char cid[160] = "";
    char ctype[256] = "";
    char keyc[256] = "";
    int ok = 0;
    char* js = NULL;
    (void)query;
    if (!g_db) { ReplyMsg(cs, 500, "数据库未就绪"); return; }
    DbLock();
    EnsureTables();
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT c.id, COALESCE(c.type,'') FROM cases c "
                "ORDER BY MAX(COALESCE((SELECT MAX(at) FROM case_events ce WHERE ce.case_id=c.id),''), "
                "COALESCE(c.created_at,'')) DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            if (S.step(st) == SQLITE_ROW) {
                ClipText(Txt(st, 0), cid, (int)sizeof(cid));
                ClipText(Txt(st, 1), ctype, (int)sizeof(ctype));
            }
            S.finalize(st);
        }
        if (cid[0]) {
            const char* cps[1] = { cid };
            int evseq = DbInt("SELECT COALESCE(MAX(seq),0) FROM case_events WHERE case_id=?", cps, 1);
            int evc = DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=?", cps, 1);
            int annc = DbInt("SELECT COUNT(*) FROM scene_annotations WHERE case_id=?", cps, 1);
            int ingc = DbInt("SELECT COUNT(*) FROM ingested_files WHERE case_id=?", cps, 1);
            int meetc = DbInt("SELECT COUNT(*) FROM meetings WHERE case_id=?", cps, 1);
            _snprintf(keyc, sizeof(keyc), "auto|%d|%d|%d|%d|%d", evseq, evc, annc, ingc, meetc);
            keyc[sizeof(keyc) - 1] = 0;
        }
    }
    DbUnlock();
    if (!cid[0]) {
        cJSON* resp = cJSON_CreateObject();
        cJSON_AddBoolToObject(resp, "ok", 1);
        cJSON_AddNumberToObject(resp, "orchestrated", 0);
        cJSON_AddBoolToObject(resp, "forced", 0);
        SendJsonTake(cs, 200, resp);
        return;
    }
    {
        const char* defs[16];
        int nd = PickChainByType(ctype, defs, 16);
        js = RunOrchestrationDag(cid, defs, nd, "手动巡检 /agent/tick", 120000, "tick", keyc, &ok);
    }
    {
        cJSON* resp = cJSON_CreateObject();
        cJSON* rj = js ? cJSON_Parse(js) : NULL;
        const char* rid = rj ? JStr(rj, "run_id") : "";
        const char* rst = rj ? JStr(rj, "status") : "";
        cJSON* idem = rj ? cJSON_GetObjectItemCaseSensitive(rj, "idempotent") : NULL;
        cJSON_AddBoolToObject(resp, "ok", 1);
        cJSON_AddNumberToObject(resp, "orchestrated", strcmp(rst, "done") == 0 ? 1 : 0);
        cJSON_AddBoolToObject(resp, "forced", 0);
        cJSON_AddStringToObject(resp, "case_id", cid);
        cJSON_AddStringToObject(resp, "run_id", rid);
        cJSON_AddStringToObject(resp, "status", rst);
        cJSON_AddBoolToObject(resp, "idempotent", (idem && cJSON_IsTrue(idem)) ? 1 : 0);
        if (rj) cJSON_Delete(rj);
        free(js);
        SendJsonTake(cs, 200, resp);
    }
}

/* ---- POST /evidence/item ：保存/更新证物条目 ----------------------------- */
static void HandleEvidenceItem(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    const char* case_in = JStr(root, "case_id");
    const char* label = JStr(root, "label");
    const char* kind = JStr(root, "kind");
    const char* model = JStr(root, "model_path");
    const char* thumb = JStr(root, "thumb_path");
    const char* note = JStr(root, "note");
    const char* id_in = JStr(root, "id");
    if (!label[0]) { ReplyMsg(cs, 400, "缺少 label"); cJSON_Delete(root); return; }
    DbLock();
    char* cid = ResolveCase(case_in ? case_in : "");
    DbUnlock();
    if (!cid) { ReplyMsg(cs, 400, "案件不存在"); cJSON_Delete(root); return; }
    char id[64];
    if (id_in && id_in[0]) { _snprintf(id, sizeof(id), "%s", id_in); }
    else { NewId("item", id, sizeof(id)); }
    const char* meta_val = "";
    char* meta_json = NULL;
    cJSON* mi = cJSON_GetObjectItemCaseSensitive(root, "metadata");
    if (mi) {
        if (cJSON_IsString(mi)) { meta_val = mi->valuestring ? mi->valuestring : ""; }
        else { meta_json = cJSON_PrintUnformatted(mi); meta_val = meta_json ? meta_json : ""; }
    }
    char at[32];
    NowStr(at, sizeof(at));
    const char* ps[9] = {
        id, cid, (kind && kind[0]) ? kind : "证物", label,
        model ? model : "", thumb ? thumb : "", note ? note : "", meta_val, at
    };
    int ok = 0;
    DbLock();
    /* 同一 id 再次保存时只更新内容字段，保留原创建时间 */
    ok = DbRun("INSERT INTO evidence_items(id,case_id,kind,label,model_path,thumb_path,note,metadata,created_at) "
               "VALUES(?,?,?,?,?,?,?,?,?) ON CONFLICT(id) DO UPDATE SET "
               "case_id=excluded.case_id,kind=excluded.kind,label=excluded.label,model_path=excluded.model_path,"
               "thumb_path=excluded.thumb_path,note=excluded.note,metadata=excluded.metadata", ps, 9);
    DbUnlock();
    if (meta_json) cJSON_free(meta_json);
    if (ok && cid && cid[0]) {
        char* kgjs = NULL;
        KgRebuildCase(cid, &kgjs);
        if (kgjs) free(kgjs);
    }
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", ok ? 1 : 0);
    if (ok) cJSON_AddStringToObject(resp, "id", id);
    SendJsonTake(cs, ok ? 200 : 500, resp);
    free(cid);
    cJSON_Delete(root);
}

/* ---- GET /evidence/items?case_id= ：列出证物条目 ------------------------- */
static void HandleEvidenceItems(SOCKET cs, const char* query) {
    char cbuf[256] = {0};
    if (!QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf)) || !cbuf[0]) { ReplyMsg(cs, 400, "缺少 case_id"); return; }
    DbLock();
    char* cid = ResolveCase(cbuf);
    DbUnlock();
    if (!cid) { ReplyMsg(cs, 400, "案件不存在"); return; }
    cJSON* arr = cJSON_CreateArray();
    DbLock();
    sqlite3_stmt* st = NULL;
    if (S.prepare_v2(g_db,
        "SELECT id,COALESCE(kind,''),COALESCE(label,''),COALESCE(model_path,''),COALESCE(thumb_path,''),"
        "COALESCE(note,''),COALESCE(created_at,'') FROM evidence_items WHERE case_id=? ORDER BY created_at DESC LIMIT 200",
        -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "id", (const char*)S.column_text(st, 0));
            cJSON_AddStringToObject(o, "kind", (const char*)S.column_text(st, 1));
            cJSON_AddStringToObject(o, "label", (const char*)S.column_text(st, 2));
            cJSON_AddStringToObject(o, "model_path", (const char*)S.column_text(st, 3));
            cJSON_AddStringToObject(o, "thumb_path", (const char*)S.column_text(st, 4));
            cJSON_AddStringToObject(o, "note", (const char*)S.column_text(st, 5));
            cJSON_AddStringToObject(o, "created_at", (const char*)S.column_text(st, 6));
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    DbUnlock();
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddItemToObject(resp, "items", arr);
    SendJsonTake(cs, 200, resp);
    free(cid);
}

/* ---- GET /evidence/detail?id= ：证物条目详情 --------------------------- */
static void HandleEvidenceDetail(SOCKET cs, const char* query) {
    char ibuf[128] = {0};
    if (!QueryGet(query, "id", ibuf, (int)sizeof(ibuf)) || !ibuf[0]) { ReplyMsg(cs, 400, "缺少 id"); return; }
    cJSON* resp = NULL;
    DbLock();
    sqlite3_stmt* st = NULL;
    if (S.prepare_v2(g_db,
        "SELECT id,COALESCE(case_id,''),COALESCE(kind,''),COALESCE(label,''),COALESCE(model_path,''),"
        "COALESCE(thumb_path,''),COALESCE(note,''),COALESCE(metadata,''),COALESCE(created_at,'') "
        "FROM evidence_items WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, ibuf, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            resp = cJSON_CreateObject();
            cJSON_AddBoolToObject(resp, "ok", 1);
            cJSON_AddStringToObject(resp, "id", (const char*)S.column_text(st, 0));
            cJSON_AddStringToObject(resp, "case_id", (const char*)S.column_text(st, 1));
            cJSON_AddStringToObject(resp, "kind", (const char*)S.column_text(st, 2));
            cJSON_AddStringToObject(resp, "label", (const char*)S.column_text(st, 3));
            cJSON_AddStringToObject(resp, "model_path", (const char*)S.column_text(st, 4));
            cJSON_AddStringToObject(resp, "thumb_path", (const char*)S.column_text(st, 5));
            cJSON_AddStringToObject(resp, "note", (const char*)S.column_text(st, 6));
            cJSON_AddStringToObject(resp, "metadata", (const char*)S.column_text(st, 7));
            cJSON_AddStringToObject(resp, "created_at", (const char*)S.column_text(st, 8));
        }
        S.finalize(st);
    }
    DbUnlock();
    if (resp) SendJsonTake(cs, 200, resp);
    else ReplyMsg(cs, 404, "证物条目不存在");
}

/* ---- GET /scene/models?case_id= ：现场模型列表 ------------------------- */
static void HandleSceneModels(SOCKET cs, const char* query) {
    char cbuf[256] = {0};
    if (!QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf)) || !cbuf[0]) { ReplyMsg(cs, 400, "缺少 case_id"); return; }
    DbLock();
    char* cid = ResolveCase(cbuf);
    DbUnlock();
    if (!cid) { ReplyMsg(cs, 400, "案件不存在"); return; }
    cJSON* arr = cJSON_CreateArray();
    char sql[512];
    _snprintf(sql, sizeof(sql),
        "SELECT id,COALESCE(name,''),COALESCE(model_path,''),COALESCE(CAST(real_length AS TEXT),''),"
        "COALESCE(CAST(real_width AS TEXT),''),COALESCE(CAST(real_height AS TEXT),''),COALESCE(created_at,'') "
        "FROM scene_models WHERE case_id=? ORDER BY created_at DESC LIMIT 100");
    DbLock();
    sqlite3_stmt* st = NULL;
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "id", (const char*)S.column_text(st, 0));
            cJSON_AddStringToObject(o, "name", (const char*)S.column_text(st, 1));
            cJSON_AddStringToObject(o, "model_path", (const char*)S.column_text(st, 2));
            cJSON_AddStringToObject(o, "real_length", (const char*)S.column_text(st, 3));
            cJSON_AddStringToObject(o, "real_width", (const char*)S.column_text(st, 4));
            cJSON_AddStringToObject(o, "real_height", (const char*)S.column_text(st, 5));
            cJSON_AddStringToObject(o, "created_at", (const char*)S.column_text(st, 6));
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    DbUnlock();
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddItemToObject(resp, "models", arr);
    SendJsonTake(cs, 200, resp);
    free(cid);
}

/* ---- 3D 模型上传/下载：base64 编解码与文件路径辅助 ----------------------- */

/* base64 编码（CRYPT_STRING_BASE64 | NOCRLF，无换行）；返回 malloc 字符串 */
static char* B64Encode(const unsigned char* data, int len) {
    DWORD need = 0;
    if (!CryptBinaryToStringA(data, (DWORD)len,
            CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, NULL, &need))
        return NULL;
    if (need == 0) need = 1;
    char* out = (char*)malloc((size_t)need);
    if (!out) return NULL;
    if (!CryptBinaryToStringA(data, (DWORD)len,
            CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, out, &need)) {
        free(out);
        return NULL;
    }
    return out;
}

/* base64 解码；成功返回 malloc 字节并写 *outlen，失败返回 NULL */
static unsigned char* B64Decode(const char* s, int slen, int* outlen) {
    *outlen = 0;
    DWORD need = 0;
    if (!CryptStringToBinaryA(s, (DWORD)slen, CRYPT_STRING_BASE64,
            NULL, &need, NULL, NULL))
        return NULL;
    if (need == 0) return NULL;
    unsigned char* out = (unsigned char*)malloc((size_t)need);
    if (!out) return NULL;
    if (!CryptStringToBinaryA(s, (DWORD)slen, CRYPT_STRING_BASE64,
            out, &need, NULL, NULL)) {
        free(out);
        return NULL;
    }
    *outlen = (int)need;
    return out;
}

/* 递归创建目录（已存在则忽略失败） */
static void EnsureDirTreeW(const wchar_t* path) {
    wchar_t tmp[MAX_PATH];
    if (!path) return;
    wcsncpy(tmp, path, MAX_PATH - 1);
    tmp[MAX_PATH - 1] = 0;
    for (wchar_t* p = tmp + 1; *p; p++) {
        if (*p == L'\\' || *p == L'/') {
            wchar_t c = *p;
            *p = 0;
            CreateDirectoryW(tmp, NULL);
            *p = c;
        }
    }
    CreateDirectoryW(tmp, NULL);
}

/* 文件/目录名安全化：仅保留字母数字 _ -，其余替换为 _ */
static void SafeName(const char* in, char* out, int cap) {
    int j = 0;
    if (cap <= 0) return;
    for (int i = 0; in && in[i] && j < cap - 1; i++) {
        char c = in[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-')
            out[j++] = c;
        else
            out[j++] = '_';
    }
    if (j == 0) out[j++] = '_';
    out[j] = 0;
}

/* ASCII 字符串拓宽为宽字符 */
static void AsciiWiden(const char* s, wchar_t* out, int cap) {
    int i = 0;
    if (cap <= 0) return;
    for (; s && s[i] && i < cap - 1; i++) out[i] = (wchar_t)(unsigned char)s[i];
    out[i] = 0;
}

/* 整文件读取（宽路径）；成功返回 malloc 缓冲并写 *outLen */
static unsigned char* ReadFileAllW(const wchar_t* path, int* outLen) {
    *outLen = 0;
    FILE* fp = _wfopen(path, L"rb");
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return NULL; }
    long sz = ftell(fp);
    if (sz < 0) { fclose(fp); return NULL; }
    rewind(fp);
    unsigned char* buf = (unsigned char*)malloc((size_t)sz + 1);
    if (!buf) { fclose(fp); return NULL; }
    size_t rd = (sz > 0) ? fread(buf, 1, (size_t)sz, fp) : 0;
    fclose(fp);
    if ((long)rd != sz) { free(buf); return NULL; }
    buf[sz] = 0;
    *outLen = (int)sz;
    return buf;
}

/* ---- POST /scene/model_upload：上传 3D 模型（PLY，base64） -------------- */
static void HandleSceneModelUpload(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }

    const char* case_in = JStr(root, "case_id");
    const char* name = JStr(root, "name");
    const char* b64 = JStr(root, "ply_base64");
    char msg[256] = {0};
    char id[64] = {0};
    char* model_path = NULL;
    char* cid = NULL;
    unsigned char* data = NULL;
    int datalen = 0;
    int http = 500, ok = 0;

    if (!case_in[0]) { ReplyMsg(cs, 400, "缺少 case_id"); cJSON_Delete(root); return; }
    if (!b64[0])     { ReplyMsg(cs, 400, "缺少 ply_base64"); cJSON_Delete(root); return; }

    data = B64Decode(b64, (int)strlen(b64), &datalen);
    if (!data || datalen <= 0) {
        free(data);
        ReplyMsg(cs, 400, "ply_base64 解码失败");
        cJSON_Delete(root);
        return;
    }

    double rl = JNum(root, "real_length", 0);
    double rw = JNum(root, "real_width", 0);
    double rh = JNum(root, "real_height", 0);

    DbLock();
    if (!g_db) { CopyS(msg, sizeof(msg), "数据库未就绪"); goto unlock; }
    EnsureTables();
    cid = ResolveCase(case_in);
    if (!cid) { http = 404; CopyS(msg, sizeof(msg), "案件不存在"); goto unlock; }

    NewId("model", id, sizeof(id));
    {
        char scase[160], sid[96];
        wchar_t wcase[176], wid[112];
        wchar_t base[MAX_PATH], wdir[MAX_PATH], wfile[MAX_PATH];
        SafeName(cid, scase, sizeof(scase));
        SafeName(id, sid, sizeof(sid));
        AsciiWiden(scase, wcase, 176);
        AsciiWiden(sid, wid, 112);

        _snwprintf(base, MAX_PATH, L"%s\\models", g_dataDir);
        base[MAX_PATH - 1] = 0;
        _snwprintf(wdir, MAX_PATH, L"%s\\%s", base, wcase);
        wdir[MAX_PATH - 1] = 0;
        EnsureDirTreeW(wdir);
        _snwprintf(wfile, MAX_PATH, L"%s\\%s.ply", wdir, wid);
        wfile[MAX_PATH - 1] = 0;

        FILE* fp = _wfopen(wfile, L"wb");
        if (!fp) { CopyS(msg, sizeof(msg), "模型文件写入失败"); goto unlock; }
        size_t wr = fwrite(data, 1, (size_t)datalen, fp);
        fclose(fp);
        if ((int)wr != datalen) { CopyS(msg, sizeof(msg), "模型文件写入不完整"); goto unlock; }

        model_path = W2U8_Alloc(wfile);
        if (!model_path || !model_path[0]) { CopyS(msg, sizeof(msg), "内存不足"); goto unlock; }
    }

    {
        char rls[64], rws[64], rhs[64], at[32];
        _snprintf(rls, sizeof(rls), "%.6f", rl); rls[sizeof(rls) - 1] = 0;
        _snprintf(rws, sizeof(rws), "%.6f", rw); rws[sizeof(rws) - 1] = 0;
        _snprintf(rhs, sizeof(rhs), "%.6f", rh); rhs[sizeof(rhs) - 1] = 0;
        NowStr(at, sizeof(at));
        const char* ps[9] = { id, cid, name, model_path, rls, rws, rhs, at, at };
        ok = DbRun("INSERT OR REPLACE INTO scene_models("
                   "id,case_id,name,model_path,real_length,real_width,real_height,"
                   "created_at,updated_at) VALUES(?,?,?,?,?,?,?,?,?)", ps, 9);
        if (!ok) CopyS(msg, sizeof(msg), "模型入库失败");
    }
    http = ok ? 200 : 500;

unlock:
    DbUnlock();
    free(data);

    if (ok) {
        Audit("闻简", "SCENE_MODEL_UPLOAD", "scene_model", id, name);
        cJSON* resp = cJSON_CreateObject();
        if (resp) {
            cJSON_AddBoolToObject(resp, "ok", 1);
            cJSON_AddStringToObject(resp, "id", id);
            cJSON_AddStringToObject(resp, "model_path", model_path ? model_path : "");
        }
        SendJsonTake(cs, 200, resp);
    } else {
        ReplyMsg(cs, http, msg[0] ? msg : "模型上传失败");
    }

    free(model_path);
    free(cid);
    cJSON_Delete(root);
}

/* ---- GET /scene/model_file?id=：下载 3D 模型（base64 编码） -------------- */
static void HandleSceneModelFile(SOCKET cs, const char* query) {
    char ibuf[128] = {0};
    if (!QueryGet(query, "id", ibuf, (int)sizeof(ibuf)) || !ibuf[0]) {
        ReplyMsg(cs, 400, "缺少 id");
        return;
    }

    char* path = NULL;
    char* name = NULL;
    DbLock();
    if (g_db) {
        EnsureTables();
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT COALESCE(model_path,''),COALESCE(name,'') "
                "FROM scene_models WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, ibuf, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                const char* p = Txt(st, 0);
                const char* nm = Txt(st, 1);
                path = _strdup(p ? p : "");
                name = _strdup(nm ? nm : "");
            }
            S.finalize(st);
        }
    }
    DbUnlock();

    if (!path || !path[0]) {
        free(path);
        free(name);
        ReplyMsg(cs, 404, "模型不存在");
        return;
    }

    wchar_t* wpath = (wchar_t*)U82W_Alloc(path);
    if (!wpath) {
        free(path);
        free(name);
        ReplyMsg(cs, 500, "内存不足");
        return;
    }
    /* 下载前校验：路径必须位于 data\models 下，禁止重解析点/符号链接/junction，且文件不超过 300MB */
    {
        wchar_t baseW[MAX_PATH], fullW[MAX_PATH * 2];
        _snwprintf(baseW, MAX_PATH, L"%s\\models", g_dataDir);
        baseW[MAX_PATH - 1] = 0;
        if (PgPathHasReparseW(baseW) || !PgSafeWithinW(baseW, wpath, 1, fullW, MAX_PATH * 2)) {
            free(wpath);
            free(path);
            free(name);
            ReplyMsg(cs, 403, "模型路径不允许访问或包含重解析点");
            return;
        }
        WIN32_FILE_ATTRIBUTE_DATA fad;
        if (!GetFileAttributesExW(fullW, GetFileExInfoStandard, &fad)) {
            free(wpath);
            free(path);
            free(name);
            ReplyMsg(cs, 404, "模型文件读取失败");
            return;
        }
        long long fsz = ((long long)fad.nFileSizeHigh << 32) | (long long)fad.nFileSizeLow;
        if (fsz > UPLOAD_MAX_TOTAL_BYTES) {
            free(wpath);
            free(path);
            free(name);
            ReplyMsg(cs, 413, "模型文件超过 300MB 限制");
            return;
        }
    }
    int flen = 0;
    unsigned char* data = wpath ? ReadFileAllW(wpath, &flen) : NULL;
    free(wpath);
    free(path);
    if (!data) {
        free(name);
        ReplyMsg(cs, 404, "模型文件读取失败");
        return;
    }

    char* b64 = B64Encode(data, flen);
    free(data);
    if (!b64) {
        free(name);
        ReplyMsg(cs, 500, "base64 编码失败");
        return;
    }

    cJSON* resp = cJSON_CreateObject();
    if (resp) {
        cJSON_AddBoolToObject(resp, "ok", 1);
        cJSON_AddStringToObject(resp, "base64", b64);
        cJSON_AddStringToObject(resp, "name", name ? name : "");
    }
    SendJsonTake(cs, 200, resp);
    free(b64);
    free(name);
}

/* ---- 分块上传会话表（单线程 accept 循环，无需加锁） --------------------- */
#define UPLOAD_MAX_SLOTS 32
#define UPLOAD_TIMEOUT_SEC     1800                        /* 会话 30 分钟超时回收 */

typedef struct {
    int      used;
    char     upload_id[64];
    char     case_id[128];
    char     name[256];
    wchar_t  part_path[MAX_PATH];
    wchar_t  final_path[MAX_PATH];
    long long received;
    time_t   started_at;
} UploadSlot;

static UploadSlot g_uploads[UPLOAD_MAX_SLOTS];

static void UploadSlotRelease(UploadSlot* slot, int delete_part) {
    if (!slot) return;
    if (delete_part && slot->used && slot->part_path[0]) DeleteFileW(slot->part_path);
    memset(slot, 0, sizeof(*slot));
}

/* 超时会话回收：删除残留 .part 并释放槽位 */
static void UploadReclaimExpired(void) {
    time_t now = time(NULL);
    for (int i = 0; i < UPLOAD_MAX_SLOTS; i++) {
        if (g_uploads[i].used && g_uploads[i].started_at > 0 &&
            (now - g_uploads[i].started_at) > UPLOAD_TIMEOUT_SEC) {
            UploadSlotRelease(&g_uploads[i], 1);
        }
    }
}

static UploadSlot* UploadFind(const char* id) {
    if (!id || !id[0]) return NULL;
    UploadReclaimExpired();
    for (int i = 0; i < UPLOAD_MAX_SLOTS; i++) {
        if (g_uploads[i].used && strcmp(g_uploads[i].upload_id, id) == 0)
            return &g_uploads[i];
    }
    return NULL;
}

/* ---- POST /scene/model_begin：开始一次分块上传 --------------------------- */
static void HandleSceneModelBegin(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    const char* case_in = JStr(root, "case_id");
    const char* name = JStr(root, "name");
    if (!case_in[0]) { ReplyMsg(cs, 400, "缺少 case_id"); cJSON_Delete(root); return; }

    UploadSlot* slot = NULL;
    UploadReclaimExpired();
    for (int i = 0; i < UPLOAD_MAX_SLOTS; i++) {
        if (!g_uploads[i].used) { slot = &g_uploads[i]; break; }
    }
    if (!slot) { ReplyMsg(cs, 503, "上传会话已满，请先完成或重试"); cJSON_Delete(root); return; }

    char* cid = NULL;
    DbLock();
    if (g_db) { EnsureTables(); cid = ResolveCase(case_in); }
    DbUnlock();
    if (!cid) { ReplyMsg(cs, 404, "案件不存在"); cJSON_Delete(root); return; }

    char id[64] = {0};
    NewId("upl", id, sizeof(id));

    char scase[160], sid[96];
    wchar_t wcase[176], wid[112];
    wchar_t base[MAX_PATH], wdir[MAX_PATH], wpart[MAX_PATH], wfinal[MAX_PATH];
    SafeName(cid, scase, sizeof(scase));
    SafeName(id, sid, sizeof(sid));
    AsciiWiden(scase, wcase, 176);
    AsciiWiden(sid, wid, 112);

    _snwprintf(base, MAX_PATH, L"%s\\models", g_dataDir);
    base[MAX_PATH - 1] = 0;
    _snwprintf(wdir, MAX_PATH, L"%s\\%s", base, wcase);
    wdir[MAX_PATH - 1] = 0;
    EnsureDirTreeW(wdir);
    _snwprintf(wpart, MAX_PATH, L"%s\\%s.part", wdir, wid);
    wpart[MAX_PATH - 1] = 0;
    _snwprintf(wfinal, MAX_PATH, L"%s\\%s.ply", wdir, wid);
    wfinal[MAX_PATH - 1] = 0;

    FILE* fp = _wfopen(wpart, L"wb");
    if (!fp) { ReplyMsg(cs, 500, "临时文件创建失败"); free(cid); cJSON_Delete(root); return; }
    fclose(fp);

    memset(slot, 0, sizeof(*slot));
    slot->used = 1;
    CopyS(slot->upload_id, sizeof(slot->upload_id), id);
    CopyS(slot->case_id, sizeof(slot->case_id), cid);
    CopyS(slot->name, sizeof(slot->name), name);
    wcscpy(slot->part_path, wpart);
    wcscpy(slot->final_path, wfinal);
    slot->received = 0;
    slot->started_at = time(NULL);

    cJSON* resp = cJSON_CreateObject();
    if (resp) {
        cJSON_AddBoolToObject(resp, "ok", 1);
        cJSON_AddStringToObject(resp, "upload_id", id);
    }
    SendJsonTake(cs, 200, resp);
    free(cid);
    cJSON_Delete(root);
}

/* ---- POST /scene/model_chunk：追加一块 base64 数据 ----------------------- */
static void HandleSceneModelChunk(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    const char* uid = JStr(root, "upload_id");
    const char* b64 = JStr(root, "chunk_base64");
    if (!uid[0]) { ReplyMsg(cs, 400, "缺少 upload_id"); cJSON_Delete(root); return; }
    UploadSlot* slot = UploadFind(uid);
    if (!slot) { ReplyMsg(cs, 404, "上传会话不存在"); cJSON_Delete(root); return; }

    int datalen = 0;
    unsigned char* data = NULL;
    if (b64[0]) {
        data = B64Decode(b64, (int)strlen(b64), &datalen);
        if (!data || datalen <= 0) {
            free(data);
            ReplyMsg(cs, 400, "chunk_base64 解码失败");
            cJSON_Delete(root);
            return;
        }
    }

    if (datalen > 0) {
        if (slot->received + (long long)datalen > UPLOAD_MAX_TOTAL_BYTES) {
            free(data);
            UploadSlotRelease(slot, 1);
            ReplyMsg(cs, 413, "模型文件超过 300MB 限制");
            cJSON_Delete(root);
            return;
        }
        FILE* fp = _wfopen(slot->part_path, L"ab");
        if (!fp) { free(data); ReplyMsg(cs, 500, "临时文件打开失败"); cJSON_Delete(root); return; }
        size_t wr = fwrite(data, 1, (size_t)datalen, fp);
        fclose(fp);
        free(data);
        if ((int)wr != datalen) { ReplyMsg(cs, 500, "临时文件写入不完整"); cJSON_Delete(root); return; }
        slot->received += datalen;
    }

    cJSON* resp = cJSON_CreateObject();
    if (resp) {
        cJSON_AddBoolToObject(resp, "ok", 1);
        cJSON_AddNumberToObject(resp, "received", (double)slot->received);
    }
    SendJsonTake(cs, 200, resp);
    cJSON_Delete(root);
}

/* ---- POST /scene/model_finish：落盘改名并写入 scene_models -------------- */
static void HandleSceneModelFinish(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    const char* uid = JStr(root, "upload_id");
    if (!uid[0]) { ReplyMsg(cs, 400, "缺少 upload_id"); cJSON_Delete(root); return; }
    UploadSlot* slot = UploadFind(uid);
    if (!slot) { ReplyMsg(cs, 404, "上传会话不存在"); cJSON_Delete(root); return; }

    /* 使用 BEGIN 时保存的路径快照，避免会话被复用；立即释放槽位（成功/失败都不残留） */
    wchar_t wpart[MAX_PATH], wfinal[MAX_PATH];
    char sid[96], sname[256], scid[128];
    wcscpy(wpart, slot->part_path);
    wcscpy(wfinal, slot->final_path);
    CopyS(sid, sizeof(sid), slot->upload_id);
    CopyS(sname, sizeof(sname), slot->name);
    CopyS(scid, sizeof(scid), slot->case_id);
    UploadSlotRelease(slot, 0);

    double rl = JNum(root, "real_length", 0);
    double rw = JNum(root, "real_width", 0);
    double rh = JNum(root, "real_height", 0);

    if (!MoveFileExW(wpart, wfinal, MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(wpart);
        ReplyMsg(cs, 500, "模型文件重命名失败");
        cJSON_Delete(root);
        return;
    }

    char* model_path = W2U8_Alloc(wfinal);
    if (!model_path || !model_path[0]) {
        free(model_path);
        DeleteFileW(wfinal);
        ReplyMsg(cs, 500, "内存不足");
        cJSON_Delete(root);
        return;
    }

    char rls[64], rws[64], rhs[64], at[32];
    _snprintf(rls, sizeof(rls), "%.6f", rl); rls[sizeof(rls) - 1] = 0;
    _snprintf(rws, sizeof(rws), "%.6f", rw); rws[sizeof(rws) - 1] = 0;
    _snprintf(rhs, sizeof(rhs), "%.6f", rh); rhs[sizeof(rhs) - 1] = 0;
    NowStr(at, sizeof(at));

    int ok = 0;
    DbLock();
    if (g_db) {
        EnsureTables();
        const char* ps[9] = { sid, scid, sname, model_path, rls, rws, rhs, at, at };
        ok = DbRun("INSERT OR REPLACE INTO scene_models("
                   "id,case_id,name,model_path,real_length,real_width,real_height,"
                   "created_at,updated_at) VALUES(?,?,?,?,?,?,?,?,?)", ps, 9);
    }
    DbUnlock();

    if (!ok) {
        DeleteFileW(wfinal);
        free(model_path);
        ReplyMsg(cs, 500, "模型入库失败");
        cJSON_Delete(root);
        return;
    }


    Audit("闻简", "SCENE_MODEL_UPLOAD", "scene_model", sid, sname);

    cJSON* resp = cJSON_CreateObject();
    if (resp) {
        cJSON_AddBoolToObject(resp, "ok", 1);
        cJSON_AddStringToObject(resp, "id", sid);
        cJSON_AddStringToObject(resp, "model_path", model_path);
    }
    SendJsonTake(cs, 200, resp);
    free(model_path);
    cJSON_Delete(root);
}

/* 会议内容快照：对 utterances + minutes 做确定性 JSON 序列化（调用前需持有 g_db_lock） */
static char* MeetingContentSnapLocked(const char* mid) {
    cJSON* o = cJSON_CreateObject();
    cJSON* ua = cJSON_CreateArray();
    cJSON* ma = cJSON_CreateArray();
    if (!o || !ua || !ma) { if (o) cJSON_Delete(o); else { if (ua) cJSON_Delete(ua); if (ma) cJSON_Delete(ma); } return NULL; }
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT id,COALESCE(speaker,0),COALESCE(text,''),COALESCE(ms,0) FROM utterances WHERE meeting_id=? ORDER BY id", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, mid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* u = cJSON_CreateArray();
                cJSON_AddItemToArray(u, cJSON_CreateString(Txt(st, 0)));
                cJSON_AddItemToArray(u, cJSON_CreateNumber((double)S.column_int64(st, 1)));
                cJSON_AddItemToArray(u, cJSON_CreateString(Txt(st, 2)));
                cJSON_AddItemToArray(u, cJSON_CreateNumber((double)S.column_int64(st, 3)));
                cJSON_AddItemToArray(ua, u);
            }
            S.finalize(st);
        }
    }
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT id,COALESCE(overview,''),COALESCE(topics,''),COALESCE(decisions,''),COALESCE(actions,'') FROM minutes WHERE meeting_id=? ORDER BY id", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, mid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* m = cJSON_CreateArray();
                cJSON_AddItemToArray(m, cJSON_CreateString(Txt(st, 0)));
                cJSON_AddItemToArray(m, cJSON_CreateString(Txt(st, 1)));
                cJSON_AddItemToArray(m, cJSON_CreateString(Txt(st, 2)));
                cJSON_AddItemToArray(m, cJSON_CreateString(Txt(st, 3)));
                cJSON_AddItemToArray(m, cJSON_CreateString(Txt(st, 4)));
                cJSON_AddItemToArray(ma, m);
            }
            S.finalize(st);
        }
    }
    cJSON_AddItemToObject(o, "utterances", ua);
    cJSON_AddItemToObject(o, "minutes", ma);
    {
        char* out = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
        return out;
    }
}

/* ---- POST /meeting/sync：鸿蒙会议转写与纪要回传，落桌面 meetings/utterances/minutes ---- */
static void HandleMeetingSync(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    const char* mid = JStr(root, "meeting_id");
    if (!mid[0]) mid = JStr(root, "id");
    if (!mid[0]) { ReplyMsg(cs, 400, "缺少 meeting_id"); cJSON_Delete(root); return; }
    const char* title = JStr(root, "title");
    const char* status = JStr(root, "status");
    const char* case_in = JStr(root, "case_id");
    /* 会议类型：payload kind/role 为 interrogation/审讯/讯问 时规范化为“审讯” */
    const char* kind_in = JStr(root, "kind");
    const char* role_in = JStr(root, "role");
    char kind_norm[64] = {0};
    {
        const char* ksrc = kind_in[0] ? kind_in : role_in;
        if (ksrc[0]) {
            if (strstr(ksrc, "审讯") || strstr(ksrc, "讯问") || _stricmp(ksrc, "interrogation") == 0)
                CopyS(kind_norm, (int)sizeof(kind_norm), "审讯");
            else
                CopyS(kind_norm, (int)sizeof(kind_norm), ksrc);
        }
    }
    /* 可选的会议级讯问人角色覆盖（officerSpeakers 数组） */
    char officer_speakers_json[128] = {0};
    {
        cJSON* osp = cJSON_GetObjectItemCaseSensitive(root, "officerSpeakers");
        if (!osp) osp = cJSON_GetObjectItemCaseSensitive(root, "officer_speakers");
        if (osp && (cJSON_IsArray(osp) || cJSON_IsNumber(osp))) {
            char* sj = cJSON_PrintUnformatted(osp);
            if (sj) {
                CopyS(officer_speakers_json, (int)sizeof(officer_speakers_json), sj);
                free(sj);
            }
        }
    }
    DbLock();
    char* cid = case_in[0] ? ResolveCase(case_in) : NULL;
    DbUnlock();
    if (case_in[0] && (!cid || !cid[0])) {
        free(cid);
        cJSON_Delete(root);
        ReplyMsg(cs, 404, "案件不存在");
        return;
    }
    char at[32];
    NowStr(at, sizeof(at));
    int utt_n = 0;
    int utt_conflicts = 0;
    int has_minutes = 0;
    char overview_copy[1024] = {0};
    char* cid_copy = cid ? _strdup(cid) : NULL;
    if (cid) free(cid);

    DbLock();
    EnsureTables();
    QcEnsureTables();
    char* snap_before = MeetingContentSnapLocked(mid);
    /* 读取旧会议并合并保护：缺省/占位标题、空状态、空 kind 不覆盖已有值 */
    char title_store[512] = {0}, kind_store[64] = {0}, case_store[256] = {0}, status_store[64] = {0};
    int meeting_exists = 0;
    {
        sqlite3_stmt* ms = NULL;
        if (S.prepare_v2(g_db,
                "SELECT COALESCE(title,''),COALESCE(kind,''),COALESCE(case_id,''),COALESCE(status,'') "
                "FROM meetings WHERE id=? LIMIT 1", -1, &ms, NULL) == SQLITE_OK) {
            S.bind_text(ms, 1, mid, -1, SQLITE_TRANSIENT);
            if (S.step(ms) == SQLITE_ROW) {
                meeting_exists = 1;
                CopyS(title_store, (int)sizeof(title_store), Txt(ms, 0));
                CopyS(kind_store, (int)sizeof(kind_store), Txt(ms, 1));
                CopyS(case_store, (int)sizeof(case_store), Txt(ms, 2));
                CopyS(status_store, (int)sizeof(status_store), Txt(ms, 3));
            }
            S.finalize(ms);
        }
    }
    /* 归属保护：已归属某案件的会议禁止被改写为其他案件 */
    if (meeting_exists && case_store[0] && cid_copy && cid_copy[0] && strcmp(case_store, cid_copy) != 0) {
        free(snap_before);
        DbUnlock();
        free(cid_copy);
        cJSON_Delete(root);
        ReplyMsg(cs, 409, "会议已归属其他案件，禁止跨案件改写");
        return;
    }
    if (title[0] && strcmp(title, "未命名会议") != 0) CopyS(title_store, (int)sizeof(title_store), title);
    else if (!title_store[0]) CopyS(title_store, (int)sizeof(title_store), "未命名会议");
    if (kind_norm[0]) CopyS(kind_store, (int)sizeof(kind_store), kind_norm);
    else if (!kind_store[0]) CopyS(kind_store, (int)sizeof(kind_store), "meeting");
    if (cid_copy && cid_copy[0]) CopyS(case_store, (int)sizeof(case_store), cid_copy);
    if (status[0]) CopyS(status_store, (int)sizeof(status_store), status);
    else if (!status_store[0]) CopyS(status_store, (int)sizeof(status_store), "completed");
    const char* mp[6] = { mid, title_store, kind_store, case_store, status_store, at };
    DbRun("INSERT INTO meetings(id,title,kind,case_id,status,created_at) VALUES(?,?,?,?,?,?) "
          "ON CONFLICT(id) DO UPDATE SET "
          "title=CASE WHEN excluded.title NOT IN ('','未命名会议') THEN excluded.title ELSE meetings.title END,"
          "kind=CASE WHEN excluded.kind<>'' THEN excluded.kind ELSE meetings.kind END,"
          "case_id=CASE WHEN excluded.case_id<>'' THEN excluded.case_id ELSE meetings.case_id END,"
          "status=CASE WHEN excluded.status='' THEN meetings.status ELSE excluded.status END", mp, 6);
    if (officer_speakers_json[0]) {
        DbRun("UPDATE meetings SET officer_speakers=? WHERE id=?", (const char*[]){ officer_speakers_json, mid }, 2);
    }

    cJSON* utt = cJSON_GetObjectItemCaseSensitive(root, "utterances");
    if (utt && cJSON_IsArray(utt)) {
        int has_stable = 0;
        cJSON* u0 = NULL;
        cJSON_ArrayForEach(u0, utt) {
            if (!cJSON_IsObject(u0)) continue;
            const char* sid0 = JStr(u0, "id");
            if (!sid0[0]) sid0 = JStr(u0, "utteranceId");
            if (sid0[0]) { has_stable = 1; break; }
        }
        /* 事务化写入：无稳定 id 时按会议删插；有稳定 id 时按 id UPSERT 保留其他记录 */
        if (S.exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) == SQLITE_OK) {
            int tx_ok = 1;
            if (!has_stable) {
                const char* dp[1] = { mid };
                if (!DbRun("DELETE FROM utterances WHERE meeting_id=?", dp, 1)) tx_ok = 0;
            }
            if (tx_ok) {
                cJSON* u = NULL;
                int idx = 0;
                cJSON_ArrayForEach(u, utt) {
                    if (!tx_ok) break;
                    if (!cJSON_IsObject(u)) { idx++; continue; }
                    const char* text = JStr(u, "text");
                    if (!text[0]) text = JStr(u, "displayText");
                    if (!text[0]) text = JStr(u, "machineText");
                    cJSON* sp = cJSON_GetObjectItemCaseSensitive(u, "speaker");
                    if (!sp) sp = cJSON_GetObjectItemCaseSensitive(u, "speakerIndex");
                    cJSON* ms = cJSON_GetObjectItemCaseSensitive(u, "ms");
                    if (!ms) ms = cJSON_GetObjectItemCaseSensitive(u, "startTimeMs");
                    int speaker = (sp && cJSON_IsNumber(sp)) ? (int)sp->valuedouble : 0;
                    int ms_v = (ms && cJSON_IsNumber(ms)) ? (int)ms->valuedouble : 0;
                    char uid[256];
                    char sp_s[16];
                    char ms_s[32];
                    const char* sid = JStr(u, "id");
                    if (!sid[0]) sid = JStr(u, "utteranceId");
                    if (sid[0] && strlen(sid) < sizeof(uid)) CopyS(uid, sizeof(uid), sid);
                    else _snprintf(uid, sizeof(uid), "%s#%d", mid, idx);
                    _snprintf(sp_s, sizeof(sp_s), "%d", speaker);
                    _snprintf(ms_s, sizeof(ms_s), "%d", ms_v);
                    const char* up[5] = { uid, mid, sp_s, text, ms_s };
                    if (sid[0]) {
                        /* 归属校验：已存在 utterance 的 meeting_id 必须与本会议一致，禁止跨会议改写 */
                        char* owner = Q1("SELECT COALESCE(meeting_id,'') FROM utterances WHERE id=? LIMIT 1", uid);
                        if (owner && owner[0] && strcmp(owner, mid) != 0) {
                            free(owner);
                            utt_conflicts++;
                            idx++;
                            continue;
                        }
                        free(owner);
                    }
                    if (DbRun("INSERT INTO utterances(id,meeting_id,speaker,text,ms) VALUES(?,?,?,?,?) "
                              "ON CONFLICT(id) DO UPDATE SET meeting_id=excluded.meeting_id,"
                              "speaker=excluded.speaker,text=excluded.text,ms=excluded.ms", up, 5)) utt_n++;
                    else tx_ok = 0;
                    idx++;
                }
            }
            if (tx_ok && S.exec(g_db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK) {
                /* committed */
            } else {
                S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
                utt_n = 0;
            }
        }
    }

    cJSON* mn = cJSON_GetObjectItemCaseSensitive(root, "minutes");
    if (mn && cJSON_IsObject(mn)) {
        has_minutes = 1;
        const char* overview = JStr(mn, "overview");
        CopyS(overview_copy, (int)sizeof(overview_copy), overview);
        char* topics_s = NULL;
        char* decisions_s = NULL;
        char* actions_s = NULL;
        cJSON* t = cJSON_GetObjectItemCaseSensitive(mn, "topics");
        cJSON* d = cJSON_GetObjectItemCaseSensitive(mn, "decisions");
        cJSON* a = cJSON_GetObjectItemCaseSensitive(mn, "actions");
        if (!a) a = cJSON_GetObjectItemCaseSensitive(mn, "actionItems");
        if (t && !cJSON_IsString(t)) topics_s = cJSON_PrintUnformatted(t);
        if (d && !cJSON_IsString(d)) decisions_s = cJSON_PrintUnformatted(d);
        if (a && !cJSON_IsString(a)) actions_s = cJSON_PrintUnformatted(a);
        char min_id[300];
        _snprintf(min_id, sizeof(min_id), "min_%s", mid);
        const char* mp2[7] = {
            min_id, mid, overview,
            topics_s ? topics_s : (t && cJSON_IsString(t) ? t->valuestring : ""),
            decisions_s ? decisions_s : (d && cJSON_IsString(d) ? d->valuestring : ""),
            actions_s ? actions_s : (a && cJSON_IsString(a) ? a->valuestring : ""),
            at
        };
        DbRun("INSERT INTO minutes(id,meeting_id,overview,topics,decisions,actions,created_at) VALUES(?,?,?,?,?,?,?) "
              "ON CONFLICT(id) DO UPDATE SET overview=excluded.overview,topics=excluded.topics,"
              "decisions=excluded.decisions,actions=excluded.actions", mp2, 7);
        /* 案件长期记忆自动积累：会议纪要按 min_id 去重更新（source=meeting） */
        if (cid_copy && cid_copy[0] && overview[0]) {
            const char* tstr = topics_s ? topics_s : (t && cJSON_IsString(t) ? t->valuestring : "");
            const char* dstr = decisions_s ? decisions_s : (d && cJSON_IsString(d) ? d->valuestring : "");
            const char* astr = actions_s ? actions_s : (a && cJSON_IsString(a) ? a->valuestring : "");
            int mcap = (int)strlen(overview) + (int)strlen(tstr) + (int)strlen(dstr) + (int)strlen(astr) + 512;
            char* mbuf = (char*)malloc((size_t)mcap);
            if (mbuf) {
                _snprintf(mbuf, (size_t)mcap, "%s", overview);
                if (dstr[0]) {
                    strncat(mbuf, "\n决定：", (size_t)mcap - strlen(mbuf) - 1);
                    strncat(mbuf, dstr, (size_t)mcap - strlen(mbuf) - 1);
                }
                if (astr[0]) {
                    strncat(mbuf, "\n行动项：", (size_t)mcap - strlen(mbuf) - 1);
                    strncat(mbuf, astr, (size_t)mcap - strlen(mbuf) - 1);
                }
                {
                    char mtitle[600], mmeta[400], mid_out[64] = "";
                    _snprintf(mtitle, sizeof(mtitle), "会议纪要：%s", title_store[0] ? title_store : mid);
                    mtitle[sizeof(mtitle) - 1] = 0;
                    _snprintf(mmeta, sizeof(mmeta), "{\"meeting_id\":\"%.180s\",\"kind\":\"%.40s\"}",
                              mid, kind_store);
                    mmeta[sizeof(mmeta) - 1] = 0;
                    CareMemSave(cid_copy, (dstr[0] ? "decision" : "summary"), mtitle, mbuf, "meeting", min_id,
                                0.8, "会议,纪要", mmeta, mid_out, (int)sizeof(mid_out));
                }
                free(mbuf);
            }
        }
        if (topics_s) cJSON_free(topics_s);
        if (decisions_s) cJSON_free(decisions_s);
        if (actions_s) cJSON_free(actions_s);
    }
    /* 内容哈希/revision 去重：utterances+minutes 与库中一致则不重复触发时间线/KG/自动编排 */
    int unchanged = 0;
    {
        char* snap_after = MeetingContentSnapLocked(mid);
        if (snap_before && snap_after && strcmp(snap_before, snap_after) == 0) unchanged = 1;
        free(snap_before);
        free(snap_after);
    }
    /* 案情相关会议：写入案件时间线（哈希链续接），供桌面审阅与 Agent 编排引用 */
    if (!unchanged && cid_copy && cid_copy[0] && overview_copy[0]) {
        char detail[1200];
        _snprintf(detail, sizeof(detail), "会议「%s」回传：%s", title[0] ? title : mid, overview_copy);
        detail[sizeof(detail) - 1] = 0;
        const char* pps[1] = { cid_copy };
        char* prev = DbScalar("SELECT hash FROM case_events WHERE case_id=? ORDER BY seq DESC LIMIT 1", pps, 1);
        char canon[1400];
        char hash[65] = {0};
        if (!prev || !prev[0]) { free(prev); prev = _strdup("GENESIS"); }
        _snprintf(canon, sizeof(canon), "%s|%s|%s|%s|%s", prev ? prev : "", cid_copy, "会议纪要", detail, at);
        canon[sizeof(canon) - 1] = 0;
        Sha256Hex(canon, hash);
        const char* ces[7] = { cid_copy, "闻简", "会议纪要", detail, at, prev ? prev : "GENESIS", hash };
        DbRun("INSERT INTO case_events(case_id,actor,kind,detail,at,prev_hash,hash) VALUES(?,?,?,?,?,?,?)", ces, 7);
        free(prev);
    }
    DbUnlock();

    /* 实时质控：转写落库后幂等重跑确定性规则（先删该会议旧 deterministic 告警） */
    int qc_n = 0;
    {
        char* qcjs = NULL;
        int qcr = QcRunMeeting(mid, &qcjs);
        if (qcr >= 0) qc_n = qcr;
        if (qcjs) free(qcjs);
    }

    Audit("闻简", "MEETING_SYNC", "meeting", mid, title);
    {
        cJSON* resp = cJSON_CreateObject();
        cJSON_AddBoolToObject(resp, "ok", 1);
        cJSON_AddStringToObject(resp, "meeting_id", mid);
        cJSON_AddNumberToObject(resp, "utterances", utt_n);
        cJSON_AddBoolToObject(resp, "has_minutes", has_minutes);
        cJSON_AddNumberToObject(resp, "qc_alerts", qc_n);
        cJSON_AddNumberToObject(resp, "utterance_conflicts", utt_conflicts);
        cJSON_AddBoolToObject(resp, "unchanged", unchanged ? 1 : 0);
        SendJsonTake(cs, 200, resp);
    }
    /* 增量触发：仅当内容实际变化时重建知识图谱并触发真实自动编排（避免重试风暴） */
    if (!unchanged && cid_copy && cid_copy[0]) {
        char* kgjs = NULL;
        KgRebuildCase(cid_copy, &kgjs);
        if (kgjs) free(kgjs);
        AgentApiAutoOrchestrateCase(cid_copy, "会议同步");
    }
    if (cid_copy) free(cid_copy);
    cJSON_Delete(root);
}

/* ---- GET /meetings?case_id= ：会议列表（含转写段数） ---- */
static void HandleMeetingList(SOCKET cs, const char* query) {
    char cbuf[256] = {0};
    int has_case = QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf)) && cbuf[0];
    char* cid = NULL;
    DbLock();
    EnsureTables();
    if (has_case) cid = ResolveCase(cbuf);
    cJSON* arr = cJSON_CreateArray();
    sqlite3_stmt* st = NULL;
    const char* sql = (cid || !has_case)
        ? "SELECT m.id,COALESCE(m.title,''),COALESCE(m.kind,''),COALESCE(m.case_id,''),COALESCE(m.status,''),"
          "COALESCE(m.created_at,''),(SELECT COUNT(*) FROM utterances u WHERE u.meeting_id=m.id) "
          "FROM meetings m WHERE (?1='' OR m.case_id=?1) ORDER BY m.created_at DESC LIMIT 100"
        : NULL;
    if (sql && S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, (cid ? cid : ""), -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "id", Txt(st, 0));
            cJSON_AddStringToObject(o, "title", Txt(st, 1));
            cJSON_AddStringToObject(o, "kind", Txt(st, 2));
            cJSON_AddStringToObject(o, "case_id", Txt(st, 3));
            cJSON_AddStringToObject(o, "status", Txt(st, 4));
            cJSON_AddStringToObject(o, "created_at", Txt(st, 5));
            cJSON_AddNumberToObject(o, "utterance_count", (double)S.column_int(st, 6));
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    DbUnlock();
    int found = (!has_case || cid != NULL);
    if (cid) free(cid);
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", found ? 1 : 0);
    cJSON_AddItemToObject(resp, "meetings", arr);
    SendJsonTake(cs, 200, resp);
}

/* ---- GET /evidence/list?case_id= ：案件证据列表（供鸿蒙证据下拉） ---- */
static void HandleEvidenceList(SOCKET cs, const char* query) {
    char cbuf[256] = {0};
    int has_case = QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf)) && cbuf[0];
    char* cid = NULL;
    DbLock();
    EnsureTables();
    if (has_case) cid = ResolveCase(cbuf);
    cJSON* arr = cJSON_CreateArray();
    sqlite3_stmt* st = NULL;
    /* 传入不存在的 case_id 时不查询，避免空过滤条件退化为返回全部案件证据 */
    const char* sql = (!has_case || cid)
        ? "SELECT id,COALESCE(code,''),COALESCE(type,''),COALESCE(status,''),"
          "COALESCE(description,''),COALESCE(collected_at,'') FROM evidence "
          "WHERE (?1='' OR case_id=?1) ORDER BY collected_at DESC LIMIT 500"
        : NULL;
    if (sql && S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, (cid ? cid : ""), -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "id", Txt(st, 0));
            cJSON_AddStringToObject(o, "code", Txt(st, 1));
            cJSON_AddStringToObject(o, "type", Txt(st, 2));
            cJSON_AddStringToObject(o, "status", Txt(st, 3));
            cJSON_AddStringToObject(o, "description", Txt(st, 4));
            cJSON_AddStringToObject(o, "collected_at", Txt(st, 5));
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    DbUnlock();
    int found = (!has_case || cid != NULL);
    if (cid) free(cid);
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", found ? 1 : 0);
    cJSON_AddItemToObject(resp, "evidences", arr);
    SendJsonTake(cs, 200, resp);
}

/* ===================== 知识图谱 / 治理记忆 / Agent 可观测 ===================== */

char* AgentTasksJson(const char* case_id, int limit) {
    cJSON* root = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    char cid[160] = "";
    int has_case = (case_id && case_id[0]) ? 1 : 0;
    sqlite3_stmt* st = NULL;
    if (!root || !arr) { if (root) cJSON_Delete(root); if (arr) cJSON_Delete(arr); return _strdup("{\"ok\":0,\"message\":\"内存不足\"}"); }
    if (limit <= 0) limit = 20;
    if (limit > 200) limit = 200;
    DbLock();
    if (g_db) {
        EnsureTables();
        if (has_case) {
            char* r = ResolveCase(case_id);
            if (r && r[0]) ClipText(r, cid, (int)sizeof(cid));
            else ClipText(case_id, cid, (int)sizeof(cid));
            free(r);
        }
        {
            const char* sql = has_case
                ? "SELECT id,COALESCE(agent_code,''),COALESCE(case_id,''),COALESCE(status,''),COALESCE(output,''),"
                  "COALESCE(created_at,''),COALESCE(error,''),COALESCE(input,'') FROM agent_tasks WHERE case_id=? "
                  "ORDER BY created_at DESC, rowid DESC LIMIT ?"
                : "SELECT id,COALESCE(agent_code,''),COALESCE(case_id,''),COALESCE(status,''),COALESCE(output,''),"
                  "COALESCE(created_at,''),COALESCE(error,''),COALESCE(input,'') FROM agent_tasks "
                  "ORDER BY created_at DESC, rowid DESC LIMIT ?";
            if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
                if (has_case) S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                S.bind_int64(st, has_case ? 2 : 1, limit);
                while (S.step(st) == SQLITE_ROW) {
                    cJSON* o = cJSON_CreateObject();
                    const char* output = Txt(st, 4);
                    char summ[300];
                    size_t olen = strlen(output);
                    ClipText(output, summ, (int)sizeof(summ));
                    if (strlen(summ) < olen) strncat(summ, "...", sizeof(summ) - strlen(summ) - 1);
                    cJSON_AddStringToObject(o, "id", Txt(st, 0));
                    cJSON_AddStringToObject(o, "agent_code", Txt(st, 1));
                    cJSON_AddStringToObject(o, "case_id", Txt(st, 2));
                    cJSON_AddStringToObject(o, "status", Txt(st, 3));
                    cJSON_AddStringToObject(o, "output_summary", summ);
                    cJSON_AddNumberToObject(o, "output_length", (double)olen);
                    cJSON_AddStringToObject(o, "created_at", Txt(st, 5));
                    cJSON_AddStringToObject(o, "error", Txt(st, 6));
                    {
                        char inbuf[240];
                        ClipText(Txt(st, 7), inbuf, (int)sizeof(inbuf));
                        cJSON_AddStringToObject(o, "input_summary", inbuf);
                    }
                    cJSON_AddItemToArray(arr, o);
                }
                S.finalize(st);
            }
        }
    }
    DbUnlock();
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddStringToObject(root, "case_id", has_case ? cid : "");
    cJSON_AddNumberToObject(root, "limit", limit);
    cJSON_AddNumberToObject(root, "count", cJSON_GetArraySize(arr));
    cJSON_AddItemToObject(root, "tasks", arr);
    {
        char* out = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        return out ? out : _strdup("{\"ok\":0,\"message\":\"序列化失败\"}");
    }
}

char* AgentSuggestionsJson(const char* case_id, int limit) {
    cJSON* root = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    char cid[160] = "";
    int has_case = (case_id && case_id[0]) ? 1 : 0;
    sqlite3_stmt* st = NULL;
    if (!root || !arr) { if (root) cJSON_Delete(root); if (arr) cJSON_Delete(arr); return _strdup("{\"ok\":0,\"message\":\"内存不足\"}"); }
    if (limit <= 0) limit = 30;
    if (limit > 300) limit = 300;
    DbLock();
    if (g_db) {
        EnsureTables();
        if (has_case) {
            char* r = ResolveCase(case_id);
            if (r && r[0]) ClipText(r, cid, (int)sizeof(cid));
            else ClipText(case_id, cid, (int)sizeof(cid));
            free(r);
        }
        {
            const char* sql = has_case
                ? "SELECT s.id,COALESCE(s.task_id,''),COALESCE(s.type,''),COALESCE(s.content,''),COALESCE(s.confidence,''),"
                  "COALESCE(t.agent_code,''),COALESCE(s.case_id,t.case_id,''),COALESCE(s.created_at,t.created_at,'') "
                  "FROM agent_suggestions s LEFT JOIN agent_tasks t ON t.id=s.task_id "
                  "WHERE COALESCE(s.case_id,t.case_id)=? ORDER BY COALESCE(s.created_at,t.created_at) DESC, s.rowid DESC LIMIT ?"
                : "SELECT s.id,COALESCE(s.task_id,''),COALESCE(s.type,''),COALESCE(s.content,''),COALESCE(s.confidence,''),"
                  "COALESCE(t.agent_code,''),COALESCE(s.case_id,t.case_id,''),COALESCE(s.created_at,t.created_at,'') "
                  "FROM agent_suggestions s LEFT JOIN agent_tasks t ON t.id=s.task_id "
                  "ORDER BY COALESCE(s.created_at,t.created_at) DESC, s.rowid DESC LIMIT ?";
            if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
                if (has_case) S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                S.bind_int64(st, has_case ? 2 : 1, limit);
                while (S.step(st) == SQLITE_ROW) {
                    cJSON* o = cJSON_CreateObject();
                    const char* content = Txt(st, 3);
                    char csum[1000];
                    size_t clen = strlen(content);
                    ClipText(content, csum, (int)sizeof(csum));
                    cJSON_AddStringToObject(o, "id", Txt(st, 0));
                    cJSON_AddStringToObject(o, "task_id", Txt(st, 1));
                    cJSON_AddStringToObject(o, "type", Txt(st, 2));
                    cJSON_AddStringToObject(o, "content", csum);
                    cJSON_AddNumberToObject(o, "content_length", (double)clen);
                    cJSON_AddNumberToObject(o, "confidence", atof(Txt(st, 4)));
                    cJSON_AddStringToObject(o, "confidence_text", Txt(st, 4));
                    cJSON_AddStringToObject(o, "agent_code", Txt(st, 5));
                    cJSON_AddStringToObject(o, "case_id", Txt(st, 6));
                    cJSON_AddStringToObject(o, "created_at", Txt(st, 7));
                    cJSON_AddItemToArray(arr, o);
                }
                S.finalize(st);
            }
        }
    }
    DbUnlock();
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddStringToObject(root, "case_id", has_case ? cid : "");
    cJSON_AddNumberToObject(root, "limit", limit);
    cJSON_AddNumberToObject(root, "count", cJSON_GetArraySize(arr));
    cJSON_AddItemToObject(root, "suggestions", arr);
    {
        char* out = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        return out ? out : _strdup("{\"ok\":0,\"message\":\"序列化失败\"}");
    }
}

char* AgentBlackboardJson(const char* case_id) {
    cJSON* root = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    char cid[160] = "";
    sqlite3_stmt* st = NULL;
    if (!case_id || !case_id[0]) return _strdup("{\"ok\":0,\"message\":\"缺少 case_id\"}");
    DbLock();
    if (g_db) {
        EnsureTables();
        {
            char* r = ResolveCase(case_id);
            if (r && r[0]) ClipText(r, cid, (int)sizeof(cid));
            else ClipText(case_id, cid, (int)sizeof(cid));
            free(r);
        }
        if (S.prepare_v2(g_db,
                "SELECT agent_code,COALESCE(content,''),COALESCE(updated_at,'') FROM agent_blackboard "
                "WHERE case_id=? ORDER BY updated_at DESC, agent_code LIMIT 100", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                const char* code = Txt(st, 0);
                const char* content = Txt(st, 1);
                const char* updated = Txt(st, 2);
                cJSON* parsed = content[0] ? cJSON_Parse(content) : NULL;
                cJSON* o = cJSON_CreateObject();
                cJSON_AddStringToObject(o, "agent_code", code);
                if (parsed && cJSON_IsObject(parsed)) {
                    cJSON* v = cJSON_GetObjectItemCaseSensitive(parsed, "agent");
                    cJSON_AddStringToObject(o, "agent", (v && cJSON_IsString(v) && v->valuestring) ? v->valuestring : code);
                    v = cJSON_GetObjectItemCaseSensitive(parsed, "confidence");
                    cJSON_AddNumberToObject(o, "confidence", (v && cJSON_IsNumber(v)) ? v->valuedouble : 0);
                    v = cJSON_GetObjectItemCaseSensitive(parsed, "output");
                    {
                        char ob[600];
                        ClipText((v && cJSON_IsString(v) && v->valuestring) ? v->valuestring : "", ob, (int)sizeof(ob));
                        cJSON_AddStringToObject(o, "output", ob);
                    }
                    v = cJSON_GetObjectItemCaseSensitive(parsed, "findings");
                    if (v && cJSON_IsArray(v)) cJSON_AddItemToObject(o, "findings", cJSON_Duplicate(v, 1));
                    else cJSON_AddItemToObject(o, "findings", cJSON_CreateArray());
                    v = cJSON_GetObjectItemCaseSensitive(parsed, "updated_at");
                    cJSON_AddStringToObject(o, "updated_at", (v && cJSON_IsString(v) && v->valuestring && v->valuestring[0]) ? v->valuestring : updated);
                    cJSON_AddItemToObject(o, "content", parsed);
                    parsed = NULL;
                } else {
                    cJSON_AddStringToObject(o, "agent", code);
                    cJSON_AddNumberToObject(o, "confidence", 0);
                    {
                        char ob[600];
                        ClipText(content, ob, (int)sizeof(ob));
                        cJSON_AddStringToObject(o, "output", ob);
                    }
                    cJSON_AddItemToObject(o, "findings", cJSON_CreateArray());
                    cJSON_AddStringToObject(o, "updated_at", updated);
                    cJSON_AddStringToObject(o, "content", content);
                }
                if (parsed) cJSON_Delete(parsed);
                cJSON_AddItemToArray(arr, o);
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddStringToObject(root, "case_id", cid);
    cJSON_AddNumberToObject(root, "count", cJSON_GetArraySize(arr));
    cJSON_AddItemToObject(root, "items", arr);
    {
        char* out = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        return out ? out : _strdup("{\"ok\":0,\"message\":\"序列化失败\"}");
    }
}

static void HandleAgentTasks(SOCKET cs, const char* query) {
    char cbuf[256] = {0}, lbuf[32] = {0};
    int limit = 0;
    QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf));
    if (QueryGet(query, "limit", lbuf, (int)sizeof(lbuf)) && lbuf[0]) limit = atoi(lbuf);
    {
        char* js = AgentTasksJson(cbuf, limit);
        if (!js) { ReplyMsg(cs, 500, "读取任务失败"); return; }
        SendHttp(cs, 200, "application/json; charset=utf-8", js);
        free(js);
    }
}

static void HandleAgentSuggestions(SOCKET cs, const char* query) {
    char cbuf[256] = {0}, lbuf[32] = {0};
    int limit = 0;
    QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf));
    if (QueryGet(query, "limit", lbuf, (int)sizeof(lbuf)) && lbuf[0]) limit = atoi(lbuf);
    {
        char* js = AgentSuggestionsJson(cbuf, limit);
        if (!js) { ReplyMsg(cs, 500, "读取建议失败"); return; }
        SendHttp(cs, 200, "application/json; charset=utf-8", js);
        free(js);
    }
}

static void HandleAgentBlackboard(SOCKET cs, const char* query) {
    char cbuf[256] = {0};
    if (!QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf)) || !cbuf[0]) { ReplyMsg(cs, 400, "缺少 case_id"); return; }
    {
        char* js = AgentBlackboardJson(cbuf);
        if (!js) { ReplyMsg(cs, 500, "读取黑板失败"); return; }
        SendHttp(cs, 200, "application/json; charset=utf-8", js);
        free(js);
    }
}

static void HandleKgGraph(SOCKET cs, const char* query) {
    char cbuf[256] = {0};
    char* cid = NULL;
    char* js;
    if (!QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf)) || !cbuf[0]) { ReplyMsg(cs, 400, "缺少 case_id"); return; }
    DbLock();
    EnsureTables();
    cid = ResolveCase(cbuf);
    DbUnlock();
    if (!cid || !cid[0]) { free(cid); ReplyMsg(cs, 404, "案件不存在"); return; }
    js = KgGraphJson(cid);
    free(cid);
    if (!js) { ReplyMsg(cs, 500, "图谱查询失败"); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleKgSearch(SOCKET cs, const char* query) {
    char cbuf[256] = {0}, qbuf[256] = {0};
    char* cid = NULL;
    char* js;
    if (!QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf)) || !cbuf[0]) { ReplyMsg(cs, 400, "缺少 case_id"); return; }
    if (!QueryGet(query, "q", qbuf, (int)sizeof(qbuf)) || !qbuf[0]) { ReplyMsg(cs, 400, "缺少 q"); return; }
    DbLock();
    EnsureTables();
    cid = ResolveCase(cbuf);
    DbUnlock();
    if (!cid || !cid[0]) { free(cid); ReplyMsg(cs, 404, "案件不存在"); return; }
    js = KgSearchJson(cid, qbuf);
    free(cid);
    if (!js) { ReplyMsg(cs, 500, "搜索失败"); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleKgConflicts(SOCKET cs, const char* query) {
    char cbuf[256] = {0};
    char* js;
    QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf));
    js = KgConflictsJson(cbuf);
    if (!js) { ReplyMsg(cs, 500, "读取冲突失败"); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleKgFacts(SOCKET cs, const char* query) {
    char cbuf[256] = {0}, sbuf[64] = {0};
    char* js;
    QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf));
    QueryGet(query, "status", sbuf, (int)sizeof(sbuf));
    js = KgFactsJson(cbuf, sbuf);
    if (!js) { ReplyMsg(cs, 500, "读取事实失败"); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleKgRevalidate(SOCKET cs, const char* body, int blen) {
    cJSON* root = NULL;
    const char* cin = "";
    char* cid = NULL;
    char* js;
    if (blen > 0) {
        root = cJSON_ParseWithLength(body, (size_t)blen);
        if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
        cin = JStr(root, "case_id");
    }
    if (cin[0]) {
        DbLock();
        EnsureTables();
        cid = ResolveCase(cin);
        DbUnlock();
        if (!cid || !cid[0]) { free(cid); if (root) cJSON_Delete(root); ReplyMsg(cs, 404, "案件不存在"); return; }
    }
    js = KgRevalidateCase(cid ? cid : "");
    free(cid);
    if (root) cJSON_Delete(root);
    if (!js) { ReplyMsg(cs, 500, "重新校验失败"); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleKgConflictResolve(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    const char* id;
    const char* choose;
    char* js;
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    id = JStr(root, "id");
    choose = JStr(root, "choose");
    if (!id[0]) { cJSON_Delete(root); ReplyMsg(cs, 400, "缺少冲突 id"); return; }
    js = KgConflictResolveJson(id, choose[0] ? choose : "old");
    cJSON_Delete(root);
    if (!js) { ReplyMsg(cs, 500, "冲突处理失败"); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleKgRebuild(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    const char* cin;
    char* cid = NULL;
    char* js = NULL;
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    cin = JStr(root, "case_id");
    if (!cin[0]) { cJSON_Delete(root); ReplyMsg(cs, 400, "缺少 case_id"); return; }
    DbLock();
    EnsureTables();
    cid = ResolveCase(cin);
    DbUnlock();
    if (!cid || !cid[0]) { free(cid); cJSON_Delete(root); ReplyMsg(cs, 404, "案件不存在"); return; }
    KgRebuildCase(cid, &js);
    free(cid);
    cJSON_Delete(root);
    if (!js) { ReplyMsg(cs, 500, "图谱重建失败"); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleKgFact(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    const char* cin;
    const char* subject;
    const char* pred;
    const char* obj;
    const char* source;
    double conf;
    int ttl;
    char* cid = NULL;
    char* js = NULL;
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    cin = JStr(root, "case_id");
    subject = JStr(root, "subject");
    pred = JStr(root, "predicate");
    obj = JStr(root, "object");
    source = JStr(root, "source");
    conf = JNum(root, "confidence", 0.8);
    ttl = (int)JNum(root, "ttl_days", 0);
    if (!cin[0] || !subject[0] || !pred[0] || !obj[0]) {
        cJSON_Delete(root);
        ReplyMsg(cs, 400, "缺少 case_id/subject/predicate/object");
        return;
    }
    DbLock();
    EnsureTables();
    cid = ResolveCase(cin);
    DbUnlock();
    if (!cid || !cid[0]) { free(cid); cJSON_Delete(root); ReplyMsg(cs, 404, "案件不存在"); return; }
    KgFactUpsert(cid, subject, pred, obj, conf, source[0] ? source : "api", ttl, &js);
    free(cid);
    cJSON_Delete(root);
    if (!js) { ReplyMsg(cs, 500, "事实写入失败"); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

/* ---- GET /interrogation/qc/alerts?meeting_id=&case_id= ：质控告警与统计 ---- */
static void HandleQcAlerts(SOCKET cs, const char* query) {
    char mbuf[256] = {0};
    char cbuf[256] = {0};
    QueryGet(query, "meeting_id", mbuf, (int)sizeof(mbuf));
    if (!mbuf[0]) QueryGet(query, "id", mbuf, (int)sizeof(mbuf));
    QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf));
    if (cbuf[0]) {
        DbLock();
        if (g_db) {
            EnsureTables();
            char* rc = ResolveCase(cbuf);
            if (rc && rc[0]) CopyS(cbuf, (int)sizeof(cbuf), rc);
            free(rc);
        }
        DbUnlock();
    }
    char* js = QcAlertsJson(mbuf, cbuf);
    if (!js) { ReplyMsg(cs, 500, "质控告警查询失败"); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

/* ---- POST /interrogation/qc/reeval {meeting_id?|case_id?} ：重跑并返回 ---- */
static void HandleQcReeval(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    const char* mid = JStr(root, "meeting_id");
    if (!mid[0]) mid = JStr(root, "id");
    const char* cin = JStr(root, "case_id");
    if (!mid[0] && !cin[0]) { cJSON_Delete(root); ReplyMsg(cs, 400, "缺少 meeting_id 或 case_id"); return; }
    if (mid[0]) {
        char midcopy[256];
        CopyS(midcopy, (int)sizeof(midcopy), mid);
        cJSON_Delete(root);
        char* js = NULL;
        int r = QcRunMeeting(midcopy, &js);
        if (r < 0 || !js) { if (js) free(js); ReplyMsg(cs, 404, "会议不存在或质控执行失败"); return; }
        SendHttp(cs, 200, "application/json; charset=utf-8", js);
        free(js);
        return;
    }
    /* 按 case_id：重跑该案件全部会议 */
    char cin_copy[256];
    CopyS(cin_copy, (int)sizeof(cin_copy), cin);
    cJSON_Delete(root);
    DbLock();
    EnsureTables();
    char* cid = ResolveCase(cin_copy);
    char cid_buf[256] = {0};
    char mids[64][256];
    int nm = 0;
    if (cid && cid[0]) CopyS(cid_buf, (int)sizeof(cid_buf), cid);
    free(cid);
    if (cid_buf[0] && g_db) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT id FROM meetings WHERE case_id=? ORDER BY created_at DESC LIMIT 64", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid_buf, -1, SQLITE_TRANSIENT);
            while (nm < 64 && S.step(st) == SQLITE_ROW) {
                const char* id = (const char*)S.column_text(st, 0);
                CopyS(mids[nm], 256, id ? id : "");
                if (mids[nm][0]) nm++;
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    if (!cid_buf[0]) { ReplyMsg(cs, 404, "案件不存在"); return; }
    int processed = 0, total_alerts = 0;
    for (int i = 0; i < nm; i++) {
        char* js = NULL;
        int r = QcRunMeeting(mids[i], &js);
        if (r >= 0) { processed++; total_alerts += r; }
        if (js) free(js);
    }
    char* aj = QcAlertsJson("", cid_buf);
    cJSON* out = aj ? cJSON_Parse(aj) : NULL;
    if (aj) free(aj);
    if (!out) out = cJSON_CreateObject();
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "case_id", cid_buf);
    cJSON_AddNumberToObject(out, "meetings_processed", processed);
    cJSON_AddNumberToObject(out, "alerts_rerun", total_alerts);
    SendJsonTake(cs, 200, out);
}

/* ---- 警用无人机 / 机器狗 设备网关 --------------------------------------- */
static void HandleDeviceHttp(SOCKET cs, const char* path, const char* body, int blen) {
    char* res = NULL;
    const char* op = NULL;
    if (strcmp(path, "/device/list") == 0) op = "list";
    else if (strcmp(path, "/device/register") == 0) op = "register";
    else if (strcmp(path, "/device/telemetry") == 0) op = "telemetry";
    else if (strcmp(path, "/device/status") == 0) op = "status";
    else if (strcmp(path, "/device/command") == 0) op = "command";
    else if (strcmp(path, "/device/commands") == 0) op = "commands";
    else if (strcmp(path, "/device/ack") == 0) op = "ack";
    else if (strcmp(path, "/device/remove") == 0) op = "remove";
    if (!op) { ReplyMsg(cs, 404, "接口不存在"); return; }
    {
        char* tmp = NULL;
        const char* ajson = "{}";
        if (body && blen > 0) {
            tmp = (char*)malloc((size_t)blen + 1);
            if (tmp) { memcpy(tmp, body, (size_t)blen); tmp[blen] = 0; ajson = tmp; }
        }
        res = DeviceOpsHandle(op, ajson);
        if (tmp) free(tmp);
        if (res && (strcmp(op, "telemetry") == 0 || strcmp(op, "ack") == 0 || strcmp(op, "command") == 0)) {
            ProactiveBrainKick("device");
        }
    }
    SendHttp(cs, 200, "application/json; charset=utf-8", res ? res : "{\"ok\":false,\"message\":\"设备操作失败\"}");
    if (res) free(res);
}

static int RouteOf(const char* path) {
    if (strcmp(path, "/ping") == 0)              return R_PING;
    if (strcmp(path, "/agent/chat") == 0)        return R_CHAT;
    if (strcmp(path, "/capabilities") == 0)      return R_CAPABILITIES;
    if (strcmp(path, "/intent/resolve") == 0)    return R_INTENT_RESOLVE;
    if (strcmp(path, "/agent/events") == 0)      return R_EVENTS;
    if (strcmp(path, "/scene/annotation") == 0)  return R_SCENE_ANN;
    if (strcmp(path, "/scene/annotation/update") == 0) return R_SCENE_ANN_UPDATE;
    if (strcmp(path, "/scene/annotations") == 0) return R_SCENE_ANNS;
    if (strcmp(path, "/scene/floorplan") == 0)   return R_SCENE_FP_SAVE;
    if (strcmp(path, "/scene/floorplans") == 0)  return R_SCENE_FP_LIST;
    if (strcmp(path, "/scene/floorplan/get") == 0) return R_SCENE_FP_GET;
    if (strcmp(path, "/scene/floorplan/delete") == 0) return R_SCENE_FP_DEL;
    if (strcmp(path, "/scene/match") == 0)       return R_SCENE_MATCH_SAVE;
    if (strcmp(path, "/scene/matches") == 0)     return R_SCENE_MATCH_LIST;
    if (strcmp(path, "/agent/ui/emit") == 0)     return R_UI_EMIT;
    if (strcmp(path, "/agent/ui/pending") == 0)  return R_UI_PENDING;
    if (strcmp(path, "/agent/ui/ack") == 0)      return R_UI_ACK;
    if (strcmp(path, "/agent/assist/context") == 0) return R_ASSIST_CTX;
    if (strcmp(path, "/cases") == 0)             return R_CASES;
    if (strcmp(path, "/case/overview") == 0)     return R_OVERVIEW;
    if (strcmp(path, "/vision/analyze") == 0)    return R_VISION;
    if (strcmp(path, "/device/list") == 0)       return R_DEVICE;
    if (strcmp(path, "/device/register") == 0)   return R_DEVICE;
    if (strcmp(path, "/device/telemetry") == 0)  return R_DEVICE;
    if (strcmp(path, "/device/status") == 0)     return R_DEVICE;
    if (strcmp(path, "/device/command") == 0)    return R_DEVICE;
    if (strcmp(path, "/device/commands") == 0)   return R_DEVICE;
    if (strcmp(path, "/device/ack") == 0)        return R_DEVICE;
    if (strcmp(path, "/device/remove") == 0)     return R_DEVICE;
    if (strcmp(path, "/face/analyze") == 0)      return R_FACE;
    if (strcmp(path, "/voice/asr") == 0)         return R_VOICE_ASR;
    if (strcmp(path, "/voice/tts") == 0)         return R_VOICE_TTS;
    if (strcmp(path, "/voice/turn") == 0)        return R_VOICE_TURN;
    if (strcmp(path, "/agent/orchestrate") == 0) return R_ORCH;
    if (strcmp(path, "/agent/tick") == 0)        return R_TICK;
    if (strcmp(path, "/evidence/item") == 0)     return R_EVID_ITEM;
    if (strcmp(path, "/evidence/items") == 0)    return R_EVID_ITEMS;
    if (strcmp(path, "/evidence/detail") == 0)   return R_EVID_DETAIL;
    if (strcmp(path, "/scene/models") == 0)      return R_SCENE_MODELS;
    if (strcmp(path, "/scene/model_upload") == 0) return R_SCENE_MODEL_UPLOAD;
    if (strcmp(path, "/scene/model_file") == 0)  return R_SCENE_MODEL_FILE;
    if (strcmp(path, "/scene/model_begin") == 0) return R_SCENE_MODEL_BEGIN;
    if (strcmp(path, "/scene/model_chunk") == 0) return R_SCENE_MODEL_CHUNK;
    if (strcmp(path, "/scene/model_finish") == 0) return R_SCENE_MODEL_FINISH;
    if (strcmp(path, "/config/ai") == 0)         return R_CONFIG_AI;
    if (strcmp(path, "/meeting/sync") == 0)      return R_MEETING_SYNC;
    if (strcmp(path, "/meetings") == 0)          return R_MEETINGS;
    if (strcmp(path, "/evidence/list") == 0)     return R_EVIDENCE_LIST;
    if (strcmp(path, "/agent/proposals") == 0)   return R_PROPOSALS;
    if (strcmp(path, "/agent/proposal/confirm") == 0) return R_PROPOSAL_CONFIRM;
    if (strcmp(path, "/kg/graph") == 0)          return R_KG_GRAPH;
    if (strcmp(path, "/kg/search") == 0)         return R_KG_SEARCH;
    if (strcmp(path, "/kg/rebuild") == 0)        return R_KG_REBUILD;
    if (strcmp(path, "/kg/fact") == 0)           return R_KG_FACT;
    if (strcmp(path, "/kg/facts") == 0)          return R_KG_FACTS;
    if (strcmp(path, "/kg/conflicts") == 0)      return R_KG_CONFLICTS;
    if (strcmp(path, "/kg/revalidate") == 0)     return R_KG_REVALIDATE;
    if (strcmp(path, "/kg/conflict/resolve") == 0) return R_KG_CONFLICT_RESOLVE;
    if (strcmp(path, "/agent/tasks") == 0)       return R_AGENT_TASKS;
    if (strcmp(path, "/agent/suggestions") == 0) return R_AGENT_SUGGESTIONS;
    if (strcmp(path, "/agent/blackboard") == 0)  return R_AGENT_BLACKBOARD;
    if (strcmp(path, "/agent/runs") == 0)        return R_AGENT_RUNS;
    if (strcmp(path, "/agent/run") == 0)         return R_AGENT_RUN;
    if (strcmp(path, "/agent/run/cancel") == 0)  return R_AGENT_RUN_CANCEL;
    if (strcmp(path, "/agent/health") == 0)      return R_AGENT_HEALTH;
    if (strcmp(path, "/agent/patrols") == 0)     return R_AGENT_PATROLS;
    if (strcmp(path, "/agent/events/offset") == 0) return R_AGENT_EVENTS_OFFSET;
    if (strcmp(path, "/interrogation/qc/alerts") == 0) return R_QC_ALERTS;
    if (strcmp(path, "/interrogation/qc/reeval") == 0) return R_QC_REEVAL;
    if (strcmp(path, "/capture/save") == 0)      return R_CAPTURE_SAVE;
    if (strcmp(path, "/captures") == 0)          return R_CAPTURES;
    if (strcmp(path, "/capture/image") == 0)     return R_CAPTURE_IMAGE;
    if (strcmp(path, "/presence/update") == 0)   return R_PRESENCE_UPDATE;
    if (strcmp(path, "/devices/presence") == 0)  return R_DEVICES_PRESENCE;
    if (strcmp(path, "/presence/push") == 0)     return R_PRESENCE_PUSH;
    if (strcmp(path, "/presence/push/ack") == 0) return R_PRESENCE_PUSH_ACK;
    if (strcmp(path, "/presence/pushes") == 0)   return R_PRESENCE_PUSHES;
    if (strcmp(path, "/push/send") == 0)         return R_PUSH_SEND;
    if (strcmp(path, "/wenjian/steps") == 0)      return R_WENJIAN_STEPS;
    if (strcmp(path, "/wenjian/summary") == 0)    return R_WENJIAN_SUMMARY;
    if (strcmp(path, "/wenjian/steps/link") == 0) return R_WENJIAN_STEPS_LINK;
    if (strcmp(path, "/case/wenjian-timeline") == 0) return R_WENJIAN_TIMELINE;
    if (strcmp(path, "/agent/memory") == 0)      return R_AGENT_MEMORY;
    if (strcmp(path, "/agent/reflect") == 0)     return R_AGENT_REFLECT;
    if (strcmp(path, "/agent/reflections") == 0) return R_AGENT_REFLECTIONS;
    if (strcmp(path, "/agent/guard/check") == 0) return R_AGENT_GUARD_CHECK;
    if (strcmp(path, "/agent/guard/rules") == 0) return R_AGENT_GUARD_RULES;
    if (strcmp(path, "/time") == 0)                      return R_TIME;
    if (strcmp(path, "/capture/session/create") == 0)    return R_CAPTURE_SESSION_CREATE;
    if (strcmp(path, "/capture/sessions") == 0)          return R_CAPTURE_SESSIONS;
    if (strcmp(path, "/capture/session") == 0)           return R_CAPTURE_SESSION;
    if (strcmp(path, "/capture/session/close") == 0)     return R_CAPTURE_SESSION_CLOSE;
    if (strcmp(path, "/capture/timeline") == 0)          return R_CAPTURE_TIMELINE;
    if (strcmp(path, "/capture/templates") == 0)         return R_CAPTURE_TEMPLATES;
    if (strcmp(path, "/capture/template/save") == 0)     return R_CAPTURE_TEMPLATE_SAVE;
    if (strcmp(path, "/capture/review") == 0)            return R_CAPTURE_REVIEW;
    if (strcmp(path, "/capture/review/confirm") == 0)    return R_CAPTURE_REVIEW_CONFIRM;
    if (strcmp(path, "/capture/seal/verify") == 0)       return R_CAPTURE_SEAL_VERIFY;
    if (strcmp(path, "/capture/seal/checks") == 0)       return R_CAPTURE_SEAL_CHECKS;
    if (strcmp(path, "/capture/tasks") == 0)             return R_CAPTURE_TASKS;
    if (strcmp(path, "/capture/tasks/save") == 0 ||
        strcmp(path, "/capture/task/save") == 0)         return R_CAPTURE_TASK_SAVE;
    if (strcmp(path, "/capture/tasks/status") == 0 ||
        strcmp(path, "/capture/task/status") == 0)       return R_CAPTURE_TASK_STATUS;
    if (strcmp(path, "/capture/tasks/delete") == 0 ||
        strcmp(path, "/capture/task/delete") == 0)       return R_CAPTURE_TASK_DELETE;
    if (strcmp(path, "/capture/dossier") == 0)           return R_CAPTURE_DOSSIER;
    if (strcmp(path, "/capture/export-package") == 0)    return R_CAPTURE_EXPORT_PACKAGE;
    if (strcmp(path, "/capture/package/verify") == 0)    return R_CAPTURE_PACKAGE_VERIFY;
    if (strcmp(path, "/linkage/analyze") == 0)           return R_LINKAGE_ANALYZE;
    if (strcmp(path, "/linkage/summary") == 0)           return R_LINKAGE_SUMMARY;
    if (strcmp(path, "/system/info") == 0)               return R_SYSTEM_INFO;
    if (strcmp(path, "/system/health") == 0)             return R_SYSTEM_HEALTH;
    if (strcmp(path, "/system/backup") == 0)             return R_SYSTEM_BACKUP;
    if (strcmp(path, "/system/restore") == 0)            return R_SYSTEM_RESTORE;
    if (strcmp(path, "/system/backups") == 0)            return R_SYSTEM_BACKUPS;
    if (strcmp(path, "/system/audit/repair") == 0)       return R_SYSTEM_AUDIT_REPAIR;
    if (strcmp(path, "/agent/checkpoints") == 0)         return R_AGENT_CHECKPOINTS;
    if (strcmp(path, "/agent/rollback") == 0)            return R_AGENT_ROLLBACK;
    if (strcmp(path, "/agent/todos") == 0)               return R_AGENT_TODOS;
    if (strcmp(path, "/agent/usage") == 0)               return R_AGENT_USAGE;
    if (strcmp(path, "/agent/budgets") == 0)             return R_AGENT_BUDGETS;
    if (strcmp(path, "/agent/events/stream") == 0)       return R_AGENT_EVENTS_STREAM;
    if (strcmp(path, "/agent/run/resume") == 0)          return R_AGENT_RUN_RESUME;
    if (strcmp(path, "/system/token/rotate") == 0)       return R_SYSTEM_TOKEN_ROTATE;
    if (strcmp(path, "/system/hmac") == 0)               return R_SYSTEM_HMAC;
    if (strcmp(path, "/auth/login") == 0)                return R_AUTH_LOGIN;
    if (strcmp(path, "/auth/logout") == 0)               return R_AUTH_LOGOUT;
    if (strcmp(path, "/auth/me") == 0)                   return R_AUTH_ME;
    if (strcmp(path, "/auth/password") == 0)             return R_AUTH_PASSWORD;
    if (strcmp(path, "/auth/users") == 0)                return R_AUTH_USERS;
    if (strcmp(path, "/auth/users/save") == 0)           return R_AUTH_USERS_SAVE;
    if (strcmp(path, "/auth/users/delete") == 0)         return R_AUTH_USERS_DELETE;
    if (strcmp(path, "/auth/approvals") == 0)            return R_AUTH_APPROVALS;
    if (strcmp(path, "/data/action") == 0)               return R_DATA_ACTION;
    if (strcmp(path, "/host/action") == 0)               return R_HOST_ACTION;
    if (strcmp(path, "/testimony/verify") == 0)          return R_TESTIMONY;
    if (strcmp(path, "/nlu/parse") == 0)                 return R_NLU_PARSE;
    if (strcmp(path, "/multimodal/understand") == 0)     return R_MULTIMODAL;
    if (strcmp(path, "/clues/add") == 0)                 return R_CLUES_ADD;
    if (strcmp(path, "/clues/list") == 0)                return R_CLUES_LIST;
    if (strcmp(path, "/clues/clear") == 0)               return R_CLUES_CLEAR;
    if (strcmp(path, "/interview/outline") == 0)         return R_INTERVIEW_OUTLINE;
    if (strcmp(path, "/search/smart") == 0)              return R_SEARCH_SMART;
    if (strcmp(path, "/ask/case") == 0)                  return R_ASK_CASE;
    if (strcmp(path, "/audit/pilot") == 0)               return R_AUDIT_PILOT;
    if (strcmp(path, "/docgen/draft") == 0)              return R_DOCGEN_DRAFT;
    if (strcmp(path, "/timeline/build") == 0)            return R_TIMELINE_BUILD;
    if (strcmp(path, "/custody/audit") == 0)             return R_CUSTODY_AUDIT;
    if (strcmp(path, "/qtree/build") == 0)               return R_QTREE_BUILD;
    if (strcmp(path, "/transcript/action") == 0)         return R_TRANSCRIPT_ACTION;
    if (strcmp(path, "/files/route") == 0)               return R_FILE_ROUTE;
    if (strcmp(path, "/pattern/link") == 0)              return R_PATTERN_LINK;
    if (strcmp(path, "/actions/suggest") == 0)           return R_ACTION_SUGGEST;
    if (strcmp(path, "/recon/register") == 0)            return R_RECON_REGISTER;
    if (strcmp(path, "/spacetime/check") == 0)           return R_SPACETIME_CHECK;
    if (strcmp(path, "/deadline/watch") == 0)            return R_DEADLINE_WATCH;
    if (strcmp(path, "/events/ingest") == 0)             return R_EVENTS_INGEST;
    if (strcmp(path, "/brief/generate") == 0)            return R_BRIEF_GENERATE;
    if (strcmp(path, "/swarm/debate") == 0)              return R_SWARM_DEBATE;
    if (strcmp(path, "/interrog/guard") == 0)            return R_INTERROG_GUARD;
    if (strcmp(path, "/testimony/contradict") == 0)      return R_TESTIMONY_CONTRADICT;
    if (strcmp(path, "/evidence/gaps") == 0)             return R_EVIDENCE_GAPS;
    if (strcmp(path, "/edata/analyze") == 0)             return R_EDATA_ANALYZE;
    if (strcmp(path, "/crosscam/link") == 0)             return R_CROSSCAM_LINK;
    if (strcmp(path, "/graph/reason") == 0)              return R_GRAPH_REASON;
    if (strcmp(path, "/mocktrial/run") == 0)             return R_MOCKTRIAL_RUN;
    if (strcmp(path, "/sign/lang") == 0)                  return R_SIGN_LANG;
    if (strcmp(path, "/sync/conflicts") == 0)             return R_SYNC_CONFLICTS;
    if (strcmp(path, "/sync/resolve") == 0)               return R_SYNC_RESOLVE;
    if (strcmp(path, "/casefile/build") == 0)             return R_CASEFILE_BUILD;
    if (strcmp(path, "/casefile/audit") == 0)             return R_CASEFILE_AUDIT;
    if (strcmp(path, "/proactive/scan") == 0)             return R_PROACTIVE_SCAN;
    if (strcmp(path, "/proactive/ack") == 0)              return R_PROACTIVE_ACK;
    if (strcmp(path, "/recon/qa") == 0)                   return R_RECON_QA;
    if (strcmp(path, "/memory/ingest") == 0)              return R_MEM_INGEST;
    if (strcmp(path, "/memory/search") == 0)              return R_MEM_SEARCH;
    if (strcmp(path, "/autopilot/plan") == 0)             return R_AUTOPILOT_PLAN;
    if (strcmp(path, "/autopilot/run") == 0)              return R_AUTOPILOT_RUN;
    if (strcmp(path, "/doc/check") == 0)                  return R_DOC_CHECK;
    if (strcmp(path, "/sigloc/ingest") == 0)              return R_SIGLOC_INGEST;
    if (strcmp(path, "/sigloc/scans") == 0)               return R_SIGLOC_SCANS;
    if (strcmp(path, "/sigloc/anchor") == 0)              return R_SIGLOC_ANCHOR;
    if (strcmp(path, "/sigloc/anchors") == 0)             return R_SIGLOC_ANCHORS;
    if (strcmp(path, "/sigloc/fingerprint") == 0)         return R_SIGLOC_FP;
    if (strcmp(path, "/sigloc/fingerprints") == 0)        return R_SIGLOC_FPS;
    if (strcmp(path, "/sigloc/barrier") == 0)             return R_SIGLOC_BARRIER;
    if (strcmp(path, "/sigloc/barriers") == 0)            return R_SIGLOC_BARRIERS;
    if (strcmp(path, "/sigloc/solve") == 0)               return R_SIGLOC_SOLVE;
    if (strcmp(path, "/sigloc/estimates") == 0)           return R_SIGLOC_ESTS;
    if (strcmp(path, "/sigloc/nl") == 0)                  return R_SIGLOC_NL;
    if (!strncmp(path, "/equip/", 7))                     return R_EQUIP;
    if (strcmp(path, "/assist/turn") == 0)            return R_ASSIST_TURN;
    if (strcmp(path, "/assist/voice/turn") == 0)      return R_ASSIST_VOICE_TURN;
    if (strcmp(path, "/assist/context") == 0)         return R_ASSIST_CONTEXT;
    if (strcmp(path, "/assist/context/report") == 0)  return R_ASSIST_CONTEXT_REPORT;
    if (strcmp(path, "/assist/plan") == 0)            return R_ASSIST_PLAN;
    if (strcmp(path, "/assist/plan/confirm") == 0)    return R_ASSIST_PLAN_CONFIRM;
    if (strcmp(path, "/assist/plan/update") == 0)     return R_ASSIST_PLAN_UPDATE;
    if (strcmp(path, "/assist/plan/cancel") == 0)     return R_ASSIST_PLAN_CANCEL;
    if (strcmp(path, "/assist/plan/retry") == 0)      return R_ASSIST_PLAN_RETRY;
    if (strcmp(path, "/assist/plan/undo") == 0)       return R_ASSIST_PLAN_UNDO;
    if (strcmp(path, "/assist/plan/reuse") == 0)      return R_ASSIST_PLAN_REUSE;
    if (strcmp(path, "/assist/plans") == 0)           return R_ASSIST_PLANS;
    if (strcmp(path, "/assist/actions") == 0)         return R_ASSIST_ACTIONS;
    if (strcmp(path, "/assist/sessions") == 0)        return R_ASSIST_SESSIONS;
    if (strcmp(path, "/assist/session/new") == 0)     return R_ASSIST_SESSION_NEW;
    if (strcmp(path, "/assist/suggest") == 0)         return R_ASSIST_SUGGEST;
    if (strcmp(path, "/assist/suggest/dismiss") == 0) return R_ASSIST_SUGGEST_DISMISS;
    if (strcmp(path, "/assist/suggest/accept") == 0)  return R_ASSIST_SUGGEST_ACCEPT;
    if (strcmp(path, "/assist/suggest/stats") == 0)   return R_ASSIST_SUGGEST_STATS;
    return R_UNKNOWN;
}

/* ---- POST /data/action：通用数据动作 HTTP 入口 ----
 * 请求体 {"name":"scene.photo3d.reconstruct","args":{...}}，复用 data_cmds.inc 的 XzDataAction。
 * 用途：鸿蒙端「协同重建」把任务提交到桌面端 8766，以及自动化测试直接驱动同一套后端动作。 */
extern char* XzDataAction(const char* name, cJSON* args);
static void HandleDataActionHttp(SOCKET cs, const char* body, int blen) {
    cJSON* root = NULL;
    cJSON* args = NULL;
    char* js = NULL;
    const char* name;
    if (blen > 0 && body) root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        ReplyMsg(cs, 400, "请求体不是有效 JSON");
        return;
    }
    name = JStr(root, "name");
    if (!name || !name[0]) name = JStr(root, "action");
    if (!name || !name[0]) { cJSON_Delete(root); ReplyMsg(cs, 400, "缺少 name（动作名）"); return; }
    args = cJSON_GetObjectItemCaseSensitive(root, "args");
    if (args && !cJSON_IsObject(args)) args = NULL;
    args = args ? cJSON_Duplicate(args, 1) : cJSON_CreateObject();
    if (!args) { cJSON_Delete(root); ReplyMsg(cs, 500, "内存不足"); return; }
    js = XzDataAction(name, args);
    cJSON_Delete(args);
    cJSON_Delete(root);
    if (!js) { ReplyMsg(cs, 500, "动作执行失败"); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

/* ---- POST /host/action：宿主感知与操控统一 HTTP 入口（契约见 research_lab/host_contract.md） ----
 * 请求体 {"name":"host.act","args":{...}}；会话令牌按角色执行 RBAC，服务令牌视为 admin。 */
extern char* XzHostActionEx(const char* name, cJSON* args, const char* user, const char* role);
static void HandleHostActionHttp(SOCKET cs, const char* body, int blen, const char* actor, const char* role) {
    cJSON* root = NULL;
    cJSON* args = NULL;
    char* js = NULL;
    const char* name;
    if (blen > 0 && body) root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        ReplyMsg(cs, 400, "请求体不是有效 JSON 对象");
        return;
    }
    name = JStr(root, "name");
    if (!name || !name[0]) name = JStr(root, "action");
    if (!name || !name[0]) { cJSON_Delete(root); ReplyMsg(cs, 400, "缺少 name（如 host.sense）"); return; }
    args = cJSON_GetObjectItemCaseSensitive(root, "args");
    if (args && !cJSON_IsObject(args)) args = NULL;
    args = args ? cJSON_Duplicate(args, 1) : cJSON_CreateObject();
    if (!args) { cJSON_Delete(root); ReplyMsg(cs, 500, "内存不足"); return; }
    js = XzHostActionEx(name, args, (actor && actor[0]) ? actor : "admin", (role && role[0]) ? role : "admin");
    cJSON_Delete(args);
    cJSON_Delete(root);
    if (!js) { ReplyMsg(cs, 404, "未知 host 动作"); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}


/* ---- POST /testimony/verify：言景核验（证言 × 3D 现场物理一致性引擎，只读不写 DB） ----
 * 请求体为统一契约 JSON（见 xz_testimony.h）；返回 JSON 响应，所有已登录角色可用。 */
static void HandleTestimonyVerifyHttp(SOCKET cs, const char* body, int blen) {
    char err[256] = "";
    char* js;
    if (!body || blen <= 0) { ReplyMsg(cs, 400, "请求体为空"); return; }
    js = XzTestimonyVerify(body, err, (int)sizeof(err));
    if (!js) { ReplyMsg(cs, 400, err[0] ? err : "言景核验失败"); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

/* ---- POST /nlu/parse 与 /multimodal/understand：纯计算 JSON 接口（只读，不写 DB） ---- */
static void HandleJsonComputeHttp(SOCKET cs, const char* body, int blen,
                                  char* (*fn)(const char*, char*, int), const char* failMsg) {
    char err[256] = "";
    char* js;
    if (!body || blen <= 0) { ReplyMsg(cs, 400, "请求体为空"); return; }
    js = fn(body, err, (int)sizeof(err));
    if (!js) { ReplyMsg(cs, 400, err[0] ? err : failMsg); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

/* ---- 应急无线信号定位（星闪/蓝牙/Wi-Fi/GNSS 多机交叉）---- */
static void HandleEquipHttp(SOCKET cs, const char* path, const char* body, int blen, const char* query) {
    const char* op = path;
    cJSON* args = NULL;
    char* req = NULL;
    char* js;
    char err[256] = "";
    if (!strncmp(path, "/equip/", 7)) op = path + 7;
    if (!op || !op[0]) { ReplyMsg(cs, 400, "缺少装备操作"); return; }
    if (blen > 0 && body && body[0]) {
        args = cJSON_ParseWithLength(body, (size_t)blen);
        if (!args || !cJSON_IsObject(args)) { if (args) cJSON_Delete(args); ReplyMsg(cs, 400, "请求体不是有效 JSON 对象"); return; }
    }
    if (!args) {
        static const char* const skeys[] = { "case_id","id","device_id","device","category","protocol","goal","text","mission_id","type","kind","name","endpoint","status","result" };
        static const char* const nkeys[] = { "battery","lat","lng","alt","x","y","heading","speed","limit" };
        int i;
        args = cJSON_CreateObject();
        for (i = 0; i < (int)(sizeof(skeys) / sizeof(skeys[0])); i++) {
            char vb[512];
            if (query && QueryGet(query, skeys[i], vb, (int)sizeof(vb)) && vb[0]) cJSON_AddStringToObject(args, skeys[i], vb);
        }
        for (i = 0; i < (int)(sizeof(nkeys) / sizeof(nkeys[0])); i++) {
            char vb[64];
            if (query && QueryGet(query, nkeys[i], vb, (int)sizeof(vb)) && vb[0]) cJSON_AddNumberToObject(args, nkeys[i], atof(vb));
        }
        {
            char vb[32];
            if (query && QueryGet(query, "execute", vb, (int)sizeof(vb)) && vb[0]) cJSON_AddBoolToObject(args, "execute", (!_stricmp(vb, "true") || !strcmp(vb, "1")) ? 1 : 0);
        }
    }
    req = cJSON_PrintUnformatted(args);
    cJSON_Delete(args);
    js = XzEquipAction(op, req ? req : "{}", err, (int)sizeof(err));
    free(req);
    if (!js) { ReplyMsg(cs, 400, err[0] ? err : "警用装备处理失败"); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleSigLocHttp(SOCKET cs, const char* action, const char* body, int blen, const char* query) {
    cJSON* args = NULL;
    char* req = NULL;
    char* js;
    char err[256] = "";
    if (blen > 0 && body && body[0]) {
        args = cJSON_ParseWithLength(body, (size_t)blen);
        if (!args || !cJSON_IsObject(args)) {
            if (args) cJSON_Delete(args);
            ReplyMsg(cs, 400, "请求体不是有效 JSON 对象");
            return;
        }
    }
    if (!args) {
        static const char* const keys[] = { "case_id","scan_id","device_id","target_kind","target_id","kind","bssid","id","x","y","floor","lat","lng","limit","use_llm","delete","name","tx_power","path_n","x1","y1","x2","y2","loss_db","note" };
        int i;
        args = cJSON_CreateObject();
        for (i = 0; i < (int)(sizeof(keys) / sizeof(keys[0])); i++) {
            char vb[512];
            if (query && QueryGet(query, keys[i], vb, (int)sizeof(vb)) && vb[0]) {
                if (!strcmp(keys[i], "limit")) cJSON_AddNumberToObject(args, keys[i], atoi(vb));
                else if (!strcmp(keys[i], "x") || !strcmp(keys[i], "y") || !strcmp(keys[i], "tx_power") || !strcmp(keys[i], "path_n") || !strcmp(keys[i], "x1") || !strcmp(keys[i], "y1") || !strcmp(keys[i], "x2") || !strcmp(keys[i], "y2") || !strcmp(keys[i], "loss_db")) cJSON_AddNumberToObject(args, keys[i], atof(vb));
                else cJSON_AddStringToObject(args, keys[i], vb);
            }
        }
    }
    req = cJSON_PrintUnformatted(args);
    cJSON_Delete(args);
    js = XzSigLocAction(action, req ? req : "{}", err, (int)sizeof(err));
    free(req);
    if (!js) { ReplyMsg(cs, 400, err[0] ? err : "信号定位处理失败"); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

/* ---- 智能体执行流 HTTP 路由：/assist/* -> XzAgentflowAction（双端共享） ---- */
static void HandleAssistHttp(SOCKET cs, const char* actionName, const char* body, int blen, const char* query) {
    cJSON* args = NULL;
    char* js = NULL;
    if (blen > 0 && body && body[0]) {
        args = cJSON_ParseWithLength(body, (size_t)blen);
        if (!args || !cJSON_IsObject(args)) {
            if (args) cJSON_Delete(args);
            ReplyMsg(cs, 400, "请求体不是有效 JSON 对象");
            return;
        }
    }
    if (!args) {
        static const char* const keys[] = { "plan_id","id","case_id","session_id","key","limit","status","role","approve","text","source","q" };
        int i;
        args = cJSON_CreateObject();
        for (i = 0; i < (int)(sizeof(keys) / sizeof(keys[0])); i++) {
            char vb[512];
            if (query && QueryGet(query, keys[i], vb, (int)sizeof(vb)) && vb[0]) {
                if (!strcmp(keys[i], "limit")) cJSON_AddNumberToObject(args, keys[i], atoi(vb));
                else if (!strcmp(keys[i], "approve")) cJSON_AddBoolToObject(args, keys[i], atoi(vb) != 0);
                else cJSON_AddStringToObject(args, keys[i], vb);
            }
        }
    }
    js = XzDataAction(actionName, args);
    cJSON_Delete(args);
    if (!js) { ReplyMsg(cs, 500, "处理失败"); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

static int RouteIsPost(int route) {
    return route == R_DATA_ACTION || route == R_HOST_ACTION || route == R_TESTIMONY || route == R_NLU_PARSE || route == R_MULTIMODAL || route == R_CLUES_ADD || route == R_CLUES_LIST || route == R_CLUES_CLEAR || route == R_INTERVIEW_OUTLINE || route == R_SEARCH_SMART || route == R_ASK_CASE || route == R_AUDIT_PILOT || route == R_DOCGEN_DRAFT || route == R_TIMELINE_BUILD || route == R_CUSTODY_AUDIT || route == R_QTREE_BUILD || route == R_TRANSCRIPT_ACTION || route == R_FILE_ROUTE || route == R_PATTERN_LINK || route == R_ACTION_SUGGEST || route == R_RECON_REGISTER || route == R_SPACETIME_CHECK || route == R_DEADLINE_WATCH || route == R_EVENTS_INGEST || route == R_BRIEF_GENERATE || route == R_SWARM_DEBATE || route == R_INTERROG_GUARD || route == R_TESTIMONY_CONTRADICT || route == R_EVIDENCE_GAPS || route == R_EDATA_ANALYZE || route == R_CROSSCAM_LINK || route == R_GRAPH_REASON || route == R_MOCKTRIAL_RUN || route == R_SIGN_LANG || route == R_SYNC_CONFLICTS || route == R_SYNC_RESOLVE || route == R_CASEFILE_BUILD || route == R_CASEFILE_AUDIT || route == R_PROACTIVE_SCAN || route == R_PROACTIVE_ACK || route == R_RECON_QA || route == R_MEM_INGEST || route == R_MEM_SEARCH || route == R_AUTOPILOT_PLAN || route == R_AUTOPILOT_RUN || route == R_DOC_CHECK || route == R_CHAT || route == R_SCENE_ANN || route == R_SCENE_ANN_UPDATE ||
           route == R_SCENE_FP_SAVE || route == R_SCENE_FP_DEL ||
           route == R_SCENE_MATCH_SAVE ||
           route == R_UI_EMIT || route == R_UI_ACK || route == R_ASSIST_CTX ||
           route == R_VISION || route == R_FACE ||
           route == R_VOICE_ASR || route == R_VOICE_TTS || route == R_VOICE_TURN ||
           route == R_ORCH || route == R_EVID_ITEM ||
           route == R_SCENE_MODEL_UPLOAD ||
           route == R_SCENE_MODEL_BEGIN || route == R_SCENE_MODEL_CHUNK ||
           route == R_SCENE_MODEL_FINISH || route == R_MEETING_SYNC ||
           route == R_PROPOSAL_CONFIRM ||
           route == R_KG_REBUILD || route == R_KG_FACT ||
           route == R_KG_REVALIDATE || route == R_KG_CONFLICT_RESOLVE ||
           route == R_QC_REEVAL || route == R_INTENT_RESOLVE ||
           route == R_AGENT_RUN || route == R_AGENT_RUN_CANCEL ||
           route == R_CAPTURE_SAVE ||
           route == R_PRESENCE_UPDATE || route == R_PRESENCE_PUSH_ACK ||
           route == R_PUSH_SEND ||
           route == R_WENJIAN_STEPS_LINK ||
           route == R_CAPTURE_SESSION_CREATE || route == R_CAPTURE_SESSION_CLOSE ||
           route == R_CAPTURE_TEMPLATE_SAVE || route == R_CAPTURE_REVIEW_CONFIRM ||
           route == R_CAPTURE_SEAL_VERIFY ||
           route == R_CAPTURE_TASK_SAVE || route == R_CAPTURE_TASK_STATUS ||
           route == R_CAPTURE_TASK_DELETE ||
           route == R_CAPTURE_DOSSIER ||
           route == R_CAPTURE_EXPORT_PACKAGE || route == R_CAPTURE_PACKAGE_VERIFY ||
           route == R_LINKAGE_ANALYZE || route == R_LINKAGE_SUMMARY ||
           route == R_SYSTEM_BACKUP || route == R_SYSTEM_RESTORE ||
           route == R_SYSTEM_AUDIT_REPAIR ||
           route == R_AGENT_ROLLBACK ||
           route == R_AGENT_RUN_RESUME ||
           route == R_SYSTEM_TOKEN_ROTATE ||
           route == R_AGENT_REFLECT || route == R_AGENT_GUARD_CHECK ||
           route == R_AUTH_LOGIN || route == R_AUTH_LOGOUT ||
           route == R_AUTH_PASSWORD || route == R_AUTH_USERS_SAVE ||
           route == R_AUTH_USERS_DELETE ||
           route == R_ASSIST_TURN || route == R_ASSIST_VOICE_TURN || route == R_ASSIST_CONTEXT_REPORT ||
           route == R_ASSIST_PLAN_CONFIRM || route == R_ASSIST_PLAN_UPDATE || route == R_ASSIST_PLAN_CANCEL ||
           route == R_ASSIST_PLAN_RETRY || route == R_ASSIST_PLAN_UNDO || route == R_ASSIST_PLAN_REUSE || route == R_ASSIST_SESSION_NEW ||
           route == R_ASSIST_SUGGEST_DISMISS || route == R_ASSIST_SUGGEST_ACCEPT ||
           route == R_SIGLOC_INGEST || route == R_SIGLOC_ANCHOR || route == R_SIGLOC_FP || route == R_SIGLOC_BARRIER || route == R_SIGLOC_SOLVE || route == R_SIGLOC_NL;
}

/* 系统级管理接口（仅 admin 角色可访问；X-Sync-Token 服务令牌保持旧行为不受限） */
static int RouteAdminOnly(int route) {
    return route == R_SYSTEM_TOKEN_ROTATE || route == R_SYSTEM_RESTORE ||
           route == R_SYSTEM_BACKUP || route == R_SYSTEM_AUDIT_REPAIR ||
           route == R_AGENT_ROLLBACK ||
           route == R_AUTH_USERS || route == R_AUTH_USERS_SAVE ||
           route == R_AUTH_USERS_DELETE;
}

/* ---- 移动现场采集：POST /capture/save、GET /captures、GET /capture/image ---- */
static void HandleCaptureSave(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    int http = 500;
    char* js;
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    js = CaptureSaveJson(root, &http);
    cJSON_Delete(root);
    if (!js) { ReplyMsg(cs, 500, "保存失败"); return; }
    SendHttp(cs, http, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleCaptures(SOCKET cs, const char* query) {
    char cbuf[256] = {0};
    char kbuf[64] = {0};
    char lbuf[32] = {0};
    int limit = 50;
    int http = 500;
    char* js;
    if (!QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf)) || !cbuf[0]) {
        ReplyMsg(cs, 400, "缺少 case_id");
        return;
    }
    if (QueryGet(query, "limit", lbuf, (int)sizeof(lbuf)) && lbuf[0]) {
        int v = atoi(lbuf);
        if (v > 0) limit = v;
    }
    if (limit > 200) limit = 200;
    QueryGet(query, "kind", kbuf, (int)sizeof(kbuf));
    js = CapturesListJson(cbuf, kbuf, limit, &http);
    if (!js) { ReplyMsg(cs, 500, "采集列表查询失败"); return; }
    SendHttp(cs, http, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleCaptureImage(SOCKET cs, const char* query) {
    char ibuf[128] = {0};
    unsigned char* data = NULL;
    int dlen = 0;
    char mime[64] = {0};
    int http = 500;
    char msg[256] = {0};
    if (!QueryGet(query, "id", ibuf, (int)sizeof(ibuf)) || !ibuf[0]) {
        ReplyMsg(cs, 400, "缺少 id");
        return;
    }
    if (!CaptureReadImage(ibuf, &data, &dlen, mime, (int)sizeof(mime),
                          &http, msg, (int)sizeof(msg))) {
        ReplyMsg(cs, http, msg[0] ? msg : "采集文件读取失败");
        return;
    }
    SendHttpBin(cs, 200, mime[0] ? mime : "application/octet-stream", data, dlen);
    free(data);
}

/* ---- 桌面端采集平台路由（第 13-17 轮） ---- */
typedef char* (*CapPlatformPostFn)(cJSON*, int*);

static void HandlePlatformPost(SOCKET cs, const char* body, int blen, CapPlatformPostFn fn) {
    cJSON* root = NULL;
    int http = 500;
    char* js;
    if (blen > 0 && body) root = cJSON_ParseWithLength(body, (size_t)blen);
    else root = cJSON_CreateObject();
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    js = fn(root, &http);
    cJSON_Delete(root);
    if (!js) { ReplyMsg(cs, 500, "处理失败"); return; }
    SendHttp(cs, http, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleTime(SOCKET cs) {
    char* js = CaptureTimeJson();
    if (!js) { ReplyMsg(cs, 500, "时间获取失败"); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleCaptureSessionCreate(SOCKET cs, const char* body, int blen) {
    HandlePlatformPost(cs, body, blen, CaptureSessionCreateJson);
}

static void HandleCaptureSessions(SOCKET cs, const char* query) {
    char cbuf[256] = {0};
    int http = 500;
    char* js;
    QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf));
    js = CaptureSessionsListJson(cbuf, &http);
    if (!js) { ReplyMsg(cs, 500, "会话列表查询失败"); return; }
    SendHttp(cs, http, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleCaptureSessionGet(SOCKET cs, const char* query) {
    char ibuf[128] = {0};
    int http = 500;
    char* js;
    if (!QueryGet(query, "id", ibuf, (int)sizeof(ibuf)) || !ibuf[0])
        QueryGet(query, "session_id", ibuf, (int)sizeof(ibuf));
    if (!ibuf[0]) { ReplyMsg(cs, 400, "缺少 id"); return; }
    js = CaptureSessionGetJson(ibuf, &http);
    if (!js) { ReplyMsg(cs, 500, "会话查询失败"); return; }
    SendHttp(cs, http, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleCaptureSessionClose(SOCKET cs, const char* body, int blen) {
    cJSON* root = NULL;
    char ibuf[128] = {0};
    int http = 500;
    char* js;
    if (blen > 0 && body) root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) { if (blen > 0 && body) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; } root = cJSON_CreateObject(); }
    {
        const char* id = JStr(root, "id");
        if (!id[0]) id = JStr(root, "session_id");
        CopyS(ibuf, (int)sizeof(ibuf), id);
    }
    cJSON_Delete(root);
    if (!ibuf[0]) { ReplyMsg(cs, 400, "缺少 id"); return; }
    js = CaptureSessionCloseJson(ibuf, &http);
    if (!js) { ReplyMsg(cs, 500, "会话关闭失败"); return; }
    SendHttp(cs, http, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleCaptureTimeline(SOCKET cs, const char* query) {
    char cbuf[256] = {0}, lbuf[32] = {0};
    int limit = 100, http = 500;
    char* js;
    if (!QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf)) || !cbuf[0]) {
        ReplyMsg(cs, 400, "缺少 case_id");
        return;
    }
    if (QueryGet(query, "limit", lbuf, (int)sizeof(lbuf)) && lbuf[0]) {
        int v = atoi(lbuf);
        if (v > 0) limit = v;
    }
    if (limit > 500) limit = 500;
    js = CaptureTimelineJson(cbuf, limit, &http);
    if (!js) { ReplyMsg(cs, 500, "时间线查询失败"); return; }
    SendHttp(cs, http, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleCaptureTemplates(SOCKET cs, const char* query) {
    char cbuf[256] = {0};
    int http = 500;
    char* js;
    QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf));
    js = CaptureTemplatesJson(cbuf, &http);
    if (!js) { ReplyMsg(cs, 500, "模板查询失败"); return; }
    SendHttp(cs, http, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleCaptureTemplateSave(SOCKET cs, const char* body, int blen) {
    HandlePlatformPost(cs, body, blen, CaptureTemplateSaveJson);
}

static void HandleCaptureReviewList(SOCKET cs, const char* query) {
    char cbuf[256] = {0}, sbuf[32] = {0};
    int http = 500;
    char* js;
    QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf));
    QueryGet(query, "status", sbuf, (int)sizeof(sbuf));
    js = CaptureReviewListJson(cbuf, sbuf, &http);
    if (!js) { ReplyMsg(cs, 500, "复核队列查询失败"); return; }
    SendHttp(cs, http, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleCaptureReviewConfirm(SOCKET cs, const char* body, int blen) {
    HandlePlatformPost(cs, body, blen, CaptureReviewConfirmJson);
}

static void HandleCaptureSealVerify(SOCKET cs, const char* body, int blen) {
    HandlePlatformPost(cs, body, blen, CaptureSealVerifyJson);
}

static void HandleCaptureSealChecks(SOCKET cs, const char* query) {
    char cbuf[256] = {0};
    int http = 500;
    char* js;
    QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf));
    js = CaptureSealChecksJson(cbuf, &http);
    if (!js) { ReplyMsg(cs, 500, "封签核对记录查询失败"); return; }
    SendHttp(cs, http, "application/json; charset=utf-8", js);
    free(js);
}

/* ---- 现场任务卡：GET /capture/tasks + POST /capture/tasks/{save,status,delete} ---- */
static void HandleCaptureTasks(SOCKET cs, const char* query) {
    char cbuf[256] = {0}, sbuf[32] = {0}, lbuf[32] = {0};
    int limit = 200, http = 500;
    char* js;
    if (!QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf)) || !cbuf[0]) {
        ReplyMsg(cs, 400, "缺少 case_id");
        return;
    }
    QueryGet(query, "status", sbuf, (int)sizeof(sbuf));
    if (QueryGet(query, "limit", lbuf, (int)sizeof(lbuf)) && lbuf[0]) {
        int v = atoi(lbuf);
        if (v > 0) limit = v;
    }
    js = CaptureTasksListJson(cbuf, sbuf, limit, &http);
    if (!js) { ReplyMsg(cs, 500, "任务卡查询失败"); return; }
    SendHttp(cs, http, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleCaptureTaskSave(SOCKET cs, const char* body, int blen) {
    HandlePlatformPost(cs, body, blen, CaptureTaskSaveJson);
}

static void HandleCaptureTaskStatus(SOCKET cs, const char* body, int blen) {
    HandlePlatformPost(cs, body, blen, CaptureTaskStatusJson);
}

static void HandleCaptureTaskDelete(SOCKET cs, const char* body, int blen) {
    HandlePlatformPost(cs, body, blen, CaptureTaskDeleteJson);
}

static void HandleCaptureDossier(SOCKET cs, const char* body, int blen) {
    HandlePlatformPost(cs, body, blen, CaptureDossierJson);
}

static void HandleCaptureExportPackage(SOCKET cs, const char* body, int blen) {
    HandlePlatformPost(cs, body, blen, CapturePackageExportJson);
}

static void HandleCapturePackageVerify(SOCKET cs, const char* body, int blen) {
    HandlePlatformPost(cs, body, blen, CapturePackageVerifyJson);
}

/* ---- 第 18-21 轮：串并案 / 系统能力 / 行动账本路由 ---- */
static void HandleLinkageAnalyze(SOCKET cs, const char* body, int blen) {
    HandlePlatformPost(cs, body, blen, SystemLinkageAnalyzeJson);
}

static void HandleLinkageSummary(SOCKET cs, const char* body, int blen) {
    HandlePlatformPost(cs, body, blen, SystemLinkageSummaryJson);
}

static void HandleSystemInfo(SOCKET cs) {
    char* js = SystemInfoJson();
    if (!js) { ReplyMsg(cs, 500, "系统信息获取失败"); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleSystemHealth(SOCKET cs) {
    char* js = SystemHealthJson();
    if (!js) { ReplyMsg(cs, 500, "系统健康检查失败"); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleSystemBackup(SOCKET cs, const char* body, int blen) {
    HandlePlatformPost(cs, body, blen, SystemBackupJson);
}

static void HandleSystemRestore(SOCKET cs, const char* body, int blen) {
    HandlePlatformPost(cs, body, blen, SystemRestoreJson);
}

static void HandleSystemBackups(SOCKET cs) {
    char* js = SystemBackupsJson();
    if (!js) { ReplyMsg(cs, 500, "备份列表查询失败"); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleSystemAuditRepair(SOCKET cs, const char* body, int blen) {
    HandlePlatformPost(cs, body, blen, SystemAuditRepairJson);
}

static void HandleAgentCheckpoints(SOCKET cs, const char* query) {
    char rbuf[128] = {0}, lbuf[32] = {0};
    int limit = 100;
    QueryGet(query, "run_id", rbuf, (int)sizeof(rbuf));
    if (QueryGet(query, "limit", lbuf, (int)sizeof(lbuf)) && lbuf[0]) {
        int v = atoi(lbuf);
        if (v > 0) limit = v;
    }
    {
        char* js = SystemAgentCheckpointsJson(rbuf, limit);
        if (!js) { ReplyMsg(cs, 500, "检查点查询失败"); return; }
        SendHttp(cs, 200, "application/json; charset=utf-8", js);
        free(js);
    }
}

static void HandleAgentRollback(SOCKET cs, const char* body, int blen) {
    HandlePlatformPost(cs, body, blen, SystemAgentRollbackJson);
}

/* ---- Harness 新增路由：任务清单 / 用量预算 / 事件流 / 运行恢复 / 安全加固 ---- */

static void HandleAgentTodosGet(SOCKET cs, const char* query) {
    char cbuf[256] = {0}, rbuf[128] = {0}, abuf[64] = {0}, sbuf[32] = {0}, lbuf[32] = {0};
    int limit = 100;
    char* js;
    QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf));
    QueryGet(query, "run_id", rbuf, (int)sizeof(rbuf));
    QueryGet(query, "agent", abuf, (int)sizeof(abuf));
    QueryGet(query, "status", sbuf, (int)sizeof(sbuf));
    if (QueryGet(query, "limit", lbuf, (int)sizeof(lbuf)) && lbuf[0]) {
        int v = atoi(lbuf);
        if (v > 0) limit = v;
    }
    js = HarnessTodosJson(cbuf, rbuf, abuf, sbuf, limit);
    if (!js) { ReplyMsg(cs, 500, "读取任务清单失败"); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleAgentTodosPost(SOCKET cs, const char* body, int blen) {
    HandlePlatformPost(cs, body, blen, HarnessTodoPostJson);
}

static void HandleAgentUsage(SOCKET cs, const char* query) {
    char cbuf[256] = {0}, fbuf[48] = {0}, tbuf[48] = {0}, rbuf[32] = {0}, lbuf[32] = {0};
    int limit = 100;
    char* js;
    QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf));
    QueryGet(query, "from", fbuf, (int)sizeof(fbuf));
    QueryGet(query, "to", tbuf, (int)sizeof(tbuf));
    QueryGet(query, "role", rbuf, (int)sizeof(rbuf));
    if (QueryGet(query, "limit", lbuf, (int)sizeof(lbuf)) && lbuf[0]) {
        int v = atoi(lbuf);
        if (v > 0) limit = v;
    }
    js = HarnessUsageJson(cbuf, fbuf, tbuf, rbuf, limit);
    if (!js) { ReplyMsg(cs, 500, "读取用量失败"); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleAgentBudgetsGet(SOCKET cs) {
    char* js = HarnessBudgetsJson();
    if (!js) { ReplyMsg(cs, 500, "读取预算失败"); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleAgentBudgetsPost(SOCKET cs, const char* body, int blen) {
    HandlePlatformPost(cs, body, blen, HarnessBudgetPostJson);
}

static void HandleAgentRunResume(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    {
        const char* rid = JStr(root, "run_id");
        if (!rid[0]) rid = JStr(root, "id");
        if (!rid[0]) { cJSON_Delete(root); ReplyMsg(cs, 400, "缺少 run_id"); return; }
        {
            char rid_copy[96];
            CopyS(rid_copy, (int)sizeof(rid_copy), rid);
            cJSON_Delete(root);
            {
                char* js = AgentRunResumeJson(rid_copy);
                if (!js) { ReplyMsg(cs, 500, "恢复失败"); return; }
                SendHttp(cs, 200, "application/json; charset=utf-8", js);
                free(js);
            }
        }
    }
}

/* ---- 办案能力扩展：案件长期记忆 / Reflexion 复核 / 护栏 / 闻简时间线 ---- */

static void HandleAgentMemory(SOCKET cs, const char* method, const char* query, const char* body, int blen) {
    if (strcmp(method, "POST") == 0) {
        HandlePlatformPost(cs, body, blen, CareMemPostJson);
        return;
    }
    {
        char cbuf[256] = {0}, qbuf[512] = {0}, kbuf[64] = {0}, lbuf[32] = {0};
        int limit = 50, http = 200;
        char* js;
        QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf));
        QueryGet(query, "q", qbuf, (int)sizeof(qbuf));
        QueryGet(query, "kind", kbuf, (int)sizeof(kbuf));
        if (QueryGet(query, "limit", lbuf, (int)sizeof(lbuf)) && lbuf[0]) {
            int v = atoi(lbuf);
            if (v > 0) limit = v;
        }
        js = CareMemListJson(cbuf, qbuf, kbuf, limit, &http);
        if (!js) { ReplyMsg(cs, 500, "读取案件记忆失败"); return; }
        SendHttp(cs, http, "application/json; charset=utf-8", js);
        free(js);
    }
}

static void HandleAgentReflect(SOCKET cs, const char* body, int blen) {
    HandlePlatformPost(cs, body, blen, CareReflectPostJson);
}

static void HandleAgentReflections(SOCKET cs, const char* query) {
    char cbuf[256] = {0}, lbuf[32] = {0};
    int limit = 50, http = 200;
    char* js;
    QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf));
    if (QueryGet(query, "limit", lbuf, (int)sizeof(lbuf)) && lbuf[0]) {
        int v = atoi(lbuf);
        if (v > 0) limit = v;
    }
    js = CareReflectListJson(cbuf, limit, &http);
    if (!js) { ReplyMsg(cs, 500, "读取复核记录失败"); return; }
    SendHttp(cs, http, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleAgentGuardCheck(SOCKET cs, const char* body, int blen) {
    HandlePlatformPost(cs, body, blen, CareGuardCheckJson);
}

static void HandleAgentGuardRules(SOCKET cs, const char* method, const char* body, int blen) {
    if (strcmp(method, "POST") == 0) {
        HandlePlatformPost(cs, body, blen, CareGuardRulesPostJson);
        return;
    }
    {
        char* js = CareGuardRulesJson();
        if (!js) { ReplyMsg(cs, 500, "读取护栏规则失败"); return; }
        SendHttp(cs, 200, "application/json; charset=utf-8", js);
        free(js);
    }
}

static void HandleWenjianTimeline(SOCKET cs, const char* query) {
    char cbuf[256] = {0}, lbuf[32] = {0};
    int limit = 100, http = 200;
    char* js;
    QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf));
    if (QueryGet(query, "limit", lbuf, (int)sizeof(lbuf)) && lbuf[0]) {
        int v = atoi(lbuf);
        if (v > 0) limit = v;
    }
    js = WenjianTimelineJson(cbuf, limit, &http);
    if (!js) { ReplyMsg(cs, 500, "读取闻简时间线失败"); return; }
    SendHttp(cs, http, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleSystemTokenRotate(SOCKET cs) {
    char* js = HarnessRotateSyncTokenJson();
    if (!js) { ReplyMsg(cs, 500, "令牌轮换失败"); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleSystemHmacGet(SOCKET cs) {
    char* js = HarnessHmacStatusJson();
    if (!js) { ReplyMsg(cs, 500, "读取 HMAC 状态失败"); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleSystemHmacPost(SOCKET cs, const char* body, int blen) {
    HandlePlatformPost(cs, body, blen, HarnessHmacManageJson);
}

/* ======================= RBAC：多用户 / 角色 / 会话 / 审批 ======================= */

static int JBoolVal(cJSON* o, const char* k, int def) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (!v) return def;
    if (cJSON_IsBool(v)) return cJSON_IsTrue(v) ? 1 : 0;
    if (cJSON_IsNumber(v)) return v->valuedouble != 0 ? 1 : 0;
    if (cJSON_IsString(v) && v->valuestring) {
        return (!strcmp(v->valuestring, "1") || _stricmp(v->valuestring, "true") == 0 ||
                _stricmp(v->valuestring, "yes") == 0 || strcmp(v->valuestring, "是") == 0) ? 1 : 0;
    }
    return def;
}

static const char* RoleLabelC(const char* role) {
    if (!role) return "";
    if (!strcmp(role, "admin")) return "管理员";
    if (!strcmp(role, "operator")) return "办案员";
    if (!strcmp(role, "viewer")) return "只读员";
    return role;
}

/* 账号密码登录：POST /auth/login {username|account, password}
 * 返回 {ok, account, username, role, role_label, display_name, token, expires_at, must_change_pwd} */
static void HandleAuthLogin(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    char u[128] = "", p[256] = "";
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    {
        const char* un = JStr(root, "username");
        if (!un[0]) un = JStr(root, "account");
        const char* pw = JStr(root, "password");
        CopyS(u, (int)sizeof(u), un);
        CopyS(p, (int)sizeof(p), pw);
    }
    cJSON_Delete(root);
    if (!u[0] || !p[0]) { ReplyMsg(cs, 400, "缺少 username 或 password"); return; }
    if (!VerifyLogin(u, p)) {
        Audit(u, "LOGIN_FAILED", "session", u, "http");
        {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddBoolToObject(o, "ok", 0);
            cJSON_AddStringToObject(o, "code", "E_LOGIN_FAILED");
            cJSON_AddStringToObject(o, "message", "账号或密码错误（或账号已禁用）");
            SendJsonTake(cs, 401, o);
        }
        return;
    }
    {
        char role[16] = "admin", disp[64] = "", tok[80] = "", exp[32] = "";
        int dis = 0;
        if (!UserGet(u, role, (int)sizeof(role), disp, (int)sizeof(disp), &dis)) {
            CopyS(role, (int)sizeof(role), "admin");
        }
        if (!AuthSessionCreate(u, role, disp, tok, (int)sizeof(tok), exp, (int)sizeof(exp))) {
            ReplyMsg(cs, 500, "创建会话失败");
            return;
        }
        Audit(u, "LOGIN", "session", u, "http");
        {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddBoolToObject(o, "ok", 1);
            cJSON_AddStringToObject(o, "account", u);
            cJSON_AddStringToObject(o, "username", u);
            cJSON_AddStringToObject(o, "role", role);
            cJSON_AddStringToObject(o, "role_label", RoleLabelC(role));
            cJSON_AddStringToObject(o, "display_name", disp[0] ? disp : u);
            cJSON_AddStringToObject(o, "token", tok);
            cJSON_AddStringToObject(o, "expires_at", exp);
            cJSON_AddBoolToObject(o, "must_change_pwd", UserMustChangePwd(u) ? 1 : 0);
            SendJsonTake(cs, 200, o);
        }
    }
}

static void HandleAuthLogout(SOCKET cs, const char* auth_token, const char* actor) {
    if (auth_token && auth_token[0]) AuthSessionDelete(auth_token);
    if (actor && actor[0]) Audit(actor, "LOGOUT", "session", actor, "http");
    {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "message", "已退出登录");
        SendJsonTake(cs, 200, o);
    }
}

static void HandleAuthMe(SOCKET cs, int auth_mode, const char* account, const char* role) {
    cJSON* o = cJSON_CreateObject();
    if (!o) { ReplyMsg(cs, 500, "内存不足"); return; }
    cJSON_AddBoolToObject(o, "ok", 1);
    if (auth_mode == 2) {
        char disp[64] = "";
        int dis = 0;
        UserGet(account, NULL, 0, disp, (int)sizeof(disp), &dis);
        cJSON_AddBoolToObject(o, "service", 0);
        cJSON_AddStringToObject(o, "account", account ? account : "");
        cJSON_AddStringToObject(o, "role", role ? role : "viewer");
        cJSON_AddStringToObject(o, "role_label", RoleLabelC(role));
        cJSON_AddStringToObject(o, "display_name", disp[0] ? disp : (account ? account : ""));
    } else {
        cJSON_AddBoolToObject(o, "service", 1);
        cJSON_AddStringToObject(o, "account", XzCurrentUser());
        cJSON_AddStringToObject(o, "role", "admin");
        cJSON_AddStringToObject(o, "role_label", RoleLabelC("admin"));
        cJSON_AddStringToObject(o, "display_name", "服务令牌");
    }
    SendJsonTake(cs, 200, o);
}

/* 修改自己的密码：POST /auth/password {old_password, new_password} */
static void HandleAuthPassword(SOCKET cs, const char* body, int blen, int auth_mode, const char* actor) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    char oldp[256] = "", newp[256] = "", acc[128] = "";
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    {
        const char* o = JStr(root, "old_password"); if (!o[0]) o = JStr(root, "old");
        const char* n = JStr(root, "new_password"); if (!n[0]) n = JStr(root, "new");
        CopyS(oldp, (int)sizeof(oldp), o);
        CopyS(newp, (int)sizeof(newp), n);
        if (auth_mode == 2) CopyS(acc, (int)sizeof(acc), actor ? actor : "");
        else { const char* a = JStr(root, "account"); if (!a[0]) a = JStr(root, "username"); CopyS(acc, (int)sizeof(acc), a); }
    }
    cJSON_Delete(root);
    if (!acc[0]) { ReplyMsg(cs, 400, "缺少账号（服务令牌调用时需显式传 account）"); return; }
    if (strlen(newp) < 10) { ReplyMsg(cs, 400, "新密码至少 10 位"); return; }
    if (!ChangePassword(acc, oldp, newp)) { ReplyMsg(cs, 400, "原密码不正确或改密失败"); return; }
    Audit(acc, "PASSWORD_CHANGED", "user", acc, "");
    {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "message", "密码已修改");
        SendJsonTake(cs, 200, o);
    }
}

/* 用户列表（admin）：GET /auth/users —— 绝不返回 salt/hash */
static void HandleAuthUsersList(SOCKET cs) {
    cJSON* arr = cJSON_CreateArray();
    int count = 0;
    DbLock();
    EnsureTables();
    if (g_db) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT account, COALESCE(name,''), COALESCE(role,'admin'), COALESCE(display_name,''), "
                "COALESCE(disabled,0), COALESCE(created_at,''), COALESCE(updated_at,''), COALESCE(must_change_pwd,0) "
                "FROM users ORDER BY account LIMIT 500", -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                const char* acc = Txt(st, 0);
                char rn[16];
                UserRoleNorm(Txt(st, 2), rn, (int)sizeof(rn));
                if (!o) continue;
                cJSON_AddStringToObject(o, "username", acc);
                cJSON_AddStringToObject(o, "account", acc);
                cJSON_AddStringToObject(o, "role", rn);
                cJSON_AddStringToObject(o, "role_label", RoleLabelC(rn));
                cJSON_AddStringToObject(o, "display_name", Txt(st, 3));
                cJSON_AddBoolToObject(o, "disabled", (S.column_int(st, 4) != 0) ? 1 : 0);
                cJSON_AddStringToObject(o, "created_at", Txt(st, 5));
                cJSON_AddStringToObject(o, "updated_at", Txt(st, 6));
                cJSON_AddBoolToObject(o, "must_change_pwd", (S.column_int(st, 7) != 0) ? 1 : 0);
                cJSON_AddItemToArray(arr, o);
                count++;
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    {
        cJSON* out = cJSON_CreateObject();
        cJSON_AddBoolToObject(out, "ok", 1);
        cJSON_AddNumberToObject(out, "count", count);
        cJSON_AddItemToObject(out, "users", arr);
        SendJsonTake(cs, 200, out);
    }
}

/* 新建/更新用户（admin）：POST /auth/users/save
 * {username|account, password?, role?, display_name?, disabled?} */
static void HandleAuthUsersSave(SOCKET cs, const char* body, int blen, const char* actor) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    char un[128] = "", pwd[256] = "", disp[128] = "", roleIn[32] = "";
    int hasDisabled = 0, disabled = 0;
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    {
        const char* x = JStr(root, "username"); if (!x[0]) x = JStr(root, "account");
        CopyS(un, (int)sizeof(un), x);
        x = JStr(root, "password"); if (!x[0]) x = JStr(root, "new_password");
        CopyS(pwd, (int)sizeof(pwd), x);
        x = JStr(root, "role"); CopyS(roleIn, (int)sizeof(roleIn), x);
        x = JStr(root, "display_name"); if (!x[0]) x = JStr(root, "name");
        CopyS(disp, (int)sizeof(disp), x);
        if (cJSON_GetObjectItemCaseSensitive(root, "disabled")) {
            hasDisabled = 1; disabled = JBoolVal(root, "disabled", 0);
        }
    }
    cJSON_Delete(root);
    if (!un[0]) { ReplyMsg(cs, 400, "缺少 username"); return; }
    if (roleIn[0] && !UserRoleValid(roleIn)) { ReplyMsg(cs, 400, "role 仅支持 admin/operator/viewer"); return; }
    if (pwd[0] && strlen(pwd) < 10) { ReplyMsg(cs, 400, "密码至少 10 位"); return; }
    {
        char oldRole[16] = "", oldDisp[64] = "";
        int oldDis = 0;
        int exists = UserGet(un, oldRole, (int)sizeof(oldRole), oldDisp, (int)sizeof(oldDisp), &oldDis);
        char newRole[16], newDisp[128], at[32];
        int newDis = hasDisabled ? disabled : (exists ? oldDis : 0);
        if (roleIn[0]) UserRoleNorm(roleIn, newRole, (int)sizeof(newRole));
        else if (exists) CopyS(newRole, (int)sizeof(newRole), oldRole);
        else CopyS(newRole, (int)sizeof(newRole), "viewer");
        if (disp[0]) CopyS(newDisp, (int)sizeof(newDisp), disp);
        else if (exists) CopyS(newDisp, (int)sizeof(newDisp), oldDisp);
        else CopyS(newDisp, (int)sizeof(newDisp), un);
        NowStr(at, (int)sizeof(at));
        if (!exists && !pwd[0]) { ReplyMsg(cs, 400, "新建用户必须设置密码（至少 10 位）"); return; }
        /* 保护：不允许禁用自己；不允许降级/禁用最后一个启用状态的 admin */
        if (exists && newDis && actor && !strcmp(actor, un)) {
            ReplyMsg(cs, 400, "不能禁用当前登录账号"); return;
        }
        if (exists && !strcmp(oldRole, "admin") && (strcmp(newRole, "admin") != 0 || newDis)) {
            int admins = DbInt("SELECT COUNT(*) FROM users WHERE lower(COALESCE(role,''))='admin' AND COALESCE(disabled,0)=0 AND account<>?",
                               (const char*[]){ un }, 1);
            if (admins <= 0) { ReplyMsg(cs, 400, "不能降级或禁用最后一个管理员"); return; }
        }
        if (!exists) {
            char salt[33], hash[65], id[64];
            DbPasswordHash(pwd, salt, (int)sizeof(salt), hash, (int)sizeof(hash));
            NewId("user", id, (int)sizeof(id));
            {
                char rolesUp[16]; CopyS(rolesUp, (int)sizeof(rolesUp), newRole);
                for (char* q = rolesUp; *q; q++) if (*q >= 'a' && *q <= 'z') *q = (char)(*q - 'a' + 'A');
                const char* ps[10] = { id, un, newDisp, salt, hash, rolesUp, newRole, newDisp, at, at };
                if (!DbRun("INSERT INTO users(id,account,name,salt,hash,roles,must_change_pwd,role,display_name,disabled,created_at,updated_at) "
                           "VALUES(?,?,?,?,?,?,0,?,?,0,?,?)", ps, 10)) {
                    ReplyMsg(cs, 500, "创建用户失败"); return;
                }
            }
            Audit(actor ? actor : "admin", "USER_CREATED", "user", un, newRole);
        } else {
            char salt[33] = "", hash[65] = "";
            if (pwd[0]) DbPasswordHash(pwd, salt, (int)sizeof(salt), hash, (int)sizeof(hash));
            {
                char disBuf[8]; _snprintf(disBuf, sizeof(disBuf), "%d", newDis);
                if (pwd[0]) {
                    const char* ps[8] = { newRole, newDisp, newDisp, at, disBuf, salt, hash, un };
                    if (!DbRun("UPDATE users SET role=?, display_name=?, name=?, updated_at=?, disabled=?, salt=?, hash=?, must_change_pwd=0 WHERE account=?", ps, 8)) {
                        ReplyMsg(cs, 500, "更新用户失败"); return;
                    }
                } else {
                    const char* ps[6] = { newRole, newDisp, newDisp, at, disBuf, un };
                    if (!DbRun("UPDATE users SET role=?, display_name=?, name=?, updated_at=?, disabled=? WHERE account=?", ps, 6)) {
                        ReplyMsg(cs, 500, "更新用户失败"); return;
                    }
                }
            }
            Audit(actor ? actor : "admin", "USER_UPDATED", "user", un, newRole);
        }
        {
            /* 禁用/角色变更后使该账号现有会话立即失效 */
            if (exists && (newDis || strcmp(oldRole, newRole) != 0)) AuthSessionDeleteByAccount(un);
        }
        {
            cJSON* out = cJSON_CreateObject();
            cJSON_AddBoolToObject(out, "ok", 1);
            cJSON_AddBoolToObject(out, "created", exists ? 0 : 1);
            cJSON_AddStringToObject(out, "username", un);
            cJSON_AddStringToObject(out, "account", un);
            cJSON_AddStringToObject(out, "role", newRole);
            cJSON_AddStringToObject(out, "display_name", newDisp);
            cJSON_AddBoolToObject(out, "disabled", newDis ? 1 : 0);
            SendJsonTake(cs, 200, out);
        }
    }
}

/* 删除用户（admin）：POST /auth/users/delete {username|account} */
static void HandleAuthUsersDelete(SOCKET cs, const char* body, int blen, const char* actor) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    char un[128] = "";
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    {
        const char* x = JStr(root, "username"); if (!x[0]) x = JStr(root, "account");
        CopyS(un, (int)sizeof(un), x);
    }
    cJSON_Delete(root);
    if (!un[0]) { ReplyMsg(cs, 400, "缺少 username"); return; }
    {
        char role[16] = "", disp[64] = "";
        int dis = 0;
        if (!UserGet(un, role, (int)sizeof(role), disp, (int)sizeof(disp), &dis)) {
            ReplyMsg(cs, 404, "用户不存在"); return;
        }
        if (actor && !strcmp(actor, un)) { ReplyMsg(cs, 400, "不能删除当前登录账号"); return; }
        if (!strcmp(role, "admin")) {
            int admins = DbInt("SELECT COUNT(*) FROM users WHERE lower(COALESCE(role,''))='admin' AND COALESCE(disabled,0)=0 AND account<>?",
                               (const char*[]){ un }, 1);
            if (admins <= 0) { ReplyMsg(cs, 400, "不能删除最后一个管理员"); return; }
        }
        {
            const char* ps[1] = { un };
            if (!DbRun("DELETE FROM users WHERE account=?", ps, 1)) { ReplyMsg(cs, 500, "删除用户失败"); return; }
            AuthSessionDeleteByAccount(un);
            Audit(actor ? actor : "admin", "USER_DELETED", "user", un, role);
        }
        {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddBoolToObject(o, "ok", 1);
            cJSON_AddStringToObject(o, "username", un);
            cJSON_AddStringToObject(o, "message", "用户已删除");
            SendJsonTake(cs, 200, o);
        }
    }
}

/* 审批列表：GET /auth/approvals?status=&case_id=&limit= */
static void HandleAuthApprovalsGet(SOCKET cs, const char* query) {
    char sbuf[32] = {0}, cbuf[128] = {0}, lbuf[32] = {0};
    int limit = 100;
    cJSON* arr = cJSON_CreateArray();
    int count = 0;
    QueryGet(query, "status", sbuf, (int)sizeof(sbuf));
    QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf));
    if (QueryGet(query, "limit", lbuf, (int)sizeof(lbuf)) && lbuf[0]) {
        int v = atoi(lbuf);
        if (v > 0) limit = v;
    }
    if (limit > 200) limit = 200;
    DbLock();
    EnsureTables();
    if (g_db) {
        sqlite3_stmt* st = NULL;
        char sql[512];
        _snprintf(sql, sizeof(sql),
            "SELECT id, COALESCE(case_id,''), COALESCE(action,''), COALESCE(payload_json,'{}'), "
            "COALESCE(requested_by,''), COALESCE(status,'pending'), COALESCE(reviewed_by,''), "
            "COALESCE(review_note,''), COALESCE(created_at,''), COALESCE(reviewed_at,'') "
            "FROM approvals WHERE (?='' OR status=?) AND (?='' OR case_id=?) "
            "ORDER BY created_at DESC, rowid DESC LIMIT ?");
        sql[sizeof(sql) - 1] = 0;
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, sbuf, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, sbuf, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 3, cbuf, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 4, cbuf, -1, SQLITE_TRANSIENT);
            S.bind_int64(st, 5, limit);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                if (!o) continue;
                cJSON_AddStringToObject(o, "id", Txt(st, 0));
                cJSON_AddStringToObject(o, "case_id", Txt(st, 1));
                cJSON_AddStringToObject(o, "action", Txt(st, 2));
                {
                    const char* pj = Txt(st, 3);
                    cJSON* p = pj[0] ? cJSON_Parse(pj) : NULL;
                    if (p) cJSON_AddItemToObject(o, "payload", p);
                    else cJSON_AddStringToObject(o, "payload", pj);
                }
                cJSON_AddStringToObject(o, "requested_by", Txt(st, 4));
                cJSON_AddStringToObject(o, "status", Txt(st, 5));
                cJSON_AddStringToObject(o, "reviewed_by", Txt(st, 6));
                cJSON_AddStringToObject(o, "review_note", Txt(st, 7));
                cJSON_AddStringToObject(o, "created_at", Txt(st, 8));
                cJSON_AddStringToObject(o, "reviewed_at", Txt(st, 9));
                cJSON_AddItemToArray(arr, o);
                count++;
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    {
        cJSON* out = cJSON_CreateObject();
        cJSON_AddBoolToObject(out, "ok", 1);
        cJSON_AddNumberToObject(out, "count", count);
        cJSON_AddItemToObject(out, "approvals", arr);
        SendJsonTake(cs, 200, out);
    }
}

/* 审批提交/审定/执行：POST /auth/approvals
 *  - 提交（operator/admin）：{action:"create"(或省略), target_action|op, case_id?, payload?}
 *  - 审批（admin）：{action:"review", id, approve:true|false, note?}
 *  - 执行（admin，已批准）：{action:"execute", id} —— 目前接入 system.restore / agent.rollback，
 *    其他动作仅记录审批状态，需管理员按审批内容手动执行 */
static void HandleAuthApprovalsPost(SOCKET cs, const char* body, int blen, int auth_mode, const char* actor, const char* role) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    {
        const char* act = JStr(root, "action");
        int is_review = (act[0] && (_stricmp(act, "review") == 0 || _stricmp(act, "decide") == 0 || _stricmp(act, "approve") == 0 || _stricmp(act, "reject") == 0));
        int is_exec = (act[0] && _stricmp(act, "execute") == 0);
        if (is_review || is_exec) {
            if (!role || strcmp(role, "admin") != 0) {
                cJSON_Delete(root);
                Audit(actor, "RBAC_DENIED", "approvals", is_review ? "review" : "execute", role ? role : "");
                ReplyMsg(cs, 403, "权限不足：仅管理员可审批或执行高风险操作");
                return;
            }
        }
        if (is_review) {
            const char* id = JStr(root, "id");
            char idbuf[96];
            int approve;
            CopyS(idbuf, (int)sizeof(idbuf), id);
            if (!idbuf[0]) { cJSON_Delete(root); ReplyMsg(cs, 400, "缺少审批 id"); return; }
            if (_stricmp(act, "approve") == 0) approve = 1;
            else if (_stricmp(act, "reject") == 0) approve = 0;
            else approve = JBoolVal(root, "approve", -1) >= 0 ? JBoolVal(root, "approve", 0) : 0;
            {
                /* 也接受 decision/status 文本 */
                cJSON* dv = cJSON_GetObjectItemCaseSensitive(root, "decision");
                if (!dv) dv = cJSON_GetObjectItemCaseSensitive(root, "status");
                if (dv && cJSON_IsString(dv) && dv->valuestring) {
                    if (_stricmp(dv->valuestring, "approved") == 0 || _stricmp(dv->valuestring, "approve") == 0 || !strcmp(dv->valuestring, "批准")) approve = 1;
                    else if (_stricmp(dv->valuestring, "rejected") == 0 || _stricmp(dv->valuestring, "reject") == 0 || !strcmp(dv->valuestring, "驳回")) approve = 0;
                }
            }
            {
                char note[512] = "";
                CopyS(note, (int)sizeof(note), JStr(root, "note"));
                cJSON_Delete(root);
                {
                    char* cur = DbScalar("SELECT status FROM approvals WHERE id=?", (const char*[]){ idbuf }, 1);
                    char at[32];
                    NowStr(at, (int)sizeof(at));
                    if (!cur) { ReplyMsg(cs, 404, "审批记录不存在"); return; }
                    if (strcmp(cur, "pending") != 0) {
                        char msg[160];
                        _snprintf(msg, sizeof(msg), "审批记录已处理（当前状态：%s）", cur);
                        msg[sizeof(msg) - 1] = 0;
                        free(cur);
                        ReplyMsg(cs, 400, msg);
                        return;
                    }
                    free(cur);
                    {
                        const char* ps[5] = { approve ? "approved" : "rejected", actor ? actor : "admin", note, at, idbuf };
                        if (!DbRun("UPDATE approvals SET status=?, reviewed_by=?, review_note=?, reviewed_at=? WHERE id=?", ps, 5)) {
                            ReplyMsg(cs, 500, "更新审批失败"); return;
                        }
                    }
                    Audit(actor ? actor : "admin", approve ? "APPROVAL_APPROVED" : "APPROVAL_REJECTED", "approval", idbuf, note);
                    {
                        cJSON* o = cJSON_CreateObject();
                        cJSON_AddBoolToObject(o, "ok", 1);
                        cJSON_AddStringToObject(o, "id", idbuf);
                        cJSON_AddStringToObject(o, "status", approve ? "approved" : "rejected");
                        cJSON_AddStringToObject(o, "reviewed_by", actor ? actor : "admin");
                        cJSON_AddStringToObject(o, "reviewed_at", at);
                        SendJsonTake(cs, 200, o);
                    }
                }
            }
            return;
        }
        if (is_exec) {
            const char* id = JStr(root, "id");
            char idbuf[96];
            CopyS(idbuf, (int)sizeof(idbuf), id);
            cJSON_Delete(root);
            if (!idbuf[0]) { ReplyMsg(cs, 400, "缺少审批 id"); return; }
            {
                cJSON* row = NULL;
                DbLock();
                EnsureTables();
                if (g_db) {
                    sqlite3_stmt* st = NULL;
                    if (S.prepare_v2(g_db, "SELECT action, COALESCE(payload_json,'{}'), COALESCE(status,'') FROM approvals WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
                        S.bind_text(st, 1, idbuf, -1, SQLITE_TRANSIENT);
                        if (S.step(st) == SQLITE_ROW) {
                            row = cJSON_CreateObject();
                            cJSON_AddStringToObject(row, "action", Txt(st, 0));
                            cJSON_AddStringToObject(row, "payload_json", Txt(st, 1));
                            cJSON_AddStringToObject(row, "status", Txt(st, 2));
                        }
                        S.finalize(st);
                    }
                }
                DbUnlock();
                if (!row) { ReplyMsg(cs, 404, "审批记录不存在"); return; }
                {
                    char tbuf2[96] = "";
                    char pjbuf[8192] = "{}";
                    CopyS(tbuf2, (int)sizeof(tbuf2), JStr(row, "action"));
                    CopyS(pjbuf, (int)sizeof(pjbuf), JStr(row, "payload_json"));
                    const char* target = tbuf2;
                    const char* pj = pjbuf;
                    const char* status = JStr(row, "status");
                    if (strcmp(status, "approved") != 0) {
                        cJSON_Delete(row);
                        ReplyMsg(cs, 400, "审批尚未通过，不能执行");
                        return;
                    }
                    if (!strcmp(target, "system.restore")) {
                        cJSON* p = pj[0] ? cJSON_Parse(pj) : cJSON_CreateObject();
                        int http = 200;
                        if (!p || !cJSON_IsObject(p)) { if (p) cJSON_Delete(p); cJSON_Delete(row); ReplyMsg(cs, 400, "审批载荷无效"); return; }
                        cJSON_DeleteItemFromObjectCaseSensitive(p, "confirm");
                        cJSON_AddBoolToObject(p, "confirm", 1);
                        {
                            char* rjs = SystemRestoreJson(p, &http);
                            cJSON_Delete(p);
                            Audit(actor ? actor : "admin", "APPROVAL_EXECUTED", "approval", idbuf, target);
                            if (!rjs) { cJSON_Delete(row); ReplyMsg(cs, 500, "执行恢复失败"); return; }
                            {
                                cJSON* out = cJSON_CreateObject();
                                cJSON* rj = cJSON_Parse(rjs);
                                free(rjs);
                                cJSON_AddBoolToObject(out, "ok", (rj && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(rj, "ok"))) ? 1 : 0);
                                cJSON_AddStringToObject(out, "approval_id", idbuf);
                                cJSON_AddStringToObject(out, "target_action", target);
                                cJSON_AddStringToObject(out, "executed_by", actor ? actor : "admin");
                                if (rj) cJSON_AddItemToObject(out, "result", rj);
                                cJSON_Delete(row);
                                SendJsonTake(cs, 200, out);
                            }
                            return;
                        }
                    }
                    Audit(actor ? actor : "admin", "APPROVAL_EXECUTE_UNSUPPORTED", "approval", idbuf, target);
                    cJSON_Delete(row);
                    {
                        cJSON* o = cJSON_CreateObject();
                        cJSON_AddBoolToObject(o, "ok", 0);
                        cJSON_AddStringToObject(o, "code", "E_APPROVAL_NOT_AUTOMATED");
                        cJSON_AddStringToObject(o, "message", "该审批动作未接入自动执行，请管理员按审批内容手动执行");
                        cJSON_AddStringToObject(o, "approval_id", idbuf);
                        cJSON_AddStringToObject(o, "target_action", target);
                        SendJsonTake(cs, 400, o);
                    }
                    return;
                }
            }
        }
        /* 创建审批（operator/admin；viewer 已在 HandleClient 的写方法规则中拒绝） */
        {
            const char* target = JStr(root, "target_action");
            if (!target[0]) target = JStr(root, "op");
            if (!target[0]) target = JStr(root, "request");
            if (!target[0] && act[0] && _stricmp(act, "create") != 0) target = act;
            char tbuf[96], cid[128] = "", reqby[128] = "";
            CopyS(tbuf, (int)sizeof(tbuf), target);
            CopyS(cid, (int)sizeof(cid), JStr(root, "case_id"));
            if (auth_mode == 2) CopyS(reqby, (int)sizeof(reqby), actor ? actor : "");
            else {
                CopyS(reqby, (int)sizeof(reqby), JStr(root, "requested_by"));
                if (!reqby[0]) CopyS(reqby, (int)sizeof(reqby), actor ? actor : "admin");
            }
            if (!tbuf[0]) { cJSON_Delete(root); ReplyMsg(cs, 400, "缺少 target_action（高风险动作名）"); return; }
            {
                char pj[8192] = "{}";
                cJSON* pv = cJSON_GetObjectItemCaseSensitive(root, "payload");
                if (pv) {
                    char* pp = cJSON_PrintUnformatted(pv);
                    if (pp) { CopyS(pj, (int)sizeof(pj), pp); free(pp); }
                }
                cJSON_Delete(root);
                {
                    char id[64], at[32];
                    NewId("appr", id, (int)sizeof(id));
                    NowStr(at, (int)sizeof(at));
                    if (!DbRun("INSERT INTO approvals(id,case_id,action,payload_json,requested_by,status,created_at) VALUES(?,?,?,?,?,'pending',?)",
                               (const char*[]){ id, cid, tbuf, pj, reqby, at }, 6)) {
                        ReplyMsg(cs, 500, "创建审批失败"); return;
                    }
                    Audit(reqby, "APPROVAL_CREATED", "approval", id, tbuf);
                    {
                        cJSON* o = cJSON_CreateObject();
                        cJSON_AddBoolToObject(o, "ok", 1);
                        cJSON_AddStringToObject(o, "id", id);
                        cJSON_AddStringToObject(o, "case_id", cid);
                        cJSON_AddStringToObject(o, "action", tbuf);
                        cJSON_AddStringToObject(o, "requested_by", reqby);
                        cJSON_AddStringToObject(o, "status", "pending");
                        cJSON_AddStringToObject(o, "created_at", at);
                        SendJsonTake(cs, 200, o);
                    }
                }
            }
        }
    }
}

/* 事件流增量输出缓冲拼接 */
static int StreamAppend(char** buf, size_t* len, size_t* cap, const char* s) {
    size_t n = s ? strlen(s) : 0;
    if (n == 0) return 1;
    if (*len + n + 1 > *cap) {
        size_t nc = *cap ? *cap * 2 : 8192;
        while (nc < *len + n + 1) nc *= 2;
        {
            char* nb = (char*)realloc(*buf, nc);
            if (!nb) return 0;
            *buf = nb;
            *cap = nc;
        }
    }
    memcpy(*buf + *len, s, n);
    *len += n;
    (*buf)[*len] = 0;
    return 1;
}

static volatile LONG g_stream_conns = 0;
#define AGENT_STREAM_MAX_CONNS 8

/* GET /agent/events/stream?since=&limit=&wait_ms=&format=jsonl|sse
 * 基于 event_stream 位点的增量推送（JSON 行或 SSE），支持短时长轮询等待；
 * 连接结束即回收，并发连接上限 8，读锁内只读取与拼装，不持锁发送。 */
static void HandleAgentEventsStream(SOCKET cs, const char* query) {
    char sbuf[64] = {0}, lbuf[32] = {0}, wbuf[32] = {0}, fbuf[16] = {0};
    long long since = 0, last = 0;
    int limit = 100, wait_ms = 0, sse = 0, sent = 0;
    int got_since = 0;
    if (QueryGet(query, "since", sbuf, (int)sizeof(sbuf)) && sbuf[0]) got_since = 1;
    if (!got_since && QueryGet(query, "offset", sbuf, (int)sizeof(sbuf)) && sbuf[0]) got_since = 1;
    if (got_since) {
        char* endp = NULL;
        long long v = _strtoi64(sbuf, &endp, 10);
        if (!endp || endp == sbuf || *endp || v < 0) {
            ReplyMsg(cs, 400, "since/offset 参数无效");
            return;
        }
        since = v;
    }
    if (QueryGet(query, "limit", lbuf, (int)sizeof(lbuf)) && lbuf[0]) {
        int v = atoi(lbuf);
        if (v > 0) limit = v;
    }
    if (limit > 500) limit = 500;
    if (QueryGet(query, "wait_ms", wbuf, (int)sizeof(wbuf)) && wbuf[0]) {
        int v = atoi(wbuf);
        if (v > 0) wait_ms = v;
    }
    if (wait_ms > 15000) wait_ms = 15000;
    if (QueryGet(query, "format", fbuf, (int)sizeof(fbuf)) && fbuf[0] && _stricmp(fbuf, "sse") == 0) sse = 1;

    if (InterlockedIncrement(&g_stream_conns) > AGENT_STREAM_MAX_CONNS) {
        InterlockedDecrement(&g_stream_conns);
        ReplyMsg(cs, 503, "事件流并发连接已达上限");
        return;
    }
    {
        char hdr[768];
        int hn = _snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: %s\r\n"
            "Cache-Control: no-cache\r\n"
            "Access-Control-Allow-Origin: https://app.local\r\n"
            "Access-Control-Allow-Methods: GET,POST,OPTIONS\r\n"
            "Access-Control-Allow-Headers: Content-Type, X-Sync-Token, X-Auth-Token, X-Xz-Timestamp, X-Xz-Signature\r\n"
            "Connection: close\r\n\r\n",
            sse ? "text/event-stream; charset=utf-8" : "application/x-ndjson; charset=utf-8");
        if (hn < 0) hn = (int)sizeof(hdr) - 1;
        if (hn > (int)sizeof(hdr) - 1) hn = (int)sizeof(hdr) - 1;
        if (!SendAll(cs, hdr, hn)) {
            InterlockedDecrement(&g_stream_conns);
            return;
        }
    }
    last = since;
    {
        ULONGLONG deadline = GetTickCount64() + (ULONGLONG)wait_ms;
        while (!g_stop) {
            int got = 0;
            char* chunk = NULL;
            size_t clen = 0, ccap = 0;
            DbLock();
            if (g_db) {
                sqlite3_stmt* st = NULL;
                int remaining = limit - sent;
                EnsureTables();
                if (remaining > 0 &&
                    S.prepare_v2(g_db, "SELECT seq,type,payload,created_at FROM event_stream WHERE seq>? "
                                       "ORDER BY seq ASC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
                    S.bind_int64(st, 1, last);
                    S.bind_int64(st, 2, remaining);
                    while (S.step(st) == SQLITE_ROW) {
                        int seq = S.column_int(st, 0);
                        const char* type = Txt(st, 1);
                        const char* payload = Txt(st, 2);
                        const char* at = Txt(st, 3);
                        cJSON* ev = cJSON_CreateObject();
                        if (!ev) continue;
                        cJSON_AddNumberToObject(ev, "seq", seq);
                        cJSON_AddStringToObject(ev, "type", type);
                        {
                            cJSON* pj = payload[0] ? cJSON_Parse(payload) : NULL;
                            if (pj) cJSON_AddItemToObject(ev, "payload", pj);
                            else cJSON_AddStringToObject(ev, "payload", payload);
                        }
                        cJSON_AddStringToObject(ev, "created_at", at);
                        {
                            char* j = cJSON_PrintUnformatted(ev);
                            if (j) {
                                if (sse) {
                                    char pre[128];
                                    _snprintf(pre, sizeof(pre), "id: %d\nevent: message\ndata: ", seq);
                                    pre[sizeof(pre) - 1] = 0;
                                    StreamAppend(&chunk, &clen, &ccap, pre);
                                    StreamAppend(&chunk, &clen, &ccap, j);
                                    StreamAppend(&chunk, &clen, &ccap, "\n\n");
                                } else {
                                    StreamAppend(&chunk, &clen, &ccap, j);
                                    StreamAppend(&chunk, &clen, &ccap, "\n");
                                }
                                free(j);
                            }
                        }
                        cJSON_Delete(ev);
                        last = seq;
                        sent++;
                        got++;
                        if (sent >= limit) break;
                    }
                    S.finalize(st);
                }
            }
            DbUnlock();
            if (chunk) {
                int sendOk = 1;
                if (clen > 0 && !SendAll(cs, chunk, (int)clen)) sendOk = 0;
                free(chunk);
                if (!sendOk) break;
            }
            if (got > 0) break;
            if (sent >= limit) break;
            if (GetTickCount64() >= deadline) break;
            Sleep(80);
        }
    }
    if (!g_stop) {
        char endbuf[256];
        if (sse)
            _snprintf(endbuf, sizeof(endbuf), "event: end\ndata: {\"type\":\"end\",\"last_seq\":%lld}\n\n", last);
        else
            _snprintf(endbuf, sizeof(endbuf), "{\"type\":\"end\",\"last_seq\":%lld}\n", last);
        endbuf[sizeof(endbuf) - 1] = 0;
        SendAll(cs, endbuf, (int)strlen(endbuf));
    }
    InterlockedDecrement(&g_stream_conns);
}

/* ---- GET /capabilities：能力目录（令牌校验沿用全局） ---- */
static void HandleCapabilities(SOCKET cs) {
    char* js = IntentCapabilitiesJson();
    if (!js) { ReplyMsg(cs, 500, "能力目录生成失败"); return; }
    {
        cJSON* root = cJSON_Parse(js);
        if (root) {
            cJSON* h = cJSON_CreateObject();
            cJSON* eps = cJSON_CreateArray();
            cJSON* acts = cJSON_CreateArray();
            static const char* epList[] = {
                "GET/POST /agent/todos", "GET /agent/usage", "GET/POST /agent/budgets",
                "GET/POST /config/ai", "GET /agent/events/stream", "POST /agent/run/resume",
                "POST /system/token/rotate", "GET/POST /system/hmac"
            };
            static const char* actList[] = {
                "agent.todos", "agent.todos.save", "agent.todos.update", "agent.todos.delete",
                "agent.usage", "agent.budgets", "agent.budgets.save", "agent.run.resume",
                "system.token.rotate", "system.hmac"
            };
            for (int i = 0; i < (int)(sizeof(epList) / sizeof(epList[0])); i++)
                cJSON_AddItemToArray(eps, cJSON_CreateString(epList[i]));
            for (int i = 0; i < (int)(sizeof(actList) / sizeof(actList[0])); i++)
                cJSON_AddItemToArray(acts, cJSON_CreateString(actList[i]));
            cJSON_AddItemToObject(h, "endpoints", eps);
            cJSON_AddItemToObject(h, "actions", acts);
            cJSON_AddItemToObject(root, "harness", h);
            {
                cJSON* care = cJSON_CreateObject();
                cJSON* ceps = cJSON_CreateArray();
                cJSON* cacts = cJSON_CreateArray();
                static const char* careEpList[] = {
                    "GET/POST /agent/memory", "POST /agent/reflect", "GET /agent/reflections",
                    "POST /agent/guard/check", "GET/POST /agent/guard/rules",
                    "GET /case/wenjian-timeline"
                };
                static const char* careActList[] = {
                    "agent.memory", "agent.memory.save", "agent.memory.update", "agent.memory.delete",
                    "agent.reflect", "agent.reflections", "agent.guard.check",
                    "agent.guard.rules", "agent.guard.rules.save", "wenjian.timeline"
                };
                for (int i = 0; i < (int)(sizeof(careEpList) / sizeof(careEpList[0])); i++)
                    cJSON_AddItemToArray(ceps, cJSON_CreateString(careEpList[i]));
                for (int i = 0; i < (int)(sizeof(careActList) / sizeof(careActList[0])); i++)
                    cJSON_AddItemToArray(cacts, cJSON_CreateString(careActList[i]));
                cJSON_AddItemToObject(care, "endpoints", ceps);
                cJSON_AddItemToObject(care, "actions", cacts);
                cJSON_AddBoolToObject(care, "fts5", CareMemFtsAvailable() ? 1 : 0);
                cJSON_AddItemToObject(root, "care", care);
            }
            free(js);
            SendJsonTake(cs, 200, root);
            return;
        }
    }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

/* ---- POST /intent/resolve：LLM 语义意图解析（主）+ 本地规则 fallback ---- */
static void HandleIntentResolve(SOCKET cs, const char* body, int blen, const char* rlKey) {
    int status = 200;
    char* js = IntentResolveBody(body, blen, "api", rlKey, &status);
    if (!js) { ReplyMsg(cs, 500, "意图解析失败"); return; }
    SendHttp(cs, status, "application/json; charset=utf-8", js);
    free(js);
}

/* ---- 闻简态势与主动推送路由 ---------------------------------------------- */
static void HandlePresenceUpdate(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    int http = 200;
    char* js;
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    js = PresenceUpdateJson(root, &http);
    cJSON_Delete(root);
    if (!js) { ReplyMsg(cs, 500, "态势更新失败"); return; }
    SendHttp(cs, http, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleDevicesPresence(SOCKET cs) {
    char* js = PresenceDevicesJson();
    if (!js) { ReplyMsg(cs, 500, "读取设备态势失败"); return; }
    SendHttp(cs, 200, "application/json; charset=utf-8", js);
    free(js);
}

static void HandlePresencePushPull(SOCKET cs, const char* query) {
    char dbuf[256] = {0}, sbuf[128] = {0};
    int http = 200;
    char* js;
    QueryGet(query, "device_id", dbuf, (int)sizeof(dbuf));
    QueryGet(query, "since", sbuf, (int)sizeof(sbuf));
    js = PresencePullJson(dbuf, sbuf, &http);
    if (!js) { ReplyMsg(cs, 500, "读取推送失败"); return; }
    SendHttp(cs, http, "application/json; charset=utf-8", js);
    free(js);
}

static void HandlePresencePushAck(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    int http = 200;
    char* js;
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    js = PresenceAckJson(root, 1, &http);
    cJSON_Delete(root);
    if (!js) { ReplyMsg(cs, 500, "确认失败"); return; }
    SendHttp(cs, http, "application/json; charset=utf-8", js);
    free(js);
}

static void HandlePresencePushes(SOCKET cs, const char* query) {
    char dbuf[256] = {0}, cbuf[256] = {0}, sbuf[64] = {0}, kbuf[64] = {0}, lbuf[32] = {0};
    int limit = 100, http = 200;
    char* js;
    QueryGet(query, "device_id", dbuf, (int)sizeof(dbuf));
    QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf));
    QueryGet(query, "status", sbuf, (int)sizeof(sbuf));
    QueryGet(query, "kind", kbuf, (int)sizeof(kbuf));
    if (QueryGet(query, "limit", lbuf, (int)sizeof(lbuf)) && lbuf[0]) {
        int v = atoi(lbuf);
        if (v > 0) limit = v;
    }
    js = PresencePushesJson(dbuf, cbuf, sbuf, kbuf, limit, &http);
    if (!js) { ReplyMsg(cs, 500, "读取推送列表失败"); return; }
    SendHttp(cs, http, "application/json; charset=utf-8", js);
    free(js);
}

static void HandlePushSend(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    int http = 200;
    char* js;
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    js = PresencePushSendJson(root, &http);
    cJSON_Delete(root);
    if (!js) { ReplyMsg(cs, 500, "发送推送失败"); return; }
    SendHttp(cs, http, "application/json; charset=utf-8", js);
    free(js);
}

/* ---- 闻简全步骤接收 / 智能关联 / 汇总路由 -------------------------------- */
static void HandleWenjianStepsPost(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    int http = 200;
    char* js;
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    js = WenjianStepsPostJson(root, &http);
    cJSON_Delete(root);
    if (!js) { ReplyMsg(cs, 500, "步骤写入失败"); return; }
    SendHttp(cs, http, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleWenjianStepsGet(SOCKET cs, const char* query) {
    char cbuf[256] = {0}, dbuf[256] = {0}, fbuf[128] = {0}, lbuf[32] = {0}, ubuf[16] = {0};
    int limit = 100, unassigned = 0, http = 200;
    char* js;
    QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf));
    QueryGet(query, "device_id", dbuf, (int)sizeof(dbuf));
    QueryGet(query, "feature", fbuf, (int)sizeof(fbuf));
    if (QueryGet(query, "limit", lbuf, (int)sizeof(lbuf)) && lbuf[0]) {
        int v = atoi(lbuf);
        if (v > 0) limit = v;
    }
    if (QueryGet(query, "unassigned", ubuf, (int)sizeof(ubuf)) && ubuf[0] &&
        strcmp(ubuf, "0") != 0 && _stricmp(ubuf, "false") != 0) unassigned = 1;
    js = WenjianStepsListJson(cbuf, dbuf, fbuf, limit, unassigned, &http);
    if (!js) { ReplyMsg(cs, 500, "步骤查询失败"); return; }
    SendHttp(cs, http, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleWenjianSummary(SOCKET cs, const char* query) {
    char cbuf[256] = {0}, lbuf[32] = {0};
    int limit = 20, http = 200;
    char* js;
    QueryGet(query, "case_id", cbuf, (int)sizeof(cbuf));
    if (QueryGet(query, "limit", lbuf, (int)sizeof(lbuf)) && lbuf[0]) {
        int v = atoi(lbuf);
        if (v > 0) limit = v;
    }
    js = WenjianSummaryJson(cbuf, limit, &http);
    if (!js) { ReplyMsg(cs, 500, "步骤汇总失败"); return; }
    SendHttp(cs, http, "application/json; charset=utf-8", js);
    free(js);
}

static void HandleWenjianStepsLink(SOCKET cs, const char* body, int blen) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)blen);
    int http = 200;
    char* js;
    if (!root) { ReplyMsg(cs, 400, "请求体不是有效 JSON"); return; }
    js = WenjianStepsLinkJson(root, &http);
    cJSON_Delete(root);
    if (!js) { ReplyMsg(cs, 500, "步骤关联失败"); return; }
    SendHttp(cs, http, "application/json; charset=utf-8", js);
    free(js);
}

/* Origin/Host 防护拒绝：HTTP 403 + 统一 JSON 错误码（保留 CORS 头由 SendHttp 负责） */
static void SendOriginForbidden(SOCKET cs) {
    SendHttp(cs, 403, "application/json; charset=utf-8",
             "{\"ok\":false,\"code\":\"E_ORIGIN_FORBIDDEN\",\"message\":\"请求来源不被允许\"}");
}

static void HandleClient(SOCKET cs) {
    DWORD tmo = AGENT_RECV_TIMEOUT_MS;
    setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tmo, sizeof(tmo));
    setsockopt(cs, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tmo, sizeof(tmo));

    Conn c;
    if (!ConnInit(&c, cs)) {
        ReplyMsg(cs, 500, "内存不足");
        return;
    }

    int head_end = 0;
    int hr = ReadHeaders(&c, &head_end);
    if (hr == -1) {
        ReplyMsg(cs, 431, "请求头过大");
        ConnFree(&c);
        return;
    }
    if (hr == 0) {
        if (c.timed_out && c.len > 0) ReplyMsg(cs, 408, "请求头读取超时");
        else if (c.len > 0) ReplyMsg(cs, 400, "请求不完整或读取超时");
        ConnFree(&c);
        return;
    }

    char method[16] = {0};
    char path[2048] = {0};
    if (!GetRequestLine(c.buf, head_end, method, (int)sizeof(method), path, (int)sizeof(path))) {
        ReplyMsg(cs, 400, "请求行无效");
        ConnFree(&c);
        return;
    }

    /* 分离查询串 */
    char* query = "";
    {
        char* qmark = strchr(path, '?');
        if (qmark) {
            *qmark = 0;
            query = qmark + 1;
        }
    }

    /* Origin / Host 防护：校验 Host 与 Origin，拒绝跨站/ DNS rebinding 请求 */
    {
        char h_host[256] = {0}, h_orig[256] = {0}, h_cookie[512] = {0};
        GetHeader(c.buf, head_end, "Host", h_host, (int)sizeof(h_host));
        GetHeader(c.buf, head_end, "Origin", h_orig, (int)sizeof(h_orig));
        GetHeader(c.buf, head_end, "Cookie", h_cookie, (int)sizeof(h_cookie));
        if (OriginGuardCheck(method, path, h_host, h_orig, h_cookie) != 0) {
            SendOriginForbidden(cs);
            ConnFree(&c);
            return;
        }
    }

    /* CORS 预检：OPTIONS 直接回 204 空体（SendHttp 已附带 CORS 头），
     * 不校验路由/令牌/请求体，兼容任意路径的预检请求。 */
    if (strcmp(method, "OPTIONS") == 0) {
        SendHttp(cs, 204, "text/plain; charset=utf-8", "");
        ConnFree(&c);
        return;
    }

    int route = RouteOf(path);
    if (route == R_UNKNOWN) {
        ReplyMsg(cs, 404, "接口不存在");
        ConnFree(&c);
        return;
    }
    {
        int is_post = RouteIsPost(route);
        int method_ok;
        if (route == R_DEVICE || route == R_EQUIP || route == R_WENJIAN_STEPS || route == R_AGENT_TODOS || route == R_AGENT_BUDGETS ||
            route == R_SYSTEM_HMAC || route == R_CONFIG_AI || route == R_AUTH_APPROVALS ||
            route == R_AGENT_MEMORY || route == R_AGENT_GUARD_RULES ||
            route == R_ASSIST_CONTEXT || route == R_ASSIST_PLAN || route == R_ASSIST_PLANS ||
            route == R_ASSIST_ACTIONS || route == R_ASSIST_SESSIONS || route == R_ASSIST_SUGGEST ||
            route == R_ASSIST_SUGGEST_STATS) {
            /* 同时支持 POST 与 GET 的双方法接口 */
            is_post = (strcmp(method, "POST") == 0);
            method_ok = (is_post || strcmp(method, "GET") == 0);
        } else {
            method_ok = is_post ? (strcmp(method, "POST") == 0)
                                : (strcmp(method, "GET") == 0);
        }
        if (!method_ok) {
            ReplyMsg(cs, 405, "方法不允许");
            ConnFree(&c);
            return;
        }
    }

    /* 令牌校验：除 /ping 外所有接口（含本机回环）一律要求正确 X-Sync-Token；
     * 兼容新增的 X-Auth-Token 会话令牌（/auth/login 返回，按用户角色执行 RBAC）。
     * auth_mode: 0=无（仅 /ping）、1=X-Sync-Token 服务令牌（保持旧行为，全权限）、2=会话令牌（按角色） */
    int cfg_sensitive = 0;
    int auth_mode = 0;
    char sess_account[128] = "";
    char sess_role[16] = "admin";
    char active_auth_token[256] = "";
    char intent_rl_key[96] = "";
    char peer_key_base[64] = "ip";
    {
        char ip[64] = "ip";
        struct sockaddr_storage ss;
        int slen = (int)sizeof(ss);
        if (getpeername(cs, (struct sockaddr*)&ss, &slen) == 0 && ss.ss_family == AF_INET) {
            struct sockaddr_in* s4 = (struct sockaddr_in*)&ss;
            if (!inet_ntop(AF_INET, &s4->sin_addr, ip, (socklen_t)sizeof(ip)))
                snprintf(ip, sizeof(ip), "ip");
        }
        _snprintf(peer_key_base, sizeof(peer_key_base), "%s", ip);
        peer_key_base[sizeof(peer_key_base) - 1] = 0;
    }
    if (route != R_PING) {
        char token[256] = {0};
        int loopback = PeerIsLoopback(cs);
        GetHeader(c.buf, head_end, "X-Sync-Token", token, (int)sizeof(token));
        if (!g_db) {
            ReplyMsg(cs, 500, "数据库未就绪");
            ConnFree(&c);
            return;
        }
        if (token[0] && SyncTokenCheck(token, loopback)) {
            auth_mode = 1;
        } else {
            char atok[256] = {0};
            GetHeader(c.buf, head_end, "X-Auth-Token", atok, (int)sizeof(atok));
            if (!atok[0]) {
                char abuf[320] = {0};
                if (GetHeader(c.buf, head_end, "Authorization", abuf, (int)sizeof(abuf)) &&
                    _strnicmp(abuf, "Bearer ", 7) == 0) {
                    _snprintf(atok, sizeof(atok), "%s", abuf + 7);
                    atok[sizeof(atok) - 1] = 0;
                }
            }
            if (atok[0] && AuthSessionCheck(atok, sess_account, (int)sizeof(sess_account),
                                            sess_role, (int)sizeof(sess_role))) {
                auth_mode = 2;
                CopyS(active_auth_token, (int)sizeof(active_auth_token), atok);
            } else if (!token[0] && !atok[0]) {
                /* 缺少 X-Sync-Token 且无会话令牌：明确提示可操作的配置指引；
                 * 不计入失败限流，避免正常客户端未配置令牌被锁成 429。 */
                ReplyMsgEx(cs, 401,
                    "缺少同步令牌 X-Sync-Token：请在闻简“设置→同步与令牌”填写犀照桌面端令牌（桌面犀照「设置」可查看）",
                    "E_TOKEN_REQUIRED", 0);
                ConnFree(&c);
                return;
            } else {
                /* 敏感接口失败限流：同来源连续认证失败 5 次后固定窗口内返回 429；
                 * 令牌存在但错误（含错误的会话令牌）才计数，保留防爆破能力。 */
                char fk[128];
                _snprintf(fk, sizeof(fk), "tok:%s", peer_key_base);
                fk[sizeof(fk) - 1] = 0;
                if (!HarnessFailLimitCheck(fk)) {
                    int ra = HarnessFailLimitRetryAfter(fk);
                    if (ra < 1) ra = 1;
                    char lm[160];
                    _snprintf(lm, sizeof(lm), "认证失败次数过多，请 %d 秒后重试", ra);
                    lm[sizeof(lm) - 1] = 0;
                    ReplyMsgEx(cs, 429, lm, "E_AUTH_RATE_LIMITED", ra);
                } else {
                    HarnessFailLimitRecordFailure(fk);
                    if (token[0]) {
                        ReplyMsgEx(cs, 401,
                            "同步令牌校验失败：请核对 设置→同步与令牌 中的 X-Sync-Token（与桌面犀照「设置」一致）",
                            "E_TOKEN_INVALID", 0);
                    } else {
                        ReplyMsgEx(cs, 401, "会话令牌校验失败", "E_SESSION_INVALID", 0);
                    }
                }
                ConnFree(&c);
                return;
            }
        }
        {
            char fk[128];
            _snprintf(fk, sizeof(fk), "tok:%s", peer_key_base);
            fk[sizeof(fk) - 1] = 0;
            HarnessFailLimitReset(fk);
        }
        /* 意图解析频率限制键：同 token/IP 哈希（不保存明文令牌） */
        {
            char canon[384];
            snprintf(canon, sizeof(canon), "%s|%s", peer_key_base,
                     auth_mode == 2 ? sess_account : token);
            Sha256Hex(canon, intent_rl_key);
        }
        if (route == R_CONFIG_AI) {
            /* /config/ai 明文仅限非浏览器客户端（无 Origin 头，如鸿蒙 App）且携带有效令牌；
             * 桌面 WebView 浏览器请求即使带令牌也只返回掩码，不返回明文密钥。 */
            char h_orig[256] = {0};
            GetHeader(c.buf, head_end, "Origin", h_orig, (int)sizeof(h_orig));
            cfg_sensitive = h_orig[0] ? 0 : 1;
        }
    }

    /* POST 读取请求体（要求 Content-Length，体积不超过 32MB） */
    char* body = NULL;
    int blen = 0;
    if (strcmp(method, "POST") == 0) {
        char clbuf[64] = {0};
        if (!GetHeader(c.buf, head_end, "Content-Length", clbuf, (int)sizeof(clbuf))) {
            ReplyMsg(cs, 411, "缺少 Content-Length");
            ConnFree(&c);
            return;
        }
        {
            char* endp = NULL;
            long long cl = _strtoi64(clbuf, &endp, 10);
            if (!endp || endp == clbuf || cl < 0 || *endp) {
                ReplyMsg(cs, 400, "Content-Length 无效");
                ConnFree(&c);
                return;
            }
            if (cl > (long long)AGENT_MAX_BODY) {
                ReplyMsg(cs, 413, "请求体超过 32MB 限制");
                ConnFree(&c);
                return;
            }
            /* 兼容 Expect: 100-continue */
            {
                char expect[64] = {0};
                if (GetHeader(c.buf, head_end, "Expect", expect, (int)sizeof(expect)) &&
                    _stricmp(expect, "100-continue") == 0) {
                    SendAll(cs, "HTTP/1.1 100 Continue\r\n\r\n", 25);
                }
            }
            {
                /* 大文件分块上传路由放宽总时长到 120s；其余 20s；统一 30s 无进展断开 */
                int bodyMs = (route == R_SCENE_MODEL_UPLOAD || route == R_SCENE_MODEL_CHUNK ||
                              route == R_CAPTURE_SAVE)
                             ? ND_BODY_UPLOAD_TOTAL_MS : ND_BODY_TOTAL_MS;
                if (!ReadBodyLen(&c, (int)cl, &body, bodyMs, ND_BODY_IDLE_MS)) {
                    ReplyMsg(cs, c.timed_out ? 408 : 400, c.timed_out ? "请求体读取超时" : "读取请求体失败");
                    ConnFree(&c);
                    return;
                }
            }
            blen = (int)cl;
        }
    }

    /* 可选 HMAC 请求签名校验（仅 POST 写接口；未配置密钥时禁用，不持锁跨网络调用） */
    if (strcmp(method, "POST") == 0 && HarnessHmacEnabled() != 0) {
        char ts[64] = {0}, sig[160] = {0}, reason[80] = {0};
        char pq[2400];
        GetHeader(c.buf, head_end, "X-Xz-Timestamp", ts, (int)sizeof(ts));
        GetHeader(c.buf, head_end, "X-Xz-Signature", sig, (int)sizeof(sig));
        if (query && query[0]) _snprintf(pq, sizeof(pq), "%s?%s", path, query);
        else _snprintf(pq, sizeof(pq), "%s", path);
        pq[sizeof(pq) - 1] = 0;
        if (!HarnessHmacVerify(method, pq, ts, sig, body ? body : "", blen, 0, reason, (int)sizeof(reason))) {
            char fk[128], msg[200];
            _snprintf(fk, sizeof(fk), "hmac:%s", peer_key_base);
            fk[sizeof(fk) - 1] = 0;
            if (!HarnessFailLimitCheck(fk)) {
                int ra = HarnessFailLimitRetryAfter(fk);
                if (ra < 1) ra = 1;
                _snprintf(msg, sizeof(msg), "签名失败次数过多，请 %d 秒后重试", ra);
                msg[sizeof(msg) - 1] = 0;
                ReplyMsgEx(cs, 429, msg, "E_HMAC_RATE_LIMITED", ra);
            } else {
                HarnessFailLimitRecordFailure(fk);
                _snprintf(msg, sizeof(msg), "HMAC 签名校验失败（%s）", reason[0] ? reason : "invalid");
                msg[sizeof(msg) - 1] = 0;
                ReplyMsg(cs, 401, msg);
            }
            ConnFree(&c);
            return;
        }
        {
            char fk[128];
            _snprintf(fk, sizeof(fk), "hmac:%s", peer_key_base);
            fk[sizeof(fk) - 1] = 0;
            HarnessFailLimitReset(fk);
        }
    }

    /* RBAC 角色鉴权（仅 X-Auth-Token 会话模式；X-Sync-Token 服务令牌保持旧行为不受限）
     *  - viewer 只读：拒绝写方法 POST/PUT/DELETE（登录/登出/改自己密码除外）与用户管理
     *  - operator 禁止系统级管理接口（token/hmac/restore/backup/audit repair/rollback/用户管理）
     *  - admin 全部允许 */
    if (auth_mode == 2) {
        int is_admin = (strcmp(sess_role, "admin") == 0);
        int is_viewer = (strcmp(sess_role, "viewer") == 0);
        int is_write = (strcmp(method, "POST") == 0 || strcmp(method, "PUT") == 0 || strcmp(method, "DELETE") == 0);
        int deny = 0;
        const char* deny_msg = "权限不足";
        if (is_viewer) {
            /* /host/action 由 xz_host.c 按动作细化只读策略（感知/查询允许，写操作返回 E_READONLY）；
             * /testimony/verify 为只读核验（不写 DB），POST 仅为承载 JSON 请求体，所有已登录角色可用 */
            if (is_write && route != R_AUTH_PASSWORD && route != R_AUTH_LOGIN && route != R_AUTH_LOGOUT &&
                route != R_HOST_ACTION && route != R_TESTIMONY && route != R_NLU_PARSE && route != R_MULTIMODAL && route != R_CLUES_LIST && route != R_INTERVIEW_OUTLINE && route != R_SEARCH_SMART && route != R_ASK_CASE && route != R_AUDIT_PILOT && route != R_DOCGEN_DRAFT && route != R_TIMELINE_BUILD && route != R_CUSTODY_AUDIT && route != R_QTREE_BUILD && route != R_FILE_ROUTE && route != R_PATTERN_LINK && route != R_ACTION_SUGGEST && route != R_SPACETIME_CHECK && route != R_DEADLINE_WATCH && route != R_BRIEF_GENERATE && route != R_SWARM_DEBATE && route != R_INTERROG_GUARD && route != R_TESTIMONY_CONTRADICT && route != R_EVIDENCE_GAPS && route != R_EDATA_ANALYZE && route != R_CROSSCAM_LINK && route != R_GRAPH_REASON && route != R_MOCKTRIAL_RUN && route != R_SIGN_LANG && route != R_SYNC_CONFLICTS && route != R_CASEFILE_BUILD && route != R_CASEFILE_AUDIT && route != R_PROACTIVE_SCAN && route != R_RECON_QA && route != R_MEM_SEARCH && route != R_AUTOPILOT_PLAN && route != R_DOC_CHECK) {
                deny = 1;
                deny_msg = "权限不足：只读账号（viewer）不允许写操作";
            } else if (route == R_AUTH_USERS || route == R_AUTH_USERS_SAVE || route == R_AUTH_USERS_DELETE) {
                deny = 1;
                deny_msg = "权限不足：仅管理员可管理用户";
            }
        }
        if (!deny && !is_admin) {
            if (RouteAdminOnly(route) || (route == R_SYSTEM_HMAC && strcmp(method, "POST") == 0)) {
                deny = 1;
                deny_msg = "权限不足：仅管理员可访问系统管理接口";
            }
        }
        if (deny) {
            char detail[128];
            _snprintf(detail, sizeof(detail), "%s %s", method, path);
            detail[sizeof(detail) - 1] = 0;
            Audit(sess_account, "RBAC_DENIED", "api", path, detail);
            {
                cJSON* o = cJSON_CreateObject();
                cJSON_AddBoolToObject(o, "ok", 0);
                cJSON_AddStringToObject(o, "code", "E_RBAC_FORBIDDEN");
                cJSON_AddStringToObject(o, "message", deny_msg);
                cJSON_AddStringToObject(o, "role", sess_role);
                SendJsonTake(cs, 403, o);
            }
            ConnFree(&c);
            return;
        }
    }

    switch (route) {
    case R_PING:
        SendHttp(cs, 200, "text/plain; charset=utf-8", "xizhao-agent ok");
        break;
    case R_CHAT:
        HandleChat(cs, body, blen);
        break;
    case R_CAPABILITIES:
        HandleCapabilities(cs);
        break;
    case R_INTENT_RESOLVE:
        HandleIntentResolve(cs, body, blen, intent_rl_key);
        break;
    case R_EVENTS:
        HandleGetEvents(cs, query);
        break;
    case R_SCENE_ANN:
        HandleSceneAnnotation(cs, body, blen);
        break;
    case R_SCENE_ANN_UPDATE:
        HandleSceneAnnotationUpdate(cs, body, blen);
        break;
    case R_SCENE_ANNS:
        HandleSceneAnnotations(cs, query);
        break;
    case R_SCENE_FP_SAVE:
        HandleSceneFloorplanSave(cs, body, blen);
        break;
    case R_SCENE_FP_LIST:
        HandleSceneFloorplans(cs, query);
        break;
    case R_SCENE_FP_GET:
        HandleSceneFloorplanGet(cs, query);
        break;
    case R_SCENE_FP_DEL:
        HandleSceneFloorplanDelete(cs, body, blen);
        break;
    case R_SCENE_MATCH_SAVE:
        HandleSceneMatchSave(cs, body, blen);
        break;
    case R_SCENE_MATCH_LIST:
        HandleSceneMatches(cs, query);
        break;
    case R_UI_EMIT:
        HandleUiEmit(cs, body, blen);
        break;
    case R_UI_PENDING:
        HandleUiPending(cs, query);
        break;
    case R_UI_ACK:
        HandleUiAck(cs, body, blen);
        break;
    case R_ASSIST_CTX:
        HandleAssistContext(cs, body, blen);
        break;
    case R_CASES:
        HandleCases(cs, query);
        break;
    case R_OVERVIEW:
        HandleCaseOverview(cs, query);
        break;
    case R_VISION:
        HandleVisionAnalyze(cs, body, blen);
        break;
    case R_DEVICE:
        HandleDeviceHttp(cs, path, body, blen);
        break;
    case R_EQUIP:
        HandleEquipHttp(cs, path, body, blen, query);
        break;
    case R_FACE:
        HandleFaceAnalyze(cs, body, blen);
        break;
    case R_VOICE_ASR:
        HandleVoiceAsr(cs, body, blen);
        break;
    case R_VOICE_TTS:
        HandleVoiceTts(cs, body, blen);
        break;
    case R_VOICE_TURN:
        HandleVoiceTurn(cs, body, blen);
        break;
    case R_ORCH:
        HandleOrchestrate(cs, body, blen);
        break;
    case R_TICK:
        HandleTick(cs, query);
        break;
    case R_EVID_ITEM:
        HandleEvidenceItem(cs, body, blen);
        break;
    case R_EVID_ITEMS:
        HandleEvidenceItems(cs, query);
        break;
    case R_EVID_DETAIL:
        HandleEvidenceDetail(cs, query);
        break;
    case R_SCENE_MODELS:
        HandleSceneModels(cs, query);
        break;
    case R_SCENE_MODEL_UPLOAD:
        HandleSceneModelUpload(cs, body, blen);
        break;
    case R_SCENE_MODEL_FILE:
        HandleSceneModelFile(cs, query);
        break;
    case R_SCENE_MODEL_BEGIN:
        HandleSceneModelBegin(cs, body, blen);
        break;
    case R_SCENE_MODEL_CHUNK:
        HandleSceneModelChunk(cs, body, blen);
        break;
    case R_SCENE_MODEL_FINISH:
        HandleSceneModelFinish(cs, body, blen);
        break;
    case R_CONFIG_AI:
        if (strcmp(method, "POST") == 0) HandleConfigAiPost(cs, body, blen);
        else HandleConfigAi(cs, cfg_sensitive);
        break;
    case R_MEETING_SYNC:
        HandleMeetingSync(cs, body, blen);
        break;
    case R_MEETINGS:
        HandleMeetingList(cs, query);
        break;
    case R_EVIDENCE_LIST:
        HandleEvidenceList(cs, query);
        break;
    case R_PROPOSALS:
        HandleProposals(cs, query);
        break;
    case R_PROPOSAL_CONFIRM:
        HandleProposalConfirm(cs, body, blen);
        break;
    case R_KG_GRAPH:
        HandleKgGraph(cs, query);
        break;
    case R_KG_SEARCH:
        HandleKgSearch(cs, query);
        break;
    case R_KG_REBUILD:
        HandleKgRebuild(cs, body, blen);
        break;
    case R_KG_FACT:
        HandleKgFact(cs, body, blen);
        break;
    case R_KG_FACTS:
        HandleKgFacts(cs, query);
        break;
    case R_KG_CONFLICTS:
        HandleKgConflicts(cs, query);
        break;
    case R_KG_REVALIDATE:
        HandleKgRevalidate(cs, body, blen);
        break;
    case R_KG_CONFLICT_RESOLVE:
        HandleKgConflictResolve(cs, body, blen);
        break;
    case R_AGENT_TASKS:
        HandleAgentTasks(cs, query);
        break;
    case R_AGENT_SUGGESTIONS:
        HandleAgentSuggestions(cs, query);
        break;
    case R_AGENT_BLACKBOARD:
        HandleAgentBlackboard(cs, query);
        break;
    case R_AGENT_RUNS:
        HandleAgentRuns(cs, query);
        break;
    case R_AGENT_RUN:
        HandleAgentRun(cs, body, blen);
        break;
    case R_AGENT_RUN_CANCEL:
        HandleAgentRunCancel(cs, body, blen);
        break;
    case R_AGENT_HEALTH:
        HandleAgentHealth(cs);
        break;
    case R_AGENT_PATROLS:
        HandleAgentPatrols(cs, query);
        break;
    case R_AGENT_EVENTS_OFFSET:
        HandleAgentEventsOffset(cs, query);
        break;
    case R_QC_ALERTS:
        HandleQcAlerts(cs, query);
        break;
    case R_QC_REEVAL:
        HandleQcReeval(cs, body, blen);
        break;
    case R_CAPTURE_SAVE:
        HandleCaptureSave(cs, body, blen);
        break;
    case R_CAPTURES:
        HandleCaptures(cs, query);
        break;
    case R_CAPTURE_IMAGE:
        HandleCaptureImage(cs, query);
        break;
    case R_PRESENCE_UPDATE:
        HandlePresenceUpdate(cs, body, blen);
        break;
    case R_DEVICES_PRESENCE:
        HandleDevicesPresence(cs);
        break;
    case R_PRESENCE_PUSH:
        HandlePresencePushPull(cs, query);
        break;
    case R_PRESENCE_PUSH_ACK:
        HandlePresencePushAck(cs, body, blen);
        break;
    case R_PRESENCE_PUSHES:
        HandlePresencePushes(cs, query);
        break;
    case R_PUSH_SEND:
        HandlePushSend(cs, body, blen);
        break;
    case R_WENJIAN_STEPS:
        if (strcmp(method, "POST") == 0) HandleWenjianStepsPost(cs, body, blen);
        else HandleWenjianStepsGet(cs, query);
        break;
    case R_WENJIAN_SUMMARY:
        HandleWenjianSummary(cs, query);
        break;
    case R_WENJIAN_STEPS_LINK:
        HandleWenjianStepsLink(cs, body, blen);
        break;
    case R_TIME:
        HandleTime(cs);
        break;
    case R_CAPTURE_SESSION_CREATE:
        HandleCaptureSessionCreate(cs, body, blen);
        break;
    case R_CAPTURE_SESSIONS:
        HandleCaptureSessions(cs, query);
        break;
    case R_CAPTURE_SESSION:
        HandleCaptureSessionGet(cs, query);
        break;
    case R_CAPTURE_SESSION_CLOSE:
        HandleCaptureSessionClose(cs, body, blen);
        break;
    case R_CAPTURE_TIMELINE:
        HandleCaptureTimeline(cs, query);
        break;
    case R_CAPTURE_TEMPLATES:
        HandleCaptureTemplates(cs, query);
        break;
    case R_CAPTURE_TEMPLATE_SAVE:
        HandleCaptureTemplateSave(cs, body, blen);
        break;
    case R_CAPTURE_REVIEW:
        HandleCaptureReviewList(cs, query);
        break;
    case R_CAPTURE_REVIEW_CONFIRM:
        HandleCaptureReviewConfirm(cs, body, blen);
        break;
    case R_CAPTURE_SEAL_VERIFY:
        HandleCaptureSealVerify(cs, body, blen);
        break;
    case R_CAPTURE_SEAL_CHECKS:
        HandleCaptureSealChecks(cs, query);
        break;
    case R_CAPTURE_TASKS:
        HandleCaptureTasks(cs, query);
        break;
    case R_CAPTURE_TASK_SAVE:
        HandleCaptureTaskSave(cs, body, blen);
        break;
    case R_CAPTURE_TASK_STATUS:
        HandleCaptureTaskStatus(cs, body, blen);
        break;
    case R_CAPTURE_TASK_DELETE:
        HandleCaptureTaskDelete(cs, body, blen);
        break;
    case R_CAPTURE_DOSSIER:
        HandleCaptureDossier(cs, body, blen);
        break;
    case R_CAPTURE_EXPORT_PACKAGE:
        HandleCaptureExportPackage(cs, body, blen);
        break;
    case R_CAPTURE_PACKAGE_VERIFY:
        HandleCapturePackageVerify(cs, body, blen);
        break;
    case R_LINKAGE_ANALYZE:
        HandleLinkageAnalyze(cs, body, blen);
        break;
    case R_LINKAGE_SUMMARY:
        HandleLinkageSummary(cs, body, blen);
        break;
    case R_SYSTEM_INFO:
        HandleSystemInfo(cs);
        break;
    case R_SYSTEM_HEALTH:
        HandleSystemHealth(cs);
        break;
    case R_SYSTEM_BACKUP:
        HandleSystemBackup(cs, body, blen);
        break;
    case R_SYSTEM_RESTORE:
        HandleSystemRestore(cs, body, blen);
        break;
    case R_SYSTEM_BACKUPS:
        HandleSystemBackups(cs);
        break;
    case R_SYSTEM_AUDIT_REPAIR:
        HandleSystemAuditRepair(cs, body, blen);
        break;
    case R_AGENT_CHECKPOINTS:
        HandleAgentCheckpoints(cs, query);
        break;
    case R_AGENT_ROLLBACK:
        HandleAgentRollback(cs, body, blen);
        break;
    case R_AGENT_TODOS:
        if (strcmp(method, "POST") == 0) HandleAgentTodosPost(cs, body, blen);
        else HandleAgentTodosGet(cs, query);
        break;
    case R_AGENT_USAGE:
        HandleAgentUsage(cs, query);
        break;
    case R_AGENT_BUDGETS:
        if (strcmp(method, "POST") == 0) HandleAgentBudgetsPost(cs, body, blen);
        else HandleAgentBudgetsGet(cs);
        break;
    case R_AGENT_EVENTS_STREAM:
        HandleAgentEventsStream(cs, query);
        break;
    case R_AGENT_RUN_RESUME:
        HandleAgentRunResume(cs, body, blen);
        break;
    case R_SYSTEM_TOKEN_ROTATE:
        HandleSystemTokenRotate(cs);
        break;
    case R_SYSTEM_HMAC:
        if (strcmp(method, "POST") == 0) HandleSystemHmacPost(cs, body, blen);
        else HandleSystemHmacGet(cs);
        break;
    case R_AGENT_MEMORY:
        HandleAgentMemory(cs, method, query, body, blen);
        break;
    case R_AGENT_REFLECT:
        HandleAgentReflect(cs, body, blen);
        break;
    case R_AGENT_REFLECTIONS:
        HandleAgentReflections(cs, query);
        break;
    case R_AGENT_GUARD_CHECK:
        HandleAgentGuardCheck(cs, body, blen);
        break;
    case R_AGENT_GUARD_RULES:
        HandleAgentGuardRules(cs, method, body, blen);
        break;
    case R_WENJIAN_TIMELINE:
        HandleWenjianTimeline(cs, query);
        break;
    case R_AUTH_LOGIN:
        HandleAuthLogin(cs, body, blen);
        break;
    case R_AUTH_LOGOUT:
        HandleAuthLogout(cs, active_auth_token, auth_mode == 2 ? sess_account : XzCurrentUser());
        break;
    case R_AUTH_ME:
        HandleAuthMe(cs, auth_mode, sess_account, sess_role);
        break;
    case R_AUTH_PASSWORD:
        HandleAuthPassword(cs, body, blen, auth_mode, auth_mode == 2 ? sess_account : "admin");
        break;
    case R_AUTH_USERS:
        HandleAuthUsersList(cs);
        break;
    case R_AUTH_USERS_SAVE:
        HandleAuthUsersSave(cs, body, blen, auth_mode == 2 ? sess_account : "admin");
        break;
    case R_AUTH_USERS_DELETE:
        HandleAuthUsersDelete(cs, body, blen, auth_mode == 2 ? sess_account : "admin");
        break;
    case R_AUTH_APPROVALS:
        if (strcmp(method, "POST") == 0)
            HandleAuthApprovalsPost(cs, body, blen, auth_mode,
                                    auth_mode == 2 ? sess_account : "admin",
                                    auth_mode == 2 ? sess_role : "admin");
        else
            HandleAuthApprovalsGet(cs, query);
        break;
    case R_DATA_ACTION:
        HandleDataActionHttp(cs, body, blen);
        break;
    case R_HOST_ACTION:
        HandleHostActionHttp(cs, body, blen,
                             auth_mode == 2 ? sess_account : XzCurrentUser(),
                             auth_mode == 2 ? sess_role : "admin");
        break;
    case R_TESTIMONY:
        HandleTestimonyVerifyHttp(cs, body, blen);
        break;
    case R_NLU_PARSE:
        HandleJsonComputeHttp(cs, body, blen, XzNluParse, "语义解析失败");
        break;
    case R_MULTIMODAL:
        HandleJsonComputeHttp(cs, body, blen, XzMultimodalUnderstand, "多模态融合失败");
        break;
    case R_CLUES_ADD:
        HandleJsonComputeHttp(cs, body, blen, XzCluesAdd, "线索写入失败");
        break;
    case R_CLUES_LIST:
        HandleJsonComputeHttp(cs, body, blen, XzCluesList, "线索查询失败");
        break;
    case R_CLUES_CLEAR:
        HandleJsonComputeHttp(cs, body, blen, XzCluesClear, "线索清理失败");
        break;
    case R_INTERVIEW_OUTLINE:
        HandleJsonComputeHttp(cs, body, blen, XzInterviewOutline, "提纲生成失败");
        break;
    case R_SEARCH_SMART:
        HandleJsonComputeHttp(cs, body, blen, XzSmartSearch, "智能检索失败");
        break;
    case R_ASK_CASE:
        HandleJsonComputeHttp(cs, body, blen, XzCaseQa, "案件问答失败");
        break;
    case R_AUDIT_PILOT:
        HandleJsonComputeHttp(cs, body, blen, XzAuditPilot, "案卷巡检失败");
        break;
    case R_DOCGEN_DRAFT:
        HandleJsonComputeHttp(cs, body, blen, XzDocDraft, "文书草稿生成失败");
        break;
    case R_TIMELINE_BUILD:
        HandleJsonComputeHttp(cs, body, blen, XzTimelineBuild, "时间线重建失败");
        break;
    case R_CUSTODY_AUDIT:
        HandleJsonComputeHttp(cs, body, blen, XzCustodyAudit, "保管链审计失败");
        break;
    case R_QTREE_BUILD:
        HandleJsonComputeHttp(cs, body, blen, XzQuestionTree, "追问树生成失败");
        break;
    case R_TRANSCRIPT_ACTION:
        HandleJsonComputeHttp(cs, body, blen, XzTranscriptAction, "询问记录操作失败");
        break;
    case R_FILE_ROUTE:
        HandleJsonComputeHttp(cs, body, blen, XzFileRoute, "文件智能分拣失败");
        break;
    case R_PATTERN_LINK:
        HandleJsonComputeHttp(cs, body, blen, XzPatternLink, "跨案手法碰撞失败");
        break;
    case R_ACTION_SUGGEST:
        HandleJsonComputeHttp(cs, body, blen, XzActionSuggest, "行动建议生成失败");
        break;
    case R_RECON_REGISTER:
        HandleJsonComputeHttp(cs, body, blen, XzReconEvidence, "重建证据登记失败");
        break;
    case R_SPACETIME_CHECK:
        HandleJsonComputeHttp(cs, body, blen, XzSpacetimeCheck, "时空轨迹核验失败");
        break;
    case R_DEADLINE_WATCH:
        HandleJsonComputeHttp(cs, body, blen, XzDeadlineWatch, "期限督办生成失败");
        break;
    case R_EVENTS_INGEST:
        HandleJsonComputeHttp(cs, body, blen, XzEventIngest, "事件归集入库失败");
        break;
    case R_BRIEF_GENERATE:
        HandleJsonComputeHttp(cs, body, blen, XzCaseBrief, "案件简报生成失败");
        break;
    case R_SWARM_DEBATE:
        HandleJsonComputeHttp(cs, body, blen, XzSwarmDebate, "专案组研判失败");
        break;
    case R_INTERROG_GUARD:
        HandleJsonComputeHttp(cs, body, blen, XzInterrogGuard, "讯问合规检查失败");
        break;
    case R_TESTIMONY_CONTRADICT:
        HandleJsonComputeHttp(cs, body, blen, XzContradict, "陈述矛盾比对失败");
        break;
    case R_EVIDENCE_GAPS:
        HandleJsonComputeHttp(cs, body, blen, XzEvidGaps, "待补证据分析失败");
        break;
    case R_EDATA_ANALYZE:
        HandleJsonComputeHttp(cs, body, blen, XzEdataAnalyze, "电子数据分析失败");
        break;
    case R_CROSSCAM_LINK:
        HandleJsonComputeHttp(cs, body, blen, XzCrosscamLink, "跨镜轨迹串联失败");
        break;
    case R_GRAPH_REASON:
        HandleJsonComputeHttp(cs, body, blen, XzGraphReason, "图谱推理失败");
        break;
    case R_MOCKTRIAL_RUN:
        HandleJsonComputeHttp(cs, body, blen, XzMockTrial, "审查预演失败");
        break;
    case R_SIGN_LANG:
        HandleJsonComputeHttp(cs, body, blen, XzSignLang, "手语译写失败");
        break;
    case R_SYNC_CONFLICTS:
        HandleJsonComputeHttp(cs, body, blen, XzSyncConflicts, "同步冲突检测失败");
        break;
    case R_SYNC_RESOLVE:
        HandleJsonComputeHttp(cs, body, blen, XzSyncResolve, "同步冲突解决失败");
        break;
    case R_CASEFILE_BUILD:
        HandleJsonComputeHttp(cs, body, blen, XzCaseFile, "卷宗组卷失败");
        break;
    case R_CASEFILE_AUDIT:
        HandleJsonComputeHttp(cs, body, blen, XzCaseAudit, "案件终检失败");
        break;
    case R_PROACTIVE_SCAN:
        HandleJsonComputeHttp(cs, body, blen, XzProactiveScan, "主动提醒扫描失败");
        break;
    case R_PROACTIVE_ACK:
        HandleJsonComputeHttp(cs, body, blen, XzProactiveAck, "主动提醒确认失败");
        break;
    case R_RECON_QA:
        HandleJsonComputeHttp(cs, body, blen, XzReconQa, "重建质检失败");
        break;
    case R_MEM_INGEST:
        HandleJsonComputeHttp(cs, body, blen, XzMemIngest, "记忆沉淀失败");
        break;
    case R_MEM_SEARCH:
        HandleJsonComputeHttp(cs, body, blen, XzMemSearch, "记忆检索失败");
        break;
    case R_AUTOPILOT_PLAN:
        HandleJsonComputeHttp(cs, body, blen, XzAutopilotPlan, "Auto-Pilot 规划失败");
        break;
    case R_AUTOPILOT_RUN:
        HandleJsonComputeHttp(cs, body, blen, XzAutopilotRun, "Auto-Pilot 执行失败");
        break;
    case R_DOC_CHECK:
        HandleJsonComputeHttp(cs, body, blen, XzDocCheck, "文书合规校验失败");
        break;
    case R_SIGLOC_INGEST:   HandleSigLocHttp(cs, "ingest", body, blen, query); break;
    case R_SIGLOC_SCANS:    HandleSigLocHttp(cs, "scans", body, blen, query); break;
    case R_SIGLOC_ANCHOR:   HandleSigLocHttp(cs, "anchor", body, blen, query); break;
    case R_SIGLOC_ANCHORS:  HandleSigLocHttp(cs, "anchors", body, blen, query); break;
    case R_SIGLOC_FP:       HandleSigLocHttp(cs, "fingerprint", body, blen, query); break;
    case R_SIGLOC_FPS:      HandleSigLocHttp(cs, "fingerprints", body, blen, query); break;
    case R_SIGLOC_BARRIER:  HandleSigLocHttp(cs, "barrier", body, blen, query); break;
    case R_SIGLOC_BARRIERS: HandleSigLocHttp(cs, "barriers", body, blen, query); break;
    case R_SIGLOC_SOLVE:    HandleSigLocHttp(cs, "solve", body, blen, query); break;
    case R_SIGLOC_ESTS:     HandleSigLocHttp(cs, "estimates", body, blen, query); break;
    case R_SIGLOC_NL:       HandleSigLocHttp(cs, "nl", body, blen, query); break;
    case R_ASSIST_TURN:          HandleAssistHttp(cs, "assist.turn", body, blen, query); break;
    case R_ASSIST_VOICE_TURN:    HandleAssistHttp(cs, "assist.voice.turn", body, blen, query); break;
    case R_ASSIST_CONTEXT:       HandleAssistHttp(cs, "assist.context.get", body, blen, query); break;
    case R_ASSIST_CONTEXT_REPORT:HandleAssistHttp(cs, "assist.ctx.report", body, blen, query); break;
    case R_ASSIST_PLAN:          HandleAssistHttp(cs, "assist.plan.get", body, blen, query); break;
    case R_ASSIST_PLAN_CONFIRM:  HandleAssistHttp(cs, "assist.plan.confirm", body, blen, query); break;
    case R_ASSIST_PLAN_UPDATE:   HandleAssistHttp(cs, "assist.plan.update", body, blen, query); break;
    case R_ASSIST_PLAN_CANCEL:   HandleAssistHttp(cs, "assist.plan.cancel", body, blen, query); break;
    case R_ASSIST_PLAN_RETRY:    HandleAssistHttp(cs, "assist.plan.retry", body, blen, query); break;
    case R_ASSIST_PLAN_UNDO:     HandleAssistHttp(cs, "assist.plan.undo", body, blen, query); break;
    case R_ASSIST_PLAN_REUSE:    HandleAssistHttp(cs, "assist.plan.reuse", body, blen, query); break;
    case R_ASSIST_PLANS:         HandleAssistHttp(cs, "assist.plan.list", body, blen, query); break;
    case R_ASSIST_ACTIONS:       HandleAssistHttp(cs, "assist.actions", body, blen, query); break;
    case R_ASSIST_SESSIONS:      HandleAssistHttp(cs, "assist.sessions", body, blen, query); break;
    case R_ASSIST_SESSION_NEW:   HandleAssistHttp(cs, "assist.session.new", body, blen, query); break;
    case R_ASSIST_SUGGEST:       HandleAssistHttp(cs, "assist.suggest", body, blen, query); break;
    case R_ASSIST_SUGGEST_DISMISS:HandleAssistHttp(cs, "assist.suggest.dismiss", body, blen, query); break;
    case R_ASSIST_SUGGEST_ACCEPT:HandleAssistHttp(cs, "assist.suggest.accept", body, blen, query); break;
    case R_ASSIST_SUGGEST_STATS: HandleAssistHttp(cs, "assist.suggest.stats", body, blen, query); break;

    default:
        ReplyMsg(cs, 404, "接口不存在");
        break;
    }

    ConnFree(&c);
}

/* ---- 接收线程 ------------------------------------------------------------ */

/* 每连接工作线程：处理完关闭套接字并回收槽位 */
static DWORD WINAPI ConnWorkerProc(LPVOID param) {
    int slot = (int)(intptr_t)param;
    SOCKET cs;
    EnterCriticalSection(&g_sock_lock);
    cs = g_clients[slot];
    LeaveCriticalSection(&g_sock_lock);
    if (cs != INVALID_SOCKET) HandleClient(cs);
    EnterCriticalSection(&g_sock_lock);
    if (cs != INVALID_SOCKET) closesocket(cs);
    g_clients[slot] = INVALID_SOCKET;
    if (g_client_threads[slot]) { CloseHandle(g_client_threads[slot]); g_client_threads[slot] = NULL; }
    if (g_active_conns > 0) g_active_conns--;
    LeaveCriticalSection(&g_sock_lock);
    return 0;
}

static DWORD WINAPI ServerThreadProc(LPVOID param) {
    (void)param;
    for (;;) {
        if (g_stop) break;

        SOCKET ls;
        EnterCriticalSection(&g_sock_lock);
        ls = g_listen;
        LeaveCriticalSection(&g_sock_lock);
        if (ls == INVALID_SOCKET) break;

        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(ls, &rf);
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 200000; /* 200ms，便于及时响应停止标志 */
        int sel = select(0, &rf, NULL, NULL, &tv);
        if (g_stop) break;
        if (sel == SOCKET_ERROR) { Sleep(50); continue; }
        if (sel == 0) continue;

        SOCKET cs = accept(ls, NULL, NULL);
        if (cs == INVALID_SOCKET) {
            if (g_stop) break;
            Sleep(20);
            continue;
        }

        EnterCriticalSection(&g_sock_lock);
        if (g_stop) {
            LeaveCriticalSection(&g_sock_lock);
            closesocket(cs);
            break;
        }
        int slot = -1;
        for (int i = 0; i < SRV_MAX_CONN; i++) {
            if (g_clients[i] == INVALID_SOCKET) { slot = i; break; }
        }
        if (slot < 0) {
            LeaveCriticalSection(&g_sock_lock);
            /* 并发连接已达上限 32：直接拒绝，不占用线程 */
            closesocket(cs);
            continue;
        }
        g_clients[slot] = cs;
        g_active_conns++;
        HANDLE h = CreateThread(NULL, 0, ConnWorkerProc, (LPVOID)(intptr_t)slot, CREATE_SUSPENDED, NULL);
        if (!h) {
            g_clients[slot] = INVALID_SOCKET;
            g_active_conns--;
            LeaveCriticalSection(&g_sock_lock);
            closesocket(cs);
            continue;
        }
        g_client_threads[slot] = h;
        LeaveCriticalSection(&g_sock_lock);
        ResumeThread(h);
    }
    return 0;
}

/* ---- 对外接口 ------------------------------------------------------------ */

int AgentApiStart(int port, char* err, int ecap) {
    if (err && ecap > 0) err[0] = 0;
    if (g_running) return 1;
    if (port <= 0) port = AGENT_DEFAULT_PORT;
    if (port > 65535) {
        SetErr2(err, ecap, "端口无效：%d", port);
        return 0;
    }

    if (!g_locks_ready) {
        InitializeCriticalSection(&g_sock_lock);
        InitializeCriticalSection(&g_dag_lock);
        g_locks_ready = 1;
    }

    {
        WSADATA wsa;
        int wr = WSAStartup(MAKEWORD(2, 2), &wsa);
        if (wr != 0) {
            SetErr2(err, ecap, "WSAStartup 失败（错误码 %d）", wr);
            return 0;
        }
        g_wsa_ready = 1;
    }

    {
        SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        int one = 1;
        if (ls == INVALID_SOCKET) {
            int e = WSAGetLastError();
            WSACleanup();
            g_wsa_ready = 0;
            SetErr2(err, ecap, "创建监听套接字失败（错误码 %d）", e);
            return 0;
        }
        (void)one;
        XZ_LISTEN_SET_ADDR_OPT(ls);

        {
            struct sockaddr_in addr;
            memset(&addr, 0, sizeof(addr));
            addr.sin_family = AF_INET;
            addr.sin_port = htons((u_short)port);
            addr.sin_addr.s_addr = htonl(INADDR_ANY);

            if (bind(ls, (struct sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
                int e = WSAGetLastError();
                closesocket(ls);
                WSACleanup();
                g_wsa_ready = 0;
                SetErr2(err, ecap, "绑定端口 %d 失败（错误码 %d）%s", port, e,
                        XZ_IS_ADDR_BUSY(e) ? "：端口已被占用，可能已有犀照实例或程序在监听" : "");
                return 0;
            }
            if (listen(ls, SOMAXCONN) == SOCKET_ERROR) {
                int e = WSAGetLastError();
                closesocket(ls);
                WSACleanup();
                g_wsa_ready = 0;
                SetErr2(err, ecap, "监听端口 %d 失败（错误码 %d）", port, e);
                return 0;
            }
        }

        EnterCriticalSection(&g_sock_lock);
        g_listen = ls;
        for (int i = 0; i < SRV_MAX_CONN; i++) { g_clients[i] = INVALID_SOCKET; g_client_threads[i] = NULL; }
        g_active_conns = 0;
        g_stop = 0;
        g_running = 1;
        LeaveCriticalSection(&g_sock_lock);
    }

    if (g_db) {
        DbLock();
        EnsureTables();
        DbUnlock();
        /* 首次启动：消费位点从当前 event_stream 最大 seq 开始，避免历史事件风暴 */
        GetEventOffset("orchestrator", 1);
    }

    g_thread = CreateThread(NULL, 0, ServerThreadProc, NULL, 0, &g_thread_id);
    if (!g_thread) {
        int e = (int)GetLastError();
        SOCKET tmp = INVALID_SOCKET;
        EnterCriticalSection(&g_sock_lock);
        g_running = 0;
        g_stop = 1;
        tmp = g_listen;
        g_listen = INVALID_SOCKET;
        LeaveCriticalSection(&g_sock_lock);
        if (tmp != INVALID_SOCKET) closesocket(tmp);
        WSACleanup();
        g_wsa_ready = 0;
        SetErr2(err, ecap, "创建接收线程失败（错误码 %d）", e);
        return 0;
    }
    /* 后台调度线程：事件增量消费 + 60s 巡检 + 队列分发 + 周期清理 */
    g_sched_thread = CreateThread(NULL, 0, SchedulerThreadProc, NULL, 0, &g_sched_id);
    if (!g_sched_thread) {
        int e = (int)GetLastError();
        Audit("orchestrator", "SCHEDULER_START_FAILED", "scheduler", "", "CreateThread failed");
        SetErr2(err, ecap, "后台调度线程启动失败（错误码 %d）", e);
        /* 服务本身继续可用；返回 1 但 err 记录原因 */
    }
    if (!PresenceStart()) {
        Audit("orchestrator", "PRESENCE_THREAD_START_FAILED", "presence", "", "CreateThread failed");
    }
    ProactiveBrainStart();
    return 1;
}

void AgentApiStop(void) {
    SOCKET ls = INVALID_SOCKET;
    SOCKET victims[SRV_MAX_CONN];
    if (!g_locks_ready) return;

    ProactiveBrainStop();
    InterlockedExchange(&g_stop, 1);

    EnterCriticalSection(&g_sock_lock);
    ls = g_listen;
    g_listen = INVALID_SOCKET;
    for (int i = 0; i < SRV_MAX_CONN; i++) victims[i] = g_clients[i];
    LeaveCriticalSection(&g_sock_lock);

    /* 打断正在进行的 recv/accept 与所有工作连接 */
    for (int i = 0; i < SRV_MAX_CONN; i++)
        if (victims[i] != INVALID_SOCKET) shutdown(victims[i], SD_BOTH);
    if (ls != INVALID_SOCKET) {
        shutdown(ls, SD_BOTH);
        closesocket(ls);
    }

    if (g_thread) {
        WaitForSingleObject(g_thread, 10000);
        CloseHandle(g_thread);
        g_thread = NULL;
    }

    /* 等待后台调度线程优雅退出 */
    if (g_sched_thread) {
        WaitForSingleObject(g_sched_thread, 15000);
        CloseHandle(g_sched_thread);
        g_sched_thread = NULL;
    }
    /* 停止主动推送评估后台线程 */
    PresenceStop();

    /* 等待工作线程退出（socket 已 shutdown，通常毫秒级返回） */
    for (int i = 0; i < 200; i++) {
        int active;
        EnterCriticalSection(&g_sock_lock);
        active = g_active_conns;
        LeaveCriticalSection(&g_sock_lock);
        if (active <= 0) break;
        Sleep(50);
    }

    EnterCriticalSection(&g_sock_lock);
    for (int i = 0; i < SRV_MAX_CONN; i++) { g_clients[i] = INVALID_SOCKET; }
    g_running = 0;
    LeaveCriticalSection(&g_sock_lock);

    if (g_wsa_ready) {
        WSACleanup();
        g_wsa_ready = 0;
    }
}

int AgentApiRunning(void) {
    return g_running ? 1 : 0;
}

int AgentApiPushEvent(const char* type, const char* payload_json) {
    char at[32];
    int ok = 0;

    if (!type || !type[0]) return 0;
    if (!g_locks_ready) return 0;

    /* 载荷必须是合法 JSON（事件接口按对象返回） */
    if (payload_json && payload_json[0]) {
        cJSON* p = cJSON_Parse(payload_json);
        if (!p) return 0;
        cJSON_Delete(p);
    }

    NowStr(at, sizeof(at));

    DbLock();
    if (g_db) {
        EnsureTables();
        ok = InsertEventLocked(type,
                               (payload_json && payload_json[0]) ? payload_json : "{}",
                               at);
    }
    DbUnlock();
    /* 事件驱动：文件入库成功后立即对关联案件执行真实自动编排 */
    if (ok && type && strcmp(type, "file.ingested") == 0 && payload_json && payload_json[0]) {
        cJSON* p = cJSON_Parse(payload_json);
        if (p) {
            cJSON* cj = cJSON_GetObjectItemCaseSensitive(p, "case_id");
            if (cj && cJSON_IsString(cj) && cj->valuestring && cj->valuestring[0]) {
                char cidbuf[160];
                ClipText(cj->valuestring, cidbuf, (int)sizeof(cidbuf));
                AgentApiAutoOrchestrateCase(cidbuf, "文件入库成功");
            }
            cJSON_Delete(p);
        }
    }
    return ok ? 1 : 0;
}
