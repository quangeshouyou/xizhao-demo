#define _CRT_SECURE_NO_WARNINGS
/* winsock2.h 必须先于 windows.h；它自身定义了 _WINSOCKAPI_ 并引入 windows.h */
#include <winsock2.h>
#include <ws2tcpip.h>

#include "sync_server.h"
#include "db.h"
#include "ai.h"
#include "cJSON.h"
#include "agent_api.h"
#include "origin_guard.h"
#include "net_deadline.h"
#include "net_listen.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

/*
 * 犀照 · 局域网回传接收服务实现
 *
 * 线程模型：
 *   一个接收线程循环 select + accept，连接按顺序同步处理（单连接串行）。
 *   网络接收、HTTP 解析在接收线程内完成；所有 SQLite 访问额外用 g_db_lock
 *   串行化。本项目 SQLite 以 SQLITE_THREADSAFE=0 编译，因此服务内部绝不并发
 *   访问数据库；跨线程（主界面）访问不在本模块职责内。
 *
 * 真实收包、真实入库：不伪造任何结果；解析失败/状态不符/案件不存在等均返回
 * 明确错误，仅成功写入证据、保管链、案件时间线后才返回 ok:true。
 */

#define SYNC_DEFAULT_PORT     8765
#define SYNC_MAX_BODY         (2 * 1024 * 1024)   /* 请求体上限 2MB */
#define SYNC_MAX_HEADER       (64 * 1024)         /* 请求头上限 64KB */
#define SYNC_RECV_TIMEOUT_MS  5000                /* 连接读写超时 5s */

#ifndef SRV_MAX_CONN
#define SRV_MAX_CONN 32
#endif
static SOCKET   g_listen      = INVALID_SOCKET;
static SOCKET   g_clients[SRV_MAX_CONN];           /* 活动连接槽位，供 Stop 打断 */
static HANDLE   g_client_threads[SRV_MAX_CONN];
static int      g_active_conns = 0;
static HANDLE   g_thread      = NULL;
static DWORD    g_thread_id   = 0;
static volatile LONG g_stop   = 0;
static volatile LONG g_running = 0;
static int      g_wsa_ready   = 0;
static int      g_locks_ready = 0;
static CRITICAL_SECTION g_sock_lock;   /* 监听/连接套接字状态 */
static CRITICAL_SECTION g_db_lock;     /* 串行所有 SQLite 操作 */

/* ---- 通用小工具 ---------------------------------------------------------- */

static void CopyS(char* d, int cap, const char* s) {
    if (!d || cap <= 0) return;
    _snprintf(d, (size_t)cap, "%s", s ? s : "");
    d[cap - 1] = 0;
}

static void SetErr(char* err, int ecap, const char* fmt, ...) {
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
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 411: return "Length Required";
    case 413: return "Payload Too Large";
    case 431: return "Request Header Fields Too Large";
    default:  return "Internal Server Error";
    }
}

static int SendAll(SOCKET s, const char* data, int len) {
    /* 响应阶段整体写超时 */
    ULONGLONG deadline = NdNow() + ND_SEND_TOTAL_MS;
    return NdSendAll(s, data, len, deadline);
}

/* 连接对端是否为本机回环地址 */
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

/* 发送完整 HTTP 响应（Connection: close），CORS 仅允许桌面 WebView 来源 */
static void SendHttp(SOCKET s, int status, const char* ctype, const char* body) {
    int blen = body ? (int)strlen(body) : 0;
    char hdr[768];
    int hn = _snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %d\r\n"
        "Access-Control-Allow-Origin: https://app.local\r\n"
        "Access-Control-Allow-Methods: GET,POST,OPTIONS\r\n"
        "Access-Control-Allow-Headers: Content-Type, X-Sync-Token\r\n"
        "Connection: close\r\n"
        "\r\n",
        status, HttpReason(status), ctype ? ctype : "text/plain", blen);
    if (hn < 0) hn = (int)sizeof(hdr) - 1;
    SendAll(s, hdr, hn);
    if (blen > 0) SendAll(s, body, blen);
}

/* {"ok":false,"message":...} 错误响应 */
static void ReplyMsg(SOCKET s, int status, const char* msg) {
    cJSON* o = cJSON_CreateObject();
    char* text = NULL;
    if (o) {
        cJSON_AddBoolToObject(o, "ok", 0);
        cJSON_AddStringToObject(o, "message", msg ? msg : "请求失败");
        text = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
    }
    SendHttp(s, status, "application/json; charset=utf-8",
             text ? text : "{\"ok\":false,\"message\":\"请求失败\"}");
    free(text);
}

/* ---- 连接缓冲与 HTTP 报文读取 ------------------------------------------- */

typedef struct {
    SOCKET s;
    char*  buf;   /* 已读入字节，始终多留 1 字节放结尾 0 */
    int    cap;
    int    len;
    int    pos;   /* 当前解析游标 */
    ULONGLONG acceptedAt;  /* 连接接入时间戳（总截止基准） */
    int    timed_out;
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

/* 读取到完整请求头（\r\n\r\n）。
   返回 1 成功；0 连接关闭/超时；-1 请求头超限。
   请求头阶段总时长自 accept 起不超过 ND_HEADER_TOTAL_MS（8s）。 */
static int ReadHeaders(Conn* c, int* head_end) {
    ULONGLONG deadline = c->acceptedAt + ND_HEADER_TOTAL_MS;
    for (;;) {
        int e = FindHeaderEnd(c->buf, c->len);
        if (e > 0) {
            *head_end = e;
            c->pos = e;
            return 1;
        }
        if (c->len >= SYNC_MAX_HEADER) return -1;
        int want = c->len + 4096;
        if (want > SYNC_MAX_HEADER + 1) want = SYNC_MAX_HEADER + 1;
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

/* 在请求头中查找字段（名字大小写不敏感，值去首尾空白）。
   返回 1 找到，0 未找到。head 为 0..head_end 的完整报文前部。 */
static int GetHeader(const char* head, int head_end, const char* name,
                     char* out, int cap) {
    if (!out || cap <= 0) return 0;
    out[0] = 0;
    int i = 0;
    /* 跳过请求行 */
    while (i + 1 < head_end && !(head[i] == '\r' && head[i + 1] == '\n')) i++;
    i += 2;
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

/* ---- 数据库辅助 ---------------------------------------------------------- */

/* 补建所需表（不修改 db.c 的 schema；重复调用安全） */
static void EnsureSyncTables(void) {
    if (!g_db) return;
    DbRun("CREATE TABLE IF NOT EXISTS evidence_custody(id TEXT PRIMARY KEY, evidence_id TEXT, "
          "action TEXT, from_party TEXT, to_party TEXT, at TEXT, signature TEXT, "
          "prev_hash TEXT, hash TEXT)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS case_events(seq INTEGER PRIMARY KEY AUTOINCREMENT, "
          "case_id TEXT, actor TEXT, kind TEXT, detail TEXT, at TEXT, prev_hash TEXT, hash TEXT)",
          NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_custody_ev ON evidence_custody(evidence_id)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_case_events_case ON case_events(case_id)", NULL, 0);
}

static char* Q1(const char* sql, const char* p) {
    const char* ps[1] = { p ? p : "" };
    return DbScalar(sql, ps, 1);
}

/* 解析案件：优先 case_id= cases.id，其次 case_no；成功返回 malloc 的案件 id。
   兼容协议中 case_id 直接携带案件编号的用法。 */
static char* ResolveCase(const char* case_id, const char* case_no) {
    if (case_id && case_id[0]) {
        char* id = Q1("SELECT id FROM cases WHERE id=? LIMIT 1", case_id);
        if (id && id[0]) return id;
        free(id);
    }
    if (case_no && case_no[0]) {
        char* id = Q1("SELECT id FROM cases WHERE case_no=? ORDER BY created_at DESC LIMIT 1", case_no);
        if (id && id[0]) return id;
        free(id);
    }
    if (case_id && case_id[0]) {
        char* id = Q1("SELECT id FROM cases WHERE case_no=? ORDER BY created_at DESC LIMIT 1", case_id);
        if (id && id[0]) return id;
        free(id);
    }
    return NULL;
}

/* 证据编号：3DGS-<task_id 后 12 位> */
static void MakeEvidenceCode(const char* task_id, char* out, int cap) {
    size_t n = task_id ? strlen(task_id) : 0;
    size_t start = n > 12 ? n - 12 : 0;
    _snprintf(out, (size_t)cap, "3DGS-%s", task_id ? task_id + start : "");
    out[cap - 1] = 0;
}

/* 取 JSON 字符串字段；缺失或非字符串时返回空串 */
static const char* JStr(cJSON* obj, const char* key) {
    cJSON* it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (it && cJSON_IsString(it) && it->valuestring) return it->valuestring;
    return "";
}

/* 组装回传响应 {"ok":...,"message":...,"evidence_id":...,"case_id":...,"duplicated":...} */
static char* RespJson(int ok, const char* msg, const char* evid, const char* caseid, int duplicated) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddBoolToObject(o, "ok", ok ? 1 : 0);
    cJSON_AddStringToObject(o, "message", msg ? msg : "");
    if (evid && evid[0]) cJSON_AddStringToObject(o, "evidence_id", evid);
    if (caseid && caseid[0]) cJSON_AddStringToObject(o, "case_id", caseid);
    if (duplicated) cJSON_AddBoolToObject(o, "duplicated", 1);
    char* s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s;
}

/* ---- POST /recon/sync 核心处理 ------------------------------------------ */

static void HandleSync(SOCKET cs, const char* body, int blen, const char* hdr_token, int loopback) {
    cJSON* root = NULL;
    char* result_json = NULL;
    char* desc = NULL;
    char* caseid = NULL;
    char* evid = NULL;
    int ok = 0, http = 400, duplicated = 0;
    char msg[256] = {0};

    /* 整个请求处理串行化：项目 SQLite 未启用多线程支持 */
    DbLock();

    if (!g_db) {
        http = 500;
        CopyS(msg, sizeof(msg), "数据库未就绪");
        goto out;
    }
    EnsureSyncTables();

    /* 令牌校验：本机回环免令牌；非回环必须提供正确 X-Sync-Token（恒定时间比较） */
    if (!SyncTokenCheck(hdr_token, loopback)) {
        http = 401;
        CopyS(msg, sizeof(msg), "令牌校验失败");
        goto out;
    }

    root = cJSON_ParseWithLength(body, (size_t)blen);
    if (!root) {
        http = 400;
        CopyS(msg, sizeof(msg), "请求体不是有效 JSON");
        goto out;
    }

    {
        const char* status  = JStr(root, "status");
        const char* task_id = JStr(root, "task_id");
        const char* cid_in  = JStr(root, "case_id");
        const char* cno_in  = JStr(root, "case_no");
        const char* note    = JStr(root, "note");

        if (_stricmp(status, "succeeded") != 0 && _stricmp(status, "completed") != 0) {
            http = 400;
            CopyS(msg, sizeof(msg), "状态必须为 succeeded 或 completed");
            goto out;
        }
        if (!task_id[0]) {
            http = 400;
            CopyS(msg, sizeof(msg), "缺少 task_id");
            goto out;
        }
        if (!cid_in[0] && !cno_in[0]) {
            http = 400;
            CopyS(msg, sizeof(msg), "缺少 case_id/case_no");
            goto out;
        }

        caseid = ResolveCase(cid_in, cno_in);
        if (!caseid) {
            http = 404;
            CopyS(msg, sizeof(msg), "案件不存在");
            goto out;
        }

        char codebuf[128];
        MakeEvidenceCode(task_id, codebuf, sizeof(codebuf));

        /* 同一 task_id 已归档：直接返回已有证据，不重复入库 */
        {
            sqlite3_stmt* st = NULL;
            char dup_ev[128] = {0}, dup_case[128] = {0};
            if (S.prepare_v2(g_db, "SELECT id,COALESCE(case_id,'') FROM evidence WHERE code=? LIMIT 1",
                             -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, codebuf, -1, SQLITE_TRANSIENT);
                if (S.step(st) == SQLITE_ROW) {
                    CopyS(dup_ev, sizeof(dup_ev), (const char*)S.column_text(st, 0));
                    CopyS(dup_case, sizeof(dup_case), (const char*)S.column_text(st, 1));
                }
                S.finalize(st);
            }
            if (dup_ev[0]) {
                evid = _strdup(dup_ev);
                free(caseid);
                caseid = _strdup(dup_case);
                ok = 1;
                duplicated = 1;
                http = 200;
                CopyS(msg, sizeof(msg), "该任务已归档");
                goto out;
            }
        }

        /* 结果 JSON 原文（这里用解析后的规范化 JSON 文本）参与哈希与描述 */
        {
            cJSON* jresult = cJSON_GetObjectItemCaseSensitive(root, "result");
            if (jresult && !cJSON_IsNull(jresult)) result_json = cJSON_PrintUnformatted(jresult);
        }
        if (!result_json) result_json = _strdup("");
        if (!result_json) {
            http = 500;
            CopyS(msg, sizeof(msg), "内存不足");
            goto out;
        }

        /* description = result JSON + note */
        {
            size_t rl = strlen(result_json);
            size_t nl = strlen(note);
            desc = (char*)malloc(rl + nl + 32);
            if (!desc) {
                http = 500;
                CopyS(msg, sizeof(msg), "内存不足");
                goto out;
            }
            char* w = desc;
            memcpy(w, result_json, rl);
            w += rl;
            if (nl) {
                const char* tag = "\n备注：";
                size_t tl = strlen(tag);
                memcpy(w, tag, tl);
                w += tl;
                memcpy(w, note, nl);
                w += nl;
            }
            *w = 0;
        }

        char hash[65] = {0};
        Sha256Hex(result_json, hash);

        char at[32];
        NowStr(at, sizeof(at));

        if (S.exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
            http = 500;
            CopyS(msg, sizeof(msg), "数据库忙，请稍后重试");
            goto out;
        }

        int committed = 0;
        {
            char evidbuf[128];
            NewId("ev", evidbuf, sizeof(evidbuf));

            /* 证据本体 */
            const char* eps[9] = {
                evidbuf, caseid, codebuf, "三维重建", "DISCOVERED",
                "鸿蒙3DGS回传", hash, desc, at
            };
            int ok1 = DbRun(
                "INSERT INTO evidence(id,case_id,code,type,status,source,hash,description,collected_at) "
                "VALUES(?,?,?,?,?,?,?,?,?)", eps, 9);

            /* 证据保管链首条：GENESIS 起始 */
            char custid[128];
            NewId("cust", custid, sizeof(custid));
            char ccanon[512], chash[65] = {0};
            _snprintf(ccanon, sizeof(ccanon), "GENESIS|%s|DISCOVERED|鸿蒙|agent|%s", evidbuf, at);
            ccanon[sizeof(ccanon) - 1] = 0;
            Sha256Hex(ccanon, chash);
            const char* cps[8] = {
                custid, evidbuf, "DISCOVERED", "鸿蒙", "agent", at, "GENESIS", chash
            };
            int ok2 = DbRun(
                "INSERT INTO evidence_custody(id,evidence_id,action,from_party,to_party,at,prev_hash,hash) "
                "VALUES(?,?,?,?,?,?,?,?)", cps, 8);

            /* 案件时间线：按该案件上一条 hash 续接 */
            const char* pps[1] = { caseid };
            char* prev = DbScalar(
                "SELECT hash FROM case_events WHERE case_id=? ORDER BY seq DESC LIMIT 1", pps, 1);
            if (!prev || !prev[0]) {
                free(prev);
                prev = _strdup("GENESIS");
            }
            char cecanon[1024], cehash[65] = {0};
            _snprintf(cecanon, sizeof(cecanon), "%s|%s|%s|%s|%s",
                      prev, caseid, "三维重建回传", codebuf, at);
            cecanon[sizeof(cecanon) - 1] = 0;
            Sha256Hex(cecanon, cehash);
            const char* ces[7] = { caseid, "鸿蒙", "三维重建回传", codebuf, at, prev, cehash };
            int ok3 = DbRun(
                "INSERT INTO case_events(case_id,actor,kind,detail,at,prev_hash,hash) "
                "VALUES(?,?,?,?,?,?,?)", ces, 7);
            free(prev);

            if (ok1 && ok2 && ok3 && S.exec(g_db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK) {
                committed = 1;
                evid = _strdup(evidbuf);
            } else {
                S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
            }
        }

        if (!committed) {
            http = 500;
            CopyS(msg, sizeof(msg), "证据入库失败");
            goto out;
        }

        ok = 1;
        http = 200;
        CopyS(msg, sizeof(msg), "三维重建结果已归档");
        Audit("鸿蒙", "RECON_SYNCED", "evidence", evid ? evid : "", task_id);
    }

out:
    DbUnlock();
    if (ok && !duplicated) {
        cJSON* pj = cJSON_CreateObject();
        if (pj) {
            cJSON_AddStringToObject(pj, "evidence_id", evid ? evid : "");
            cJSON_AddStringToObject(pj, "case_id", caseid ? caseid : "");
            cJSON_AddStringToObject(pj, "result", result_json ? result_json : "");
            char* ps = cJSON_PrintUnformatted(pj);
            cJSON_Delete(pj);
            if (ps) { AgentApiPushEvent("recon.synced", ps); free(ps); }
        }
    }
    {
        char* resp = RespJson(ok, msg, evid, caseid, duplicated);
        if (resp) {
            SendHttp(cs, http, "application/json; charset=utf-8", resp);
            free(resp);
        } else {
            ReplyMsg(cs, 500, "内存不足");
        }
    }
    if (root) cJSON_Delete(root);
    free(result_json);
    free(desc);
    free(evid);
    free(caseid);
}

/* ---- HTTP 连接处理 ------------------------------------------------------- */

/* Origin/Host 防护拒绝：HTTP 403 + 统一 JSON 错误码（保留 CORS 头由 SendHttp 负责） */
static void SendOriginForbidden(SOCKET cs) {
    SendHttp(cs, 403, "application/json; charset=utf-8",
             "{\"ok\":false,\"code\":\"E_ORIGIN_FORBIDDEN\",\"message\":\"请求来源不被允许\"}");
}

static void HandleClient(SOCKET cs) {
    DWORD tmo = SYNC_RECV_TIMEOUT_MS;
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
    if (!GetRequestLine(c.buf, head_end, method, sizeof(method), path, sizeof(path))) {
        ReplyMsg(cs, 400, "请求行无效");
        ConnFree(&c);
        return;
    }
    char* qmark = strchr(path, '?');
    if (qmark) *qmark = 0;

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

    int is_ping = (strcmp(method, "GET") == 0 && strcmp(path, "/ping") == 0);
    int is_sync = (strcmp(method, "POST") == 0 && strcmp(path, "/recon/sync") == 0);

    if (!is_ping && !is_sync) {
        if (strcmp(path, "/ping") == 0 || strcmp(path, "/recon/sync") == 0)
            ReplyMsg(cs, 405, "方法不允许");
        else
            ReplyMsg(cs, 404, "接口不存在");
        ConnFree(&c);
        return;
    }

    if (is_ping) {
        SendHttp(cs, 200, "text/plain; charset=utf-8", "xizhao-sync ok");
        ConnFree(&c);
        return;
    }

    /* 先完成路由与令牌校验再读取请求体：未认证请求不得占用读体资源 */
    char token[256] = {0};
    GetHeader(c.buf, head_end, "X-Sync-Token", token, sizeof(token));
    if (!g_db) {
        ReplyMsg(cs, 500, "数据库未就绪");
        ConnFree(&c);
        return;
    }
    if (!SyncTokenCheck(token, PeerIsLoopback(cs))) {
        ReplyMsg(cs, 401, "令牌校验失败");
        ConnFree(&c);
        return;
    }

    /* POST /recon/sync：必须有 Content-Length，且不超过 2MB */
    char clbuf[64] = {0};
    if (!GetHeader(c.buf, head_end, "Content-Length", clbuf, sizeof(clbuf))) {
        ReplyMsg(cs, 411, "缺少 Content-Length");
        ConnFree(&c);
        return;
    }
    char* endp = NULL;
    long long cl = _strtoi64(clbuf, &endp, 10);
    if (!endp || endp == clbuf || cl < 0 || *endp) {
        ReplyMsg(cs, 400, "Content-Length 无效");
        ConnFree(&c);
        return;
    }
    if (cl > SYNC_MAX_BODY) {
        ReplyMsg(cs, 413, "请求体超过 2MB 限制");
        ConnFree(&c);
        return;
    }

    /* 兼容 Expect: 100-continue，避免客户端等待导致读取超时 */
    {
        char expect[64] = {0};
        if (GetHeader(c.buf, head_end, "Expect", expect, sizeof(expect)) &&
            _stricmp(expect, "100-continue") == 0) {
            SendAll(cs, "HTTP/1.1 100 Continue\r\n\r\n", 25);
        }
    }

    char* body = NULL;
    if (!ReadBodyLen(&c, (int)cl, &body, ND_BODY_TOTAL_MS, ND_BODY_IDLE_MS)) {
        ReplyMsg(cs, c.timed_out ? 408 : 400, c.timed_out ? "请求体读取超时" : "读取请求体失败");
        ConnFree(&c);
        return;
    }

    HandleSync(cs, body, (int)cl, token, PeerIsLoopback(cs));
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

int SyncServerStart(int port, char* err, int ecap) {
    if (err && ecap > 0) err[0] = 0;
    if (g_running) return 1;
    if (port <= 0) port = SYNC_DEFAULT_PORT;
    if (port > 65535) {
        SetErr(err, ecap, "端口无效：%d", port);
        return 0;
    }

    if (!g_locks_ready) {
        InitializeCriticalSection(&g_sock_lock);
        InitializeCriticalSection(&g_db_lock);
        g_locks_ready = 1;
    }

    WSADATA wsa;
    int wr = WSAStartup(MAKEWORD(2, 2), &wsa);
    if (wr != 0) {
        SetErr(err, ecap, "WSAStartup 失败（错误码 %d）", wr);
        return 0;
    }
    g_wsa_ready = 1;

    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) {
        int e = WSAGetLastError();
        WSACleanup();
        g_wsa_ready = 0;
        SetErr(err, ecap, "创建监听套接字失败（错误码 %d）", e);
        return 0;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((u_short)port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    /* Windows 使用 SO_EXCLUSIVEADDRUSE 独占端口；鸿蒙/Linux 用 SO_REUSEADDR 仅放行 TIME_WAIT */
    XZ_LISTEN_SET_ADDR_OPT(ls);
    if (bind(ls, (struct sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
        int e = WSAGetLastError();
        closesocket(ls);
        WSACleanup();
        g_wsa_ready = 0;
        SetErr(err, ecap, "绑定端口 %d 失败（错误码 %d）%s", port, e,
               XZ_IS_ADDR_BUSY(e) ? "：端口已被占用，可能已有犀照实例或程序在监听" : "");
        return 0;
    }
    if (listen(ls, SOMAXCONN) == SOCKET_ERROR) {
        int e = WSAGetLastError();
        closesocket(ls);
        WSACleanup();
        g_wsa_ready = 0;
        SetErr(err, ecap, "监听端口 %d 失败（错误码 %d）", port, e);
        return 0;
    }

    EnterCriticalSection(&g_sock_lock);
    g_listen = ls;
    for (int i = 0; i < SRV_MAX_CONN; i++) { g_clients[i] = INVALID_SOCKET; g_client_threads[i] = NULL; }
    g_active_conns = 0;
    g_stop = 0;
    g_running = 1;
    LeaveCriticalSection(&g_sock_lock);

    if (g_db) {
        DbLock();
        EnsureSyncTables();
        DbUnlock();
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
        SetErr(err, ecap, "创建接收线程失败（错误码 %d）", e);
        return 0;
    }
    return 1;
}

void SyncServerStop(void) {
    SOCKET ls = INVALID_SOCKET;
    SOCKET victims[SRV_MAX_CONN];
    if (!g_locks_ready) return;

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

int SyncServerRunning(void) {
    return g_running ? 1 : 0;
}
