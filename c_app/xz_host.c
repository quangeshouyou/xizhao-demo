/* xz_host.c - 犀照「宿主电脑感知与操控」桌面端实现（Windows 11）
 *
 * 契约：E:\yixiang\research_lab\host_contract.md（与鸿蒙端对齐）
 * 入口：XzHostActionEx(name,args,user,role)；由 data_cmds.inc / agent_api(/host/action) 调用。
 * 模块划分（本文件内）：
 *   1. 基础工具 / 配置 / 权限 / 数据库 / 审计
 *   2. 截图（GDI + WIC PNG）、显示器、窗口、进程、系统信息、音量、剪贴板、文件搜索、视觉 OCR
 *   3. 宿主操控 host.act（鼠标/键盘/窗口/启动/剪贴板/音量/Shell 白名单/等待/截图）
 *   4. 蜂群规划 host.plan（五专家并行：规则+LLM / 感知 / 执行 / 验证 / 安全审查）
 *   5. 任务队列 host.run / host.task.*（异步调度、确认令牌、暂停/取消/急停/重试/编辑/重放）
 *   6. 主动监控 host.watch.*（资源/窗口/文件/提醒，节流去重）
 *   7. 配置 / 审计 / 导出 / 截图读取
 * 说明：全部为真实 Windows API 操作；不可用能力诚实返回错误，不伪造成功。
 */
#define _CRT_SECURE_NO_WARNINGS
#define _WIN32_WINNT 0x0A00
#include <winsock2.h>
#include <windows.h>
#include <wincodec.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <iphlpapi.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <mmsystem.h>
#include <wincrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h>
#include <stdarg.h>
#include <math.h>
#include "cJSON.h"
#include "db.h"
#include "ai.h"
#include "vision_ai.h"
#include "proactive_brain.h"
#include "xz_host.h"

#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "psapi.lib")
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "ws2_32.lib")

/* ================================================================== */
/* 1. 基础工具                                                         */
/* ================================================================== */

static void HCpy(char* dst, int cap, const char* src) {
    if (!dst || cap <= 0) return;
    if (!src) src = "";
    _snprintf(dst, (size_t)cap, "%s", src);
    dst[cap - 1] = 0;
}
static char* HDup(const char* s) { return _strdup(s ? s : ""); }
static void HTrim(char* s) {
    char* p = s;
    size_t n;
    if (!s) return;
    while (*p && (unsigned char)*p <= ' ') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    n = strlen(s);
    while (n > 0 && (unsigned char)s[n - 1] <= ' ') s[--n] = 0;
}
static void HClipUtf8(char* dst, int cap, const char* src, int maxBytes) {
    int n;
    if (!dst || cap <= 0) return;
    dst[0] = 0;
    if (!src) return;
    n = (int)strlen(src);
    if (n > maxBytes) n = maxBytes;
    if (n >= cap) n = cap - 1;
    if (n < 0) n = 0;
    if (n < (int)strlen(src)) while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    memcpy(dst, src, (size_t)n);
    dst[n] = 0;
}
static void HAppend(char* buf, int cap, const char* fmt, ...) {
    size_t len;
    va_list ap;
    if (!buf || cap <= 0) return;
    len = strlen(buf);
    if (len >= (size_t)cap - 1) return;
    va_start(ap, fmt);
    _vsnprintf(buf + len, (size_t)cap - len, fmt, ap);
    va_end(ap);
    buf[cap - 1] = 0;
}
static int HStrcmpI(const char* a, const char* b) { return _stricmp(a ? a : "", b ? b : ""); }
static int HHasAny(const char* text, const char* const* kws, int n) {
    int i;
    if (!text) return 0;
    for (i = 0; i < n; i++) if (kws[i] && kws[i][0] && strstr(text, kws[i])) return 1;
    return 0;
}
static const char* HStr(cJSON* o, const char* k) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (v && cJSON_IsString(v) && v->valuestring) return v->valuestring;
    return "";
}
static int HInt(cJSON* o, const char* k, int def) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (!v) return def;
    if (cJSON_IsNumber(v)) return (int)v->valuedouble;
    if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) return atoi(v->valuestring);
    if (cJSON_IsBool(v)) return cJSON_IsTrue(v) ? 1 : 0;
    return def;
}
static double HNum(cJSON* o, const char* k, double def) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (!v) return def;
    if (cJSON_IsNumber(v)) return v->valuedouble;
    if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) return atof(v->valuestring);
    return def;
}
static int HBool(cJSON* o, const char* k, int def) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (!v) return def;
    if (cJSON_IsBool(v)) return cJSON_IsTrue(v) ? 1 : 0;
    if (cJSON_IsNumber(v)) return v->valuedouble != 0.0 ? 1 : 0;
    if (cJSON_IsString(v) && v->valuestring) {
        const char* s = v->valuestring;
        if (!_stricmp(s, "true") || !strcmp(s, "1") || !_stricmp(s, "yes") || !_stricmp(s, "on")) return 1;
        if (!_stricmp(s, "false") || !strcmp(s, "0") || !_stricmp(s, "no") || !_stricmp(s, "off")) return 0;
    }
    return def;
}
static void HJText(cJSON* o, const char* k, char* out, int cap) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    out[0] = 0;
    if (!v) return;
    if (cJSON_IsString(v) && v->valuestring) HCpy(out, cap, v->valuestring);
    else if (cJSON_IsNumber(v)) _snprintf(out, (size_t)cap, "%.0f", v->valuedouble);
    else if (cJSON_IsBool(v)) HCpy(out, cap, cJSON_IsTrue(v) ? "1" : "0");
    out[cap - 1] = 0;
}
static long long HTick(void) { return (long long)GetTickCount64(); }
static char* HPrint(cJSON* o) {
    char* s;
    if (!o) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s ? s : _strdup("{\"ok\":false,\"message\":\"序列化失败\"}");
}
static char* HPrintKeep(cJSON* o) {
    char* s = cJSON_PrintUnformatted(o);
    return s ? s : _strdup("{}");
}
/* UTF-8 → 宽字符（malloc） */
static wchar_t* HU8W(const char* s) {
    int n;
    wchar_t* w;
    if (!s) s = "";
    n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n <= 0) n = 1;
    w = (wchar_t*)malloc((size_t)n * sizeof(wchar_t));
    if (!w) return NULL;
    if (n == 1) w[0] = 0;
    else MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}
/* 宽字符 → UTF-8（malloc） */
static char* HWU8(const wchar_t* w) {
    int n;
    char* s;
    if (!w) return _strdup("");
    n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (n <= 0) return _strdup("");
    s = (char*)malloc((size_t)n + 1);
    if (!s) return _strdup("");
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
    s[n] = 0;
    return s;
}
static void HExeDirW(wchar_t* out, int cap) {
    GetModuleFileNameW(NULL, out, (DWORD)cap);
    {
        wchar_t* sl = wcsrchr(out, L'\\');
        if (sl) *sl = 0;
    }
    out[cap - 1] = 0;
}

/* ---------- Base64 ---------- */
static char* HB64Encode(const unsigned char* data, int len) {
    DWORD need = 0;
    char* out;
    if (!data || len <= 0) return _strdup("");
    if (!CryptBinaryToStringA(data, (DWORD)len, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, NULL, &need))
        return NULL;
    if (need == 0) need = 1;
    out = (char*)malloc((size_t)need + 1);
    if (!out) return NULL;
    if (!CryptBinaryToStringA(data, (DWORD)len, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, out, &need)) {
        free(out);
        return NULL;
    }
    out[need] = 0;
    return out;
}
static unsigned char* HB64Decode(const char* s, int* outLen) {
    DWORD need = 0;
    unsigned char* out;
    *outLen = 0;
    if (!s || !s[0]) return NULL;
    if (!CryptStringToBinaryA(s, 0, CRYPT_STRING_BASE64, NULL, &need, NULL, NULL)) return NULL;
    if (need == 0) return NULL;
    out = (unsigned char*)malloc((size_t)need + 1);
    if (!out) return NULL;
    if (!CryptStringToBinaryA(s, 0, CRYPT_STRING_BASE64, out, &need, NULL, NULL)) {
        free(out);
        return NULL;
    }
    out[need] = 0;
    *outLen = (int)need;
    return out;
}

/* ---------- 配置 ---------- */
static const char* H_DEFAULT_CFG =
    "{\"mode\":\"standard\",\"allow_shell\":true,\"confirm_ttl_s\":120,\"max_steps\":8,"
    "\"step_timeout_ms\":15000,\"task_timeout_ms\":120000,\"sense_min_interval_ms\":150,"
    "\"clipboard_redact\":true,\"vision_enabled\":true,\"watch_enabled\":true,"
    "\"whitelist_dirs\":[]}";

static void HConfigFillDefaults(cJSON* o) {
    cJSON* d = cJSON_Parse(H_DEFAULT_CFG);
    cJSON* it = NULL;
    if (!o || !d) { if (d) cJSON_Delete(d); return; }
    cJSON_ArrayForEach(it, d) {
        if (!cJSON_GetObjectItemCaseSensitive(o, it->string)) {
            cJSON_AddItemToObject(o, it->string, cJSON_Duplicate(it, 1));
        }
    }
    cJSON_Delete(d);
}
static cJSON* HConfigLoad(void) {
    char buf[8192] = {0};
    cJSON* o = NULL;
    if (AiGetSetting("host_config", buf, (int)sizeof(buf)) && buf[0]) o = cJSON_Parse(buf);
    if (!o || !cJSON_IsObject(o)) { if (o) cJSON_Delete(o); o = cJSON_CreateObject(); }
    HConfigFillDefaults(o);
    return o;
}
static int HConfigSave(cJSON* cfg) {
    char* js = cJSON_PrintUnformatted(cfg);
    int ok;
    if (!js) return 0;
    ok = AiSetSetting("host_config", js);
    free(js);
    return ok;
}
static void HModeNorm(const char* in, char* out, int cap) {
    if (in && (!_stricmp(in, "readonly") || !strcmp(in, "只读"))) HCpy(out, cap, "readonly");
    else if (in && (!_stricmp(in, "full") || !strcmp(in, "完全"))) HCpy(out, cap, "full");
    else HCpy(out, cap, "standard");
}
static void HRoleNorm(const char* in, char* out, int cap) {
    if (in && !_stricmp(in, "admin")) HCpy(out, cap, "admin");
    else if (in && (!_stricmp(in, "operator") || !_stricmp(in, "oper"))) HCpy(out, cap, "operator");
    else if (in && !_stricmp(in, "viewer")) HCpy(out, cap, "viewer");
    else HCpy(out, cap, "viewer");
}

typedef struct {
    char actor[80];
    char role[16];
    char cfg_mode[16];
    char eff[16];
    int admin, operator, viewer;
    int allow_shell;
    int confirm_ttl_s;
    int max_steps;
    int step_timeout_ms;
    int task_timeout_ms;
    int sense_min_ms;
    int clipboard_redact;
    int vision_enabled;
    int watch_enabled;
} HostPerm;

static void HPermBuild(const char* user, const char* roleIn, HostPerm* p) {
    cJSON* cfg = HConfigLoad();
    char mode[16] = "standard";
    memset(p, 0, sizeof(*p));
    HCpy(p->actor, (int)sizeof(p->actor), (user && user[0]) ? user : "admin");
    HRoleNorm(roleIn, p->role, (int)sizeof(p->role));
    p->admin = !strcmp(p->role, "admin");
    p->operator = !strcmp(p->role, "operator");
    p->viewer = !strcmp(p->role, "viewer");
    HModeNorm(HStr(cfg, "mode"), mode, (int)sizeof(mode));
    HCpy(p->cfg_mode, (int)sizeof(p->cfg_mode), mode);
    if (p->viewer) HCpy(p->eff, (int)sizeof(p->eff), "readonly");
    else if (p->operator) HCpy(p->eff, (int)sizeof(p->eff), (!strcmp(mode, "full") || !strcmp(mode, "readonly")) ? (mode[0] ? (strcmp(mode, "full") ? "readonly" : "standard") : "standard") : "standard");
    else HCpy(p->eff, (int)sizeof(p->eff), mode);
    /* operator 最高 standard：把 full 降级为 standard */
    if (p->operator && strcmp(p->eff, "readonly") != 0) HCpy(p->eff, (int)sizeof(p->eff), "standard");
    p->allow_shell = HBool(cfg, "allow_shell", 1);
    p->confirm_ttl_s = HInt(cfg, "confirm_ttl_s", 120);
    if (p->confirm_ttl_s < 10 || p->confirm_ttl_s > 3600) p->confirm_ttl_s = 120;
    p->max_steps = HInt(cfg, "max_steps", 8);
    if (p->max_steps < 1 || p->max_steps > 20) p->max_steps = 8;
    p->step_timeout_ms = HInt(cfg, "step_timeout_ms", 15000);
    if (p->step_timeout_ms < 500 || p->step_timeout_ms > 180000) p->step_timeout_ms = 15000;
    p->task_timeout_ms = HInt(cfg, "task_timeout_ms", 120000);
    if (p->task_timeout_ms < 1000 || p->task_timeout_ms > 900000) p->task_timeout_ms = 120000;
    p->sense_min_ms = HInt(cfg, "sense_min_interval_ms", 150);
    if (p->sense_min_ms < 0 || p->sense_min_ms > 5000) p->sense_min_ms = 150;
    p->clipboard_redact = HBool(cfg, "clipboard_redact", 1);
    p->vision_enabled = HBool(cfg, "vision_enabled", 1);
    p->watch_enabled = HBool(cfg, "watch_enabled", 1);
    cJSON_Delete(cfg);
}

/* ---------- 统一响应信封 ---------- */
static cJSON* HEnv(const char* action, const HostPerm* p, const char* risk) {
    cJSON* o = cJSON_CreateObject();
    cJSON* pm = cJSON_CreateObject();
    char ts[32];
    NowStr(ts, (int)sizeof(ts));
    cJSON_AddBoolToObject(o, "ok", 0);
    cJSON_AddStringToObject(o, "action", action ? action : "");
    cJSON_AddStringToObject(o, "code", "OK");
    cJSON_AddStringToObject(o, "message", "");
    cJSON_AddStringToObject(pm, "role", p ? p->role : "viewer");
    cJSON_AddStringToObject(pm, "mode", p ? p->cfg_mode : "standard");
    cJSON_AddStringToObject(pm, "effective", p ? p->eff : "readonly");
    cJSON_AddItemToObject(o, "permission", pm);
    cJSON_AddStringToObject(o, "risk", risk ? risk : "low");
    cJSON_AddItemToObject(o, "result", cJSON_CreateObject());
    cJSON_AddItemToObject(o, "evidence", cJSON_CreateObject());
    cJSON_AddItemToObject(o, "error", cJSON_CreateNull());
    cJSON_AddBoolToObject(o, "need_confirm", 0);
    cJSON_AddStringToObject(o, "confirm_token", "");
    cJSON_AddStringToObject(o, "ts", ts);
    return o;
}
static void HSetErr(cJSON* env, const char* code, const char* msg) {
    cJSON* e;
    if (!env) return;
    cJSON_Delete(cJSON_DetachItemFromObjectCaseSensitive(env, "error"));
    e = cJSON_CreateObject();
    cJSON_AddStringToObject(e, "code", code ? code : "E_INTERNAL");
    cJSON_AddStringToObject(e, "message", msg ? msg : "操作失败");
    cJSON_AddItemToObject(env, "error", e);
    cJSON_ReplaceItemInObjectCaseSensitive(env, "ok", cJSON_CreateFalse());
    cJSON_ReplaceItemInObjectCaseSensitive(env, "code", cJSON_CreateString(code ? code : "E_INTERNAL"));
    cJSON_ReplaceItemInObjectCaseSensitive(env, "message", cJSON_CreateString(msg ? msg : "操作失败"));
}
static void HSetOk(cJSON* env, const char* msg) {
    if (!env) return;
    cJSON_ReplaceItemInObjectCaseSensitive(env, "ok", cJSON_CreateTrue());
    cJSON_ReplaceItemInObjectCaseSensitive(env, "code", cJSON_CreateString("OK"));
    if (msg) cJSON_ReplaceItemInObjectCaseSensitive(env, "message", cJSON_CreateString(msg));
}

/* ================================================================== */
/* 数据库表与初始化                                                    */
/* ================================================================== */

static CRITICAL_SECTION g_host_cs;
static LONG g_host_cs_init = 0;
static LONG g_host_inited = 0;
static LONG g_host_sched_started = 0;
static LONG g_host_watch_started = 0;
static LONG g_host_estop = 0;
static HANDLE g_host_sched_thread = NULL;
static HANDLE g_host_watch_thread = NULL;
static char g_host_last_task[80] = "";

static void HCsEnter(void) {
    if (InterlockedCompareExchange(&g_host_cs_init, 1, 0) == 0) InitializeCriticalSection(&g_host_cs);
    else while (InterlockedCompareExchange(&g_host_cs_init, 2, 1) == 0) Sleep(0);
    EnterCriticalSection(&g_host_cs);
}
static void HCsLeave(void) { LeaveCriticalSection(&g_host_cs); }

static void HostEnsureTables(void) {
    const char* sqls[] = {
        "CREATE TABLE IF NOT EXISTS host_tasks("
        "id TEXT PRIMARY KEY, goal TEXT, title TEXT, status TEXT, risk TEXT, permission TEXT,"
        "actor TEXT, role TEXT, case_id TEXT, planner TEXT,"
        "steps_total INTEGER DEFAULT 0, steps_done INTEGER DEFAULT 0, approved INTEGER DEFAULT 0,"
        "plan_json TEXT, result_json TEXT, error TEXT,"
        "created_at TEXT, started_at TEXT, finished_at TEXT, duration_ms INTEGER DEFAULT 0)",
        "CREATE INDEX IF NOT EXISTS ix_host_tasks_created ON host_tasks(created_at)",
        "CREATE TABLE IF NOT EXISTS host_task_steps("
        "id INTEGER PRIMARY KEY AUTOINCREMENT, task_id TEXT, idx INTEGER, title TEXT,"
        "tool TEXT, op TEXT, args_json TEXT, status TEXT DEFAULT 'pending', risk TEXT,"
        "confirm_state TEXT DEFAULT 'auto', result_json TEXT, evidence_json TEXT, verify_json TEXT,"
        "error TEXT, attempts INTEGER DEFAULT 0, started_at TEXT, finished_at TEXT, duration_ms INTEGER DEFAULT 0)",
        "CREATE INDEX IF NOT EXISTS ix_host_task_steps_task ON host_task_steps(task_id, idx)",
        "CREATE TABLE IF NOT EXISTS host_confirm("
        "token TEXT PRIMARY KEY, actor TEXT, action TEXT, args_hash TEXT, risk TEXT,"
        "created_at TEXT, expires_at TEXT, used INTEGER DEFAULT 0, used_at TEXT, detail TEXT)",
        "CREATE TABLE IF NOT EXISTS host_audit("
        "seq INTEGER PRIMARY KEY AUTOINCREMENT, at TEXT, actor TEXT, role TEXT, action TEXT,"
        "op TEXT, task_id TEXT, params TEXT, result TEXT, code TEXT, ok INTEGER,"
        "duration_ms INTEGER DEFAULT 0, risk TEXT)",
        "CREATE INDEX IF NOT EXISTS ix_host_audit_task ON host_audit(task_id)",
        "CREATE TABLE IF NOT EXISTS host_watches("
        "id TEXT PRIMARY KEY, name TEXT, kind TEXT, config_json TEXT, enabled INTEGER DEFAULT 1,"
        "interval_s INTEGER DEFAULT 30, cooldown_s INTEGER DEFAULT 120, actor TEXT,"
        "created_at TEXT, last_check_at TEXT, last_fire_at TEXT, last_state TEXT)",
        "CREATE TABLE IF NOT EXISTS host_watch_events("
        "seq INTEGER PRIMARY KEY AUTOINCREMENT, watch_id TEXT, at TEXT, kind TEXT,"
        "title TEXT, detail TEXT, data_json TEXT, acked INTEGER DEFAULT 0)",
        "CREATE INDEX IF NOT EXISTS ix_host_watch_events_w ON host_watch_events(watch_id)",
        "CREATE TABLE IF NOT EXISTS host_shots("
        "id TEXT PRIMARY KEY, path TEXT, rel_path TEXT, thumb_path TEXT, thumb_rel TEXT,"
        "width INTEGER, height INTEGER, bytes INTEGER, kind TEXT, actor TEXT,"
        "task_id TEXT, created_at TEXT)",
        NULL
    };
    int i;
    for (i = 0; sqls[i]; i++) DbRun(sqls[i], NULL, 0);
}

/* 服务重启后：将遗留的非终态任务标记为失败（历史保留可查） */
static void HostRecoverStale(void) {
    char ts[32];
    NowStr(ts, (int)sizeof(ts));
    DbRun("UPDATE host_tasks SET status='failed', error='服务重启中断', finished_at=? "
          "WHERE status IN ('queued','running','paused')", (const char*[]){ ts }, 1);
}

static int HostAuditInsert(const char* actor, const char* role, const char* action, const char* op,
                           const char* task_id, const char* risk, const char* params,
                           const char* result_summary, int ok, const char* code, long long ms) {
    char ts[32], paramsCut[900], resCut[500], detail[1400], auditAct[96];
    const char* ps[13];
    char msStr[32], okStr[8];
    NowStr(ts, (int)sizeof(ts));
    HClipUtf8(paramsCut, (int)sizeof(paramsCut), params ? params : "", 600);
    HClipUtf8(resCut, (int)sizeof(resCut), result_summary ? result_summary : "", 360);
    _snprintf(auditAct, sizeof(auditAct), "HOST_%s", action ? action : "ACTION");
    auditAct[sizeof(auditAct) - 1] = 0;
    _snprintf(detail, sizeof(detail), "%s|op=%s|task=%s|ok=%d|code=%s|ms=%lld|params=%s|result=%s",
              action ? action : "", op ? op : "", task_id ? task_id : "", ok,
              code ? code : "", ms, paramsCut, resCut);
    detail[sizeof(detail) - 1] = 0;
    _snprintf(msStr, sizeof(msStr), "%lld", ms);
    _snprintf(okStr, sizeof(okStr), "%d", ok ? 1 : 0);
    ps[0] = ts; ps[1] = actor ? actor : ""; ps[2] = role ? role : ""; ps[3] = action ? action : "";
    ps[4] = op ? op : ""; ps[5] = task_id ? task_id : ""; ps[6] = paramsCut; ps[7] = resCut;
    ps[8] = code ? code : ""; ps[9] = okStr; ps[10] = msStr; ps[11] = risk ? risk : "low"; ps[12] = ts;
    (void)ps;
    DbRun("INSERT INTO host_audit(at,actor,role,action,op,task_id,params,result,code,ok,duration_ms,risk) "
          "VALUES(?,?,?,?,?,?,?,?,?,?,?,?)",
          (const char*[]){ ts, actor ? actor : "", role ? role : "", action ? action : "",
                           op ? op : "", task_id ? task_id : "", paramsCut, resCut,
                           code ? code : "", ok ? "1" : "0", msStr, risk ? risk : "low" }, 12);
    Audit(actor ? actor : "", auditAct, "host",
          (task_id && task_id[0]) ? task_id : (op ? op : ""), detail);
    return 1;
}

/* 参数脱敏（type/clipboard_set 的文本不落明文） */
static char* HParamsRedacted(const char* name, cJSON* args) {
    cJSON* cp = args ? cJSON_Duplicate(args, 1) : cJSON_CreateObject();
    char* js;
    if (!cp) return HDup("{}");
    {
        const char* op = HStr(cp, "op");
        if (!op[0]) op = HStr(cp, "action");
        if (!strcmp(op, "type") || !strcmp(op, "clipboard_set")) {
            cJSON* tx = cJSON_GetObjectItemCaseSensitive(cp, "text");
            if (tx && cJSON_IsString(tx)) {
                char tmp[64];
                _snprintf(tmp, sizeof(tmp), "[redacted:len=%d]", (int)strlen(tx->valuestring));
                tmp[sizeof(tmp) - 1] = 0;
                cJSON_ReplaceItemInObjectCaseSensitive(cp, "text", cJSON_CreateString(tmp));
            }
        }
        if (!strcmp(name, "host.act")) {
            cJSON* cj = cJSON_GetObjectItemCaseSensitive(cp, "confirm");
            if (cj) cJSON_ReplaceItemInObjectCaseSensitive(cp, "confirm", cJSON_CreateString("[confirmed]"));
        }
    }
    js = HPrintKeep(cp);
    cJSON_Delete(cp);
    return js;
}

/* ================================================================== */
/* 2. 截图（GDI + WIC PNG）、显示器                                    */
/* ================================================================== */

typedef struct {
    unsigned char* bgra;
    int w, h, stride;
} HShot;

typedef struct {
    int index, x, y, w, h, primary, dpi;
    char device[64];
} HMon;

typedef HRESULT (WINAPI *PFnGetDpiForMonitor)(HMONITOR, int, UINT*, UINT*);
static PFnGetDpiForMonitor g_host_dpi_fn = NULL;
static int g_host_dpi_inited = 0;

static int HMonDpi(HMONITOR hm) {
    if (!g_host_dpi_inited) {
        HMODULE sh = LoadLibraryW(L"shcore.dll");
        if (sh) g_host_dpi_fn = (PFnGetDpiForMonitor)GetProcAddress(sh, "GetDpiForMonitor");
        g_host_dpi_inited = 1;
    }
    if (g_host_dpi_fn && hm) {
        UINT dx = 96, dy = 96;
        if (SUCCEEDED(g_host_dpi_fn(hm, 0, &dx, &dy)) && dx >= 48 && dx <= 960) return (int)dx;
    }
    return 96;
}

typedef struct { HMon* arr; int cap; int count; } HMonEnumCtx;
static BOOL CALLBACK HMonEnumProc(HMONITOR hm, HDC hdc, LPRECT rc, LPARAM lp) {
    HMonEnumCtx* c = (HMonEnumCtx*)lp;
    (void)hdc; (void)rc;
    if (c->count < c->cap) {
        MONITORINFOEXW mi;
        memset(&mi, 0, sizeof(mi));
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hm, (LPMONITORINFO)&mi)) {
            HMon* m = &c->arr[c->count];
            memset(m, 0, sizeof(*m));
            m->index = c->count;
            m->x = mi.rcMonitor.left;
            m->y = mi.rcMonitor.top;
            m->w = mi.rcMonitor.right - mi.rcMonitor.left;
            m->h = mi.rcMonitor.bottom - mi.rcMonitor.top;
            m->primary = (mi.dwFlags & MONITORINFOF_PRIMARY) ? 1 : 0;
            m->dpi = HMonDpi(hm);
            {
                char* d = HWU8(mi.szDevice);
                HCpy(m->device, (int)sizeof(m->device), d ? d : "");
                free(d);
            }
            c->count++;
        }
    }
    return TRUE;
}
static int HEnumMonitors(HMon* arr, int cap) {
    HMonEnumCtx c;
    c.arr = arr; c.cap = cap; c.count = 0;
    EnumDisplayMonitors(NULL, NULL, HMonEnumProc, (LPARAM)&c);
    return c.count;
}

static void HShotFree(HShot* s) {
    if (s && s->bgra) { free(s->bgra); s->bgra = NULL; }
    if (s) { s->w = 0; s->h = 0; s->stride = 0; }
}

/* 抓取虚拟屏幕坐标 (x,y,w,h) 的像素（BGRA，top-down） */
static int HCaptureRect(int x, int y, int w, int h, HShot* out) {
    HDC sdc, mdc;
    BITMAPINFO bmi;
    void* bits = NULL;
    HBITMAP hbmp;
    HGDIOBJ old;
    int i, n;
    memset(out, 0, sizeof(*out));
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384) return 0;
    sdc = GetDC(NULL);
    if (!sdc) return 0;
    mdc = CreateCompatibleDC(sdc);
    if (!mdc) { ReleaseDC(NULL, sdc); return 0; }
    memset(&bmi, 0, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h; /* top-down */
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    hbmp = CreateDIBSection(mdc, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!hbmp || !bits) {
        if (hbmp) DeleteObject(hbmp);
        DeleteDC(mdc); ReleaseDC(NULL, sdc);
        return 0;
    }
    old = SelectObject(mdc, hbmp);
    BitBlt(mdc, 0, 0, w, h, sdc, x, y, SRCCOPY | CAPTUREBLT);
    GdiFlush();
    out->w = w; out->h = h; out->stride = w * 4;
    out->bgra = (unsigned char*)malloc((size_t)w * h * 4);
    if (!out->bgra) {
        SelectObject(mdc, old); DeleteObject(hbmp); DeleteDC(mdc); ReleaseDC(NULL, sdc);
        return 0;
    }
    memcpy(out->bgra, bits, (size_t)w * h * 4);
    /* 强制 alpha = 255（BitBlt 未定义 alpha，避免 PNG 透明） */
    n = w * h;
    for (i = 0; i < n; i++) out->bgra[i * 4 + 3] = 255;
    SelectObject(mdc, old);
    DeleteObject(hbmp);
    DeleteDC(mdc);
    ReleaseDC(NULL, sdc);
    return 1;
}

/* 缩放（双线性，BGRA） */
static int HScaleShot(const HShot* src, int maxW, int maxH, HShot* dst) {
    int dw, dh, x, y;
    double sx, sy;
    memset(dst, 0, sizeof(*dst));
    if (!src || !src->bgra || src->w <= 0 || src->h <= 0) return 0;
    dw = src->w; dh = src->h;
    if (maxW > 0 && dw > maxW) { dh = (int)((double)dh * maxW / dw + 0.5); dw = maxW; }
    if (maxH > 0 && dh > maxH) { dw = (int)((double)dw * maxH / dh + 0.5); dh = maxH; }
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    if (dw == src->w && dh == src->h) {
        dst->w = dw; dst->h = dh; dst->stride = dw * 4;
        dst->bgra = (unsigned char*)malloc((size_t)dw * dh * 4);
        if (!dst->bgra) return 0;
        memcpy(dst->bgra, src->bgra, (size_t)dw * dh * 4);
        return 1;
    }
    dst->w = dw; dst->h = dh; dst->stride = dw * 4;
    dst->bgra = (unsigned char*)malloc((size_t)dw * dh * 4);
    if (!dst->bgra) return 0;
    sx = (double)src->w / (double)dw;
    sy = (double)src->h / (double)dh;
    for (y = 0; y < dh; y++) {
        double fy = (y + 0.5) * sy - 0.5;
        int y0 = (int)floor(fy), y1;
        double wy;
        if (y0 < 0) { y0 = 0; fy = 0; }
        y1 = y0 + 1; if (y1 >= src->h) y1 = src->h - 1;
        wy = fy - y0; if (wy < 0) wy = 0; if (wy > 1) wy = 1;
        for (x = 0; x < dw; x++) {
            double fx = (x + 0.5) * sx - 0.5;
            int x0 = (int)floor(fx), x1;
            double wx;
            const unsigned char *p00, *p10, *p01, *p11;
            unsigned char* d = dst->bgra + (size_t)y * dst->stride + x * 4;
            int c;
            if (x0 < 0) { x0 = 0; fx = 0; }
            x1 = x0 + 1; if (x1 >= src->w) x1 = src->w - 1;
            wx = fx - x0; if (wx < 0) wx = 0; if (wx > 1) wx = 1;
            p00 = src->bgra + (size_t)y0 * src->stride + x0 * 4;
            p10 = src->bgra + (size_t)y0 * src->stride + x1 * 4;
            p01 = src->bgra + (size_t)y1 * src->stride + x0 * 4;
            p11 = src->bgra + (size_t)y1 * src->stride + x1 * 4;
            for (c = 0; c < 3; c++) {
                double v = (p00[c] * (1 - wx) + p10[c] * wx) * (1 - wy) +
                           (p01[c] * (1 - wx) + p11[c] * wx) * wy;
                int iv = (int)(v + 0.5);
                if (iv < 0) iv = 0; if (iv > 255) iv = 255;
                d[c] = (unsigned char)iv;
            }
            d[3] = 255;
        }
    }
    return 1;
}

/* 两个同尺寸截图差异百分比（抽样每 4 像素） */
static double HDiffPercent(const HShot* a, const HShot* b) {
    long long i, total = 0, diff = 0;
    int step, c;
    if (!a || !b || !a->bgra || !b->bgra || a->w != b->w || a->h != b->h) return -1.0;
    step = 4;
    for (i = 0; i < (long long)a->w * a->h; i += step) {
        int d = 0;
        for (c = 0; c < 3; c++) {
            int dv = (int)a->bgra[i * 4 + c] - (int)b->bgra[i * 4 + c];
            if (dv < 0) dv = -dv;
            if (dv > d) d = dv;
        }
        if (d > 12) diff++;
        total++;
    }
    return total > 0 ? (100.0 * (double)diff / (double)total) : 0.0;
}

/* WIC PNG 编码到内存（返回 malloc 字节；调用方 free） */
static unsigned char* HEncodePng(const unsigned char* bgra, int w, int h, int stride, int* outLen) {
    IWICImagingFactory* fac = NULL;
    IStream* stm = NULL;
    IWICBitmapEncoder* enc = NULL;
    IWICBitmapFrameEncode* frame = NULL;
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    unsigned char* out = NULL;
    HRESULT hr;
    int coInit = 0;
    *outLen = 0;
    hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (hr == S_OK || hr == S_FALSE) coInit = 1;
    if (FAILED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER,
                                &IID_IWICImagingFactory, (void**)&fac)) || !fac) goto done;
    if (FAILED(CreateStreamOnHGlobal(NULL, TRUE, &stm)) || !stm) goto done;
    if (FAILED(fac->lpVtbl->CreateEncoder(fac, &GUID_ContainerFormatPng, NULL, &enc)) || !enc) goto done;
    if (FAILED(enc->lpVtbl->Initialize(enc, stm, WICBitmapEncoderNoCache))) goto done;
    if (FAILED(enc->lpVtbl->CreateNewFrame(enc, &frame, NULL)) || !frame) goto done;
    if (FAILED(frame->lpVtbl->Initialize(frame, NULL))) goto done;
    if (FAILED(frame->lpVtbl->SetSize(frame, (UINT)w, (UINT)h))) goto done;
    if (FAILED(frame->lpVtbl->SetPixelFormat(frame, &fmt))) goto done;
    if (FAILED(frame->lpVtbl->WritePixels(frame, (UINT)h, (UINT)stride, (UINT)(stride * h), (BYTE*)bgra))) goto done;
    if (FAILED(frame->lpVtbl->Commit(frame))) goto done;
    if (FAILED(enc->lpVtbl->Commit(enc))) goto done;
    {
        STATSTG st;
        memset(&st, 0, sizeof(st));
        if (SUCCEEDED(stm->lpVtbl->Stat(stm, &st, STATFLAG_NONAME))) {
            LARGE_INTEGER sz;
            sz.QuadPart = (LONGLONG)st.cbSize.QuadPart;
            if (sz.QuadPart > 0 && sz.QuadPart < 64 * 1024 * 1024) {
                HGLOBAL hg = NULL;
                if (SUCCEEDED(GetHGlobalFromStream(stm, &hg)) && hg) {
                    void* p = GlobalLock(hg);
                    if (p) {
                        out = (unsigned char*)malloc((size_t)sz.QuadPart);
                        if (out) { memcpy(out, p, (size_t)sz.QuadPart); *outLen = (int)sz.QuadPart; }
                        GlobalUnlock(hg);
                    }
                }
            }
        }
    }
done:
    if (frame) frame->lpVtbl->Release(frame);
    if (enc) enc->lpVtbl->Release(enc);
    if (stm) stm->lpVtbl->Release(stm);
    if (fac) fac->lpVtbl->Release(fac);
    if (coInit) CoUninitialize();
    return out;
}

static int HWriteFileW(const wchar_t* path, const unsigned char* data, int len) {
    FILE* f = NULL;
    if (_wfopen_s(&f, path, L"wb") != 0 || !f) return 0;
    if (len > 0 && fwrite(data, 1, (size_t)len, f) != (size_t)len) { fclose(f); return 0; }
    fclose(f);
    return 1;
}
static unsigned char* HReadFileW(const wchar_t* path, int* outLen) {
    FILE* f = NULL;
    long sz;
    unsigned char* buf;
    *outLen = 0;
    if (_wfopen_s(&f, path, L"rb") != 0 || !f) return NULL;
    fseek(f, 0, SEEK_END);
    sz = ftell(f);
    if (sz < 0 || sz > 64 * 1024 * 1024) { fclose(f); return NULL; }
    rewind(f);
    buf = (unsigned char*)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return NULL; }
    buf[sz] = 0;
    fclose(f);
    *outLen = (int)sz;
    return buf;
}

static void HMakeDirW(const wchar_t* dir) {
    wchar_t tmp[MAX_PATH * 2];
    size_t i, n;
    _snwprintf(tmp, sizeof(tmp) / sizeof(tmp[0]), L"%s", dir ? dir : L"");
    tmp[sizeof(tmp) / sizeof(tmp[0]) - 1] = 0;
    n = wcslen(tmp);
    for (i = 0; i < n; i++) {
        if (tmp[i] == L'\\' || tmp[i] == L'/') {
            wchar_t c = tmp[i];
            if (i == 2 && tmp[1] == L':') continue; /* C:\ */
            tmp[i] = 0;
            if (tmp[0]) CreateDirectoryW(tmp, NULL);
            tmp[i] = c;
        }
    }
    CreateDirectoryW(tmp, NULL);
}
static void HHostDirW(wchar_t* out, int cap, const wchar_t* sub) {
    _snwprintf(out, (size_t)cap, L"%s\\host\\%s", g_dataDir[0] ? g_dataDir : L"data", sub ? sub : L"");
    out[cap - 1] = 0;
}

/* 保存截图到 data/host/shots，返回信息 JSON：{id,path,rel_path,width,height,bytes,kind} */
static cJSON* HSaveShot(const HShot* shot, int maxW, const char* kind, const char* actor, const char* task_id, int makeThumb) {
    HShot scaled, thumb;
    const HShot* use = shot;
    cJSON* info = cJSON_CreateObject();
    unsigned char* png = NULL;
    int pngLen = 0;
    wchar_t dirW[MAX_PATH * 2], pathW[MAX_PATH * 2], thumbW[MAX_PATH * 2];
    char id[64], fname[96], ts[32];
    char *pathU8 = NULL, *relU8 = NULL, *thumbU8 = NULL, *thumbRelU8 = NULL;
    wchar_t* wfn = NULL;
    memset(&scaled, 0, sizeof(scaled));
    memset(&thumb, 0, sizeof(thumb));
    NowStr(ts, (int)sizeof(ts));
    {
        char rnd[17];
        RandomHex(8, rnd, (int)sizeof(rnd));
        _snprintf(id, sizeof(id), "shot_%08lx_%s", (unsigned long)time(NULL), rnd);
        id[sizeof(id) - 1] = 0;
        _snprintf(fname, sizeof(fname), "%s.png", id);
        fname[sizeof(fname) - 1] = 0;
    }
    HHostDirW(dirW, (int)(sizeof(dirW) / sizeof(dirW[0])), L"shots");
    HMakeDirW(dirW);
    wfn = HU8W(fname);
    _snwprintf(pathW, sizeof(pathW) / sizeof(pathW[0]), L"%s\\%s", dirW, wfn ? wfn : L"shot.png");
    free(wfn);
    pathW[sizeof(pathW) / sizeof(pathW[0]) - 1] = 0;
    if (maxW > 0 && shot->w > maxW) {
        if (!HScaleShot(shot, maxW, 0, &scaled)) { cJSON_Delete(info); return NULL; }
        use = &scaled;
    }
    png = HEncodePng(use->bgra, use->w, use->h, use->stride, &pngLen);
    if (!png || pngLen <= 0) {
        if (png) free(png);
        HShotFree(&scaled);
        cJSON_Delete(info);
        return NULL;
    }
    if (!HWriteFileW(pathW, png, pngLen)) {
        free(png); HShotFree(&scaled); cJSON_Delete(info); return NULL;
    }
    pathU8 = HWU8(pathW);
    {
        char rel[256];
        _snprintf(rel, sizeof(rel), "host/shots/%s", fname);
        rel[sizeof(rel) - 1] = 0;
        relU8 = HDup(rel);
    }
    cJSON_AddStringToObject(info, "id", id);
    cJSON_AddStringToObject(info, "path", pathU8 ? pathU8 : "");
    cJSON_AddStringToObject(info, "rel_path", relU8 ? relU8 : "");
    cJSON_AddNumberToObject(info, "width", use->w);
    cJSON_AddNumberToObject(info, "height", use->h);
    cJSON_AddNumberToObject(info, "bytes", pngLen);
    cJSON_AddStringToObject(info, "kind", kind ? kind : "");
    /* 缩略图（可选） */
    if (makeThumb) {
        if (HScaleShot(use, 720, 0, &thumb)) {
            int tlen = 0;
            unsigned char* tp = HEncodePng(thumb.bgra, thumb.w, thumb.h, thumb.stride, &tlen);
            wchar_t* wid = HU8W(id);
            _snwprintf(thumbW, sizeof(thumbW) / sizeof(thumbW[0]), L"%s\\%s_t.png", dirW, wid ? wid : L"shot");
            free(wid);
            thumbW[sizeof(thumbW) / sizeof(thumbW[0]) - 1] = 0;
            if (tp && tlen > 0 && HWriteFileW(thumbW, tp, tlen)) {
                char rel[256];
                thumbU8 = HWU8(thumbW);
                _snprintf(rel, sizeof(rel), "host/shots/%s_t.png", id);
                rel[sizeof(rel) - 1] = 0;
                thumbRelU8 = HDup(rel);
                cJSON_AddStringToObject(info, "thumb_path", thumbU8 ? thumbU8 : "");
                cJSON_AddStringToObject(info, "thumb_rel", thumbRelU8 ? thumbRelU8 : "");
            }
            if (tp) free(tp);
        }
        HShotFree(&thumb);
    }
    /* 写 host_shots 表 */
    {
        char ts2[32], wS[16], hS[16], bS[16];
        char *tpU8 = thumbU8 ? thumbU8 : (char*)"", *trU8 = thumbRelU8 ? thumbRelU8 : (char*)"";
        NowStr(ts2, (int)sizeof(ts2));
        _snprintf(wS, sizeof(wS), "%d", use->w);
        _snprintf(hS, sizeof(hS), "%d", use->h);
        _snprintf(bS, sizeof(bS), "%d", pngLen);
        DbRun("INSERT OR REPLACE INTO host_shots(id,path,rel_path,thumb_path,thumb_rel,width,height,bytes,kind,actor,task_id,created_at) "
              "VALUES(?,?,?,?,?,?,?,?,?,?,?,?)",
              (const char*[]){ id, pathU8 ? pathU8 : "", relU8 ? relU8 : "", tpU8, trU8,
                               wS, hS, bS, kind ? kind : "",
                               actor ? actor : "", task_id ? task_id : "", ts2 }, 12);
    }
    free(png);
    free(pathU8); free(relU8); free(thumbU8); free(thumbRelU8);
    HShotFree(&scaled);
    return info;
}

/* 保存截图到指定目录/文件名（host.act screenshot save 用）；成功返回 info 或 NULL */
static cJSON* HSaveShotToFile(const HShot* shot, const wchar_t* dirW, const wchar_t* fileW,
                              const char* kind, const char* actor, const char* task_id,
                              char* err, int ecap) {
    cJSON* info = cJSON_CreateObject();
    unsigned char* png = NULL;
    int pngLen = 0;
    wchar_t pathW[MAX_PATH * 2];
    char id[64], ts[32];
    char* pu8 = NULL;
    char* fu8 = NULL;
    if (!shot || !dirW || !fileW) { cJSON_Delete(info); return NULL; }
    HMakeDirW(dirW);
    _snwprintf(pathW, sizeof(pathW) / sizeof(pathW[0]), L"%s\\%s", dirW, fileW);
    pathW[sizeof(pathW) / sizeof(pathW[0]) - 1] = 0;
    png = HEncodePng(shot->bgra, shot->w, shot->h, shot->stride, &pngLen);
    if (!png || pngLen <= 0) {
        if (png) free(png);
        if (err) HCpy(err, ecap, "PNG 编码失败");
        cJSON_Delete(info); return NULL;
    }
    if (!HWriteFileW(pathW, png, pngLen)) {
        free(png);
        if (err) HCpy(err, ecap, "截图写入失败");
        cJSON_Delete(info); return NULL;
    }
    {
        char rnd[17];
        RandomHex(8, rnd, (int)sizeof(rnd));
        _snprintf(id, sizeof(id), "shot_%08lx_%s", (unsigned long)time(NULL), rnd);
        id[sizeof(id) - 1] = 0;
    }
    NowStr(ts, (int)sizeof(ts));
    pu8 = HWU8(pathW);
    fu8 = HWU8(fileW);
    cJSON_AddStringToObject(info, "id", id);
    cJSON_AddStringToObject(info, "path", pu8 ? pu8 : "");
    cJSON_AddStringToObject(info, "name", fu8 ? fu8 : "");
    cJSON_AddNumberToObject(info, "width", shot->w);
    cJSON_AddNumberToObject(info, "height", shot->h);
    cJSON_AddNumberToObject(info, "bytes", pngLen);
    cJSON_AddStringToObject(info, "kind", kind ? kind : "screenshot");
    {
        char wS[16], hS[16], bS[16];
        _snprintf(wS, sizeof(wS), "%d", shot->w);
        _snprintf(hS, sizeof(hS), "%d", shot->h);
        _snprintf(bS, sizeof(bS), "%d", pngLen);
        DbRun("INSERT OR REPLACE INTO host_shots(id,path,rel_path,thumb_path,thumb_rel,width,height,bytes,kind,actor,task_id,created_at) "
              "VALUES(?,?,?,?,?,?,?,?,?,?,?,?)",
              (const char*[]){ id, pu8 ? pu8 : "", pu8 ? pu8 : "", "", "", wS, hS, bS,
                               kind ? kind : "screenshot", actor ? actor : "", task_id ? task_id : "", ts }, 12);
    }
    free(pu8); free(fu8); free(png);
    return info;
}

/* 读取保存的截图转 base64 */
static char* HShotBase64(const wchar_t* pathW, int* outLen, char* err, int ecap) {
    unsigned char* data;
    int len = 0;
    char* b64;
    data = HReadFileW(pathW, &len);
    if (!data) { if (err) HCpy(err, ecap, "截图文件不存在或读取失败"); return NULL; }
    b64 = HB64Encode(data, len);
    free(data);
    if (!b64) { if (err) HCpy(err, ecap, "base64 编码失败"); return NULL; }
    if (outLen) *outLen = len;
    return b64;
}

/* ================================================================== */
/* 窗口 / 进程 / 系统信息                                              */
/* ================================================================== */

static void HProcName(DWORD pid, char* out, int cap) {
    HANDLE h;
    wchar_t buf[MAX_PATH * 2];
    DWORD n = (DWORD)(sizeof(buf) / sizeof(buf[0]));
    char* u;
    const char* base;
    out[0] = 0;
    h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return;
    if (QueryFullProcessImageNameW(h, 0, buf, &n)) {
        u = HWU8(buf);
        base = strrchr(u ? u : "", '\\');
        base = base ? base + 1 : (u ? u : "");
        HCpy(out, cap, base);
        free(u);
    }
    CloseHandle(h);
}

static int HWindowIsApp(HWND h) {
    wchar_t cls[64] = {0};
    if (!IsWindowVisible(h)) return 0;
    if (GetWindow(h, GW_OWNER)) return 0;
    GetClassNameW(h, cls, 63);
    if (!_wcsicmp(cls, L"Progman") || !_wcsicmp(cls, L"WorkerW") || !_wcsicmp(cls, L"Shell_TrayWnd") ||
        !_wcsicmp(cls, L"Windows.UI.Core.CoreWindow") || !_wcsicmp(cls, L"ApplicationFrameWindow"))
        return 0;
    return 1;
}

/* 安全获取窗口标题：优先 InternalGetWindowText（不向窗口线程发送同步消息，避免跨线程死锁），
 * 失败时用 SendMessageTimeout 兜底（50ms，UI 挂起则放弃）。 */
static int HWinTitleW(HWND h, wchar_t* out, int cap) {
    int n = 0;
    if (!out || cap <= 0) return 0;
    out[0] = 0;
    if (!h) return 0;
    n = InternalGetWindowText(h, out, cap);
    if (n <= 0) {
        DWORD_PTR r = 0;
        if (SendMessageTimeoutW(h, WM_GETTEXT, (WPARAM)cap, (LPARAM)out, SMTO_ABORTIFHUNG | SMTO_BLOCK, 50, &r) && r > 0)
            n = (int)r;
    }
    if (n < 0) n = 0;
    if (n >= cap) n = cap - 1;
    out[cap - 1] = 0;
    return (int)wcslen(out);
}
static cJSON* HWindowInfoJson(HWND h, HWND fg) {
    cJSON* o = cJSON_CreateObject();
    wchar_t wt[512] = {0};
    RECT rc;
    DWORD pid = 0;
    char proc[128] = {0};
    HWinTitleW(h, wt, 512);
    GetWindowThreadProcessId(h, &pid);
    HProcName(pid, proc, (int)sizeof(proc));
    GetWindowRect(h, &rc);
    cJSON_AddNumberToObject(o, "hwnd", (double)(long long)(intptr_t)h);
    cJSON_AddStringToObject(o, "title", HWU8(wt));
    cJSON_AddStringToObject(o, "process", proc);
    cJSON_AddNumberToObject(o, "pid", (double)pid);
    cJSON_AddNumberToObject(o, "x", rc.left);
    cJSON_AddNumberToObject(o, "y", rc.top);
    cJSON_AddNumberToObject(o, "width", rc.right - rc.left);
    cJSON_AddNumberToObject(o, "height", rc.bottom - rc.top);
    cJSON_AddBoolToObject(o, "visible", IsWindowVisible(h) ? 1 : 0);
    cJSON_AddBoolToObject(o, "minimized", IsIconic(h) ? 1 : 0);
    cJSON_AddBoolToObject(o, "maximized", IsZoomed(h) ? 1 : 0);
    cJSON_AddBoolToObject(o, "foreground", (h == fg) ? 1 : 0);
    return o;
}

typedef struct { HWND fg; cJSON* arr; int includeAll; int limit; } HWinEnumCtx;
static BOOL CALLBACK HWinEnumProc(HWND h, LPARAM lp) {
    HWinEnumCtx* c = (HWinEnumCtx*)lp;
    wchar_t wt[256] = {0};
    if (h == c->fg) return TRUE; /* 前台窗口已置于首位 */
    if (c->includeAll) {
        if (!IsWindowVisible(h) && HWinTitleW(h, wt, 256) == 0) return TRUE;
    } else {
        if (!HWindowIsApp(h)) return TRUE;
    }
    if (c->limit > 0 && cJSON_GetArraySize(c->arr) >= c->limit) return TRUE;
    HWinTitleW(h, wt, 256);
    if (!c->includeAll && wt[0] == 0) return TRUE;
    cJSON_AddItemToArray(c->arr, HWindowInfoJson(h, c->fg));
    return TRUE;
}
static cJSON* HWindowsJson(int includeAll, int limit) {
    HWinEnumCtx c;
    c.fg = GetForegroundWindow();
    c.includeAll = includeAll;
    c.limit = limit;
    c.arr = cJSON_CreateArray();
    if (c.fg) {
        cJSON* fg = HWindowInfoJson(c.fg, c.fg);
        cJSON_AddItemToArray(c.arr, fg);
    }
    EnumWindows(HWinEnumProc, (LPARAM)&c);
    return c.arr;
}

/* 进程列表与资源 */
typedef struct { DWORD pid; char name[128]; double memMB; double cpu; } HProcRow;
static int HProcRowCmp(const void* a, const void* b) {
    const HProcRow* x = (const HProcRow*)a;
    const HProcRow* y = (const HProcRow*)b;
    if (y->memMB > x->memMB) return 1;
    if (y->memMB < x->memMB) return -1;
    return 0;
}
static int HProcessListJson(int limit, int cpuSample, cJSON** out) {
    HANDLE snap;
    PROCESSENTRY32W pe;
    HProcRow* rows = NULL;
    int n = 0, cap = 0, i;
    cJSON* arr;
    cJSON* sys;
    if (limit < 1) limit = 12;
    if (limit > 100) limit = 100;
    arr = cJSON_CreateArray();
    *out = arr;
    snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (n >= cap) {
                int nc = cap ? cap * 2 : 128;
                HProcRow* nr = (HProcRow*)realloc(rows, (size_t)nc * sizeof(HProcRow));
                if (!nr) break;
                rows = nr; cap = nc;
            }
            rows[n].pid = pe.th32ProcessID;
            {
                char* nm = HWU8(pe.szExeFile);
                HCpy(rows[n].name, (int)sizeof(rows[n].name), nm ? nm : "");
                free(nm);
            }
            rows[n].memMB = 0;
            rows[n].cpu = 0;
            if (pe.th32ProcessID != 0) {
                HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE, pe.th32ProcessID);
                if (hp) {
                    PROCESS_MEMORY_COUNTERS pmc;
                    memset(&pmc, 0, sizeof(pmc));
                    if (GetProcessMemoryInfo(hp, &pmc, sizeof(pmc)))
                        rows[n].memMB = (double)pmc.WorkingSetSize / (1024.0 * 1024.0);
                    CloseHandle(hp);
                }
            }
            n++;
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    if (cpuSample && n > 0) {
        /* 采样两次 GetProcessTimes，计算进程 CPU 百分比（估算） */
        typedef struct { DWORD pid; ULONGLONG k, u; } HCpuT;
        HCpuT* t0 = (HCpuT*)calloc((size_t)n, sizeof(HCpuT));
        HCpuT* t1 = (HCpuT*)calloc((size_t)n, sizeof(HCpuT));
        ULONGLONG sys0 = 0, sys1 = 0, dummy = 0, usr0 = 0, usr1 = 0;
        if (t0 && t1) {
            for (i = 0; i < n; i++) {
                HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, rows[i].pid);
                FILETIME ct, et, kt, ut;
                t0[i].pid = rows[i].pid;
                if (hp && GetProcessTimes(hp, &ct, &et, &kt, &ut)) {
                    t0[i].k = ((ULONGLONG)kt.dwHighDateTime << 32) | kt.dwLowDateTime;
                    t0[i].u = ((ULONGLONG)ut.dwHighDateTime << 32) | ut.dwLowDateTime;
                }
                if (hp) CloseHandle(hp);
            }
            GetSystemTimes((FILETIME*)&dummy, (FILETIME*)&sys0, (FILETIME*)&usr0);
            Sleep(200);
            for (i = 0; i < n; i++) {
                HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, rows[i].pid);
                FILETIME ct, et, kt, ut;
                t1[i].pid = rows[i].pid;
                if (hp && GetProcessTimes(hp, &ct, &et, &kt, &ut)) {
                    t1[i].k = ((ULONGLONG)kt.dwHighDateTime << 32) | kt.dwLowDateTime;
                    t1[i].u = ((ULONGLONG)ut.dwHighDateTime << 32) | ut.dwLowDateTime;
                }
                if (hp) CloseHandle(hp);
            }
            GetSystemTimes((FILETIME*)&dummy, (FILETIME*)&sys1, (FILETIME*)&usr1);
            {
                double total = (double)((sys1 - sys0) + (usr1 - usr0));
                ULONGLONG ncpu = 1;
                SYSTEM_INFO si;
                GetSystemInfo(&si);
                if (si.dwNumberOfProcessors > 0) ncpu = si.dwNumberOfProcessors;
                for (i = 0; i < n; i++) {
                    double d = (double)((t1[i].k - t0[i].k) + (t1[i].u - t0[i].u));
                    double pct = (total > 0) ? (d * 100.0 / total) : 0.0;
                    if (pct > 100.0) pct = 100.0;
                    rows[i].cpu = pct;
                }
            }
        }
        free(t0); free(t1);
    }
    if (n > 1) qsort(rows, (size_t)n, sizeof(HProcRow), HProcRowCmp);
    for (i = 0; i < n && i < limit; i++) {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "pid", (double)rows[i].pid);
        cJSON_AddStringToObject(o, "name", rows[i].name);
        cJSON_AddNumberToObject(o, "memory_mb", (double)((long long)(rows[i].memMB * 10 + 0.5)) / 10.0);
        cJSON_AddNumberToObject(o, "cpu_percent", (double)((long long)(rows[i].cpu * 10 + 0.5)) / 10.0);
        cJSON_AddItemToArray(arr, o);
    }
    free(rows);
    sys = cJSON_GetObjectItemCaseSensitive(*out, "__none__"); (void)sys;
    return n;
}

/* 系统级资源（CPU/内存/磁盘/电量/GPU/网络） */
static void HSystemTimesCpu(double* outPercent) {
    FILETIME ftIdle, ftKernel, ftUser;
    ULONGLONG i0, k0, u0, i1, k1, u1;
    double idle, total;
    *outPercent = 0.0;
    if (!GetSystemTimes(&ftIdle, &ftKernel, &ftUser)) return;
    i0 = ((ULONGLONG)ftIdle.dwHighDateTime << 32) | ftIdle.dwLowDateTime;
    k0 = ((ULONGLONG)ftKernel.dwHighDateTime << 32) | ftKernel.dwLowDateTime;
    u0 = ((ULONGLONG)ftUser.dwHighDateTime << 32) | ftUser.dwLowDateTime;
    Sleep(180);
    if (!GetSystemTimes(&ftIdle, &ftKernel, &ftUser)) return;
    i1 = ((ULONGLONG)ftIdle.dwHighDateTime << 32) | ftIdle.dwLowDateTime;
    k1 = ((ULONGLONG)ftKernel.dwHighDateTime << 32) | ftKernel.dwLowDateTime;
    u1 = ((ULONGLONG)ftUser.dwHighDateTime << 32) | ftUser.dwLowDateTime;
    idle = (double)(i1 - i0);
    total = (double)((k1 - k0) + (u1 - u0));
    if (total > 0) {
        double pct = (1.0 - idle / total) * 100.0;
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        *outPercent = pct;
    }
}

typedef struct { int ok; int percent; int muted; char source[24]; } HVolumeState;
/* Core Audio 相关 GUID（显式定义，避免依赖额外导入库） */
static const GUID H_CLSID_MMDeviceEnumerator = { 0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E } };
static const GUID H_IID_IMMDeviceEnumerator = { 0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 } };
static const GUID H_IID_IAudioEndpointVolume = { 0x5CDF2C82, 0x841E, 0x4546, { 0x97, 0x22, 0x0C, 0xF7, 0x40, 0x78, 0x22, 0x9A } };
static int HCoInitLocal(int* uninit) {
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    *uninit = 0;
    if (hr == S_OK || hr == S_FALSE) { *uninit = 1; return 1; }
    if (hr == RPC_E_CHANGED_MODE) return 1;
    return 0;
}
static int HVolumeEndpointGet(HVolumeState* st) {
    IMMDeviceEnumerator* en = NULL;
    IMMDevice* dev = NULL;
    IAudioEndpointVolume* ep = NULL;
    int co = 0, ok = 0;
    HRESULT hr;
    if (!HCoInitLocal(&co)) return 0;
    hr = CoCreateInstance(&H_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &H_IID_IMMDeviceEnumerator, (void**)&en);
    if (SUCCEEDED(hr) && en) {
        hr = en->lpVtbl->GetDefaultAudioEndpoint(en, eRender, eConsole, &dev);
        if (SUCCEEDED(hr) && dev) {
            hr = dev->lpVtbl->Activate(dev, &H_IID_IAudioEndpointVolume, CLSCTX_ALL, NULL, (void**)&ep);
            if (SUCCEEDED(hr) && ep) {
                float f = 0.0f;
                BOOL mute = FALSE;
                if (SUCCEEDED(ep->lpVtbl->GetMasterVolumeLevelScalar(ep, &f))) {
                    st->percent = (int)(f * 100.0f + 0.5f);
                    if (st->percent < 0) st->percent = 0;
                    if (st->percent > 100) st->percent = 100;
                    st->ok = 1;
                    ok = 1;
                }
                if (SUCCEEDED(ep->lpVtbl->GetMute(ep, &mute))) st->muted = mute ? 1 : 0;
                HCpy(st->source, (int)sizeof(st->source), "endpoint");
                ep->lpVtbl->Release(ep);
            }
        }
        if (dev) dev->lpVtbl->Release(dev);
        en->lpVtbl->Release(en);
    }
    if (co) CoUninitialize();
    return ok;
}
static int HVolumeEndpointSet(int percent, int setMute, int muteVal) {
    IMMDeviceEnumerator* en = NULL;
    IMMDevice* dev = NULL;
    IAudioEndpointVolume* ep = NULL;
    int co = 0, ok = 0;
    HRESULT hr;
    if (!HCoInitLocal(&co)) return 0;
    hr = CoCreateInstance(&H_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &H_IID_IMMDeviceEnumerator, (void**)&en);
    if (SUCCEEDED(hr) && en) {
        hr = en->lpVtbl->GetDefaultAudioEndpoint(en, eRender, eConsole, &dev);
        if (SUCCEEDED(hr) && dev) {
            hr = dev->lpVtbl->Activate(dev, &H_IID_IAudioEndpointVolume, CLSCTX_ALL, NULL, (void**)&ep);
            if (SUCCEEDED(hr) && ep) {
                if (percent >= 0) {
                    float f = (float)percent / 100.0f;
                    if (f < 0) f = 0; if (f > 1) f = 1;
                    if (SUCCEEDED(ep->lpVtbl->SetMasterVolumeLevelScalar(ep, f, NULL))) ok = 1;
                }
                if (setMute) {
                    if (SUCCEEDED(ep->lpVtbl->SetMute(ep, muteVal ? TRUE : FALSE, NULL))) ok = 1;
                }
                ep->lpVtbl->Release(ep);
            }
        }
        if (dev) dev->lpVtbl->Release(dev);
        en->lpVtbl->Release(en);
    }
    if (co) CoUninitialize();
    return ok;
}
static void HVolumeGet(HVolumeState* st) {
    memset(st, 0, sizeof(*st));
    HCpy(st->source, (int)sizeof(st->source), "unavailable");
    if (HVolumeEndpointGet(st)) return;
    {
        DWORD vol = 0;
        if (waveOutGetVolume((UINT)0, &vol) == MMSYSERR_NOERROR) {
            int left = (int)(vol & 0xFFFF);
            st->percent = left * 100 / 65535;
            st->ok = 1;
            st->muted = (vol == 0) ? 1 : 0;
            HCpy(st->source, (int)sizeof(st->source), "waveout");
        }
    }
}

/* 剪贴板 */
static char* HClipGet(int* outLen, int* truncated) {
    char* out = NULL;
    int tries;
    *outLen = 0; if (truncated) *truncated = 0;
    for (tries = 0; tries < 12; tries++) {
        if (OpenClipboard(NULL)) break;
        Sleep(15);
    }
    if (tries >= 12) return NULL;
    {
        HANDLE h = GetClipboardData(CF_UNICODETEXT);
        if (h) {
            const wchar_t* w = (const wchar_t*)GlobalLock(h);
            if (w) {
                size_t wlen = wcslen(w);
                wchar_t* tmp;
                if (wlen > 32768) { wlen = 32768; if (truncated) *truncated = 1; }
                tmp = (wchar_t*)malloc((wlen + 1) * sizeof(wchar_t));
                if (tmp) {
                    memcpy(tmp, w, wlen * sizeof(wchar_t));
                    tmp[wlen] = 0;
                    out = HWU8(tmp);
                    *outLen = (int)wlen;
                    free(tmp);
                }
                GlobalUnlock(h);
            }
        }
    }
    CloseClipboard();
    return out ? out : _strdup("");
}
static int HClipSet(const char* utf8) {
    wchar_t* w = HU8W(utf8 ? utf8 : "");
    size_t bytes;
    HGLOBAL hg;
    int tries, ok = 0;
    if (!w) return 0;
    bytes = (wcslen(w) + 1) * sizeof(wchar_t);
    hg = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!hg) { free(w); return 0; }
    memcpy(GlobalLock(hg), w, bytes);
    GlobalUnlock(hg);
    free(w);
    for (tries = 0; tries < 12; tries++) {
        if (OpenClipboard(NULL)) break;
        Sleep(15);
    }
    if (tries >= 12) { GlobalFree(hg); return 0; }
    EmptyClipboard();
    if (SetClipboardData(CF_UNICODETEXT, hg)) ok = 1;
    else GlobalFree(hg);
    CloseClipboard();
    return ok;
}
static char* HClipMask(const char* in) {
    /* 将 >=20 位的字母数字随机串替换为 ***（近似 token/密钥脱敏） */
    size_t n = strlen(in ? in : "");
    char* out = (char*)malloc(n + 1);
    size_t i = 0, j = 0;
    if (!out) return HDup("");
    while (i < n) {
        size_t s = i;
        int hasDigit = 0, hasAlpha = 0;
        while (i < n && (isalnum((unsigned char)in[i]) || in[i] == '-' || in[i] == '_')) {
            if (isdigit((unsigned char)in[i])) hasDigit = 1;
            if (isalpha((unsigned char)in[i])) hasAlpha = 1;
            i++;
        }
        if (i - s >= 20 && hasDigit && hasAlpha) {
            out[j++] = '*'; out[j++] = '*'; out[j++] = '*';
        } else {
            size_t k;
            for (k = s; k < i; k++) out[j++] = in[k];
        }
        if (i < n) out[j++] = in[i++];
    }
    out[j] = 0;
    return out;
}

/* ---------- 路径与文件搜索 ---------- */

static void HUserDirW(const wchar_t* name, wchar_t* out, int cap) {
    wchar_t up[MAX_PATH] = {0};
    if (!GetEnvironmentVariableW(L"USERPROFILE", up, MAX_PATH)) up[0] = 0;
    _snwprintf(out, (size_t)cap, L"%s\\%s", up, name ? name : L"");
    out[cap - 1] = 0;
}
static int HRootPathW(const char* key, wchar_t* out, int cap) {
    if (!strcmp(key, "desktop")) { HUserDirW(L"Desktop", out, cap); return 1; }
    if (!strcmp(key, "documents")) { HUserDirW(L"Documents", out, cap); return 1; }
    if (!strcmp(key, "downloads")) { HUserDirW(L"Downloads", out, cap); return 1; }
    if (!strcmp(key, "pictures")) { HUserDirW(L"Pictures", out, cap); return 1; }
    if (!strcmp(key, "music")) { HUserDirW(L"Music", out, cap); return 1; }
    if (!strcmp(key, "videos")) { HUserDirW(L"Videos", out, cap); return 1; }
    if (!strcmp(key, "data")) { _snwprintf(out, (size_t)cap, L"%s", g_dataDir); out[cap - 1] = 0; return 1; }
    return 0;
}
static int HPathHasPrefixI(const wchar_t* path, const wchar_t* root) {
    size_t n = wcslen(root);
    if (!n) return 0;
    if (_wcsnicmp(path, root, n) != 0) return 0;
    return path[n] == 0 || path[n] == L'\\' || path[n] == L'/';
}
static int HPathSensitiveW(const wchar_t* path) {
    static const wchar_t* bad[] = {
        L"\\.ssh", L"\\.gnupg", L"\\appdata", L"\\id_rsa", L"\\id_ed25519", L".pem", L".key",
        L".pfx", L".p12", L".kdbx", L".env", L"password", L"passwd", L"credential", L"secret",
        L"token", L"\\cookies", L"login data", L"web data", L"ntds", L"git-credentials", L"wallet",
        L"\\windows\\system32\\config", NULL
    };
    int i;
    wchar_t low[MAX_PATH * 2];
    size_t n = wcslen(path);
    if (n >= sizeof(low) / sizeof(low[0])) n = sizeof(low) / sizeof(low[0]) - 1;
    for (i = 0; i < (int)n; i++) low[i] = (wchar_t)towlower(path[i]);
    low[n] = 0;
    for (i = 0; bad[i]; i++) if (wcsstr(low, bad[i])) return 1;
    return 0;
}
static int HPathBlockedSystemW(const wchar_t* path) {
    wchar_t sys[MAX_PATH] = {0}, pf[MAX_PATH] = {0}, pf86[MAX_PATH] = {0}, pd[MAX_PATH] = {0};
    GetWindowsDirectoryW(sys, MAX_PATH);
    GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH);
    GetEnvironmentVariableW(L"ProgramFiles(x86)", pf86, MAX_PATH);
    GetEnvironmentVariableW(L"ProgramData", pd, MAX_PATH);
    if (sys[0] && HPathHasPrefixI(path, sys)) return 1;
    if (pf[0] && HPathHasPrefixI(path, pf)) return 1;
    if (pf86[0] && HPathHasPrefixI(path, pf86)) return 1;
    if (pd[0] && HPathHasPrefixI(path, pd)) return 1;
    return 0;
}
static int HPathAllowedW(const wchar_t* path) {
    static const wchar_t* dirs[] = { L"Desktop", L"Documents", L"Downloads", L"Pictures", L"Music", L"Videos" };
    wchar_t root[MAX_PATH * 2];
    int i;
    if (!path || !path[0]) return 0;
    if (HPathSensitiveW(path) || HPathBlockedSystemW(path)) return 0;
    if (g_dataDir[0] && HPathHasPrefixI(path, g_dataDir)) return 1;
    for (i = 0; i < 6; i++) {
        HUserDirW(dirs[i], root, (int)(sizeof(root) / sizeof(root[0])));
        if (root[0] && HPathHasPrefixI(path, root)) return 1;
    }
    /* 配置白名单 */
    {
        cJSON* cfg = HConfigLoad();
        cJSON* wl = cJSON_GetObjectItemCaseSensitive(cfg, "whitelist_dirs");
        if (wl && cJSON_IsArray(wl)) {
            cJSON* it;
            cJSON_ArrayForEach(it, wl) {
                if (cJSON_IsString(it) && it->valuestring && it->valuestring[0]) {
                    wchar_t* ww = HU8W(it->valuestring);
                    if (ww && HPathHasPrefixI(path, ww)) { free(ww); cJSON_Delete(cfg); return 1; }
                    free(ww);
                }
            }
        }
        cJSON_Delete(cfg);
    }
    return 0;
}
static void HFullPathW(const wchar_t* in, wchar_t* out, int cap) {
    if (!GetFullPathNameW(in, (DWORD)cap, out, NULL)) {
        _snwprintf(out, (size_t)cap, L"%s", in ? in : L"");
        out[cap - 1] = 0;
    }
}
static int HIsAbsPathU8(const char* p) {
    if (!p) return 0;
    if (p[0] == '\\' || p[0] == '/') return 1;
    return (isalpha((unsigned char)p[0]) && p[1] == ':') ? 1 : 0;
}
static int HSafeRelPath(const char* rel) {
    if (!rel) return 0;
    if (strstr(rel, "..")) return 0;
    if (strchr(rel, ':')) return 0;
    return 1;
}

static int HSensitiveNameW(const wchar_t* name) {
    static const wchar_t* bad[] = {
        L".ssh", L".gnupg", L"id_rsa", L"id_ed25519", L".pem", L".key", L".pfx", L".p12",
        L".kdbx", L".env", L"password", L"passwd", L"credential", L"secret", L"token",
        L"cookies", L"login data", L"web data", L"ntds", L"git-credentials", L"wallet", L"seed", NULL
    };
    int i;
    wchar_t low[256];
    size_t n = wcslen(name), k;
    if (n > 255) n = 255;
    for (k = 0; k < n; k++) low[k] = (wchar_t)towlower(name[k]);
    low[n] = 0;
    for (i = 0; bad[i]; i++) if (wcsstr(low, bad[i])) return 1;
    return 0;
}

static void HFileNameTime(const wchar_t* dir, const wchar_t* name, char* out, int cap) {
    wchar_t full[MAX_PATH * 2];
    WIN32_FILE_ATTRIBUTE_DATA fad;
    _snwprintf(full, sizeof(full) / sizeof(full[0]), L"%s\\%s", dir, name);
    full[sizeof(full) / sizeof(full[0]) - 1] = 0;
    out[0] = 0;
    if (GetFileAttributesExW(full, GetFileExInfoStandard, &fad)) {
        FILETIME lf;
        SYSTEMTIME st;
        FileTimeToLocalFileTime(&fad.ftLastWriteTime, &lf);
        FileTimeToSystemTime(&lf, &st);
        _snprintf(out, (size_t)cap, "%04d-%02d-%02d %02d:%02d:%02d",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    }
    out[cap - 1] = 0;
}
static unsigned long long HFileMTime(const wchar_t* dir, const wchar_t* name) {
    wchar_t full[MAX_PATH * 2];
    WIN32_FILE_ATTRIBUTE_DATA fad;
    _snwprintf(full, sizeof(full) / sizeof(full[0]), L"%s\\%s", dir, name);
    full[sizeof(full) / sizeof(full[0]) - 1] = 0;
    if (!GetFileAttributesExW(full, GetFileExInfoStandard, &fad)) return 0;
    return ((unsigned long long)fad.ftLastWriteTime.dwHighDateTime << 32) | fad.ftLastWriteTime.dwLowDateTime;
}

typedef struct {
    const char* q;         /* UTF-8 关键词（子串，不区分大小写） */
    int wantDir;           /* -1 any, 1 dir only, 0 file only */
    int depth, maxDepth;
    int scanned, maxScan;
    int maxItems;
    double minSize;
    cJSON* items;
    char typeFilter[16];
} HSearchCtx;

static int HNameHasI(const char* nameU8, const char* q) {
    size_t ql;
    char a[512], b[512];
    size_t i;
    if (!q || !q[0]) return 1;
    HCpy(a, (int)sizeof(a), nameU8);
    HCpy(b, (int)sizeof(b), q);
    for (i = 0; a[i]; i++) a[i] = (char)tolower((unsigned char)a[i]);
    for (i = 0; b[i]; i++) b[i] = (char)tolower((unsigned char)b[i]);
    ql = strlen(b);
    return strstr(a, b) != NULL && ql > 0;
}

static void HSearchDirW(const wchar_t* dir, HSearchCtx* c) {
    wchar_t pat[MAX_PATH * 2];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    if (c->depth > c->maxDepth || c->scanned >= c->maxScan || cJSON_GetArraySize(c->items) >= c->maxItems) return;
    _snwprintf(pat, sizeof(pat) / sizeof(pat[0]), L"%s\\*", dir);
    pat[sizeof(pat) / sizeof(pat[0]) - 1] = 0;
    h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        int isDir;
        char* nameU8;
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        c->scanned++;
        if (c->scanned > c->maxScan) break;
        isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 1 : 0;
        if (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        if (HSensitiveNameW(fd.cFileName)) continue;
        nameU8 = HWU8(fd.cFileName);
        if (isDir) {
            if (!_wcsicmp(fd.cFileName, L"node_modules") || !_wcsicmp(fd.cFileName, L".git") ||
                !_wcsicmp(fd.cFileName, L"AppData") || !_wcsicmp(fd.cFileName, L"$Recycle.Bin")) {
                free(nameU8);
                continue;
            }
            if (c->wantDir != 0 && HNameHasI(nameU8, c->q)) {
                wchar_t full[MAX_PATH * 2];
                char* fu;
                cJSON* o;
                _snwprintf(full, sizeof(full) / sizeof(full[0]), L"%s\\%s", dir, fd.cFileName);
                full[sizeof(full) / sizeof(full[0]) - 1] = 0;
                fu = HWU8(full);
                o = cJSON_CreateObject();
                cJSON_AddStringToObject(o, "name", nameU8 ? nameU8 : "");
                cJSON_AddStringToObject(o, "path", fu ? fu : "");
                cJSON_AddBoolToObject(o, "is_dir", 1);
                cJSON_AddNumberToObject(o, "size", 0);
                {
                    char mt[32];
                    HFileNameTime(dir, fd.cFileName, mt, (int)sizeof(mt));
                    cJSON_AddStringToObject(o, "modified", mt);
                    cJSON_AddNumberToObject(o, "_mtime", (double)(HFileMTime(dir, fd.cFileName) / 10000000ULL));
                }
                cJSON_AddItemToArray(c->items, o);
                free(fu);
            }
            if (c->depth < c->maxDepth) {
                wchar_t sub[MAX_PATH * 2];
                _snwprintf(sub, sizeof(sub) / sizeof(sub[0]), L"%s\\%s", dir, fd.cFileName);
                sub[sizeof(sub) / sizeof(sub[0]) - 1] = 0;
                c->depth++;
                HSearchDirW(sub, c);
                c->depth--;
            }
        } else {
            unsigned long long fsz = ((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
            if (c->wantDir != 1 && HNameHasI(nameU8, c->q) && (double)fsz >= c->minSize) {
                wchar_t full[MAX_PATH * 2];
                char* fu;
                cJSON* o;
                _snwprintf(full, sizeof(full) / sizeof(full[0]), L"%s\\%s", dir, fd.cFileName);
                full[sizeof(full) / sizeof(full[0]) - 1] = 0;
                fu = HWU8(full);
                o = cJSON_CreateObject();
                cJSON_AddStringToObject(o, "name", nameU8 ? nameU8 : "");
                cJSON_AddStringToObject(o, "path", fu ? fu : "");
                cJSON_AddBoolToObject(o, "is_dir", 0);
                cJSON_AddNumberToObject(o, "size", (double)fsz);
                {
                    char mt[32];
                    HFileNameTime(dir, fd.cFileName, mt, (int)sizeof(mt));
                    cJSON_AddStringToObject(o, "modified", mt);
                    cJSON_AddNumberToObject(o, "_mtime", (double)(HFileMTime(dir, fd.cFileName) / 10000000ULL));
                }
                cJSON_AddItemToArray(c->items, o);
                free(fu);
            }
        }
        free(nameU8);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

static int HFileItemCmpMtime(const void* a, const void* b) {
    const cJSON* x = *(const cJSON* const*)a;
    const cJSON* y = *(const cJSON* const*)b;
    double mx = HNum((cJSON*)x, "_mtime", 0), my = HNum((cJSON*)y, "_mtime", 0);
    if (my > mx) return 1;
    if (my < mx) return -1;
    return 0;
}
static void HSortByMtime(cJSON* arr) {
    int n = cJSON_GetArraySize(arr), i;
    cJSON** list;
    if (n <= 1) return;
    list = (cJSON**)malloc((size_t)n * sizeof(cJSON*));
    if (!list) return;
    for (i = 0; i < n; i++) list[i] = cJSON_GetArrayItem(arr, i);
    qsort(list, (size_t)n, sizeof(cJSON*), HFileItemCmpMtime);
    /* 先摘除全部元素（所有权仍在 list[] 指向的节点），再按排序结果重新挂回，避免索引错位 */
    while (cJSON_GetArraySize(arr) > 0) cJSON_DetachItemFromArray(arr, 0);
    for (i = 0; i < n; i++) cJSON_AddItemToArray(arr, list[i]);
    free(list);
}

/* 搜索顶层封装：rootsKey 逗号分隔（desktop,documents,...）；返回 items 数组（已按时间倒序） */
static cJSON* HSearchFiles(const char* q, int kind, const char* rootsKey, int maxItems, int maxDepth, int* outScanned) {
    cJSON* items = cJSON_CreateArray();
    HSearchCtx c;
    char roots[256];
    char* tok;
    char* next = NULL;
    memset(&c, 0, sizeof(c));
    c.q = q ? q : "";
    c.wantDir = (kind == 1) ? 1 : (kind == 0 ? -1 : (kind == 2 ? 0 : -1));
    /* kind: 0 any, 1 dir, 2 file；open_latest 传 1/2 */
    if (!strcmp(rootsKey ? rootsKey : "", "dir")) c.wantDir = 1;
    if (!strcmp(rootsKey ? rootsKey : "", "file")) c.wantDir = 0;
    c.maxDepth = maxDepth > 0 ? maxDepth : 3;
    if (c.maxDepth > 5) c.maxDepth = 5;
    if (!c.q[0]) c.maxDepth = 0; /* 无关键词时仅列出根目录直属项，避免全盘扫描 */
    c.maxScan = 6000;
    c.maxItems = maxItems > 0 ? maxItems : 30;
    if (c.maxItems > 100) c.maxItems = 100;
    c.items = items;
    HCpy(roots, (int)sizeof(roots), (rootsKey && rootsKey[0] && strcmp(rootsKey, "dir") && strcmp(rootsKey, "file")) ? rootsKey : "desktop,documents,downloads,pictures");
    tok = strtok_s(roots, ",", &next);
    while (tok) {
        wchar_t rootW[MAX_PATH * 2];
        HTrim(tok);
        if (HRootPathW(tok, rootW, (int)(sizeof(rootW) / sizeof(rootW[0])))) {
            DWORD attr = GetFileAttributesW(rootW);
            if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
                c.depth = 0;
                HSearchDirW(rootW, &c);
            }
        }
        tok = strtok_s(NULL, ",", &next);
    }
    if (outScanned) *outScanned = c.scanned;
    HSortByMtime(items);
    while (cJSON_GetArraySize(items) > c.maxItems) cJSON_DeleteItemFromArray(items, cJSON_GetArraySize(items) - 1);
    {
        int i, n = cJSON_GetArraySize(items);
        for (i = 0; i < n; i++) cJSON_DeleteItemFromObjectCaseSensitive(cJSON_GetArrayItem(items, i), "_mtime");
    }
    return items;
}

/* ---------- 视觉 / OCR ---------- */

static int HRunProcessCaptureW(const wchar_t* cmdline, const wchar_t* cwdW, int timeoutMs,
                               const char* taskId, char** outUtf8, int* outTrunc, int* exitCode, long long* durMs);

static int HIsCancelRequested(const char* taskId) {
    if (InterlockedCompareExchange(&g_host_estop, 0, 0) != 0) return 1;
    if (taskId && taskId[0]) {
        char* st = NULL;
        DbLock();
        st = DbScalar("SELECT status FROM host_tasks WHERE id=?", (const char*[]){ taskId }, 1);
        DbUnlock();
        if (st) {
            int c = !strcmp(st, "canceled");
            free(st);
            return c;
        }
    }
    return 0;
}

/* 本地 OCR：python scripts/host_ocr.py <png> → JSON */
static cJSON* HLocalOcr(const wchar_t* imgPathW, char* err, int ecap) {
    wchar_t exeDir[MAX_PATH], scriptW[MAX_PATH * 2], pyPath[MAX_PATH];
    cJSON* out = NULL;
    if (!SearchPathW(NULL, L"python.exe", NULL, MAX_PATH, pyPath, NULL)) {
        if (err) HCpy(err, ecap, "未找到 python.exe，跳过本地 OCR");
        return NULL;
    }
    HExeDirW(exeDir, MAX_PATH);
    _snwprintf(scriptW, sizeof(scriptW) / sizeof(scriptW[0]), L"%s\\scripts\\host_ocr.py", exeDir);
    scriptW[sizeof(scriptW) / sizeof(scriptW[0]) - 1] = 0;
    {
        DWORD attr = GetFileAttributesW(scriptW);
        if (attr == INVALID_FILE_ATTRIBUTES) {
            /* 开发环境：当前工作目录 scripts\host_ocr.py */
            _snwprintf(scriptW, sizeof(scriptW) / sizeof(scriptW[0]), L"scripts\\host_ocr.py");
            scriptW[sizeof(scriptW) / sizeof(scriptW[0]) - 1] = 0;
        }
    }
    {
        wchar_t cmd[4096];
        char* stdoutU8 = NULL;
        int trunc = 0, code = 0;
        long long dur = 0;
        _snwprintf(cmd, sizeof(cmd) / sizeof(cmd[0]), L"\"%s\" \"%s\" \"%s\"", pyPath, scriptW, imgPathW);
        cmd[sizeof(cmd) / sizeof(cmd[0]) - 1] = 0;
        if (HRunProcessCaptureW(cmd, exeDir, 20000, NULL, &stdoutU8, &trunc, &code, &dur) && stdoutU8) {
            out = cJSON_Parse(stdoutU8);
            if (!out) {
                if (err) HCpy(err, ecap, "本地 OCR 输出不是合法 JSON");
            } else if (!HBool(out, "ok", 0)) {
                if (err) HCpy(err, ecap, HStr(out, "error"));
                cJSON_Delete(out);
                out = NULL;
            }
            free(stdoutU8);
        } else if (err) {
            HCpy(err, ecap, "本地 OCR 脚本执行失败");
        }
    }
    return out;
}

static cJSON* HVisionInsight(const wchar_t* imgPathW, const char* mode, const char* engine, char* err, int ecap) {
    cJSON* r = cJSON_CreateObject();
    int pass = 0;
    if (err) err[0] = 0;
    if (!mode || !mode[0]) mode = "ocr";
    if (!engine || !engine[0]) engine = "auto";
    cJSON_AddStringToObject(r, "mode", mode);
    cJSON_AddBoolToObject(r, "ok", 0);
    if (!strcmp(mode, "ocr") && strcmp(engine, "vision") != 0) {
        char lerr[256] = {0};
        cJSON* loc = HLocalOcr(imgPathW, lerr, (int)sizeof(lerr));
        if (loc) {
            char src[64], eng[32];
            cJSON_Delete(r);
            cJSON_AddStringToObject(loc, "mode", "ocr");
            HCpy(eng, (int)sizeof(eng), HStr(loc, "engine"));
            _snprintf(src, sizeof(src), "local:%s", eng[0] ? eng : "ocr");
            src[sizeof(src) - 1] = 0;
            cJSON_AddStringToObject(loc, "source", src);
            {
                cJSON* cf = cJSON_GetObjectItemCaseSensitive(loc, "confidence");
                cJSON_AddBoolToObject(loc, "confidence_reported", (cf && cJSON_IsNumber(cf)) ? 1 : 0);
            }
            if (!cJSON_GetObjectItemCaseSensitive(loc, "elements")) {
                cJSON* lines = cJSON_GetObjectItemCaseSensitive(loc, "lines");
                cJSON* els = cJSON_CreateArray();
                int i, n = lines && cJSON_IsArray(lines) ? cJSON_GetArraySize(lines) : 0;
                for (i = 0; i < n; i++) {
                    cJSON* ln = cJSON_GetArrayItem(lines, i);
                    cJSON* el = cJSON_CreateObject();
                    cJSON* cv = cJSON_GetObjectItemCaseSensitive(ln, "conf");
                    cJSON_AddNumberToObject(el, "index", i);
                    cJSON_AddStringToObject(el, "text", HStr(ln, "text"));
                    if (cv && cJSON_IsNumber(cv)) cJSON_AddNumberToObject(el, "confidence", cv->valuedouble);
                    else cJSON_AddItemToObject(el, "confidence", cJSON_CreateNull());
                    cJSON_AddItemToArray(els, el);
                }
                cJSON_AddItemToObject(loc, "elements", els);
            }
            return loc;
        }
        if (err) HCpy(err, ecap, lerr);
        if (!strcmp(engine, "local")) {
            cJSON_AddStringToObject(r, "error", lerr);
            return r;
        }
        pass = 1; /* auto：回退视觉模型 */
    } else if (!strcmp(engine, "local")) {
        cJSON_AddStringToObject(r, "error", "本地引擎仅支持 OCR 模式");
        return r;
    }
    (void)pass;
    /* 视觉模型 VisionAnalyze */
    {
        unsigned char* img = NULL;
        int imgLen = 0, outCap = 65536;
        char* b64 = NULL;
        char* outBuf = (char*)malloc((size_t)outCap);
        char verr[512] = {0};
        int ok = 0;
        img = HReadFileW(imgPathW, &imgLen);
        if (!img) {
            if (err) HCpy(err, ecap, "截图读取失败");
            free(outBuf);
            cJSON_AddStringToObject(r, "error", "截图读取失败");
            return r;
        }
        b64 = HB64Encode(img, imgLen);
        free(img);
        if (b64 && outBuf) {
            ok = VisionAnalyze(b64, "image/png", mode, outBuf, outCap, verr, (int)sizeof(verr));
        }
        if (b64) free(b64);
        if (ok && outBuf && outBuf[0]) {
            cJSON_Delete(r);
            r = cJSON_CreateObject();
            cJSON_AddBoolToObject(r, "ok", 1);
            cJSON_AddStringToObject(r, "mode", mode);
            cJSON_AddStringToObject(r, "source", "vision_api");
            cJSON_AddStringToObject(r, "text", outBuf);
            if (!strcmp(mode, "ocr")) {
                /* 逐行拆分 elements；视觉模型不提供逐元素置信度，如实标注 */
                cJSON* lines = cJSON_CreateArray();
                cJSON* els = cJSON_CreateArray();
                char* p = outBuf;
                int idx = 0;
                while (*p) {
                    char* nl = strchr(p, '\n');
                    char line[1024];
                    int ll = nl ? (int)(nl - p) : (int)strlen(p);
                    if (ll > 1000) ll = 1000;
                    memcpy(line, p, (size_t)ll); line[ll] = 0; HTrim(line);
                    if (line[0]) {
                        cJSON* lo = cJSON_CreateObject();
                        cJSON_AddStringToObject(lo, "text", line);
                        cJSON_AddItemToObject(lo, "confidence", cJSON_CreateNull());
                        cJSON_AddItemToArray(lines, lo);
                        {
                            cJSON* eo = cJSON_CreateObject();
                            cJSON_AddNumberToObject(eo, "index", idx++);
                            cJSON_AddStringToObject(eo, "text", line);
                            cJSON_AddItemToObject(eo, "confidence", cJSON_CreateNull());
                            cJSON_AddItemToArray(els, eo);
                        }
                    }
                    if (!nl) break;
                    p = nl + 1;
                }
                cJSON_AddItemToObject(r, "lines", lines);
                cJSON_AddItemToObject(r, "elements", els);
            }
            cJSON_AddItemToObject(r, "confidence", cJSON_CreateNull());
            cJSON_AddBoolToObject(r, "confidence_reported", 0);
            cJSON_AddStringToObject(r, "note", "视觉模型返回自由文本，未提供逐元素置信度；低置信内容请人工核对");
            if (err) err[0] = 0;
        } else {
            if (err) HCpy(err, ecap, verr[0] ? verr : "视觉服务不可用");
            cJSON_ReplaceItemInObjectCaseSensitive(r, "ok", cJSON_CreateFalse());
            cJSON_AddStringToObject(r, "available", 0);
            cJSON_AddStringToObject(r, "error", verr[0] ? verr : "视觉服务不可用");
        }
        if (outBuf) free(outBuf);
    }
    return r;
}

/* ================================================================== */
/* 3. 宿主操控：输入 / 窗口 / 启动 / Shell / 感知                          */
/* ================================================================== */

typedef struct {
    HostPerm* perm;
    const char* task_id;
    int approved;
    char errcode[32];
    char errmsg[256];
} HActCtx;

static void HActErr(HActCtx* c, const char* code, const char* msg) {
    if (!c) return;
    HCpy(c->errcode, (int)sizeof(c->errcode), code ? code : "E_INTERNAL");
    HCpy(c->errmsg, (int)sizeof(c->errmsg), msg ? msg : "操作失败");
}

/* ---------- 鼠标 ---------- */
static int HVirtualX(void) { return GetSystemMetrics(SM_XVIRTUALSCREEN); }
static int HVirtualY(void) { return GetSystemMetrics(SM_YVIRTUALSCREEN); }
static int HVirtualW(void) { int v = GetSystemMetrics(SM_CXVIRTUALSCREEN); return v > 0 ? v : GetSystemMetrics(SM_CXSCREEN); }
static int HVirtualH(void) { int v = GetSystemMetrics(SM_CYVIRTUALSCREEN); return v > 0 ? v : GetSystemMetrics(SM_CYSCREEN); }

static void HMouseSend(DWORD flags, int dx, int dy, DWORD data) {
    INPUT in;
    memset(&in, 0, sizeof(in));
    in.type = INPUT_MOUSE;
    in.mi.dx = dx; in.mi.dy = dy;
    in.mi.mouseData = data;
    in.mi.dwFlags = flags;
    SendInput(1, &in, sizeof(in));
}
static void HMouseMoveAbs(int x, int y) {
    int vx = HVirtualX(), vy = HVirtualY(), vw = HVirtualW(), vh = HVirtualH();
    long ax = (vw > 1) ? (long)(((long long)(x - vx) * 65535) / (vw - 1)) : 0;
    long ay = (vh > 1) ? (long)(((long long)(y - vy) * 65535) / (vh - 1)) : 0;
    if (ax < 0) ax = 0; if (ax > 65535) ax = 65535;
    if (ay < 0) ay = 0; if (ay > 65535) ay = 65535;
    HMouseSend(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK, (int)ax, (int)ay, 0);
    Sleep(12);
}
static int HClickAt(int x, int y, int hasXY, int button, int count) {
    int i;
    DWORD dn, up;
    if (count < 1) count = 1;
    if (count > 3) count = 3;
    if (button == 1) { dn = MOUSEEVENTF_RIGHTDOWN; up = MOUSEEVENTF_RIGHTUP; }
    else if (button == 2) { dn = MOUSEEVENTF_MIDDLEDOWN; up = MOUSEEVENTF_MIDDLEUP; }
    else { dn = MOUSEEVENTF_LEFTDOWN; up = MOUSEEVENTF_LEFTUP; }
    if (hasXY) HMouseMoveAbs(x, y);
    for (i = 0; i < count; i++) {
        HMouseSend(dn, 0, 0, 0);
        Sleep(25);
        HMouseSend(up, 0, 0, 0);
        if (i + 1 < count) Sleep(70);
    }
    return 1;
}
static void HDragTo(int x1, int y1, int x2, int y2, int durationMs, const char* taskId) {
    int steps = 14, i;
    if (durationMs < 120) durationMs = 120;
    if (durationMs > 5000) durationMs = 5000;
    HMouseMoveAbs(x1, y1);
    HMouseSend(MOUSEEVENTF_LEFTDOWN, 0, 0, 0);
    Sleep(40);
    for (i = 1; i <= steps; i++) {
        int cx = x1 + (x2 - x1) * i / steps;
        int cy = y1 + (y2 - y1) * i / steps;
        HMouseMoveAbs(cx, cy);
        Sleep(durationMs / steps);
        if (taskId && HIsCancelRequested(taskId)) break;
    }
    HMouseSend(MOUSEEVENTF_LEFTUP, 0, 0, 0);
}
static void HScrollAt(int dx, int dy) {
    if (dy != 0) HMouseSend(MOUSEEVENTF_WHEEL, 0, 0, (DWORD)((LONG)(dy * 120)));
    if (dx != 0) HMouseSend(MOUSEEVENTF_HWHEEL, 0, 0, (DWORD)((LONG)(dx * 120)));
}

/* ---------- 键盘 ---------- */
static int HKeyIsExt(WORD vk) {
    switch (vk) {
    case VK_UP: case VK_DOWN: case VK_LEFT: case VK_RIGHT:
    case VK_HOME: case VK_END: case VK_PRIOR: case VK_NEXT:
    case VK_INSERT: case VK_DELETE: case VK_DIVIDE: case VK_NUMLOCK:
    case VK_RCONTROL: case VK_RMENU: case VK_SNAPSHOT:
        return 1;
    default: return 0;
    }
}
static WORD HVkFromName(const char* in) {
    char name[48];
    int i;
    if (!in) return 0;
    HCpy(name, (int)sizeof(name), in);
    HTrim(name);
    for (i = 0; name[i]; i++) name[i] = (char)tolower((unsigned char)name[i]);
    if (!strcmp(name, "enter") || !strcmp(name, "return")) return VK_RETURN;
    if (!strcmp(name, "esc") || !strcmp(name, "escape")) return VK_ESCAPE;
    if (!strcmp(name, "tab")) return VK_TAB;
    if (!strcmp(name, "space") || !strcmp(name, "spacebar")) return VK_SPACE;
    if (!strcmp(name, "backspace") || !strcmp(name, "bs")) return VK_BACK;
    if (!strcmp(name, "delete") || !strcmp(name, "del")) return VK_DELETE;
    if (!strcmp(name, "insert") || !strcmp(name, "ins")) return VK_INSERT;
    if (!strcmp(name, "up")) return VK_UP;
    if (!strcmp(name, "down")) return VK_DOWN;
    if (!strcmp(name, "left")) return VK_LEFT;
    if (!strcmp(name, "right")) return VK_RIGHT;
    if (!strcmp(name, "home")) return VK_HOME;
    if (!strcmp(name, "end")) return VK_END;
    if (!strcmp(name, "pageup") || !strcmp(name, "pgup") || !strcmp(name, "prior")) return VK_PRIOR;
    if (!strcmp(name, "pagedown") || !strcmp(name, "pgdn") || !strcmp(name, "next")) return VK_NEXT;
    if (!strcmp(name, "capslock")) return VK_CAPITAL;
    if (!strcmp(name, "printscreen") || !strcmp(name, "print") || !strcmp(name, "prtsc")) return VK_SNAPSHOT;
    if (!strcmp(name, "win") || !strcmp(name, "lwin") || !strcmp(name, "super")) return VK_LWIN;
    if (!strcmp(name, "rwin")) return VK_RWIN;
    if (!strcmp(name, "ctrl") || !strcmp(name, "control") || !strcmp(name, "lctrl")) return VK_LCONTROL;
    if (!strcmp(name, "rctrl")) return VK_RCONTROL;
    if (!strcmp(name, "alt") || !strcmp(name, "lalt") || !strcmp(name, "menu")) return VK_LMENU;
    if (!strcmp(name, "ralt")) return VK_RMENU;
    if (!strcmp(name, "shift") || !strcmp(name, "lshift")) return VK_LSHIFT;
    if (!strcmp(name, "rshift")) return VK_RSHIFT;
    if (!strcmp(name, "plus") || !strcmp(name, "+")) return VK_ADD;
    if (!strcmp(name, "minus") || !strcmp(name, "-")) return VK_SUBTRACT;
    if (name[0] == 'f' && name[1] >= '1' && name[1] <= '9') {
        int n = atoi(name + 1);
        if (n >= 1 && n <= 24) return (WORD)(VK_F1 + n - 1);
    }
    if (name[0] && !name[1]) {
        if ((name[0] >= 'a' && name[0] <= 'z')) return (WORD)toupper((unsigned char)name[0]);
        if (name[0] >= '0' && name[0] <= '9') return (WORD)name[0];
    }
    return 0;
}
static void HSendKeyVk(WORD vk, int down) {
    INPUT in;
    DWORD flags = down ? 0 : KEYEVENTF_KEYUP;
    if (HKeyIsExt(vk)) flags |= KEYEVENTF_EXTENDEDKEY;
    memset(&in, 0, sizeof(in));
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.wScan = (WORD)MapVirtualKeyW(vk, 0);
    in.ki.dwFlags = flags;
    SendInput(1, &in, sizeof(in));
}
static void HKeyTap(WORD vk) {
    HSendKeyVk(vk, 1);
    Sleep(18);
    HSendKeyVk(vk, 0);
}
static int HHotkey(const char* combo, HActCtx* ctx) {
    char buf[256];
    char* parts[8];
    int n = 0, i;
    WORD vks[8];
    char* next = NULL;
    char* tok;
    if (!combo || !combo[0]) { HActErr(ctx, "E_BAD_ARGS", "缺少 keys"); return 0; }
    HCpy(buf, (int)sizeof(buf), combo);
    tok = strtok_s(buf, "+", &next);
    while (tok && n < 8) {
        HTrim(tok);
        parts[n] = tok;
        n++;
        tok = strtok_s(NULL, "+", &next);
    }
    /* "ctrl++" 之类：若最后一个空且前一个是 ctrl，则补 plus */
    if (n == 0) { HActErr(ctx, "E_BAD_ARGS", "无法解析组合键"); return 0; }
    for (i = 0; i < n; i++) {
        vks[i] = HVkFromName(parts[i]);
        if (!vks[i]) {
            /* 允许最后一个 token 为 "+" 被 strtok 吞掉 */
            if (i == n - 1 && !strcmp(parts[i], "")) { vks[i] = VK_ADD; continue; }
            HActErr(ctx, "E_BAD_ARGS", "未知按键名");
            return 0;
        }
    }
    /* 若存在末尾加号场景：ctrl++ 解析为 ctrl 后空 token，strtok 会跳过；做简单兜底 */
    if (n >= 0 && strlen(combo) >= 2 && combo[strlen(combo) - 1] == '+' && combo[strlen(combo) - 2] == '+') {
        n = 0;
        {
            char tmp[256];
            HCpy(tmp, (int)sizeof(tmp), combo);
            tmp[strlen(tmp) - 1] = 0;
            tok = strtok_s(tmp, "+", &next);
            while (tok && n < 7) { HTrim(tok); vks[n] = HVkFromName(tok); if (!vks[n]) return 0; n++; tok = strtok_s(NULL, "+", &next); }
            vks[n++] = VK_ADD;
        }
    }
    {
        WORD tap = vks[n - 1];
        for (i = 0; i < n - 1; i++) { HSendKeyVk(vks[i], 1); Sleep(15); }
        HKeyTap(tap);
        for (i = n - 2; i >= 0; i--) { HSendKeyVk(vks[i], 0); Sleep(10); }
    }
    return 1;
}
static int HTypeText(const char* utf8, int pasteMode, const char* taskId, HActCtx* ctx) {
    wchar_t* w;
    size_t i, n;
    if (!utf8) utf8 = "";
    if (pasteMode) {
        char* old = HClipGet(NULL, NULL);
        int ok;
        if (!HClipSet(utf8)) { HActErr(ctx, "E_INTERNAL", "剪贴板写入失败，无法粘贴"); if (old) free(old); return 0; }
        Sleep(80);
        HHotkey("ctrl+v", ctx);
        Sleep(220);
        if (old) { HClipSet(old); free(old); }
        ok = 1;
        return ok;
    }
    w = HU8W(utf8);
    if (!w) { HActErr(ctx, "E_INTERNAL", "内存不足"); return 0; }
    n = wcslen(w);
    for (i = 0; i < n; i++) {
        wchar_t ch = w[i];
        if (taskId && (i % 32) == 31 && HIsCancelRequested(taskId)) break;
        if (ch == L'\r') continue;
        if (ch == L'\n') { HKeyTap(VK_RETURN); Sleep(15); continue; }
        if (ch == L'\t') { HKeyTap(VK_TAB); Sleep(15); continue; }
        {
            INPUT in[2];
            memset(in, 0, sizeof(in));
            in[0].type = INPUT_KEYBOARD;
            in[0].ki.wVk = 0;
            in[0].ki.wScan = ch;
            in[0].ki.dwFlags = KEYEVENTF_UNICODE;
            in[1] = in[0];
            in[1].ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
            SendInput(2, in, sizeof(INPUT));
            if ((unsigned short)ch >= 0xD800 && (unsigned short)ch <= 0xDBFF) continue; /* 代理对：下一码元单独发送 */
            Sleep(8);
        }
    }
    free(w);
    return 1;
}

/* ---------- 目标窗口解析 ---------- */
typedef struct {
    const char* title;     /* UTF-8 小写化前的子串 */
    const char* process;
    HWND best;
    int bestScore;
    HWND fg;
} HFindWinCtx;

static int HUtf8ContainsI(const char* hay, const char* needle) {
    char a[512], b[256];
    size_t i;
    if (!needle || !needle[0]) return 1;
    HCpy(a, (int)sizeof(a), hay ? hay : "");
    HCpy(b, (int)sizeof(b), needle);
    for (i = 0; a[i]; i++) a[i] = (char)tolower((unsigned char)a[i]);
    for (i = 0; b[i]; i++) b[i] = (char)tolower((unsigned char)b[i]);
    return strstr(a, b) != NULL;
}
static BOOL CALLBACK HFindWinProc(HWND h, LPARAM lp) {
    HFindWinCtx* c = (HFindWinCtx*)lp;
    wchar_t wt[512] = {0};
    DWORD pid = 0;
    char proc[128] = {0};
    int match = 1, score = 0;
    char* titleU8;
    if (!IsWindow(h)) return TRUE;
    HWinTitleW(h, wt, 512);
    GetWindowThreadProcessId(h, &pid);
    titleU8 = HWU8(wt);
    if (c->title && c->title[0]) {
        if (!HUtf8ContainsI(titleU8 ? titleU8 : "", c->title)) match = 0;
        else score += 4;
    }
    if (match && c->process && c->process[0]) {
        char lower[128];
        size_t i;
        HProcName(pid, proc, (int)sizeof(proc));
        HCpy(lower, (int)sizeof(lower), proc);
        for (i = 0; lower[i]; i++) lower[i] = (char)tolower((unsigned char)lower[i]);
        if (!strstr(lower, c->process)) match = 0;
        else score += 3;
    }
    /* 若只按标题/进程匹配无结果，允许空标题窗口按进程命中 */
    if (match && (!titleU8 || !titleU8[0]) && IsWindowVisible(h) && c->process && c->process[0]) score -= 1;
    free(titleU8);
    if (match) {
        if (IsWindowVisible(h)) score += 2;
        if (!IsIconic(h)) score += 2;
        if (h == c->fg) score += 1;
        if (score > c->bestScore) { c->bestScore = score; c->best = h; }
    }
    return TRUE;
}
static int HWndFromJson(cJSON* o) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, "hwnd") : NULL;
    if (!v) return 0;
    if (cJSON_IsNumber(v)) return (int)v->valuedouble;
    if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) {
        return (int)strtoul(v->valuestring, NULL, 0);
    }
    return 0;
}
static int HResolveTarget(cJSON* args, HWND* out, char* err, int ecap) {
    cJSON* tj = args ? cJSON_GetObjectItemCaseSensitive(args, "target") : NULL;
    cJSON* obj = (tj && cJSON_IsObject(tj)) ? tj : args;
    const char* tstr = (tj && cJSON_IsString(tj)) ? tj->valuestring : NULL;
    const char* title = NULL;
    const char* proc = NULL;
    int hwnd = 0;
    HWND fg = GetForegroundWindow();
    *out = NULL;
    if (err) err[0] = 0;
    if (tstr && tstr[0]) {
        if (!_stricmp(tstr, "foreground") || !strcmp(tstr, "当前窗口") || !strcmp(tstr, "当前") || !strcmp(tstr, "current")) {
            if (fg) { *out = fg; return 1; }
            if (err) HCpy(err, ecap, "当前没有前台窗口");
            return 0;
        }
        if (!_strnicmp(tstr, "0x", 2)) hwnd = (int)strtoul(tstr, NULL, 0);
        else if (isdigit((unsigned char)tstr[0]) && strlen(tstr) <= 10) hwnd = atoi(tstr);
        else title = tstr;
    }
    if (!hwnd) hwnd = HWndFromJson(obj);
    if (!hwnd && obj != args) hwnd = HWndFromJson(args);
    if (!title) {
        title = HStr(obj, "title");
        if (!title[0] && obj != args) title = HStr(args, "title");
    }
    proc = HStr(obj, "process");
    if (!proc[0] && obj != args) proc = HStr(args, "process");
    /* 特例：目标 "foreground" */
    if (title && (!_stricmp(title, "foreground") || !strcmp(title, "当前窗口"))) {
        if (fg) { *out = fg; return 1; }
    }
    if (hwnd) {
        HWND h = (HWND)(intptr_t)hwnd;
        if (IsWindow(h)) { *out = h; return 1; }
        if (err) _snprintf(err, (size_t)ecap, "窗口句柄不存在：%d", hwnd);
        return 0;
    }
    if ((!title || !title[0]) && (!proc || !proc[0])) {
        if (fg) { *out = fg; return 1; }
        if (err) HCpy(err, ecap, "未指定目标窗口且当前无前台窗口");
        return 0;
    }
    {
        HFindWinCtx c;
        char plow[128];
        size_t i;
        memset(&c, 0, sizeof(c));
        c.title = (title && title[0]) ? title : NULL;
        if (proc && proc[0]) {
            HCpy(plow, (int)sizeof(plow), proc);
            for (i = 0; plow[i]; i++) plow[i] = (char)tolower((unsigned char)plow[i]);
            c.process = plow;
        }
        c.fg = fg;
        EnumWindows(HFindWinProc, (LPARAM)&c);
        if (c.best) { *out = c.best; return 1; }
    }
    if (err) {
        _snprintf(err, (size_t)ecap, "未找到目标窗口（title=%s, process=%s）",
                  (title && title[0]) ? title : "-", (proc && proc[0]) ? proc : "-");
        err[ecap - 1] = 0;
    }
    return 0;
}

/* ---------- 通用截图范围 ---------- */
static int HCaptureScope(cJSON* sargs, HShot* shot, RECT* rcOut, int* dpiOut, int* monIdxOut, char* err, int ecap) {
    const char* scope = HStr(sargs, "scope");
    HMon mons[8];
    int nmon;
    int x = HVirtualX(), y = HVirtualY(), w = HVirtualW(), h = HVirtualH();
    int dpi = 96, mi = -1;
    if (!scope[0]) scope = "full";
    mons[0].dpi = 96;
    nmon = HEnumMonitors(mons, 8);
    for (mi = 0; mi < nmon; mi++) if (mons[mi].primary) { dpi = mons[mi].dpi; break; }
    if (!strcmp(scope, "monitor")) {
        int idx = HInt(sargs, "monitor", 0);
        if (idx < 0 || idx >= nmon) {
            if (err) HCpy(err, ecap, "显示器索引不存在");
            return 0;
        }
        x = mons[idx].x; y = mons[idx].y; w = mons[idx].w; h = mons[idx].h;
        dpi = mons[idx].dpi;
    } else if (!strcmp(scope, "window")) {
        cJSON* win = cJSON_GetObjectItemCaseSensitive(sargs, "window");
        cJSON* targ = win ? win : sargs;
        HWND hw = NULL;
        RECT wr;
        char terr[128] = {0};
        if (!HResolveTarget(targ, &hw, terr, (int)sizeof(terr)) || !hw) {
            if (err) HCpy(err, ecap, terr[0] ? terr : "未找到截图目标窗口");
            return 0;
        }
        GetWindowRect(hw, &wr);
        if (wr.right <= wr.left || wr.bottom <= wr.top) {
            if (err) HCpy(err, ecap, "目标窗口尺寸无效（可能已最小化）");
            return 0;
        }
        x = wr.left; y = wr.top; w = wr.right - wr.left; h = wr.bottom - wr.top;
        /* 裁剪到虚拟屏幕范围，避免越界抓取 */
        {
            int vx = HVirtualX(), vy = HVirtualY(), vw = HVirtualW(), vh = HVirtualH();
            if (x < vx) { w -= (vx - x); x = vx; }
            if (y < vy) { h -= (vy - y); y = vy; }
            if (x + w > vx + vw) w = vx + vw - x;
            if (y + h > vy + vh) h = vy + vh - y;
            if (w <= 0 || h <= 0) {
                if (err) HCpy(err, ecap, "目标窗口不在可见屏幕内");
                return 0;
            }
        }
    } else if (!strcmp(scope, "rect")) {
        cJSON* r = cJSON_GetObjectItemCaseSensitive(sargs, "rect");
        if (r && cJSON_IsObject(r)) {
            x = HInt(r, "x", x); y = HInt(r, "y", y);
            w = HInt(r, "w", HInt(r, "width", w));
            h = HInt(r, "h", HInt(r, "height", h));
        } else {
            x = HInt(sargs, "x", x); y = HInt(sargs, "y", y);
            w = HInt(sargs, "w", w); h = HInt(sargs, "h", h);
        }
        if (w <= 0 || h <= 0) { if (err) HCpy(err, ecap, "截图区域尺寸无效"); return 0; }
    }
    if (dpiOut) *dpiOut = dpi;
    if (monIdxOut) *monIdxOut = (mi >= 0) ? mi : 0;
    if (rcOut) { rcOut->left = x; rcOut->top = y; rcOut->right = x + w; rcOut->bottom = y + h; }
    if (!HCaptureRect(x, y, w, h, shot)) {
        if (err) HCpy(err, ecap, "屏幕抓取失败");
        return 0;
    }
    return 1;
}

static void HMonitorsJson(cJSON* arr) {
    HMon mons[8];
    int n = HEnumMonitors(mons, 8), i;
    for (i = 0; i < n; i++) {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "index", mons[i].index);
        cJSON_AddBoolToObject(o, "primary", mons[i].primary);
        cJSON_AddNumberToObject(o, "x", mons[i].x);
        cJSON_AddNumberToObject(o, "y", mons[i].y);
        cJSON_AddNumberToObject(o, "w", mons[i].w);
        cJSON_AddNumberToObject(o, "h", mons[i].h);
        cJSON_AddNumberToObject(o, "dpi", mons[i].dpi);
        cJSON_AddStringToObject(o, "device", mons[i].device);
        cJSON_AddItemToArray(arr, o);
    }
}

/* ---------- 系统信息 ---------- */
static void HRegStr(HKEY root, const wchar_t* sub, const wchar_t* val, char* out, int cap) {
    HKEY k = NULL;
    wchar_t buf[512] = {0};
    DWORD sz = (DWORD)sizeof(buf), type = 0;
    out[0] = 0;
    if (RegOpenKeyExW(root, sub, 0, KEY_READ, &k) != ERROR_SUCCESS) return;
    if (RegQueryValueExW(k, val, NULL, &type, (BYTE*)buf, &sz) == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ)) {
        char* u = HWU8(buf);
        HCpy(out, cap, u ? u : "");
        free(u);
    }
    RegCloseKey(k);
}
static cJSON* HDisksJson(void) {
    cJSON* arr = cJSON_CreateArray();
    DWORD mask = GetLogicalDrives();
    int i;
    for (i = 0; i < 26; i++) {
        if (!(mask & (1u << i))) continue;
        wchar_t root[8];
        UINT type;
        ULARGE_INTEGER total, freeb, avail;
        _snwprintf(root, 8, L"%c:\\", (wchar_t)(L'A' + i));
        type = GetDriveTypeW(root);
        if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE && type != DRIVE_REMOTE) continue;
        if (!GetDiskFreeSpaceExW(root, &avail, &total, &freeb)) continue;
        {
            cJSON* o = cJSON_CreateObject();
            double tm = (double)total.QuadPart / (1024.0 * 1024.0);
            double fm = (double)freeb.QuadPart / (1024.0 * 1024.0);
            cJSON_AddStringToObject(o, "drive", (const char[]){ (char)('A' + i), ':', 0 });
            cJSON_AddStringToObject(o, "type", type == DRIVE_FIXED ? "fixed" : (type == DRIVE_REMOVABLE ? "removable" : "network"));
            cJSON_AddNumberToObject(o, "total_mb", (double)((long long)(tm + 0.5)));
            cJSON_AddNumberToObject(o, "free_mb", (double)((long long)(fm + 0.5)));
            cJSON_AddNumberToObject(o, "percent_used", tm > 0 ? (double)((long long)(((tm - fm) * 100.0 / tm) * 10 + 0.5)) / 10.0 : 0);
            cJSON_AddItemToArray(arr, o);
        }
    }
    return arr;
}
static cJSON* HNetworkJson(void) {
    cJSON* arr = cJSON_CreateArray();
    IP_ADAPTER_INFO* buf = NULL;
    ULONG sz = 0;
    if (GetAdaptersInfo(NULL, &sz) == ERROR_BUFFER_OVERFLOW && sz > 0) {
        buf = (IP_ADAPTER_INFO*)malloc(sz);
        if (buf && GetAdaptersInfo(buf, &sz) == NO_ERROR) {
            IP_ADAPTER_INFO* a = buf;
            while (a) {
                IP_ADDR_STRING* ip = &a->IpAddressList;
                while (ip) {
                    if (ip->IpAddress.String[0] && strcmp(ip->IpAddress.String, "0.0.0.0") != 0) {
                        cJSON* o = cJSON_CreateObject();
                        wchar_t wdesc[256];
                        char* du;
                        MultiByteToWideChar(CP_ACP, 0, a->Description, -1, wdesc, 255);
                        wdesc[255] = 0;
                        du = HWU8(wdesc);
                        cJSON_AddStringToObject(o, "name", du ? du : "");
                        free(du);
                        cJSON_AddStringToObject(o, "ip", ip->IpAddress.String);
                        cJSON_AddItemToArray(arr, o);
                    }
                    ip = ip->Next;
                }
                a = a->Next;
            }
        }
    }
    if (buf) free(buf);
    return arr;
}
static void HSystemSummaryJson(cJSON* o, int includeVolume, int includeNet) {
    char buf[256];
    {
        typedef struct { ULONG sz, maj, min, build, plat; WCHAR csd[128]; } HOsVer;
        typedef LONG (WINAPI *PFnRtlGetVersion)(HOsVer*);
        HMODULE nt = GetModuleHandleW(L"ntdll.dll");
        HOsVer v;
        memset(&v, 0, sizeof(v));
        v.sz = sizeof(v);
        if (nt) {
            PFnRtlGetVersion fn = (PFnRtlGetVersion)GetProcAddress(nt, "RtlGetVersion");
            if (fn) fn(&v);
        }
        _snprintf(buf, sizeof(buf), "Windows %lu.%lu (build %lu)", v.maj ? v.maj : 10, v.min ? v.min : 0, v.build);
        cJSON_AddStringToObject(o, "os", buf);
        _snprintf(buf, sizeof(buf), "%lu.%lu.%lu", v.maj ? v.maj : 10, v.min ? v.min : 0, v.build);
        cJSON_AddStringToObject(o, "version", buf);
    }
    {
        wchar_t wb[256];
        DWORD n = 256;
        char* u;
        if (GetComputerNameW(wb, &n)) { u = HWU8(wb); cJSON_AddStringToObject(o, "hostname", u ? u : ""); free(u); }
        n = 256;
        if (GetUserNameW(wb, &n)) { u = HWU8(wb); cJSON_AddStringToObject(o, "user", u ? u : ""); free(u); }
    }
    {
        char ts[32];
        NowStr(ts, (int)sizeof(ts));
        cJSON_AddStringToObject(o, "time", ts);
        cJSON_AddNumberToObject(o, "uptime_s", (double)(GetTickCount64() / 1000ULL));
    }
    {
        HMon mons[8];
        int n = HEnumMonitors(mons, 8), i, px = 0, py = 0, pw = 0, ph = 0, dpi = 96;
        for (i = 0; i < n; i++) {
            px += mons[i].w; py += mons[i].h;
            if (mons[i].primary) { pw = mons[i].w; ph = mons[i].h; dpi = mons[i].dpi; }
        }
        (void)px; (void)py;
        cJSON* scr = cJSON_CreateObject();
        if (!pw) { pw = GetSystemMetrics(SM_CXSCREEN); ph = GetSystemMetrics(SM_CYSCREEN); }
        cJSON_AddNumberToObject(scr, "width", pw);
        cJSON_AddNumberToObject(scr, "height", ph);
        cJSON_AddNumberToObject(scr, "dpi", dpi);
        cJSON_AddNumberToObject(scr, "monitor_count", n);
        cJSON_AddItemToObject(o, "screen", scr);
    }
    {
        SYSTEM_POWER_STATUS ps;
        cJSON* bat = cJSON_CreateObject();
        memset(&ps, 0, sizeof(ps));
        if (GetSystemPowerStatus(&ps)) {
            cJSON_AddBoolToObject(bat, "present", ps.BatteryFlag != 128 && ps.BatteryFlag != 255);
            cJSON_AddNumberToObject(bat, "percent", ps.BatteryLifePercent == 255 ? -1 : ps.BatteryLifePercent);
            cJSON_AddBoolToObject(bat, "charging", ps.ACLineStatus == 1);
        } else {
            cJSON_AddBoolToObject(bat, "present", 0);
            cJSON_AddNumberToObject(bat, "percent", -1);
            cJSON_AddBoolToObject(bat, "charging", 0);
        }
        cJSON_AddItemToObject(o, "battery", bat);
    }
    if (includeVolume) {
        HVolumeState vs;
        cJSON* vo = cJSON_CreateObject();
        HVolumeGet(&vs);
        cJSON_AddNumberToObject(vo, "percent", vs.percent);
        cJSON_AddBoolToObject(vo, "muted", vs.muted);
        cJSON_AddStringToObject(vo, "source", vs.source);
        cJSON_AddItemToObject(o, "volume", vo);
    }
    {
        MEMORYSTATUSEX ms;
        char* cpuName = (char*)malloc(256);
        cJSON* mem = cJSON_CreateObject();
        memset(&ms, 0, sizeof(ms));
        ms.dwLength = sizeof(ms);
        if (GlobalMemoryStatusEx(&ms)) {
            cJSON_AddNumberToObject(mem, "mem_total_mb", (double)(ms.ullTotalPhys / (1024ULL * 1024ULL)));
            cJSON_AddNumberToObject(mem, "mem_used_mb", (double)((ms.ullTotalPhys - ms.ullAvailPhys) / (1024ULL * 1024ULL)));
            cJSON_AddNumberToObject(mem, "mem_percent", (double)ms.dwMemoryLoad);
        }
        cJSON_AddItemToObject(o, "memory", mem);
        if (cpuName) {
            HRegStr(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString", cpuName, 256);
            if (cpuName[0]) cJSON_AddStringToObject(o, "cpu_name", cpuName);
            free(cpuName);
        }
    }
    cJSON_AddItemToObject(o, "disks", HDisksJson());
    {
        cJSON* gpus = cJSON_CreateArray();
        DISPLAY_DEVICEW dd;
        int i;
        memset(&dd, 0, sizeof(dd));
        dd.cb = sizeof(dd);
        for (i = 0; i < 8; i++) {
            if (!EnumDisplayDevicesW(NULL, (DWORD)i, &dd, 0)) break;
            if ((dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) {
                char* u = HWU8(dd.DeviceString);
                if (u && u[0]) {
                    cJSON* g = cJSON_CreateObject();
                    char* d2 = HWU8(dd.DeviceName);
                    cJSON_AddStringToObject(g, "name", u);
                    cJSON_AddStringToObject(g, "adapter", d2 ? d2 : "");
                    cJSON_AddItemToArray(gpus, g);
                    free(d2);
                }
                free(u);
            }
        }
        cJSON_AddItemToObject(o, "gpu", gpus);
    }
    if (includeNet) cJSON_AddItemToObject(o, "network", HNetworkJson());
}

/* ---------- 进程输出捕获（Shell / OCR 共用） ---------- */
static int HGbkToUtf8(const char* data, int len, char** out) {
    wchar_t* w;
    int wn;
    *out = NULL;
    if (len <= 0) { *out = HDup(""); return 1; }
    wn = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, data, len, NULL, 0);
    if (wn <= 0) wn = MultiByteToWideChar(CP_OEMCP, 0, data, len, NULL, 0);
    if (wn <= 0) wn = MultiByteToWideChar(CP_ACP, 0, data, len, NULL, 0);
    if (wn <= 0) { *out = HDup(""); return 0; }
    w = (wchar_t*)malloc(((size_t)wn + 1) * sizeof(wchar_t));
    if (!w) { *out = HDup(""); return 0; }
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, data, len, w, wn);
    if (GetLastError() == ERROR_NO_UNICODE_TRANSLATION || wn <= 0) {
        /* fallback */
    }
    /* 再试一次以确认识别成功（上面可能已失败但返回 0） */
    {
        int ok = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, data, len, w, wn);
        if (ok <= 0) {
            wn = MultiByteToWideChar(CP_OEMCP, 0, data, len, NULL, 0);
            if (wn <= 0) wn = MultiByteToWideChar(CP_ACP, 0, data, len, NULL, 0);
            if (wn > 0) MultiByteToWideChar(CP_OEMCP, 0, data, len, w, wn);
        }
    }
    w[wn] = 0;
    *out = HWU8(w);
    free(w);
    return 1;
}
static int HRunProcessCaptureW(const wchar_t* cmdline, const wchar_t* cwdW, int timeoutMs,
                               const char* taskId, char** outUtf8, int* outTrunc, int* exitCode, long long* durMs) {
    SECURITY_ATTRIBUTES sa;
    HANDLE hRead = NULL, hWrite = NULL;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    wchar_t* cmdBuf;
    char* outBuf;
    int outLen = 0, truncated = 0, timedOut = 0;
    long long t0 = HTick();
    if (outUtf8) *outUtf8 = NULL;
    if (outTrunc) *outTrunc = 0;
    if (exitCode) *exitCode = -1;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    if (!CreatePipe(&hRead, &hWrite, &sa, 0)) return 0;
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = hWrite;
    si.hStdError = hWrite;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    memset(&pi, 0, sizeof(pi));
    cmdBuf = _wcsdup(cmdline ? cmdline : L"");
    if (!cmdBuf) { CloseHandle(hRead); CloseHandle(hWrite); return 0; }
    if (!CreateProcessW(NULL, cmdBuf, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, cwdW, &si, &pi)) {
        free(cmdBuf); CloseHandle(hRead); CloseHandle(hWrite);
        if (outUtf8) *outUtf8 = HDup("");
        return 0;
    }
    free(cmdBuf);
    CloseHandle(hWrite);
    outBuf = (char*)malloc(65536 + 1);
    if (!outBuf) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 2000);
        CloseHandle(pi.hProcess); CloseHandle(pi.hThread); CloseHandle(hRead);
        return 0;
    }
    for (;;) {
        DWORD avail = 0;
        if (PeekNamedPipe(hRead, NULL, 0, NULL, &avail, NULL) && avail > 0) {
            char tmp[4096];
            DWORD got = 0;
            DWORD want = avail > sizeof(tmp) ? (DWORD)sizeof(tmp) : avail;
            if (ReadFile(hRead, tmp, want, &got, NULL) && got > 0) {
                int canTake = 65536 - outLen;
                if (canTake > (int)got) canTake = (int)got;
                if (canTake > 0) { memcpy(outBuf + outLen, tmp, (size_t)canTake); outLen += canTake; }
                if ((int)got > canTake) truncated = 1;
                continue;
            }
        }
        {
            DWORD w = WaitForSingleObject(pi.hProcess, 0);
            if (w == WAIT_OBJECT_0) {
                /* 进程已结束：排空剩余数据 */
                while (PeekNamedPipe(hRead, NULL, 0, NULL, &avail, NULL) && avail > 0) {
                    char tmp[4096];
                    DWORD got = 0;
                    DWORD want = avail > sizeof(tmp) ? (DWORD)sizeof(tmp) : avail;
                    if (!ReadFile(hRead, tmp, want, &got, NULL) || got == 0) break;
                    {
                        int canTake = 65536 - outLen;
                        if (canTake > (int)got) canTake = (int)got;
                        if (canTake > 0) { memcpy(outBuf + outLen, tmp, (size_t)canTake); outLen += canTake; }
                        if ((int)got > canTake) truncated = 1;
                    }
                }
                break;
            }
        }
        if (timeoutMs > 0 && (HTick() - t0) > timeoutMs) { timedOut = 1; break; }
        if (taskId && taskId[0] && HIsCancelRequested(taskId)) { timedOut = 1; break; }
        Sleep(25);
    }
    if (timedOut) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 1500);
    }
    {
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        if (exitCode) *exitCode = timedOut ? -2 : (int)code;
    }
    if (durMs) *durMs = HTick() - t0;
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    CloseHandle(hRead);
    outBuf[outLen] = 0;
    if (outUtf8) {
        /* 先尝试 UTF-8，失败回退 OEM/ACP */
        HGbkToUtf8(outBuf, outLen, outUtf8);
    }
    if (outTrunc) *outTrunc = truncated;
    free(outBuf);
    return timedOut ? 0 : 1;
}

/* ---------- Shell 白名单/黑名单 ---------- */
static int HShellClassify(const char* cmd, char* firstTok, int tokcap, char* reason, int rcap) {
    static const char* deny[] = {
        "format", "diskpart", "bcdedit", "shutdown", "restart-computer", "stop-computer",
        "taskkill", "stop-process", "kill", "del", "erase", "rd", "rmdir", "remove-item",
        "cipher", "takeown", "icacls", "cacls", "reg", "sc", "net", "wmic", "powershell", "pwsh",
        "vssadmin", "wbadmin", "sfc", "chkdsk", "schtasks", "netsh", "runas", "start-process",
        "invoke-expression", "iex", "downloadstring", "curl", "wget", "bitsadmin", "certutil",
        "move", "ren", "rename", "mountvol", "subst", "fsutil", "defrag", "label", "openfiles",
        "assoc", "ftype", "taskkill", "start", "call", "cmd", "cscript", "wscript", "mshta",
        "attrib", "bootrec", "reagentc", "secpol", "gpedit", "lusrmgr", "compmgmt", "diskmgmt",
        "services", "regedit", "taskmgr", NULL
    };
    static const char* ro[] = {
        "dir", "echo", "whoami", "hostname", "ver", "ipconfig", "systeminfo", "tasklist",
        "netstat", "arp", "route", "getmac", "vol", "date", "time", "where", "chcp", NULL
    };
    static const char* ext[] = {
        "mkdir", "md", "copy", "xcopy", "robocopy", "findstr", "sort", "fc", "more", "tree",
        "ping", "tracert", "nslookup", "echo", "dir", NULL
    };
    char clean[1024];
    char tok[64];
    int i, n = 0;
    if (reason && rcap > 0) reason[0] = 0;
    if (firstTok && tokcap > 0) firstTok[0] = 0;
    if (!cmd) { if (reason) HCpy(reason, rcap, "命令为空"); return -1; }
    HCpy(clean, (int)sizeof(clean), cmd);
    HTrim(clean);
    if (!clean[0]) { if (reason) HCpy(reason, rcap, "命令为空"); return -1; }
    for (i = 0; clean[i]; i++) {
        unsigned char ch = (unsigned char)clean[i];
        if (ch == '&' || ch == '|' || ch == '>' || ch == '<' || ch == '^' || ch == '`' ||
            ch == '!' || ch == '%' || ch == '\n' || ch == '\r' || ch == ';') {
            if (reason) HCpy(reason, rcap, "命令包含被禁止的管道/重定向/串联字符");
            return -1;
        }
    }
    while (clean[n] && clean[n] != ' ' && clean[n] != '\t' && n < 63) { tok[n] = clean[n]; n++; }
    tok[n] = 0;
    for (i = 0; tok[i]; i++) tok[i] = (char)tolower((unsigned char)tok[i]);
    {
        char* dot = strrchr(tok, '.');
        if (dot && (!strcmp(dot, ".exe") || !strcmp(dot, ".com") || !strcmp(dot, ".bat") || !strcmp(dot, ".cmd")))
            *dot = 0;
    }
    if (strchr(tok, '\\') || strchr(tok, '/') || strchr(tok, ':')) {
        if (reason) HCpy(reason, rcap, "Shell 仅允许白名单内的裸命令名（禁止路径/脚本）");
        return -1;
    }
    if (firstTok && tokcap > 0) HCpy(firstTok, tokcap, tok);
    for (i = 0; deny[i]; i++) if (!strcmp(tok, deny[i])) {
        if (reason) _snprintf(reason, (size_t)rcap, "命令「%s」在永久黑名单内（危险/破坏性/绕过安全）", tok);
        return -1;
    }
    for (i = 0; ro[i]; i++) if (!strcmp(tok, ro[i])) return 0; /* 只读白名单 */
    for (i = 0; ext[i]; i++) if (!strcmp(tok, ext[i])) return 1; /* 扩展白名单（需 admin+full+确认） */
    if (reason) _snprintf(reason, (size_t)rcap, "命令「%s」不在白名单内，已拒绝", tok);
    return -1;
}

/* ---------- 风险判定（0 low, 1 medium, 2 high, 3 blocked） ---------- */
static int HOpRisk(const char* op, cJSON* args, const char** riskName, char* reason, int rcap) {
    const char* rn = "low";
    int lvl = 0;
    if (reason && rcap) reason[0] = 0;
    if (!op) op = "";
    if (!strcmp(op, "move") || !strcmp(op, "click") || !strcmp(op, "double_click") ||
        !strcmp(op, "right_click") || !strcmp(op, "drag") || !strcmp(op, "scroll") ||
        !strcmp(op, "type") || !strcmp(op, "key") || !strcmp(op, "hotkey") ||
        !strcmp(op, "wait") || !strcmp(op, "screenshot") || !strcmp(op, "window_list") ||
        !strcmp(op, "window_state") || !strcmp(op, "clipboard_get") || !strcmp(op, "volume_get") ||
        !strcmp(op, "window_wait")) {
        lvl = 0; rn = "low";
    } else if (!strcmp(op, "window_activate") || !strcmp(op, "window_minimize") ||
               !strcmp(op, "window_restore") || !strcmp(op, "window_maximize") ||
               !strcmp(op, "window_move") || !strcmp(op, "window_resize") ||
               !strcmp(op, "window_arrange") || !strcmp(op, "window_minimize_others") ||
               !strcmp(op, "window_minimize_all_except_self") ||
               !strcmp(op, "clipboard_set") || !strcmp(op, "volume_set") ||
               !strcmp(op, "volume_up") || !strcmp(op, "volume_down") || !strcmp(op, "mute") ||
               !strcmp(op, "media") || !strcmp(op, "open_url")) {
        lvl = 1; rn = "medium";
    } else if (!strcmp(op, "find_file")) {
        lvl = HBool(args, "open", 0) ? 1 : 0;
        rn = lvl ? "medium" : "low";
    } else if (!strcmp(op, "open_latest")) {
        lvl = HBool(args, "open", 1) ? 1 : 0;
        rn = lvl ? "medium" : "low";
    } else if (!strcmp(op, "open_app")) {
        const char* app = HStr(args, "app");
        const char* path = HStr(args, "path");
        static const char* okapps[] = { "notepad", "calc", "explorer", "mspaint", "settings",
                                        "taskmgr", "snipping", "browser", NULL };
        int known = 0, i;
        for (i = 0; okapps[i]; i++) if (app[0] && !_stricmp(app, okapps[i])) known = 1;
        if (!known && !path[0]) { lvl = 3; rn = "blocked"; if (reason) _snprintf(reason, (size_t)rcap, "未在白名单内的应用：%s", app[0] ? app : "(空)"); }
        else if (path[0]) {
            wchar_t* pw = HU8W(path);
            wchar_t full[MAX_PATH * 2];
            HFullPathW(pw, full, MAX_PATH * 2);
            free(pw);
            if (HPathSensitiveW(full) || HPathBlockedSystemW(full)) { lvl = 3; rn = "blocked"; if (reason) HCpy(reason, rcap, "路径属于敏感/系统目录，禁止启动"); }
            else if (!HPathAllowedW(full)) { lvl = 2; rn = "high"; if (reason) HCpy(reason, rcap, "启动允许目录之外的路径需确认"); }
            else { lvl = 1; rn = "medium"; }
        } else { lvl = 1; rn = "medium"; }
    } else if (!strcmp(op, "open_path")) {
        const char* path = HStr(args, "path");
        wchar_t* pw = HU8W(path);
        wchar_t full[MAX_PATH * 2];
        HFullPathW(pw, full, MAX_PATH * 2);
        free(pw);
        if (!path[0]) { lvl = 3; rn = "blocked"; }
        else if (HPathSensitiveW(full) || HPathBlockedSystemW(full)) { lvl = 3; rn = "blocked"; if (reason) HCpy(reason, rcap, "路径属于敏感/系统目录，禁止打开"); }
        else if (!HPathAllowedW(full)) { lvl = 2; rn = "high"; if (reason) HCpy(reason, rcap, "打开允许目录之外的路径需确认"); }
        else { lvl = 1; rn = "medium"; }
    } else if (!strcmp(op, "window_close")) {
        lvl = 2; rn = "high";
    } else if (!strcmp(op, "shell")) {
        char ft[64], rs[256];
        int cls = HShellClassify(HStr(args, "cmd"), ft, (int)sizeof(ft), rs, (int)sizeof(rs));
        if (cls < 0) { lvl = 3; rn = "blocked"; if (reason) HCpy(reason, rcap, rs); }
        else if (cls == 0) { lvl = 0; rn = "low"; }
        else { lvl = 2; rn = "high"; if (reason) HCpy(reason, rcap, "非只读 Shell 命令需管理员在完全模式下确认"); }
    } else if (!strcmp(op, "clipboard_get")) {
        lvl = 0; rn = "low";
    } else {
        lvl = 3; rn = "blocked";
        if (reason) _snprintf(reason, (size_t)rcap, "不支持的操作：%s", op);
    }
    if (riskName) *riskName = rn;
    return lvl;
}
static int HOpIsReadOnly(const char* op, cJSON* args) {
    if (!op) return 0;
    if (!strcmp(op, "screenshot") || !strcmp(op, "window_list") || !strcmp(op, "window_state") ||
        !strcmp(op, "clipboard_get") || !strcmp(op, "volume_get") || !strcmp(op, "window_wait") ||
        !strcmp(op, "wait")) return 1;
    if (!strcmp(op, "shell")) {
        char ft[64], rs[128];
        return HShellClassify(HStr(args, "cmd"), ft, (int)sizeof(ft), rs, (int)sizeof(rs)) == 0;
    }
    /* find_file 仅在 open=false 时属于只读；open=true 会在资源管理器中打开，只读模式必须拒绝 */
    if (!strcmp(op, "find_file")) return !HBool(args, "open", 0);
    return 0;
}

/* ---------- 打开应用 / 路径 / URL / 最新文件 ---------- */
static int HWaitNewWindow(DWORD pid, const wchar_t* expectProc, HWND* existing, int nexist, HWND* outHwnd, int timeoutMs, char* outProc, int pcap, char* outTitle, int tcap) {
    long long t0 = HTick();
    char expU8[80] = "";
    if (expectProc && expectProc[0]) {
        char* u = HWU8(expectProc);
        if (u) { HCpy(expU8, (int)sizeof(expU8), u); free(u); }
    }
    if (outHwnd) *outHwnd = NULL;
    while (HTick() - t0 < timeoutMs) {
        HWND h = GetTopWindow(NULL);
        while (h) {
            if (IsWindowVisible(h)) {
                wchar_t wtProbe[8] = {0};
                DWORD wpid = 0;
                int seen = 0, i;
                if (HWinTitleW(h, wtProbe, 8) <= 0) { h = GetWindow(h, GW_HWNDNEXT); continue; }
                for (i = 0; i < nexist; i++) if (existing[i] == h) { seen = 1; break; }
                if (!seen) {
                    GetWindowThreadProcessId(h, &wpid);
                    {
                        char pn[128] = {0};
                        int match = 0;
                        HProcName(wpid, pn, (int)sizeof(pn));
                        if (pid && wpid == pid) match = 1;
                        if (expU8[0] && pn[0]) {
                            if (HUtf8ContainsI(pn, expU8)) match = 1;
                            if (strstr(expU8, "CalculatorApp") && HUtf8ContainsI(pn, "ApplicationFrameHost")) match = 1;
                            if (strstr(expU8, "notepad") && HUtf8ContainsI(pn, "notepad")) match = 1;
                        }
                        if (match) {
                            if (outHwnd) *outHwnd = h;
                            if (outTitle && tcap > 0) { wchar_t wt[256] = {0}; char* u; HWinTitleW(h, wt, 256); u = HWU8(wt); HCpy(outTitle, tcap, u ? u : ""); free(u); }
                            if (outProc && pcap > 0) HCpy(outProc, pcap, pn);
                            return 1;
                        }
                    }
                }
            }
            h = GetWindow(h, GW_HWNDNEXT);
        }
        Sleep(60);
    }
    return 0;
}
static int HCollectWindows(HWND* arr, int cap) {
    HWND h = GetTopWindow(NULL);
    int n = 0;
    while (h && n < cap) {
        arr[n++] = h;
        h = GetWindow(h, GW_HWNDNEXT);
    }
    return n;
}
static int HOpenApp(cJSON* args, HActCtx* ctx, cJSON* res) {
    const char* app = HStr(args, "app");
    const char* path = HStr(args, "path");
    static const struct { const char* app; const wchar_t* exe; const char* expect; } map[] = {
        { "notepad", L"notepad.exe", "notepad.exe" },
        { "calc", L"calc.exe", "CalculatorApp" },
        { "explorer", L"explorer.exe", "explorer.exe" },
        { "mspaint", L"mspaint.exe", "mspaint.exe" },
        { "taskmgr", L"taskmgr.exe", "taskmgr.exe" },
        { "snipping", L"snippingtool.exe", "snippingtool.exe" },
        { "settings", L"ms-settings:", "" },
        { "browser", L"", "" },
        { NULL, NULL, NULL }
    };
    int i, matched = -1;
    wchar_t targetW[MAX_PATH * 2] = {0};
    const wchar_t* verb = L"open";
    SHELLEXECUTEINFOW sei;
    DWORD pid = 0;
    HWND before[512];
    int nbefore;
    HWND hwnd = NULL;
    char proc[128] = {0}, title[256] = {0};
    if (!app[0] && !path[0]) { HActErr(ctx, "E_BAD_ARGS", "缺少 app 或 path"); return 0; }
    if (app[0]) {
        for (i = 0; map[i].app; i++) if (!_stricmp(app, map[i].app)) { matched = i; break; }
        if (matched < 0) { HActErr(ctx, "E_BLOCKED", "应用不在白名单内"); return 0; }
    }
    nbefore = HCollectWindows(before, 512);
    if (path[0]) {
        wchar_t* pw = HU8W(path);
        wchar_t full[MAX_PATH * 2];
        HFullPathW(pw, full, MAX_PATH * 2);
        free(pw);
        if (!HPathAllowedW(full)) { HActErr(ctx, "E_BLOCKED", "路径不在允许目录内"); return 0; }
        _snwprintf(targetW, sizeof(targetW) / sizeof(targetW[0]), L"%s", full);
    } else if (matched >= 0 && map[matched].exe[0]) {
        _snwprintf(targetW, sizeof(targetW) / sizeof(targetW[0]), L"%s", map[matched].exe);
    } else if (matched >= 0 && !map[matched].exe[0]) { /* browser */
        wchar_t* urlW = HU8W("https://www.bing.com");
        _snwprintf(targetW, sizeof(targetW) / sizeof(targetW[0]), L"%s", urlW ? urlW : L"https://www.bing.com");
        free(urlW);
    } else {
        HActErr(ctx, "E_BAD_ARGS", "缺少可启动目标");
        return 0;
    }
    memset(&sei, 0, sizeof(sei));
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
    sei.lpVerb = verb;
    sei.lpFile = targetW;
    sei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei)) {
        char msg[128];
        _snprintf(msg, sizeof(msg), "启动失败（错误码 %lu）", (unsigned long)GetLastError());
        HActErr(ctx, "E_INTERNAL", msg);
        return 0;
    }
    if (sei.hProcess) {
        pid = GetProcessId(sei.hProcess);
        CloseHandle(sei.hProcess);
    }
    if (matched >= 0 && !_stricmp(app, "settings")) {
        cJSON_AddBoolToObject(res, "launched", 1);
        cJSON_AddStringToObject(res, "app", app);
        cJSON_AddNumberToObject(res, "pid", 0);
        cJSON_AddNumberToObject(res, "hwnd", 0);
        cJSON_AddStringToObject(res, "title", "");
        cJSON_AddStringToObject(res, "process", "SystemSettings");
        cJSON_AddBoolToObject(res, "window_found", 0);
        return 1;
    }
    {
        wchar_t expectW[64] = {0};
        if (matched >= 0 && map[matched].expect[0]) {
            int n = MultiByteToWideChar(CP_UTF8, 0, map[matched].expect, -1, expectW, 63);
            expectW[n > 0 ? n - 1 : 0] = 0;
        }
        HWaitNewWindow(pid, expectW[0] ? expectW : NULL, before, nbefore, &hwnd, 4000, proc, (int)sizeof(proc), title, (int)sizeof(title));
        if (!hwnd && (pid || expectW[0])) {
            /* UWP/别名进程：放宽 pid 限制，仅按进程名特征再找一次 */
            HWaitNewWindow(0, expectW[0] ? expectW : NULL, before, nbefore, &hwnd, 1800, proc, (int)sizeof(proc), title, (int)sizeof(title));
        }
    }
    cJSON_AddBoolToObject(res, "launched", 1);
    cJSON_AddStringToObject(res, "app", app[0] ? app : path);
    cJSON_AddNumberToObject(res, "pid", (double)pid);
    cJSON_AddNumberToObject(res, "hwnd", (double)(long long)(intptr_t)hwnd);
    cJSON_AddStringToObject(res, "title", title);
    cJSON_AddStringToObject(res, "process", proc);
    cJSON_AddBoolToObject(res, "window_found", hwnd ? 1 : 0);
    return 1;
}
static int HOpenUrl(cJSON* args, HActCtx* ctx, cJSON* res) {
    const char* url = HStr(args, "url");
    wchar_t* w;
    HINSTANCE r;
    if (!url[0] || ( _strnicmp(url, "http://", 7) != 0 && _strnicmp(url, "https://", 8) != 0)) {
        HActErr(ctx, "E_BLOCKED", "仅允许 http/https URL");
        return 0;
    }
    if (strlen(url) > 2000) { HActErr(ctx, "E_BAD_ARGS", "URL 过长"); return 0; }
    w = HU8W(url);
    r = ShellExecuteW(NULL, L"open", w, NULL, NULL, SW_SHOWNORMAL);
    free(w);
    if ((intptr_t)r <= 32) { HActErr(ctx, "E_INTERNAL", "无法调用默认浏览器打开 URL"); return 0; }
    cJSON_AddBoolToObject(res, "opened", 1);
    cJSON_AddStringToObject(res, "url", url);
    return 1;
}
static int HOpenPath(cJSON* args, HActCtx* ctx, cJSON* res) {
    const char* path = HStr(args, "path");
    wchar_t* pw;
    wchar_t full[MAX_PATH * 2];
    DWORD attr;
    HINSTANCE r;
    if (!path[0]) { HActErr(ctx, "E_BAD_ARGS", "缺少 path"); return 0; }
    pw = HU8W(path);
    HFullPathW(pw, full, MAX_PATH * 2);
    free(pw);
    attr = GetFileAttributesW(full);
    if (attr == INVALID_FILE_ATTRIBUTES) { HActErr(ctx, "E_NOT_FOUND", "路径不存在"); return 0; }
    if (!HPathAllowedW(full)) { HActErr(ctx, "E_BLOCKED", "路径不在允许目录内"); return 0; }
    if (attr & FILE_ATTRIBUTE_DIRECTORY) {
        r = ShellExecuteW(NULL, L"open", full, NULL, NULL, SW_SHOWNORMAL);
    } else {
        wchar_t params[MAX_PATH * 2 + 16];
        _snwprintf(params, sizeof(params) / sizeof(params[0]), L"/select,\"%s\"", full);
        params[sizeof(params) / sizeof(params[0]) - 1] = 0;
        r = ShellExecuteW(NULL, L"open", L"explorer.exe", params, NULL, SW_SHOWNORMAL);
    }
    if ((intptr_t)r <= 32) { HActErr(ctx, "E_INTERNAL", "打开路径失败"); return 0; }
    {
        char* f8 = HWU8(full);
        cJSON_AddBoolToObject(res, "opened", 1);
        cJSON_AddStringToObject(res, "path", f8 ? f8 : "");
        cJSON_AddBoolToObject(res, "is_dir", (attr & FILE_ATTRIBUTE_DIRECTORY) ? 1 : 0);
        free(f8);
    }
    return 1;
}

/* 关键词“任一命中”搜索并取最新 */
static cJSON* HSearchLatest(cJSON* keywords, int kind, const char* roots, int maxDepth, int* outScanned) {
    cJSON* all = cJSON_CreateArray();
    int nk = (keywords && cJSON_IsArray(keywords)) ? cJSON_GetArraySize(keywords) : 0;
    int scanned = 0;
    if (nk == 0) {
        cJSON* got = HSearchFiles("", kind, roots, 40, maxDepth, &scanned);
        int i, n = cJSON_GetArraySize(got);
        for (i = 0; i < n; i++) cJSON_AddItemToArray(all, cJSON_Duplicate(cJSON_GetArrayItem(got, i), 1));
        cJSON_Delete(got);
    } else {
        int k;
        for (k = 0; k < nk; k++) {
            cJSON* kv = cJSON_GetArrayItem(keywords, k);
            const char* kw = cJSON_IsString(kv) ? kv->valuestring : (cJSON_IsNumber(kv) ? "" : "");
            cJSON* got;
            int i, j, n;
            if (!kw || !kw[0]) continue;
            got = HSearchFiles(kw, kind, roots, 30, maxDepth, &scanned);
            n = cJSON_GetArraySize(got);
            for (i = 0; i < n; i++) {
                cJSON* it = cJSON_GetArrayItem(got, i);
                const char* p = HStr(it, "path");
                int dup = 0;
                int an = cJSON_GetArraySize(all);
                for (j = 0; j < an; j++) {
                    if (!strcmp(HStr(cJSON_GetArrayItem(all, j), "path"), p)) { dup = 1; break; }
                }
                if (!dup) cJSON_AddItemToArray(all, cJSON_Duplicate(it, 1));
            }
            cJSON_Delete(got);
        }
    }
    if (outScanned) *outScanned = scanned;
    HSortByMtime(all);
    return all;
}
static int HOpenLatest(cJSON* args, HActCtx* ctx, cJSON* res, int doOpen) {
    const char* kindS = HStr(args, "kind");
    int kind = (!_stricmp(kindS, "file")) ? 2 : 1;
    const char* roots = HStr(args, "roots");
    cJSON* kws = cJSON_GetObjectItemCaseSensitive(args, "keywords");
    cJSON* list;
    int scanned = 0, n;
    const char* kwbuf[8];
    cJSON* kwarr = NULL;
    int i;
    if (!roots[0]) roots = "desktop,documents,downloads,pictures";
    if (cJSON_IsString(kws) && kws->valuestring && kws->valuestring[0]) {
        /* 字符串拆分为 2-4 字关键词（中文按顿号/空格/逗号拆分；整体 + 分词） */
        kwarr = cJSON_CreateArray();
        {
            char tmp[256];
            char* next = NULL;
            char* tok;
            HCpy(tmp, (int)sizeof(tmp), kws->valuestring);
            tok = strtok_s(tmp, ", ，、;；/", &next);
            while (tok) {
                HTrim(tok);
                if (tok[0]) cJSON_AddItemToArray(kwarr, cJSON_CreateString(tok));
                tok = strtok_s(NULL, ", ，、;；/", &next);
            }
            if (cJSON_GetArraySize(kwarr) == 0) cJSON_AddItemToArray(kwarr, cJSON_CreateString(kws->valuestring));
        }
        kws = kwarr;
    }
    list = HSearchLatest(kws, kind, roots, HInt(args, "depth", 4), &scanned);
    n = cJSON_GetArraySize(list);
    cJSON_AddNumberToObject(res, "scanned", scanned);
    cJSON_AddNumberToObject(res, "matches", n);
    if (n == 0) {
        cJSON_AddBoolToObject(res, "found", 0);
        cJSON_AddStringToObject(res, "message", "未找到匹配的文件/文件夹");
        cJSON_Delete(list);
        if (kwarr) cJSON_Delete(kwarr);
        return 1; /* 操作本身成功，found=false 如实返回 */
    }
    {
        cJSON* best = cJSON_GetArrayItem(list, 0);
        const char* path = HStr(best, "path");
        cJSON_AddBoolToObject(res, "found", 1);
        cJSON_AddStringToObject(res, "path", path);
        cJSON_AddStringToObject(res, "name", HStr(best, "name"));
        cJSON_AddBoolToObject(res, "is_dir", HBool(best, "is_dir", 0));
        cJSON_AddStringToObject(res, "modified", HStr(best, "modified"));
        {
            cJSON* cands = cJSON_CreateArray();
            for (i = 0; i < n && i < 5; i++) {
                cJSON* c = cJSON_CreateObject();
                cJSON* it = cJSON_GetArrayItem(list, i);
                cJSON_AddStringToObject(c, "name", HStr(it, "name"));
                cJSON_AddStringToObject(c, "path", HStr(it, "path"));
                cJSON_AddStringToObject(c, "modified", HStr(it, "modified"));
                cJSON_AddBoolToObject(c, "is_dir", HBool(it, "is_dir", 0));
                cJSON_AddItemToArray(cands, c);
            }
            cJSON_AddItemToObject(res, "candidates", cands);
        }
        if (doOpen) {
            wchar_t* pw = HU8W(path);
            wchar_t full[MAX_PATH * 2];
            HFullPathW(pw, full, MAX_PATH * 2);
            free(pw);
            if (!HPathAllowedW(full)) {
                cJSON_AddBoolToObject(res, "opened", 0);
                cJSON_AddStringToObject(res, "open_error", "匹配路径不在允许目录内，未打开");
            } else if (HBool(best, "is_dir", 0)) {
                HINSTANCE r = ShellExecuteW(NULL, L"open", full, NULL, NULL, SW_SHOWNORMAL);
                cJSON_AddBoolToObject(res, "opened", (intptr_t)r > 32 ? 1 : 0);
            } else {
                wchar_t params[MAX_PATH * 2 + 16];
                _snwprintf(params, sizeof(params) / sizeof(params[0]), L"/select,\"%s\"", full);
                params[sizeof(params) / sizeof(params[0]) - 1] = 0;
                {
                    HINSTANCE r = ShellExecuteW(NULL, L"open", L"explorer.exe", params, NULL, SW_SHOWNORMAL);
                    cJSON_AddBoolToObject(res, "opened", (intptr_t)r > 32 ? 1 : 0);
                }
            }
        }
    }
    /* 清理未用变量告警 */
    (void)kwbuf;
    cJSON_Delete(list);
    if (kwarr) cJSON_Delete(kwarr);
    return 1;
}

/* ---------- host.act 执行（内部，不处理确认令牌） ---------- */
static cJSON* HActExec(const char* op, cJSON* args, HActCtx* ctx, int* okOut);

static int HWaitInterruptible(int ms, const char* taskId) {
    long long t0 = HTick();
    if (ms < 0) ms = 0;
    if (ms > 10000) ms = 10000;
    while (HTick() - t0 < ms) {
        if (taskId && taskId[0] && HIsCancelRequested(taskId)) return 0;
        Sleep(60);
    }
    return 1;
}

/* 触摸所有操作分支（实现较长，见下） */
static cJSON* HActExec(const char* op, cJSON* args, HActCtx* ctx, int* okOut) {
    cJSON* res = cJSON_CreateObject();
    int ok = 1;
    if (okOut) *okOut = 1;
    if (!op) op = "";
    if (!strcmp(op, "move")) {
        int x = HInt(args, "x", 0), y = HInt(args, "y", 0);
        HMouseMoveAbs(x, y);
        cJSON_AddStringToObject(res, "op", "move");
        cJSON_AddNumberToObject(res, "x", x);
        cJSON_AddNumberToObject(res, "y", y);
    } else if (!strcmp(op, "click") || !strcmp(op, "double_click") || !strcmp(op, "right_click")) {
        int hasXY = (args && (cJSON_GetObjectItemCaseSensitive(args, "x") || cJSON_GetObjectItemCaseSensitive(args, "y")));
        int x = HInt(args, "x", 0), y = HInt(args, "y", 0);
        int button = !strcmp(op, "right_click") ? 1 : 0;
        const char* bs = HStr(args, "button");
        if (!_stricmp(bs, "right")) button = 1;
        else if (!_stricmp(bs, "middle")) button = 2;
        else if (!_stricmp(bs, "left")) button = 0;
        {
            int count = HInt(args, "count", !strcmp(op, "double_click") ? 2 : 1);
            HClickAt(x, y, hasXY, button, count);
            cJSON_AddStringToObject(res, "op", op);
            cJSON_AddBoolToObject(res, "has_xy", hasXY);
            cJSON_AddNumberToObject(res, "x", x);
            cJSON_AddNumberToObject(res, "y", y);
            cJSON_AddNumberToObject(res, "count", count);
        }
    } else if (!strcmp(op, "drag")) {
        cJSON* from = cJSON_GetObjectItemCaseSensitive(args, "from");
        cJSON* to = cJSON_GetObjectItemCaseSensitive(args, "to");
        int x1 = from ? HInt(from, "x", 0) : HInt(args, "x1", HInt(args, "x", 0));
        int y1 = from ? HInt(from, "y", 0) : HInt(args, "y1", HInt(args, "y", 0));
        int x2 = to ? HInt(to, "x", 0) : HInt(args, "x2", 0);
        int y2 = to ? HInt(to, "y", 0) : HInt(args, "y2", 0);
        HDragTo(x1, y1, x2, y2, HInt(args, "duration_ms", 500), ctx->task_id);
        cJSON_AddStringToObject(res, "op", "drag");
        cJSON_AddNumberToObject(res, "from_x", x1); cJSON_AddNumberToObject(res, "from_y", y1);
        cJSON_AddNumberToObject(res, "to_x", x2); cJSON_AddNumberToObject(res, "to_y", y2);
    } else if (!strcmp(op, "scroll")) {
        int dy = HInt(args, "dy", HInt(args, "delta", -3));
        int dx = HInt(args, "dx", 0);
        if (cJSON_GetObjectItemCaseSensitive(args, "x") || cJSON_GetObjectItemCaseSensitive(args, "y"))
            HMouseMoveAbs(HInt(args, "x", 0), HInt(args, "y", 0));
        HScrollAt(dx, dy);
        cJSON_AddStringToObject(res, "op", "scroll");
        cJSON_AddNumberToObject(res, "dy", dy);
        cJSON_AddNumberToObject(res, "dx", dx);
    } else if (!strcmp(op, "type")) {
        const char* text = HStr(args, "text");
        if (!HTypeText(text, HBool(args, "paste", 0), ctx->task_id, ctx)) { ok = 0; }
        else {
            cJSON_AddStringToObject(res, "op", "type");
            cJSON_AddNumberToObject(res, "length", (double)strlen(text));
            cJSON_AddStringToObject(res, "method", HBool(args, "paste", 0) ? "clipboard_paste" : "unicode_input");
        }
    } else if (!strcmp(op, "key")) {
        const char* kn = HStr(args, "key");
        WORD vk;
        if (!kn[0]) kn = HStr(args, "keys");
        vk = HVkFromName(kn);
        if (!vk) { HActErr(ctx, "E_BAD_ARGS", "未知按键名"); ok = 0; }
        else { HKeyTap(vk); cJSON_AddStringToObject(res, "op", "key"); cJSON_AddStringToObject(res, "key", kn); }
    } else if (!strcmp(op, "hotkey")) {
        const char* keys = HStr(args, "keys");
        if (!keys[0]) keys = HStr(args, "combo");
        if (!HHotkey(keys, ctx)) ok = 0;
        else { cJSON_AddStringToObject(res, "op", "hotkey"); cJSON_AddStringToObject(res, "keys", keys); }
    } else if (!strcmp(op, "wait")) {
        int ms = HInt(args, "ms", 500);
        if (ms > 10000) ms = 10000;
        if (!HWaitInterruptible(ms, ctx->task_id)) { HActErr(ctx, "E_CANCELLED", "等待被取消/急停"); ok = 0; }
        else { cJSON_AddStringToObject(res, "op", "wait"); cJSON_AddNumberToObject(res, "ms", ms); }
    } else if (!strcmp(op, "screenshot")) {
        HShot shot;
        RECT rc;
        int dpi = 96, mi = 0;
        char err[256] = {0};
        if (!HCaptureScope(args, &shot, &rc, &dpi, &mi, err, (int)sizeof(err))) {
            HActErr(ctx, "E_INTERNAL", err); ok = 0;
        } else {
            cJSON* info = NULL;
            const char* save = HStr(args, "save");
            if (save[0]) {
                wchar_t dirW[MAX_PATH * 2], fileW[MAX_PATH];
                wchar_t* sw;
                const char* nm = HStr(args, "name");
                int isAbs = HIsAbsPathU8(save);
                char fname[160];
                if (nm[0]) HCpy(fname, (int)sizeof(fname), nm);
                else {
                    char ts[32];
                    NowStr(ts, (int)sizeof(ts));
                    _snprintf(fname, sizeof(fname), "host_%s.png", ts);
                    fname[sizeof(fname) - 1] = 0;
                }
                {
                    size_t i;
                    for (i = 0; fname[i]; i++) if (fname[i] == '/' || fname[i] == '\\' || fname[i] == ':' || fname[i] == '*' || fname[i] == '?' || fname[i] == '"' || fname[i] == '<' || fname[i] == '>' || fname[i] == '|') fname[i] = '_';
                }
                if (!strstr(fname, ".")) strncat(fname, ".png", sizeof(fname) - strlen(fname) - 1);
                if (isAbs) {
                    sw = HU8W(save);
                    {
                        wchar_t full[MAX_PATH * 2];
                        HFullPathW(sw, full, MAX_PATH * 2);
                        if (HPathSensitiveW(full) || HPathBlockedSystemW(full) || !HPathAllowedW(full)) {
                            HActErr(ctx, "E_BLOCKED", "截图保存路径不在允许目录内");
                            ok = 0;
                        } else {
                            const wchar_t* dot = wcsrchr(full, L'.');
                            const wchar_t* sl = wcsrchr(full, L'\\');
                            if (dot && sl && dot > sl) {
                                size_t dlen = (size_t)(dot - full);
                                wcsncpy(dirW, full, dlen); dirW[dlen] = 0;
                                wcsncpy(fileW, full + dlen + 1, MAX_PATH - 1); fileW[MAX_PATH - 1] = 0;
                            } else {
                                wcsncpy(dirW, full, MAX_PATH * 2 - 1); dirW[MAX_PATH * 2 - 1] = 0;
                                {
                                    wchar_t* fw = HU8W(fname);
                                    _snwprintf(fileW, MAX_PATH, L"%s", fw ? fw : L"shot.png");
                                    free(fw);
                                }
                            }
                        }
                    }
                    free(sw);
                }
                if (ok) {
                    if (!isAbs) {
                        wchar_t* sw2;
                        if (!HSafeRelPath(save)) { HActErr(ctx, "E_BAD_ARGS", "save 相对路径非法"); ok = 0; }
                        else {
                            /* 若 save 指定为目录（如 tests），目录=files\tests；若 save 含 .png 视为文件 */
                            int saveIsFile = (strstr(save, ".png") != NULL);
                            char dirRel[256];
                            HCpy(dirRel, (int)sizeof(dirRel), save);
                            if (saveIsFile) {
                                char* sl1 = strrchr(dirRel, '/');
                                char* sl2 = strrchr(dirRel, '\\');
                                char* sl = sl1 > sl2 ? sl1 : sl2;
                                if (sl) { *sl = 0; HCpy(fname, (int)sizeof(fname), sl + 1); } else { HCpy(fname, (int)sizeof(fname), dirRel); dirRel[0] = 0; }
                            }
                            sw2 = HU8W(dirRel);
                            HHostDirW(dirW, (int)(sizeof(dirW) / sizeof(dirW[0])), L"files");
                            if (sw2 && sw2[0]) {
                                size_t dl = wcslen(dirW);
                                _snwprintf(dirW + dl, (sizeof(dirW) / sizeof(dirW[0])) - dl, L"\\%s", sw2);
                            }
                            free(sw2);
                            {
                                wchar_t* fw = HU8W(fname);
                                _snwprintf(fileW, MAX_PATH, L"%s", fw ? fw : L"shot.png");
                                free(fw);
                            }
                        }
                    }
                    if (ok) {
                        info = HSaveShotToFile(&shot, dirW, fileW, "screenshot", ctx->perm ? ctx->perm->actor : "", ctx->task_id, err, (int)sizeof(err));
                        if (!info) { HActErr(ctx, "E_INTERNAL", err[0] ? err : "截图保存失败"); ok = 0; }
                    }
                }
            } else {
                info = HSaveShot(&shot, 0, "screenshot", ctx->perm ? ctx->perm->actor : "", ctx->task_id, 1);
                if (!info) { HActErr(ctx, "E_INTERNAL", "截图保存失败"); ok = 0; }
            }
            if (ok && info) {
                cJSON_AddNumberToObject(info, "capture_x", rc.left);
                cJSON_AddNumberToObject(info, "capture_y", rc.top);
                cJSON_AddNumberToObject(info, "capture_w", rc.right - rc.left);
                cJSON_AddNumberToObject(info, "capture_h", rc.bottom - rc.top);
                cJSON_AddNumberToObject(info, "dpi", dpi);
                cJSON* shots = cJSON_CreateObject();
                cJSON_AddStringToObject(res, "op", "screenshot");
                cJSON_AddItemToObject(res, "shot", cJSON_Duplicate(info, 1));
                cJSON_AddItemToObject(shots, "shot", info);
                cJSON_AddItemToObject(res, "__evidence_shots", shots);
            }
            HShotFree(&shot);
        }
    } else if (!strcmp(op, "window_list")) {
        cJSON* arr = HWindowsJson(HBool(args, "include_all", 0), HInt(args, "limit", 80));
        cJSON_AddStringToObject(res, "op", "window_list");
        cJSON_AddItemToObject(res, "windows", arr);
        cJSON_AddNumberToObject(res, "count", cJSON_GetArraySize(arr));
    } else if (!strcmp(op, "window_state")) {
        HWND h = NULL;
        char err[128] = {0};
        if (!HResolveTarget(args, &h, err, (int)sizeof(err)) || !h) { HActErr(ctx, "E_NOT_FOUND", err); ok = 0; }
        else {
            cJSON_AddStringToObject(res, "op", "window_state");
            cJSON_AddItemToObject(res, "window", HWindowInfoJson(h, GetForegroundWindow()));
            cJSON_AddItemToObject(res, "foreground", HWindowInfoJson(GetForegroundWindow(), GetForegroundWindow()));
        }
    } else if (!strcmp(op, "clipboard_get")) {
        int len = 0, trunc = 0;
        char* txt = HClipGet(&len, &trunc);
        int mask = HBool(args, "mask", ctx->perm ? ctx->perm->clipboard_redact : 1);
        char* final = mask ? HClipMask(txt ? txt : "") : HDup(txt ? txt : "");
        cJSON_AddStringToObject(res, "op", "clipboard_get");
        cJSON_AddStringToObject(res, "text", final ? final : "");
        cJSON_AddNumberToObject(res, "length", len);
        cJSON_AddBoolToObject(res, "truncated", trunc);
        cJSON_AddBoolToObject(res, "masked", mask);
        free(final);
        if (txt) free(txt);
    } else if (!strcmp(op, "clipboard_set")) {
        const char* text = HStr(args, "text");
        if (!HClipSet(text)) { HActErr(ctx, "E_INTERNAL", "写入剪贴板失败"); ok = 0; }
        else {
            cJSON_AddStringToObject(res, "op", "clipboard_set");
            cJSON_AddNumberToObject(res, "length", (double)strlen(text));
            cJSON_AddBoolToObject(res, "written", 1);
        }
    } else if (!strcmp(op, "volume_get")) {
        HVolumeState vs;
        HVolumeGet(&vs);
        cJSON_AddStringToObject(res, "op", "volume_get");
        cJSON_AddNumberToObject(res, "percent", vs.percent);
        cJSON_AddBoolToObject(res, "muted", vs.muted);
        cJSON_AddStringToObject(res, "source", vs.source);
        cJSON_AddBoolToObject(res, "available", vs.ok);
    } else if (!strcmp(op, "volume_set") || !strcmp(op, "volume_up") || !strcmp(op, "volume_down") || !strcmp(op, "mute")) {
        HVolumeState before, after;
        int target = -1, setMute = 0, muteVal = 0;
        HVolumeGet(&before);
        if (!strcmp(op, "volume_set")) {
            target = HInt(args, "percent", HInt(args, "value", -1));
            if (target < 0 || target > 100) { HActErr(ctx, "E_BAD_ARGS", "percent 需在 0-100"); ok = 0; }
        } else if (!strcmp(op, "volume_up")) {
            int delta = HInt(args, "delta", 10);
            target = before.percent + delta; if (target > 100) target = 100;
        } else if (!strcmp(op, "volume_down")) {
            int delta = HInt(args, "delta", 10);
            target = before.percent - delta; if (target < 0) target = 0;
        } else {
            setMute = 1; muteVal = HBool(args, "muted", !before.muted);
        }
        if (ok) {
            int done = HVolumeEndpointSet(target, setMute, muteVal);
            if (!done) {
                if (target >= 0) {
                    DWORD v = (DWORD)(target * 65535 / 100);
                    done = (waveOutSetVolume(0, v | (v << 16)) == MMSYSERR_NOERROR);
                } else if (setMute) {
                    DWORD v = muteVal ? 0 : 0xFFFF;
                    done = (waveOutSetVolume(0, v | (v << 16)) == MMSYSERR_NOERROR);
                }
            }
            if (!done) { HActErr(ctx, "E_UNSUPPORTED", "音量控制接口不可用"); ok = 0; }
            else {
                HVolumeGet(&after);
                cJSON_AddStringToObject(res, "op", op);
                cJSON_AddNumberToObject(res, "before_percent", before.percent);
                cJSON_AddNumberToObject(res, "after_percent", after.percent);
                cJSON_AddBoolToObject(res, "after_muted", after.muted);
                cJSON_AddStringToObject(res, "source", after.source);
                cJSON_AddNumberToObject(res, "percent", after.percent);
                cJSON_AddBoolToObject(res, "muted", after.muted);
            }
        }
    } else if (!strcmp(op, "media")) {
        const char* act = HStr(args, "action");
        WORD vk = VK_MEDIA_PLAY_PAUSE;
        if (!_stricmp(act, "next")) vk = VK_MEDIA_NEXT_TRACK;
        else if (!_stricmp(act, "prev") || !_stricmp(act, "previous")) vk = VK_MEDIA_PREV_TRACK;
        else if (!_stricmp(act, "stop")) vk = VK_MEDIA_STOP;
        else if (!_stricmp(act, "play") || !_stricmp(act, "pause") || !_stricmp(act, "play_pause") || !act[0]) vk = VK_MEDIA_PLAY_PAUSE;
        else { HActErr(ctx, "E_BAD_ARGS", "未知媒体动作"); ok = 0; }
        if (ok) { HKeyTap(vk); cJSON_AddStringToObject(res, "op", "media"); cJSON_AddStringToObject(res, "action", act[0] ? act : "play_pause"); }
    } else if (!strcmp(op, "window_activate") || !strcmp(op, "window_minimize") || !strcmp(op, "window_restore") ||
               !strcmp(op, "window_maximize") || !strcmp(op, "window_move") || !strcmp(op, "window_resize")) {
        HWND h = NULL;
        char err[128] = {0};
        if (!HResolveTarget(args, &h, err, (int)sizeof(err)) || !h) { HActErr(ctx, "E_NOT_FOUND", err); ok = 0; }
        else {
            if (!strcmp(op, "window_activate")) {
                if (IsIconic(h)) ShowWindow(h, SW_RESTORE);
                if (IsWindowVisible(h)) {
                    DWORD fgTid = GetWindowThreadProcessId(GetForegroundWindow(), NULL);
                    DWORD myTid = GetCurrentThreadId();
                    AttachThreadInput(myTid, fgTid, TRUE);
                    BringWindowToTop(h);
                    SetForegroundWindow(h);
                    SetActiveWindow(h);
                    AttachThreadInput(myTid, fgTid, FALSE);
                }
                Sleep(200);
                cJSON_AddBoolToObject(res, "foreground_ok", GetForegroundWindow() == h ? 1 : 0);
            } else if (!strcmp(op, "window_minimize")) {
                ShowWindow(h, SW_MINIMIZE);
                Sleep(120);
            } else if (!strcmp(op, "window_restore")) {
                ShowWindow(h, SW_RESTORE);
                Sleep(120);
            } else if (!strcmp(op, "window_maximize")) {
                ShowWindow(h, SW_MAXIMIZE);
                Sleep(160);
            } else {
                RECT rc;
                int x, y, w, hh;
                GetWindowRect(h, &rc);
                x = HInt(args, "x", rc.left);
                y = HInt(args, "y", rc.top);
                w = HInt(args, "w", rc.right - rc.left);
                hh = HInt(args, "h", rc.bottom - rc.top);
                if (x < -10000 || y < -10000 || w < 80 || hh < 60 || w > 10000 || hh > 10000) { HActErr(ctx, "E_BAD_ARGS", "窗口位置/尺寸无效"); ok = 0; }
                else { MoveWindow(h, x, y, w, hh, TRUE); Sleep(120); }
            }
            if (ok) {
                cJSON_AddStringToObject(res, "op", op);
                cJSON_AddItemToObject(res, "window", HWindowInfoJson(h, GetForegroundWindow()));
                cJSON_AddNumberToObject(res, "hwnd", (double)(long long)(intptr_t)h);
                cJSON_AddBoolToObject(res, "is_minimized", IsIconic(h) ? 1 : 0);
                cJSON_AddBoolToObject(res, "is_maximized", IsZoomed(h) ? 1 : 0);
            }
        }
    } else if (!strcmp(op, "window_arrange") || !strcmp(op, "window_minimize_others") || !strcmp(op, "window_minimize_all_except_self")) {
        const char* mode = HStr(args, "mode");
        if (!strcmp(op, "window_minimize_others") || !strcmp(op, "window_minimize_all_except_self")) mode = "minimize_others";
        if (!mode[0]) mode = "tile_h";
        if (!strcmp(mode, "minimize_others")) {
            HWND self = GetForegroundWindow();
            DWORD myPid = GetCurrentProcessId();
            HWND list[64];
            int n = 0, i, minimized = 0;
            HWND h = GetTopWindow(NULL);
            cJSON* names = cJSON_CreateArray();
            /* 排除本应用窗口（犀照自身不最小化） */
            while (h && n < 64) {
                if (h != self && IsWindowVisible(h) && !IsIconic(h) && !GetWindow(h, GW_OWNER)) {
                    DWORD pid = 0;
                    { wchar_t tw0[8] = {0}; if (HWinTitleW(h, tw0, 8) <= 0) goto wn_next1; }
                    char pn[128] = {0};
                    GetWindowThreadProcessId(h, &pid);
                    HProcName(pid, pn, (int)sizeof(pn));
                    if (pid != myPid && _stricmp(pn, "XizhaoC.exe") != 0) list[n++] = h;
                }
                wn_next1:
                h = GetWindow(h, GW_HWNDNEXT);
            }
            for (i = 0; i < n; i++) {
                wchar_t wt[128] = {0};
                char* u;
                HWinTitleW(list[i], wt, 128);
                ShowWindow(list[i], SW_MINIMIZE);
                minimized++;
                u = HWU8(wt);
                cJSON_AddItemToArray(names, cJSON_CreateString(u ? u : ""));
                free(u);
            }
            Sleep(150);
            cJSON_AddStringToObject(res, "op", op);
            cJSON_AddStringToObject(res, "mode", "minimize_others");
            cJSON_AddNumberToObject(res, "affected", minimized);
            cJSON_AddItemToObject(res, "windows", names);
        } else {
            HWND list[64];
            int n = 0, i;
            RECT wa;
            HWND h = GetTopWindow(NULL);
            DWORD myPid = GetCurrentProcessId();
            SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
            while (h && n < 64) {
                if (IsWindowVisible(h) && !IsIconic(h) && !GetWindow(h, GW_OWNER)) {
                    DWORD pid = 0;
                    { wchar_t tw0[8] = {0}; if (HWinTitleW(h, tw0, 8) <= 0) { h = GetWindow(h, GW_HWNDNEXT); continue; } }
                    GetWindowThreadProcessId(h, &pid);
                    if (pid != myPid) list[n++] = h;
                }
                h = GetWindow(h, GW_HWNDNEXT);
            }
            if (n == 0) { HActErr(ctx, "E_NOT_FOUND", "没有可排列的窗口"); ok = 0; }
            else {
                int cols = (int)ceil(sqrt((double)n));
                int rows = (n + cols - 1) / cols;
                int aw = wa.right - wa.left, ah = wa.bottom - wa.top;
                for (i = 0; i < n; i++) {
                    int cx = i % cols, cy = i / cols;
                    int x = wa.left + cx * aw / cols, y = wa.top + cy * ah / rows;
                    int w = aw / cols, hh = ah / rows;
                    if (!strcmp(mode, "cascade")) { x = wa.left + i * 28; y = wa.top + i * 28; w = aw - 56; hh = ah - 56; }
                    ShowWindow(list[i], SW_RESTORE);
                    MoveWindow(list[i], x, y, w, hh, TRUE);
                }
                Sleep(150);
                cJSON_AddStringToObject(res, "op", op);
                cJSON_AddStringToObject(res, "mode", mode);
                cJSON_AddNumberToObject(res, "affected", n);
            }
        }
    } else if (!strcmp(op, "window_wait")) {
        HWND h = NULL;
        char err[128] = {0};
        int timeout = HInt(args, "timeout_ms", 5000);
        if (timeout > 30000) timeout = 30000;
        {
            long long t0 = HTick();
            int found = 0;
            while (HTick() - t0 < timeout) {
                if (HResolveTarget(args, &h, err, (int)sizeof(err)) && h) { found = 1; break; }
                if (ctx->task_id && HIsCancelRequested(ctx->task_id)) break;
                Sleep(120);
            }
            if (!found) { HActErr(ctx, "E_TIMEOUT", err[0] ? err : "等待窗口超时"); ok = 0; }
            else {
                cJSON_AddStringToObject(res, "op", "window_wait");
                cJSON_AddBoolToObject(res, "found", 1);
                cJSON_AddItemToObject(res, "window", HWindowInfoJson(h, GetForegroundWindow()));
                cJSON_AddNumberToObject(res, "hwnd", (double)(long long)(intptr_t)h);
            }
        }
    } else if (!strcmp(op, "window_close")) {
        HWND h = NULL;
        char err[128] = {0};
        if (!HResolveTarget(args, &h, err, (int)sizeof(err)) || !h) { HActErr(ctx, "E_NOT_FOUND", err); ok = 0; }
        else {
            DWORD pid = 0;
            char info[128] = {0};
            GetWindowThreadProcessId(h, &pid);
            HProcName(pid, info, (int)sizeof(info));
            if (pid == GetCurrentProcessId() || !_stricmp(info, "XizhaoC.exe")) {
                HActErr(ctx, "E_BLOCKED", "禁止关闭犀照自身窗口");
                ok = 0;
            } else {
                cJSON* wi = HWindowInfoJson(h, GetForegroundWindow());
                int discard = HBool(args, "discard", 0);
                if (discard && IsWindowVisible(h)) {
                    if (IsIconic(h)) ShowWindow(h, SW_RESTORE);
                    SetForegroundWindow(h);
                    Sleep(120);
                }
                PostMessageW(h, WM_CLOSE, 0, 0);
                {
                    long long t0 = HTick();
                    int closed = 0, promptHandled = 0;
                    while (HTick() - t0 < 1500) {
                        if (!IsWindow(h)) { closed = 1; break; }
                        Sleep(60);
                    }
                    if (!closed && discard) {
                        /* 目标弹出“是否保存”确认：针对本次任务/测试打开的窗口选择“不保存(N)” */
                        Sleep(350);
                        if (IsWindow(h)) {
                            keybd_event((BYTE)'N', 0, 0, 0);
                            Sleep(45);
                            keybd_event((BYTE)'N', 0, KEYEVENTF_KEYUP, 0);
                            promptHandled = 1;
                        }
                        t0 = HTick();
                        while (HTick() - t0 < 1800) {
                            if (!IsWindow(h)) { closed = 1; break; }
                            Sleep(60);
                        }
                    }
                    cJSON_AddStringToObject(res, "op", "window_close");
                    cJSON_AddBoolToObject(res, "closed", closed);
                    cJSON_AddBoolToObject(res, "discard", discard ? 1 : 0);
                    cJSON_AddBoolToObject(res, "prompt_handled", promptHandled);
                    cJSON_AddItemToObject(res, "window", wi);
                    if (!closed) {
                        cJSON_AddStringToObject(res, "note", "窗口未关闭（可能弹出保存确认/或忽略 WM_CLOSE）；未强制结束进程");
                    }
                }
            }
        }
    } else if (!strcmp(op, "open_app")) {
        ok = HOpenApp(args, ctx, res);
    } else if (!strcmp(op, "open_url")) {
        ok = HOpenUrl(args, ctx, res);
    } else if (!strcmp(op, "open_path")) {
        ok = HOpenPath(args, ctx, res);
    } else if (!strcmp(op, "open_latest") || !strcmp(op, "find_file")) {
        int doOpen = !strcmp(op, "find_file") ? HBool(args, "open", 0) : HBool(args, "open", 1);
        HOpenLatest(args, ctx, res, doOpen);
        cJSON_AddStringToObject(res, "op", op);
    } else if (!strcmp(op, "shell")) {
        const char* cmd = HStr(args, "cmd");
        char ft[64], rs[256];
        int cls = HShellClassify(cmd, ft, (int)sizeof(ft), rs, (int)sizeof(rs));
        if (cls < 0) { HActErr(ctx, "E_BLOCKED", rs); ok = 0; }
        else if (cls == 1 && !(ctx->perm && ctx->perm->admin && !strcmp(ctx->perm->eff, "full"))) {
            HActErr(ctx, "E_PERMISSION_DENIED", "非只读 Shell 命令仅限管理员在完全模式下执行");
            ok = 0;
        } else {
            wchar_t cmdline[4096];
            wchar_t cwdW[MAX_PATH * 2];
            wchar_t* cw = NULL;
            const char* cwdArg = HStr(args, "cwd");
            int timeout = HInt(args, "timeout_ms", 15000);
            char* out8 = NULL;
            int trunc = 0, code = 0;
            long long dur = 0;
            if (timeout < 500) timeout = 500;
            if (timeout > 60000) timeout = 60000;
            if (cwdArg[0]) {
                wchar_t* cw0 = HU8W(cwdArg);
                HFullPathW(cw0, cwdW, MAX_PATH * 2);
                free(cw0);
                if (!HPathAllowedW(cwdW)) {
                    if (!(ctx->perm && ctx->perm->admin && !strcmp(ctx->perm->eff, "full"))) {
                        HActErr(ctx, "E_BLOCKED", "工作目录不在允许范围内");
                        ok = 0;
                    }
                }
            } else {
                HHostDirW(cwdW, MAX_PATH * 2, L"files");
                HMakeDirW(cwdW);
            }
            if (ok) {
                wchar_t* cwU8 = HU8W(cmd);
                _snwprintf(cmdline, sizeof(cmdline) / sizeof(cmdline[0]),
                           L"cmd.exe /d /s /c \"%s 2>&1\"", cwU8 ? cwU8 : L"");
                free(cwU8);
                cmdline[sizeof(cmdline) / sizeof(cmdline[0]) - 1] = 0;
                if (!cmd || !cmd[0]) { HActErr(ctx, "E_BAD_ARGS", "缺少 cmd"); ok = 0; }
                else {
                    HRunProcessCaptureW(cmdline, cwdW, timeout, ctx->task_id, &out8, &trunc, &code, &dur);
                    cJSON_AddStringToObject(res, "op", "shell");
                    cJSON_AddStringToObject(res, "cmd", cmd);
                    cJSON_AddNumberToObject(res, "exit_code", code);
                    cJSON_AddStringToObject(res, "stdout", out8 ? out8 : "");
                    cJSON_AddStringToObject(res, "stderr", "");
                    cJSON_AddBoolToObject(res, "truncated", trunc);
                    cJSON_AddBoolToObject(res, "readonly", cls == 0);
                    cJSON_AddNumberToObject(res, "duration_ms", (double)dur);
                    {
                        char cwd8[MAX_PATH * 2];
                        char* cu = HWU8(cwdW);
                        HCpy(cwd8, (int)sizeof(cwd8), cu ? cu : "");
                        free(cu);
                        cJSON_AddStringToObject(res, "cwd", cwd8);
                    }
                    if (code == -2) { HActErr(ctx, "E_TIMEOUT", "Shell 执行超时已终止"); ok = 0; }
                    else if (code != 0) { HActErr(ctx, "E_STEP_FAILED", "Shell 退出码非 0"); ok = 0; }
                }
            }
            if (out8) free(out8);
            (void)cw;
        }
    } else {
        HActErr(ctx, "E_UNSUPPORTED", "不支持的 host.act 操作");
        ok = 0;
    }
    if (okOut) *okOut = ok;
    return res;
}

/* ================================================================== */
/* 感知：host.sense / host.snapshot                                     */
/* ================================================================== */

static cJSON* HForegroundJson(void) {
    HWND fg = GetForegroundWindow();
    if (!fg) return cJSON_CreateNull();
    return HWindowInfoJson(fg, fg);
}

static int HSenseScreen(cJSON* args, const HostPerm* p, int defaultSave, cJSON** outResult, cJSON** outEvidence) {
    cJSON* sargs = cJSON_GetObjectItemCaseSensitive(args, "screen");
    HShot shot, thumbShot;
    RECT rc;
    int dpi = 96, mi = 0;
    char err[256] = {0};
    cJSON* scr;
    cJSON* ev = NULL;
    int doSave;
    if (!sargs || !cJSON_IsObject(sargs)) sargs = args;
    memset(&shot, 0, sizeof(shot));
    memset(&thumbShot, 0, sizeof(thumbShot));
    if (!HCaptureScope(sargs, &shot, &rc, &dpi, &mi, err, (int)sizeof(err))) {
        scr = cJSON_CreateObject();
        cJSON_AddBoolToObject(scr, "ok", 0);
        cJSON_AddStringToObject(scr, "error", err[0] ? err : "屏幕抓取失败");
        *outResult = scr;
        return 0;
    }
    doSave = HBool(sargs, "save", defaultSave);
    scr = cJSON_CreateObject();
    cJSON_AddBoolToObject(scr, "ok", 1);
    cJSON_AddNumberToObject(scr, "width", shot.w);
    cJSON_AddNumberToObject(scr, "height", shot.h);
    cJSON_AddNumberToObject(scr, "dpi", dpi);
    cJSON_AddNumberToObject(scr, "scale", (double)dpi / 96.0);
    {
        cJSON* v = cJSON_CreateObject();
        cJSON_AddNumberToObject(v, "x", HVirtualX());
        cJSON_AddNumberToObject(v, "y", HVirtualY());
        cJSON_AddNumberToObject(v, "w", HVirtualW());
        cJSON_AddNumberToObject(v, "h", HVirtualH());
        cJSON_AddItemToObject(scr, "virtual", v);
    }
    {
        cJSON* cr = cJSON_CreateObject();
        cJSON_AddNumberToObject(cr, "x", rc.left);
        cJSON_AddNumberToObject(cr, "y", rc.top);
        cJSON_AddNumberToObject(cr, "w", rc.right - rc.left);
        cJSON_AddNumberToObject(cr, "h", rc.bottom - rc.top);
        cJSON_AddItemToObject(scr, "capture_rect", cr);
    }
    {
        cJSON* mons = cJSON_CreateArray();
        HMonitorsJson(mons);
        cJSON_AddItemToObject(scr, "monitors", mons);
    }
    /* 缩略图 base64 */
    {
        int thumbW = HInt(sargs, "thumb_width", 960);
        int tlen = 0;
        unsigned char* tpng = NULL;
        if (thumbW < 120) thumbW = 120;
        if (thumbW > 1920) thumbW = 1920;
        if (HScaleShot(&shot, thumbW, 0, &thumbShot)) {
            tpng = HEncodePng(thumbShot.bgra, thumbShot.w, thumbShot.h, thumbShot.stride, &tlen);
            if (tpng && tlen > 0) {
                char* b64 = HB64Encode(tpng, tlen);
                cJSON* th = cJSON_CreateObject();
                cJSON_AddStringToObject(th, "mime", "image/png");
                cJSON_AddNumberToObject(th, "width", thumbShot.w);
                cJSON_AddNumberToObject(th, "height", thumbShot.h);
                cJSON_AddNumberToObject(th, "bytes", tlen);
                cJSON_AddStringToObject(th, "base64", b64 ? b64 : "");
                cJSON_AddItemToObject(scr, "thumbnail", th);
                if (b64) free(b64);
            }
            if (tpng) free(tpng);
        }
        HShotFree(&thumbShot);
    }
    if (doSave) {
        cJSON* info = HSaveShot(&shot, 0, "screen", p ? p->actor : "", "", 1);
        if (info) {
            cJSON* evShot = cJSON_CreateObject();
            cJSON_AddStringToObject(evShot, "id", HStr(info, "id"));
            cJSON_AddStringToObject(evShot, "path", HStr(info, "path"));
            cJSON_AddStringToObject(evShot, "rel_path", HStr(info, "rel_path"));
            cJSON_AddStringToObject(evShot, "thumb_path", HStr(info, "thumb_path"));
            cJSON_AddNumberToObject(evShot, "width", HNum(info, "width", 0));
            cJSON_AddNumberToObject(evShot, "height", HNum(info, "height", 0));
            cJSON_AddStringToObject(scr, "id", HStr(info, "id"));
            cJSON_AddStringToObject(scr, "path", HStr(info, "path"));
            cJSON_AddStringToObject(scr, "rel_path", HStr(info, "rel_path"));
            cJSON_AddStringToObject(scr, "thumb_path", HStr(info, "thumb_path"));
            ev = cJSON_CreateArray();
            cJSON_AddItemToArray(ev, evShot);
            cJSON_Delete(info);
        }
    }
    HShotFree(&shot);
    *outResult = scr;
    *outEvidence = ev;
    return 1;
}

static cJSON* HWindowsResult(int includeAll, int limit) {
    cJSON* w = cJSON_CreateObject();
    cJSON* fg = HForegroundJson();
    cJSON* items = HWindowsJson(includeAll, limit);
    cJSON_AddItemToObject(w, "foreground", fg);
    cJSON_AddNumberToObject(w, "count", cJSON_GetArraySize(items));
    cJSON_AddItemToObject(w, "items", items);
    return w;
}

static cJSON* HProcessesResult(int limit, int cpuSample) {
    cJSON* p = cJSON_CreateObject();
    cJSON* top = NULL;
    int n;
    double cpu = 0;
    if (limit < 1) limit = 12;
    if (limit > 100) limit = 100;
    n = HProcessListJson(limit, cpuSample, &top);
    HSystemTimesCpu(&cpu);
    cJSON_AddNumberToObject(p, "count", n);
    cJSON_AddItemToObject(p, "top", top);
    {
        cJSON* sys = cJSON_CreateObject();
        MEMORYSTATUSEX ms;
        memset(&ms, 0, sizeof(ms));
        ms.dwLength = sizeof(ms);
        cJSON_AddNumberToObject(sys, "cpu_percent", (double)((long long)(cpu * 10 + 0.5)) / 10.0);
        if (GlobalMemoryStatusEx(&ms)) {
            cJSON_AddNumberToObject(sys, "mem_total_mb", (double)(ms.ullTotalPhys / (1024ULL * 1024ULL)));
            cJSON_AddNumberToObject(sys, "mem_used_mb", (double)((ms.ullTotalPhys - ms.ullAvailPhys) / (1024ULL * 1024ULL)));
            cJSON_AddNumberToObject(sys, "mem_percent", (double)ms.dwMemoryLoad);
        }
        cJSON_AddItemToObject(p, "system", sys);
    }
    return p;
}

static cJSON* HFilesResult(cJSON* fargs, const HostPerm* p) {
    cJSON* f = cJSON_CreateObject();
    cJSON* rootsArr = cJSON_CreateArray();
    cJSON* items;
    char rootsKey[256];
    const char* q = HStr(fargs, "q");
    if (!q[0]) q = HStr(fargs, "keyword");
    {
        const char* kindS = HStr(fargs, "kind");
        int kind = (!_stricmp(kindS, "dir")) ? 1 : ((!_stricmp(kindS, "file")) ? 2 : 0);
        const char* rk = HStr(fargs, "roots");
        int maxItems = HInt(fargs, "max", 30);
        int depth = HInt(fargs, "depth", 3);
        int scanned = 0;
        char rootsBuf[256];
        if (cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(fargs, "roots"))) {
            /* roots 数组：拼接为逗号分隔 */
            cJSON* ra = cJSON_GetObjectItemCaseSensitive(fargs, "roots");
            int i, n = cJSON_GetArraySize(ra);
            rootsBuf[0] = 0;
            for (i = 0; i < n; i++) {
                cJSON* it = cJSON_GetArrayItem(ra, i);
                if (cJSON_IsString(it) && it->valuestring) {
                    if (rootsBuf[0]) strncat(rootsBuf, ",", sizeof(rootsBuf) - strlen(rootsBuf) - 1);
                    strncat(rootsBuf, it->valuestring, sizeof(rootsBuf) - strlen(rootsBuf) - 1);
                }
            }
            if (!rootsBuf[0]) HCpy(rootsBuf, (int)sizeof(rootsBuf), "desktop,documents,downloads,pictures");
        } else {
            HCpy(rootsBuf, (int)sizeof(rootsBuf), rk[0] ? rk : "desktop,documents,downloads,pictures");
        }
        HCpy(rootsKey, (int)sizeof(rootsKey), rootsBuf);
        items = HSearchFiles(q, kind, rootsKey, maxItems, depth, &scanned);
        cJSON_AddNumberToObject(f, "scanned", scanned);
        cJSON_AddNumberToObject(f, "count", cJSON_GetArraySize(items));
        cJSON_AddItemToObject(f, "items", items);
    }
    {
        static const struct { const char* key; const char* label; } rd[] = {
            { "desktop", "桌面" }, { "documents", "文档" }, { "downloads", "下载" },
            { "pictures", "图片" }, { "music", "音乐" }, { "videos", "视频" }, { "data", "犀照数据目录" }
        };
        int i;
        for (i = 0; i < 7; i++) {
            wchar_t rw[MAX_PATH * 2];
            if (HRootPathW(rd[i].key, rw, MAX_PATH * 2)) {
                char* u = HWU8(rw);
                if (u && u[0]) {
                    cJSON* o = cJSON_CreateObject();
                    cJSON_AddStringToObject(o, "key", rd[i].key);
                    cJSON_AddStringToObject(o, "label", rd[i].label);
                    cJSON_AddStringToObject(o, "path", u);
                    cJSON_AddItemToArray(rootsArr, o);
                }
                free(u);
            }
        }
    }
    cJSON_AddItemToObject(f, "roots", rootsArr);
    (void)p;
    return f;
}

static cJSON* HClipboardResult(cJSON* cargs, const HostPerm* p) {
    cJSON* c = cJSON_CreateObject();
    int len = 0, trunc = 0;
    char* txt = HClipGet(&len, &trunc);
    int mask = HBool(cargs, "mask", p ? p->clipboard_redact : 1);
    if (!txt) {
        cJSON_AddStringToObject(c, "text", "");
        cJSON_AddNumberToObject(c, "length", 0);
        cJSON_AddBoolToObject(c, "truncated", 0);
        cJSON_AddBoolToObject(c, "masked", mask ? 1 : 0);
        cJSON_AddStringToObject(c, "note", "剪贴板当前不可读取或非文本");
        cJSON_AddBoolToObject(c, "ok", 0);
        return c;
    }
    {
        char* out = mask ? HClipMask(txt) : HDup(txt);
        cJSON_AddStringToObject(c, "text", out ? out : "");
        cJSON_AddNumberToObject(c, "length", len);
        cJSON_AddBoolToObject(c, "truncated", trunc);
        cJSON_AddBoolToObject(c, "masked", mask ? 1 : 0);
        cJSON_AddBoolToObject(c, "ok", 1);
        free(out);
    }
    free(txt);
    return c;
}

static char* g_snap_cache = NULL;
static long long g_snap_tick = 0;
static char g_snap_role[16] = "";
static char g_snap_key[256] = "";

/* 感知动作统一入口（name: host.sense / host.snapshot） */
static void HSenseAction(const char* name, cJSON* args, HostPerm* p, cJSON* env) {
    int isSnap = !strcmp(name, "host.snapshot");
    int force = HBool(args, "force", 0);
    int fresh = HBool(args, "fresh", 0);
    int whatScreen = 0, whatWin = 0, whatProc = 0, whatSys = 0, whatClip = 0, whatFiles = 0, whatVision = 0;
    cJSON* what = cJSON_GetObjectItemCaseSensitive(args, "what");
    cJSON* result = cJSON_GetObjectItemCaseSensitive(env, "result");
    cJSON* evidence = cJSON_GetObjectItemCaseSensitive(env, "evidence");
    char cacheKey[256] = "";
    if (p->eff && !strcmp(p->eff, "readonly")) { /* 感知允许 */ }
    if (isSnap) {
        cJSON* cp = args ? cJSON_Duplicate(args, 1) : cJSON_CreateObject();
        if (cp && cJSON_IsObject(cp)) {
            cJSON_DeleteItemFromObjectCaseSensitive(cp, "fresh");
            cJSON_DeleteItemFromObjectCaseSensitive(cp, "force");
        }
        {
            char* js = cp ? HPrintKeep(cp) : HDup("{}");
            _snprintf(cacheKey, sizeof(cacheKey), "%s|%s", p->role, js ? js : "");
            cacheKey[sizeof(cacheKey) - 1] = 0;
            if (js) free(js);
            if (cp) cJSON_Delete(cp);
        }
    }
    /* 缓存：host.snapshot 600ms */
    if (isSnap && !fresh) {
        HCsEnter();
        if (g_snap_cache && g_snap_tick && (HTick() - g_snap_tick) < 600 &&
            !strcmp(g_snap_role, p->role) && !strcmp(g_snap_key, cacheKey)) {
            char* dup = HDup(g_snap_cache);
            HCsLeave();
            if (dup) {
                cJSON* cached = cJSON_Parse(dup);
                free(dup);
                if (cached) {
                    cJSON_ReplaceItemInObjectCaseSensitive(cached, "ok", cJSON_CreateTrue());
                    cJSON_ReplaceItemInObjectCaseSensitive(cached, "code", cJSON_CreateString("OK"));
                    cJSON_ReplaceItemInObjectCaseSensitive(cached, "message", cJSON_CreateString("感知快照（缓存）"));
                    cJSON_AddBoolToObject(cached, "cached", 1);
                    cJSON_AddBoolToObject(env, "cached", 1);
                    /* 用缓存整体替换 env 字段 */
                    {
                        const char* keys[] = { "result", "evidence", "permission", "ts" };
                        int ki;
                        for (ki = 0; ki < 4; ki++) {
                            cJSON* nv = cJSON_GetObjectItemCaseSensitive(cached, keys[ki]);
                            cJSON* old = cJSON_DetachItemFromObjectCaseSensitive(env, keys[ki]);
                            if (old) cJSON_Delete(old);
                            if (nv) cJSON_AddItemToObject(env, keys[ki], cJSON_Duplicate(nv, 1));
                        }
                    }
                    cJSON_Delete(cached);
                    return;
                }
            }
        } else {
            HCsLeave();
        }
    }
    /* 节流（仅 host.sense） */
    if (!isSnap && !force) {
        static long long last = 0;
        HCsEnter();
        if (last && (HTick() - last) < p->sense_min_ms) {
            HCsLeave();
            HSetErr(env, "E_THROTTLED", "感知请求过于频繁，请稍后重试或设置 force:true");
            return;
        }
        last = HTick();
        HCsLeave();
    }
    if (what && cJSON_IsArray(what)) {
        int i, n = cJSON_GetArraySize(what);
        for (i = 0; i < n; i++) {
            cJSON* it = cJSON_GetArrayItem(what, i);
            const char* s = cJSON_IsString(it) ? it->valuestring : "";
            if (!strcmp(s, "screen")) whatScreen = 1;
            else if (!strcmp(s, "windows")) whatWin = 1;
            else if (!strcmp(s, "processes")) whatProc = 1;
            else if (!strcmp(s, "system")) whatSys = 1;
            else if (!strcmp(s, "clipboard")) whatClip = 1;
            else if (!strcmp(s, "files")) whatFiles = 1;
            else if (!strcmp(s, "vision")) whatVision = 1;
            else if (!strcmp(s, "all")) { whatScreen = whatWin = whatProc = whatSys = whatClip = whatFiles = 1; }
        }
    } else {
        whatScreen = whatWin = whatProc = whatSys = 1;
    }
    {
        cJSON* sargs = cJSON_GetObjectItemCaseSensitive(args, "screen");
        cJSON* wargs = cJSON_GetObjectItemCaseSensitive(args, "windows");
        cJSON* pargs = cJSON_GetObjectItemCaseSensitive(args, "processes");
        cJSON* fargs = cJSON_GetObjectItemCaseSensitive(args, "files");
        cJSON* cargs = cJSON_GetObjectItemCaseSensitive(args, "clipboard");
        cJSON* vargs = cJSON_GetObjectItemCaseSensitive(args, "vision");
        if (!sargs || !cJSON_IsObject(sargs)) sargs = cJSON_CreateObject();
        else sargs = cJSON_Duplicate(sargs, 1);
        if (!wargs || !cJSON_IsObject(wargs)) wargs = cJSON_CreateObject();
        else wargs = cJSON_Duplicate(wargs, 1);
        if (!pargs || !cJSON_IsObject(pargs)) pargs = cJSON_CreateObject();
        else pargs = cJSON_Duplicate(pargs, 1);
        if (!fargs || !cJSON_IsObject(fargs)) fargs = cJSON_CreateObject();
        else fargs = cJSON_Duplicate(fargs, 1);
        if (!cargs || !cJSON_IsObject(cargs)) cargs = cJSON_CreateObject();
        else cargs = cJSON_Duplicate(cargs, 1);
        if (!vargs || !cJSON_IsObject(vargs)) vargs = cJSON_CreateObject();
        else vargs = cJSON_Duplicate(vargs, 1);
        if (isSnap) {
            if (!cJSON_GetObjectItemCaseSensitive(sargs, "thumbnail")) cJSON_AddBoolToObject(sargs, "thumbnail", 1);
            if (!cJSON_GetObjectItemCaseSensitive(sargs, "save")) cJSON_AddBoolToObject(sargs, "save", 0);
        }
        if (whatScreen || whatVision) {
            cJSON* scrRes = NULL;
            cJSON* scrEv = NULL;
            cJSON* tmp = cJSON_CreateObject();
            char visionPath[1024] = "";
            cJSON_AddItemToObject(tmp, "screen", cJSON_Duplicate(sargs, 1));
            if (!HSenseScreen(tmp, p, 1, &scrRes, &scrEv)) {
                if (whatScreen) cJSON_AddItemToObject(result, "screen", scrRes);
                else cJSON_Delete(scrRes);
                if (scrEv) cJSON_Delete(scrEv);
                if (whatVision) {
                    cJSON* vr = cJSON_CreateObject();
                    cJSON_AddBoolToObject(vr, "ok", 0);
                    cJSON_AddStringToObject(vr, "error", "屏幕抓取失败，无法进行视觉理解");
                    cJSON_AddItemToObject(result, "vision", vr);
                }
            } else {
                cJSON* pv = cJSON_GetObjectItemCaseSensitive(scrRes, "path");
                if (pv && cJSON_IsString(pv) && pv->valuestring[0]) HCpy(visionPath, (int)sizeof(visionPath), pv->valuestring);
                if (whatScreen) cJSON_AddItemToObject(result, "screen", scrRes);
                else cJSON_Delete(scrRes);
                if (scrEv) {
                    cJSON* shots = cJSON_GetObjectItemCaseSensitive(evidence, "shots");
                    int i, n = cJSON_GetArraySize(scrEv);
                    if (!shots) { shots = cJSON_CreateArray(); cJSON_AddItemToObject(evidence, "shots", shots); }
                    for (i = 0; i < n; i++) cJSON_AddItemToArray(shots, cJSON_Duplicate(cJSON_GetArrayItem(scrEv, i), 1));
                    cJSON_Delete(scrEv);
                }
                if (whatVision) {
                    if (!visionPath[0]) {
                        HShot shot;
                        RECT rc;
                        int dpi = 96, mi = 0;
                        char err[128] = {0};
                        if (HCaptureScope(sargs, &shot, &rc, &dpi, &mi, err, (int)sizeof(err))) {
                            cJSON* info = HSaveShot(&shot, 0, "vision", p->actor, "", 0);
                            if (info) {
                                cJSON* evShot = cJSON_CreateObject();
                                cJSON* shots = cJSON_GetObjectItemCaseSensitive(evidence, "shots");
                                if (!shots) { shots = cJSON_CreateArray(); cJSON_AddItemToObject(evidence, "shots", shots); }
                                cJSON_AddStringToObject(evShot, "id", HStr(info, "id"));
                                cJSON_AddStringToObject(evShot, "path", HStr(info, "path"));
                                cJSON_AddStringToObject(evShot, "kind", "vision");
                                cJSON_AddItemToArray(shots, evShot);
                                HCpy(visionPath, (int)sizeof(visionPath), HStr(info, "path"));
                                cJSON_Delete(info);
                            }
                            HShotFree(&shot);
                        }
                    }
                    if (visionPath[0]) cJSON_AddStringToObject(result, "__vision_path", visionPath);
                }
            }
            cJSON_Delete(tmp);
        }
        if (whatWin) {
            int incAll = HBool(wargs, "include_all", 0);
            int limit = HInt(wargs, "limit", HInt(args, "window_limit", 60));
            cJSON_AddItemToObject(result, "windows", HWindowsResult(incAll, limit));
        }
        if (whatProc) {
            int lim = HInt(pargs, "limit", HInt(args, "process_limit", 20));
            int cpuSample = HBool(pargs, "cpu_sample", HBool(args, "cpu_sample", isSnap ? 1 : 0));
            cJSON_AddItemToObject(result, "processes", HProcessesResult(lim, cpuSample));
        }
        if (whatSys) {
            cJSON* syso = cJSON_CreateObject();
            HSystemSummaryJson(syso, 1, 1);
            cJSON_AddItemToObject(result, "system", syso);
        }
        if (whatFiles) {
            cJSON_AddItemToObject(result, "files", HFilesResult(fargs, p));
        }
        if (whatClip) {
            cJSON_AddItemToObject(result, "clipboard", HClipboardResult(cargs, p));
        }
        if (whatVision) {
            cJSON* vp = cJSON_GetObjectItemCaseSensitive(result, "__vision_path");
            if (vp && cJSON_IsString(vp) && vp->valuestring[0]) {
                wchar_t* pw = HU8W(vp->valuestring);
                char verr[256] = {0};
                cJSON* vr;
                if (!p->vision_enabled) {
                    vr = cJSON_CreateObject();
                    cJSON_AddBoolToObject(vr, "ok", 0);
                    cJSON_AddStringToObject(vr, "error", "视觉理解已在配置中禁用（vision_enabled=false）");
                } else {
                    vr = HVisionInsight(pw, HStr(vargs, "mode"), HStr(vargs, "engine"), verr, (int)sizeof(verr));
                }
                free(pw);
                cJSON_AddItemToObject(result, "vision", vr);
            } else {
                cJSON* vr = cJSON_CreateObject();
                cJSON_AddBoolToObject(vr, "ok", 0);
                cJSON_AddStringToObject(vr, "error", "未获取到截图，无法进行视觉理解");
                cJSON_AddItemToObject(result, "vision", vr);
            }
        }
        if (cJSON_GetObjectItemCaseSensitive(result, "__vision_path")) cJSON_DeleteItemFromObjectCaseSensitive(result, "__vision_path");
        /* 清理临时 sargs 副本 */
        {
            cJSON* sc = cJSON_GetObjectItemCaseSensitive(args, "screen");
            if (sc && cJSON_IsObject(sc)) {
                /* sargs 是副本，直接删除 */
            }
            cJSON_Delete(sargs);
            cJSON_Delete(wargs);
            cJSON_Delete(pargs);
            cJSON_Delete(fargs);
            cJSON_Delete(cargs);
            cJSON_Delete(vargs);
        }
    }
    HSetOk(env, isSnap ? "感知快照完成" : "感知完成");
    /* 写入缓存 */
    if (isSnap) {
        char* js = HPrintKeep(env);
        if (js) {
            HCsEnter();
            if (g_snap_cache) free(g_snap_cache);
            g_snap_cache = HDup(js);
            g_snap_tick = HTick();
            HCpy(g_snap_role, (int)sizeof(g_snap_role), p->role);
            HCpy(g_snap_key, (int)sizeof(g_snap_key), cacheKey);
            HCsLeave();
            free(js);
        }
    }
}

/* ================================================================== */
/* 确认令牌                                                            */
/* ================================================================== */

static char* HArgsHash(const char* action, cJSON* args) {
    static char out[65];
    cJSON* cp = args ? cJSON_Duplicate(args, 1) : cJSON_CreateObject();
    char* js;
    char* full;
    if (cp && args) {
        /* 如果 args 是数组/非对象，包装 */
        if (!cJSON_IsObject(cp)) {
            cJSON* wrap = cJSON_CreateObject();
            cJSON_AddItemToObject(wrap, "value", cp);
            cp = wrap;
        }
        cJSON_DeleteItemFromObjectCaseSensitive(cp, "confirm");
        cJSON_DeleteItemFromObjectCaseSensitive(cp, "evidence");
    }
    js = cp ? HPrintKeep(cp) : HDup("{}");
    if (cp) cJSON_Delete(cp);
    {
        size_t len = strlen(action ? action : "") + strlen(js ? js : "") + 4;
        full = (char*)malloc(len);
        if (full) {
            _snprintf(full, len, "%s|%s", action ? action : "", js ? js : "");
            Sha256Hex(full, out);
            free(full);
        } else out[0] = 0;
    }
    if (js) free(js);
    return out;
}
static int g_host_confirm_ttl_cached = 120;

static int HConfirmCreate(const char* actor, const char* action, const char* argsHash, const char* risk,
                          const char* detail, int ttlSec, char* tokOut, int tcap) {
    char tok[64], ts[32], exp[32];
    char rnd[17];
    time_t now = time(NULL), ex;
    struct tm tmv;
    RandomHex(8, rnd, (int)sizeof(rnd));
    _snprintf(tok, sizeof(tok), "hc_%s", rnd);
    tok[sizeof(tok) - 1] = 0;
    NowStr(ts, (int)sizeof(ts));
    if (ttlSec <= 0) ttlSec = g_host_confirm_ttl_cached;
    ex = now + ttlSec;
    localtime_s(&tmv, &ex);
    strftime(exp, sizeof(exp), "%Y-%m-%d %H:%M:%S", &tmv);
    DbRun("INSERT OR REPLACE INTO host_confirm(token,actor,action,args_hash,risk,created_at,expires_at,used,used_at,detail) "
          "VALUES(?,?,?,?,?,?,?,0,'',?)",
          (const char*[]){ tok, actor ? actor : "", action ? action : "", argsHash ? argsHash : "",
                           risk ? risk : "high", ts, exp, detail ? detail : "" }, 8);
    if (tokOut) HCpy(tokOut, tcap, tok);
    return 1;
}

static int HConfirmUse(const char* token, const char* actor, const char* action, const char* argsHash,
                       char* err, int ecap) {
    char ts[32];
    int ok = 0;
    NowStr(ts, (int)sizeof(ts));
    if (!token || !token[0]) { if (err) HCpy(err, ecap, "缺少确认令牌"); return 0; }
    DbLock();
    {
        char* rowActor = NULL, *rowAction = NULL, *rowHash = NULL, *exp = NULL, *used = NULL;
        char* parts[6];
        int i;
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT actor,action,args_hash,expires_at,COALESCE(used,0) FROM host_confirm WHERE token=?", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, token, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                const unsigned char* u;
                u = S.column_text(st, 0); rowActor = _strdup((const char*)(u ? u : ""));
                u = S.column_text(st, 1); rowAction = _strdup((const char*)(u ? u : ""));
                u = S.column_text(st, 2); rowHash = _strdup((const char*)(u ? u : ""));
                u = S.column_text(st, 3); exp = _strdup((const char*)(u ? u : ""));
                u = S.column_text(st, 4); used = _strdup((const char*)(u ? u : "0"));
            }
            S.finalize(st);
        }
        parts[0] = rowActor; parts[1] = rowAction; parts[2] = rowHash; parts[3] = exp; parts[4] = used;
        if (!rowActor) { if (err) HCpy(err, ecap, "确认令牌无效"); }
        else if (used && !strcmp(used, "1")) { if (err) HCpy(err, ecap, "确认令牌已使用"); }
        else if (exp && strcmp(exp, ts) < 0) { if (err) HCpy(err, ecap, "确认令牌已过期"); }
        else if (actor && strcmp(rowActor, actor) != 0) { if (err) HCpy(err, ecap, "确认令牌与操作者不匹配"); }
        else if (action && strcmp(rowAction, action) != 0) { if (err) HCpy(err, ecap, "确认令牌与动作不匹配"); }
        else if (argsHash && strcmp(rowHash, argsHash) != 0) { if (err) HCpy(err, ecap, "确认令牌与参数不匹配"); }
        else {
            ok = DbRun("UPDATE host_confirm SET used=1, used_at=? WHERE token=?", (const char*[]){ ts, token }, 2);
            if (err) HCpy(err, ecap, ok ? "" : "确认令牌更新失败");
        }
        for (i = 0; i < 5; i++) if (parts[i]) free(parts[i]);
        if (ok) {
            /* 清理过期令牌（保留记录但允许清理过旧项） */
            (void)0;
        }
    }
    DbUnlock();
    return ok;
}

/* ================================================================== */
/* 4. host.act 包装（确认 / 验证 / 证据） 与 蜂群规划                    */
/* ================================================================== */

static int HVerifyAct(const char* op, cJSON* args, int exeOk, cJSON* res, const char* code, const char* msg,
                      cJSON** verifyOut) {
    cJSON* v = cJSON_CreateObject();
    int ok = exeOk ? 1 : 0;
    const char* type = "execute";
    char detail[512] = "";
    if (!exeOk) {
        _snprintf(detail, sizeof(detail), "%s", msg && msg[0] ? msg : "操作执行失败");
    } else if (!strcmp(op, "window_maximize")) {
        type = "window_maximized";
        ok = res && HBool(res, "is_maximized", 0);
        _snprintf(detail, sizeof(detail), "IsZoomed=%d", res ? HBool(res, "is_maximized", 0) : 0);
    } else if (!strcmp(op, "window_minimize")) {
        type = "window_minimized";
        ok = res && HBool(res, "is_minimized", 0);
        _snprintf(detail, sizeof(detail), "IsIconic=%d", res ? HBool(res, "is_minimized", 0) : 0);
    } else if (!strcmp(op, "window_restore")) {
        type = "window_restored";
        ok = res && !HBool(res, "is_minimized", 0) && !HBool(res, "is_maximized", 0);
        _snprintf(detail, sizeof(detail), "minimized=%d maximized=%d",
                  res ? HBool(res, "is_minimized", 0) : -1, res ? HBool(res, "is_maximized", 0) : -1);
    } else if (!strcmp(op, "window_activate")) {
        type = "window_foreground";
        ok = res && HBool(res, "foreground_ok", 0);
        _snprintf(detail, sizeof(detail), "foreground_ok=%d", res ? HBool(res, "foreground_ok", 0) : 0);
    } else if (!strcmp(op, "window_move") || !strcmp(op, "window_resize")) {
        cJSON* w = res ? cJSON_GetObjectItemCaseSensitive(res, "window") : NULL;
        type = "window_geometry";
        ok = w ? 1 : 0;
        _snprintf(detail, sizeof(detail), "x=%d y=%d w=%d h=%d", HInt(w, "x", 0), HInt(w, "y", 0),
                  HInt(w, "width", 0), HInt(w, "height", 0));
    } else if (!strcmp(op, "window_close")) {
        type = "window_closed";
        ok = res && HBool(res, "closed", 0);
        _snprintf(detail, sizeof(detail), "closed=%d %s", res ? HBool(res, "closed", 0) : 0,
                  res ? HStr(res, "note") : "");
    } else if (!strcmp(op, "screenshot")) {
        cJSON* sh = res ? cJSON_GetObjectItemCaseSensitive(res, "shot") : NULL;
        const char* path = HStr(sh, "path");
        wchar_t* pw = HU8W(path);
        DWORD attr = path[0] ? GetFileAttributesW(pw) : INVALID_FILE_ATTRIBUTES;
        free(pw);
        type = "file_exists";
        ok = (attr != INVALID_FILE_ATTRIBUTES);
        _snprintf(detail, sizeof(detail), "截图文件%s：%s", ok ? "已生成" : "不存在", path);
    } else if (!strcmp(op, "shell")) {
        type = "exit_code_zero";
        ok = res && HInt(res, "exit_code", 1) == 0;
        _snprintf(detail, sizeof(detail), "exit_code=%d", res ? HInt(res, "exit_code", -1) : -1);
    } else if (!strcmp(op, "open_app")) {
        type = "window_appeared";
        ok = res && HBool(res, "launched", 0) && (HBool(res, "window_found", 0) || !strcmp(HStr(res, "app"), "settings"));
        _snprintf(detail, sizeof(detail), "launched=%d window_found=%d hwnd=%.0f process=%s",
                  res ? HBool(res, "launched", 0) : 0, res ? HBool(res, "window_found", 0) : 0,
                  res ? HNum(res, "hwnd", 0) : 0, res ? HStr(res, "process") : "");
    } else if (!strcmp(op, "open_url")) {
        type = "url_opened";
        ok = res && HBool(res, "opened", 0);
        HCpy(detail, (int)sizeof(detail), res ? HStr(res, "url") : "");
    } else if (!strcmp(op, "open_path")) {
        type = "path_opened";
        ok = res && HBool(res, "opened", 0);
        HCpy(detail, (int)sizeof(detail), res ? HStr(res, "path") : "");
    } else if (!strcmp(op, "open_latest") || !strcmp(op, "find_file")) {
        int doOpen = HBool(args, "open", !strcmp(op, "open_latest") ? 1 : 0);
        type = "latest_found";
        ok = res && HBool(res, "found", 0);
        if (ok && doOpen) ok = HBool(res, "opened", 0);
        _snprintf(detail, sizeof(detail), "found=%d path=%s", res ? HBool(res, "found", 0) : 0,
                  res ? HStr(res, "path") : "");
    } else if (!strcmp(op, "clipboard_set")) {
        int len = 0;
        char* got = HClipGet(&len, NULL);
        type = "clipboard_equals";
        ok = got && !strcmp(got, HStr(args, "text"));
        _snprintf(detail, sizeof(detail), "剪贴板回读%s", ok ? "一致" : "不一致");
        if (got) free(got);
    } else if (!strcmp(op, "volume_set") || !strcmp(op, "volume_up") || !strcmp(op, "volume_down")) {
        int target = HInt(args, "percent", -1);
        type = "volume_changed";
        ok = res && HNum(res, "after_percent", 0) >= 0;
        if (target >= 0 && res) ok = (abs(HInt(res, "after_percent", -1) - target) <= 2);
        _snprintf(detail, sizeof(detail), "before=%d after=%d", res ? HInt(res, "before_percent", -1) : -1,
                  res ? HInt(res, "after_percent", -1) : -1);
    } else if (!strcmp(op, "mute")) {
        type = "mute_changed";
        ok = res ? (HBool(res, "after_muted", 0) == HBool(args, "muted", !HBool(res, "before_muted", 0))) : 0;
        _snprintf(detail, sizeof(detail), "muted=%d", res ? HBool(res, "after_muted", 0) : -1);
    } else if (!strcmp(op, "type") || !strcmp(op, "key") || !strcmp(op, "hotkey") || !strcmp(op, "click") ||
               !strcmp(op, "double_click") || !strcmp(op, "right_click") || !strcmp(op, "move") ||
               !strcmp(op, "drag") || !strcmp(op, "scroll")) {
        type = "input_injected";
        ok = exeOk ? 1 : 0;
        HCpy(detail, (int)sizeof(detail), "输入事件已注入（系统无目标控件回执，效果由前后截图对比辅助验证）");
    } else {
        type = "execute";
        HCpy(detail, (int)sizeof(detail), code && strcmp(code, "OK") ? msg : "执行成功");
    }
    cJSON_AddStringToObject(v, "type", type);
    cJSON_AddBoolToObject(v, "ok", ok ? 1 : 0);
    cJSON_AddStringToObject(v, "detail", detail);
    if (verifyOut) *verifyOut = v; else cJSON_Delete(v);
    return ok;
}

static int HEvidenceGrab(HActCtx* ctx, const char* kind, HShot* rawOut, cJSON** infoOut) {
    memset(rawOut, 0, sizeof(*rawOut));
    *infoOut = NULL;
    if (!HCaptureRect(HVirtualX(), HVirtualY(), HVirtualW(), HVirtualH(), rawOut)) return 0;
    *infoOut = HSaveShot(rawOut, 1280, kind, ctx->perm ? ctx->perm->actor : "", ctx->task_id, 0);
    return *infoOut ? 1 : 0;
}

/* 执行单个操作（含证据/验证），供 host.act 与任务步骤复用 */
static int HActRunOne(const char* op, cJSON* args, HostPerm* perm, const char* task_id, int approved,
                      int evidenceMode, cJSON** outResult, cJSON** outEvidence,
                      char* code, int ccap, char* msg, int mcap, int* okOut) {
    HActCtx ctx;
    cJSON* res;
    cJSON* ev = NULL;
    cJSON* verify = NULL;
    HShot beforeRaw;
    cJSON* beforeInfo = NULL;
    cJSON* afterInfo = NULL;
    cJSON* beforeFg = NULL;
    cJSON* afterFg = NULL;
    char reason[256] = {0};
    const char* rn = "low";
    int risk;
    int ok = 0;
    memset(&beforeRaw, 0, sizeof(beforeRaw));
    memset(&ctx, 0, sizeof(ctx));
    ctx.perm = perm;
    ctx.task_id = task_id;
    ctx.approved = approved;
    if (code && ccap) code[0] = 0;
    if (msg && mcap) msg[0] = 0;
    if (outResult) *outResult = NULL;
    if (outEvidence) *outEvidence = NULL;
    if (okOut) *okOut = 0;
    risk = HOpRisk(op, args, &rn, reason, (int)sizeof(reason));
    if (risk == 3) {
        HCpy(code, ccap, "E_BLOCKED");
        HCpy(msg, mcap, reason[0] ? reason : "操作被安全策略拒绝");
        return 0;
    }
    if (perm && !strcmp(perm->eff, "readonly") && !HOpIsReadOnly(op, args)) {
        HCpy(code, ccap, "E_READONLY");
        HCpy(msg, mcap, "只读权限/模式下禁止执行写操作");
        return 0;
    }
    if (!strcmp(op, "shell") && perm && !perm->allow_shell) {
        HCpy(code, ccap, "E_BLOCKED");
        HCpy(msg, mcap, "Shell 执行已在配置中禁用（allow_shell=false）");
        return 0;
    }
    if (evidenceMode) {
        beforeFg = HForegroundJson();
        HEvidenceGrab(&ctx, "before", &beforeRaw, &beforeInfo);
    }
    res = HActExec(op, args, &ctx, &ok);
    /* 提取内部 evidence_shots */
    {
        cJSON* es = cJSON_DetachItemFromObjectCaseSensitive(res, "__evidence_shots");
        if (es) {
            if (!ev) ev = cJSON_CreateObject();
            cJSON* shots = cJSON_GetObjectItemCaseSensitive(ev, "shots");
            if (!shots) { shots = cJSON_CreateArray(); cJSON_AddItemToObject(ev, "shots", shots); }
            {
                cJSON* item = NULL;
                cJSON_ArrayForEach(item, es) {
                    cJSON_AddItemToArray(shots, cJSON_Duplicate(item, 1));
                }
            }
            cJSON_Delete(es);
        }
    }
    if (evidenceMode) {
        HShot afterRaw;
        memset(&afterRaw, 0, sizeof(afterRaw));
        afterFg = HForegroundJson();
        HEvidenceGrab(&ctx, "after", &afterRaw, &afterInfo);
        if (!ev) ev = cJSON_CreateObject();
        {
            cJSON* b = cJSON_CreateObject();
            cJSON* a = cJSON_CreateObject();
            cJSON_AddItemToObject(b, "foreground", beforeFg ? cJSON_Duplicate(beforeFg, 1) : cJSON_CreateNull());
            if (beforeInfo) cJSON_AddItemToObject(b, "shot", cJSON_Duplicate(beforeInfo, 1));
            cJSON_AddItemToObject(a, "foreground", afterFg ? cJSON_Duplicate(afterFg, 1) : cJSON_CreateNull());
            if (afterInfo) cJSON_AddItemToObject(a, "shot", cJSON_Duplicate(afterInfo, 1));
            cJSON_AddItemToObject(ev, "before", b);
            cJSON_AddItemToObject(ev, "after", a);
            if (beforeRaw.bgra && afterRaw.bgra) {
                double d = HDiffPercent(&beforeRaw, &afterRaw);
                if (d >= 0) {
                    cJSON_AddNumberToObject(ev, "diff_percent", (double)((long long)(d * 100 + 0.5)) / 100.0);
                }
            }
        }
        if (beforeInfo) cJSON_Delete(beforeInfo);
        if (afterInfo) cJSON_Delete(afterInfo);
        if (beforeFg) cJSON_Delete(beforeFg);
        if (afterFg) cJSON_Delete(afterFg);
        HShotFree(&beforeRaw);
        HShotFree(&afterRaw);
    }
    if (!ok && ctx.errcode[0] == 0) HActErr(&ctx, "E_INTERNAL", "操作失败");
    HCpy(code, ccap, ok ? "OK" : ctx.errcode);
    HCpy(msg, mcap, ok ? "操作成功" : ctx.errmsg);
    HVerifyAct(op, args, ok, res, code, msg, &verify);
    if (!ev && verify && evidenceMode) ev = cJSON_CreateObject();
    if (!ev && verify && !evidenceMode && !outEvidence) {
        /* 即使未要求过程截图，也保留简单验证结果，便于调用方确认 */
        ev = cJSON_CreateObject();
    }
    if (ev && verify) cJSON_AddItemToObject(ev, "verify", verify);
    else if (verify) cJSON_Delete(verify);
    if (ev && !evidenceMode) {
        /* 仅返回验证信息，不附加空过程字段 */
    }
    if (okOut) *okOut = ok;
    if (outResult) *outResult = res; else cJSON_Delete(res);
    if (outEvidence) *outEvidence = ev; else if (ev) cJSON_Delete(ev);
    return ok;
}

/* ---------- 规划辅助：步骤构造 / 规则规划 / LLM ---------- */
static cJSON* HNewStep(const char* title, const char* op, cJSON* args) {
    cJSON* s = cJSON_CreateObject();
    if (!args) args = cJSON_CreateObject();
    if (op && op[0] && !cJSON_GetObjectItemCaseSensitive(args, "op")) cJSON_AddStringToObject(args, "op", op);
    cJSON_AddStringToObject(s, "title", title ? title : op);
    cJSON_AddStringToObject(s, "tool", "host.act");
    cJSON_AddStringToObject(s, "op", op ? op : "");
    cJSON_AddItemToObject(s, "args", args);
    cJSON_AddStringToObject(s, "risk", "low");
    cJSON_AddStringToObject(s, "confirm", "auto");
    cJSON_AddBoolToObject(s, "blocked", 0);
    cJSON_AddItemToObject(s, "verify", cJSON_CreateObject());
    cJSON_AddStringToObject(s, "status", "pending");
    return s;
}
static cJSON* HArgs1S(const char* k, const char* v) {
    cJSON* a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, k, v ? v : "");
    return a;
}
static cJSON* HArgs2I(const char* k1, int v1, const char* k2, int v2) {
    cJSON* a = cJSON_CreateObject();
    cJSON_AddNumberToObject(a, k1, v1);
    cJSON_AddNumberToObject(a, k2, v2);
    return a;
}
static void HLowerAscii(char* s) {
    for (; s && *s; s++) if (*s >= 'A' && *s <= 'Z') *s = (char)(*s - 'A' + 'a');
}
static const char* HFindAny(const char* hay, const char* const* kws, int n, int* whichOut) {
    int i;
    const char* best = NULL;
    int bw = -1;
    if (whichOut) *whichOut = -1;
    for (i = 0; i < n; i++) {
        const char* p = kws[i] ? strstr(hay, kws[i]) : NULL;
        if (p && (!best || p < best)) { best = p; bw = i; }
    }
    if (whichOut) *whichOut = bw;
    return best;
}
static void HStripTrail(char* s, const char* const* suf, int n) {
    int i, changed = 1;
    while (changed) {
        changed = 0;
        for (i = 0; i < n; i++) {
            size_t sl = strlen(suf[i]), l = strlen(s);
            if (sl && l >= sl && strcmp(s + l - sl, suf[i]) == 0) {
                s[l - sl] = 0;
                HTrim(s);
                changed = 1;
            }
        }
    }
}

static const char* H_APP_KEYS[][2] = {
    { "记事本", "notepad" }, { "notepad", "notepad" },
    { "计算器", "calc" }, { "calc", "calc" },
    { "资源管理器", "explorer" }, { "文件管理器", "explorer" }, { "explorer", "explorer" },
    { "画图", "mspaint" }, { "mspaint", "mspaint" },
    { "任务管理器", "taskmgr" }, { "taskmgr", "taskmgr" },
    { "截图工具", "snipping" }, { "snipping", "snipping" },
    { "系统设置", "settings" }, { "设置", "settings" },
    { "浏览器", "browser" }, { "chrome", "browser" }, { "edge", "browser" }, { "browser", "browser" },
    { NULL, NULL }
};
static const char* HDetectApp(const char* low, int* atOut) {
    int i;
    for (i = 0; H_APP_KEYS[i][0]; i++) {
        const char* p = strstr(low, H_APP_KEYS[i][0]);
        if (p) { if (atOut) *atOut = (int)(p - low); return H_APP_KEYS[i][1]; }
    }
    return NULL;
}
static void HExtractUrl(const char* goal, char* out, int cap) {
    const char* p = strstr(goal, "http://");
    if (!p) p = strstr(goal, "https://");
    out[0] = 0;
    if (!p) return;
    {
        int i = 0;
        while (p[i] && p[i] != ' ' && p[i] != '\t' && p[i] != '\n' && p[i] != '。' && p[i] != '，' &&
               p[i] != ',' && p[i] != '；' && p[i] != ';' && p[i] != '”' && p[i] != '"' && i < cap - 1) {
            out[i] = p[i]; i++;
        }
        out[i] = 0;
    }
}

/* 规则规划：返回 malloc steps 数组（可为空）；blocked/warn 输出 */
static cJSON* HRulePlan(const char* goalIn, char* summary, int scap, char* plannerOut, int pcap,
                        int* blockedOut, char* warn, int wcap) {
    char goal[2048], low[2048];
    cJSON* steps = cJSON_CreateArray();
    const char* app = NULL;
    int appAt = -1;
    int appStepIdx = 0;
    int joinedSomething = 0;
    const char* urlPtr;
    char url[2048];
    if (blockedOut) *blockedOut = 0;
    if (warn && wcap) warn[0] = 0;
    if (summary && scap) summary[0] = 0;
    if (plannerOut) HCpy(plannerOut, pcap, "rule");
    HCpy(goal, (int)sizeof(goal), goalIn ? goalIn : "");
    HCpy(low, (int)sizeof(low), goal);
    HLowerAscii(low);
    /* 危险目标硬拒绝 */
    {
        static const char* bad[] = {
            "格式化", "format ", "关机", "重启电脑", "重启系统", "删除文件", "删除目录", "删掉文件",
            "结束进程", "杀进程", "taskkill", "注册表", "regedit", "powershell", "格式化磁盘",
            "清空回收站", "卸载", "diskpart", "bcdedit", "vssadmin", "关闭犀照", "退出犀照", NULL
        };
        int i;
        for (i = 0; bad[i]; i++) {
            if (strstr(low, bad[i])) {
                if (blockedOut) *blockedOut = 1;
                if (warn) _snprintf(warn, (size_t)wcap, "目标涉及高风险/破坏性操作（命中：%s），已拒绝规划", bad[i]);
                if (summary) HCpy(summary, scap, "拒绝：危险/破坏性操作");
                return steps;
            }
        }
    }
    /* URL / 浏览器 */
    HExtractUrl(goal, url, (int)sizeof(url));
    urlPtr = url;
    if (urlPtr[0]) {
        cJSON* a = HArgs1S("url", urlPtr);
        cJSON_AddItemToArray(steps, HNewStep("用默认浏览器打开 URL", "open_url", a));
        HAppend(summary, scap, "打开 URL；");
        joinedSomething = 1;
    }
    app = HDetectApp(low, &appAt);
    if (app && !urlPtr[0]) {
        cJSON* a = HArgs1S("app", app);
        cJSON* st = HNewStep("", "open_app", a);
        char title[128];
        _snprintf(title, sizeof(title), "启动应用：%s", app);
        title[sizeof(title) - 1] = 0;
        cJSON_ReplaceItemInObjectCaseSensitive(st, "title", cJSON_CreateString(title));
        appStepIdx = cJSON_GetArraySize(steps) + 1;
        cJSON_AddItemToArray(steps, st);
        HAppend(summary, scap, "打开应用 %s；", app);
        joinedSomething = 1;
        /* 浏览器 + 案件材料页面 等无 URL 目标：仅打开浏览器并说明 */
        if (!strcmp(app, "browser") && (strstr(goal, "案件材料") || strstr(goal, "页面"))) {
            HAppend(warn, wcap, "未给出具体 URL，已规划打开默认浏览器；可在步骤中补充 url 或改用 open_url。");
        }
    }
    /* 打开路径（打开文件夹/文件）：若目标含“找/搜索/最新”意图，交给下方查找最新规则处理 */
    if (!app && !urlPtr[0] && (strstr(goal, "打开") || strstr(goal, "进入")) &&
        !strstr(goal, "找") && !strstr(low, "搜索") && !strstr(low, "查找") && !strstr(low, "最新")) {
        if (cJSON_GetArraySize(steps) == 0 && (strstr(goal, "文件夹") || strstr(goal, "目录") || strstr(goal, "桌面") ||
            strstr(goal, "文档") || strstr(goal, "下载"))) {
            if (strstr(goal, "桌面")) cJSON_AddItemToArray(steps, HNewStep("打开桌面文件夹", "open_path", HArgs1S("path", "desktop")));
            else if (strstr(goal, "文档")) cJSON_AddItemToArray(steps, HNewStep("打开文档文件夹", "open_path", HArgs1S("path", "documents")));
            else if (strstr(goal, "下载")) cJSON_AddItemToArray(steps, HNewStep("打开下载文件夹", "open_path", HArgs1S("path", "downloads")));
            else cJSON_AddItemToArray(steps, HNewStep("打开常用文件夹", "open_path", HArgs1S("path", "documents")));
            HAppend(summary, scap, "打开文件夹；");
            joinedSomething = 1;
        }
    }
    /* 窗口最大化 / 最小化 / 还原 */
    if (strstr(low, "最大化") || strstr(low, "全屏窗口")) {
        cJSON* a = cJSON_CreateObject();
        if (appStepIdx > 0) {
            cJSON* tg = cJSON_CreateObject();
            char hvar[32];
            _snprintf(hvar, sizeof(hvar), "$step%d.hwnd", appStepIdx);
            cJSON_AddStringToObject(tg, "hwnd", hvar);
            cJSON_AddItemToObject(a, "target", tg);
        } else cJSON_AddStringToObject(a, "target", "foreground");
        cJSON_AddItemToArray(steps, HNewStep("最大化窗口", "window_maximize", a));
        HAppend(summary, scap, "最大化窗口；");
        joinedSomething = 1;
    }
    if (strstr(low, "最小化") && !strstr(low, "无关") && !strstr(low, "整理")) {
        cJSON* a = cJSON_CreateObject();
        if (appStepIdx > 0) {
            cJSON* tg = cJSON_CreateObject();
            char hvar[32];
            _snprintf(hvar, sizeof(hvar), "$step%d.hwnd", appStepIdx);
            cJSON_AddStringToObject(tg, "hwnd", hvar);
            cJSON_AddItemToObject(a, "target", tg);
        } else cJSON_AddStringToObject(a, "target", "foreground");
        cJSON_AddItemToArray(steps, HNewStep("最小化窗口", "window_minimize", a));
        HAppend(summary, scap, "最小化窗口；");
        joinedSomething = 1;
    }
    if (strstr(low, "还原窗口") || strstr(low, "恢复窗口")) {
        cJSON* a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "target", "foreground");
        cJSON_AddItemToArray(steps, HNewStep("还原窗口", "window_restore", a));
        HAppend(summary, scap, "还原窗口；");
        joinedSomething = 1;
    }
    /* 关闭无关窗口 / 整理窗口（安全版：仅最小化，不关闭） */
    if (strstr(low, "无关窗口") || strstr(low, "整理桌面") || strstr(low, "整理窗口")) {
        cJSON* a = HArgs1S("mode", "minimize_others");
        cJSON_AddItemToArray(steps, HNewStep("最小化无关窗口（可逆，不关闭）", "window_arrange", a));
        HAppend(summary, scap, "最小化无关窗口；");
        if (strstr(low, "整理") || strstr(low, "排列")) {
            cJSON* w = cJSON_CreateObject();
            cJSON_AddNumberToObject(w, "ms", 350);
            cJSON_AddItemToArray(steps, HNewStep("等待窗口动画", "wait", w));
            cJSON_AddItemToArray(steps, HNewStep("平铺排列窗口", "window_arrange", HArgs1S("mode", "tile_h")));
            HAppend(summary, scap, "平铺排列窗口；");
        }
        HAppend(warn, wcap, "为安全起见未关闭任何窗口，仅最小化无关窗口（可还原）。");
        joinedSomething = 1;
    }
    /* 输入文本 */
    {
        static const char* typeKw[] = { "输入", "键入", "写入", "打字" };
        int wi = -1;
        const char* p = HFindAny(goal, typeKw, 4, &wi);
        if (p) {
            const char* rest = p + strlen(typeKw[wi]);
            char text[1024] = "";
            int i = 0;
            static const char* stops[] = { "并截图", "然后", "并", "再", "截图", "截屏", "保存", "关闭", "回车",
                                           "，", ",", "。", ";", "；", "\n", "到", "至", NULL };
            int stopLen = 0;
            /* 跳过前导空白、冒号、引号；去除“文本/内容”前缀（仅当后跟冒号或引号） */
            while (*rest == ' ' || *rest == '\t' || *rest == ':' || *rest == '：') rest++;
            if ((!strncmp(rest, "文本", 6) || !strncmp(rest, "内容", 6)) &&
                (rest[6] == ':' || rest[6] == '：' || (unsigned char)rest[6] == 0xE2)) {
                /* 形如“文本：xxx”或“文本“xxx”” */
                rest += 6;
                while (*rest == ' ' || *rest == ':' || *rest == '：') rest++;
            }
            if ((unsigned char)rest[0] == 0xE2 && (unsigned char)rest[1] == 0x80) { /* “ */
                rest += 3;
                while (*rest && !((unsigned char)rest[0] == 0xE2 && (unsigned char)rest[1] == 0x80)) { if (i < 1020) text[i++] = *rest; rest++; }
                if (*rest) rest += 3;
            } else {
                for (; rest[i]; i++) {
                    int k, stopHere = 0;
                    for (k = 0; stops[k]; k++) {
                        size_t sl = strlen(stops[k]);
                        if (strncmp(rest + i, stops[k], sl) == 0) { stopHere = 1; stopLen = (int)sl; break; }
                    }
                    if (stopHere) break;
                    if (i < 1020) text[i] = rest[i];
                }
                text[i < 1020 ? i : 1020] = 0;
                (void)stopLen;
            }
            HTrim(text);
            if (text[0]) {
                const char* appOpenText = (app && !strcmp(app, "notepad")) ? "输入文本" : "输入文本";
                cJSON_AddItemToArray(steps, HNewStep(appOpenText, "type", HArgs1S("text", text)));
                HAppend(summary, scap, "输入文本 %s；", text);
                joinedSomething = 1;
            }
        }
    }
    /* 回车 / 快捷键 */
    if (strstr(low, "回车") || strstr(low, "按 enter") || strstr(low, "按enter")) {
        cJSON_AddItemToArray(steps, HNewStep("按回车键", "key", HArgs1S("key", "enter")));
        joinedSomething = 1;
    }
    {
        const char* hk = strstr(low, "ctrl+");
        if (!hk) hk = strstr(low, "alt+");
        if (!hk) hk = strstr(low, "win+");
        if (hk) {
            char keys[64];
            int i = 0;
            while (hk[i] && hk[i] != ' ' && hk[i] != '，' && hk[i] != ',' && hk[i] != '。' && hk[i] != '；' && i < 60) { keys[i] = hk[i]; i++; }
            keys[i] = 0;
            cJSON_AddItemToArray(steps, HNewStep("发送快捷键", "hotkey", HArgs1S("keys", keys)));
            HAppend(summary, scap, "发送快捷键 %s；", keys);
            joinedSomething = 1;
        }
    }
    /* 点击坐标：点击(100,200) / 坐标(100,200) */
    if (strstr(goal, "点击") && strchr(goal, '(')) {
        const char* lp = strchr(goal, '(');
        int x = 0, y = 0;
        if (sscanf(lp + 1, "%d , %d", &x, &y) == 2 || sscanf(lp + 1, "%d,%d", &x, &y) == 2) {
            cJSON* a = HArgs2I("x", x, "y", y);
            cJSON_AddStringToObject(a, "op", "click");
            cJSON_AddItemToArray(steps, HNewStep("点击指定坐标", "click", a));
            HAppend(summary, scap, "点击(%d,%d)；", x, y);
            joinedSomething = 1;
        }
    }
    /* 查找并打开最新文件夹/文件 */
    if (strstr(low, "找") || strstr(low, "搜索") || strstr(low, "查找") || strstr(low, "最新")) {
        if (strstr(goal, "文件夹") || strstr(goal, "目录") || strstr(goal, "照片") || strstr(goal, "图片") ||
            strstr(goal, "文件") || strstr(goal, "材料") || strstr(goal, "图纸")) {
            cJSON* a = cJSON_CreateObject();
            cJSON* kws = cJSON_CreateArray();
            const char* terms[] = { "现场", "照片", "图片", "案件", "材料", "证据", "视频", "文档", "图纸", "扫描", "笔录", "卷宗", NULL };
            int i;
            for (i = 0; terms[i]; i++) if (strstr(goal, terms[i])) cJSON_AddItemToArray(kws, cJSON_CreateString(terms[i]));
            if (cJSON_GetArraySize(kws) == 0) {
                /* 默认取“找/搜索/最新”后到“的/文件夹/目录”的短语 */
                const char* p0 = strstr(goal, "最新");
                if (p0) p0 += 6;
                else {
                    static const char* k2[] = { "找到", "查找", "搜索", "找" };
                    int wi = -1;
                    p0 = HFindAny(goal, k2, 4, &wi);
                    if (p0) p0 += strlen(k2[wi]);
                }
                if (p0) {
                    char kw[128];
                    int j = 0;
                    while (p0[j] && j < 120 && strncmp(p0 + j, "文件夹", 9) != 0 && strncmp(p0 + j, "目录", 6) != 0 &&
                           strncmp(p0 + j, "文件", 6) != 0 && p0[j] != '的' && p0[j] != ' ' && p0[j] != '，' && p0[j] != '。') {
                        kw[j] = p0[j]; j++;
                    }
                    kw[j] = 0;
                    HTrim(kw);
                    if (kw[0] && strcmp(kw, "最新")) cJSON_AddItemToArray(kws, cJSON_CreateString(kw));
                }
            }
            {
                int wantDir = (strstr(goal, "文件夹") || strstr(goal, "目录")) ? 1 : 0;
                cJSON_AddStringToObject(a, "kind", wantDir ? "dir" : "file");
                cJSON_AddStringToObject(a, "op", "open_latest");
                cJSON_AddItemToObject(a, "keywords", kws);
                cJSON_AddStringToObject(a, "roots", "desktop,documents,downloads,pictures");
                cJSON_AddBoolToObject(a, "open", 1);
                cJSON_AddNumberToObject(a, "depth", 4);
            }
            cJSON_AddItemToArray(steps, HNewStep("查找并打开最新匹配的文件夹/文件", "open_latest", a));
            HAppend(summary, scap, "查找并打开最新匹配项；");
            joinedSomething = 1;
        }
    }
    /* 音量 */
    if (strstr(goal, "音量") || strstr(goal, "静音") || strstr(goal, "声音")) {
        if (strstr(goal, "静音") || strstr(goal, "声音关") || strstr(goal, "关闭声音")) {
            int unmute = (strstr(goal, "取消静音") || strstr(goal, "开启声音") || strstr(goal, "恢复声音")) ? 1 : 0;
            cJSON* a = cJSON_CreateObject();
            cJSON_AddStringToObject(a, "op", "mute");
            cJSON_AddBoolToObject(a, "muted", unmute ? 0 : 1);
            cJSON_AddItemToArray(steps, HNewStep(unmute ? "取消静音" : "静音", "mute", a));
            HAppend(summary, scap, "%s；", unmute ? "取消静音" : "静音");
            joinedSomething = 1;
        } else if (strstr(goal, "调大") || strstr(goal, "增大") || strstr(goal, "调高") || strstr(goal, "提高")) {
            cJSON_AddItemToArray(steps, HNewStep("调高音量", "volume_up", HArgs2I("delta", 10, "x", 0)));
            joinedSomething = 1;
        } else if (strstr(goal, "调小") || strstr(goal, "降低") || strstr(goal, "减小")) {
            cJSON_AddItemToArray(steps, HNewStep("调低音量", "volume_down", HArgs2I("delta", 10, "x", 0)));
            joinedSomething = 1;
        } else {
            int pct = -1;
            const char* dp = low;
            while ((dp = strchr(dp, '%')) != NULL) {
                const char* q2 = dp;
                while (q2 > low && (isdigit((unsigned char)q2[-1]) || q2[-1] == ' ')) q2--;
                if (q2 < dp) { pct = atoi(q2); dp++; break; }
                dp++;
            }
            if (pct < 0) {
                const char* pn = strstr(low, "音量");
                if (pn) { const char* q3 = pn + 6; while (*q3 == ' ' || *q3 == '到' || *q3 == '为' || *q3 == '：') q3++; if (isdigit((unsigned char)*q3)) pct = atoi(q3); }
            }
            if (pct >= 0) {
                cJSON* a = cJSON_CreateObject();
                cJSON_AddStringToObject(a, "op", "volume_set");
                cJSON_AddNumberToObject(a, "percent", pct);
                cJSON_AddItemToArray(steps, HNewStep("设置音量", "volume_set", a));
                HAppend(summary, scap, "设置音量 %d%%；", pct);
            } else {
                cJSON_AddItemToArray(steps, HNewStep("读取音量", "volume_get", cJSON_CreateObject()));
                HAppend(summary, scap, "读取音量；");
            }
            joinedSomething = 1;
        }
    }
    /* 剪贴板 */
    if (strstr(goal, "剪贴板")) {
        if (strstr(goal, "读取") || strstr(goal, "查看") || strstr(goal, "内容") || strstr(goal, "是什么")) {
            if (!strstr(goal, "复制") && !strstr(goal, "写入") && !strstr(goal, "设置") && !strstr(goal, "放")) {
                cJSON_AddItemToArray(steps, HNewStep("读取剪贴板", "clipboard_get", cJSON_CreateObject()));
                HAppend(summary, scap, "读取剪贴板；");
                joinedSomething = 1;
            }
        }
        if (strstr(goal, "复制") || strstr(goal, "写入") || strstr(goal, "设置") || strstr(goal, "放")) {
            char text[1024] = "";
            const char* p0 = strstr(goal, "复制");
            if (!p0) p0 = strstr(goal, "把");
            if (!p0) p0 = strstr(goal, "写入");
            if (!p0) p0 = strstr(goal, "设置");
            if (p0) {
                const char* st = p0;
                if (!strncmp(p0, "复制", 6)) st = p0 + 6;
                else if (!strncmp(p0, "把", 3)) st = p0 + 3;
                else if (!strncmp(p0, "写入", 6)) st = p0 + 6;
                else if (!strncmp(p0, "设置", 6)) st = p0 + 6;
                while (*st == ' ' || *st == ':' || *st == '：') st++;
                {
                    int i = 0;
                    while (st[i] && st[i] != '到' && st[i] != '至' && st[i] != '，' && st[i] != ',' && st[i] != '。' && i < 1000) {
                        text[i] = st[i]; i++;
                    }
                    text[i] = 0;
                }
                HTrim(text);
                if (text[0]) {
                    cJSON_AddItemToArray(steps, HNewStep("写入剪贴板", "clipboard_set", HArgs1S("text", text)));
                    HAppend(summary, scap, "写入剪贴板；");
                    joinedSomething = 1;
                }
            }
        }
    }
    /* 截图 */
    if (strstr(goal, "截图") || strstr(goal, "截屏") || strstr(goal, "屏幕截图")) {
        char save[256] = "";
        static const char* saveKw[] = { "保存到", "保存至", "存到", "放到", "保存为", "存入", "保存在", "保存" };
        int wi = -1;
        const char* sp = HFindAny(goal, saveKw, 8, &wi);
        if (sp) {
            char tmp[256];
            int i = 0;
            sp += strlen(saveKw[wi]);
            while (*sp == ' ' || *sp == ':' || *sp == '：') sp++;
            while (sp[i] && sp[i] != '。' && sp[i] != '，' && sp[i] != ',' && sp[i] != '；' && sp[i] != ';' &&
                   sp[i] != '并' && sp[i] != ' ' && i < 200) {
                tmp[i] = sp[i]; i++;
            }
            tmp[i] = 0;
            HTrim(tmp);
            {
                static const char* suf[] = { "目录", "文件夹", "下面", "下", "里", "中" };
                HStripTrail(tmp, suf, 6);
            }
            HCpy(save, (int)sizeof(save), tmp);
        }
        {
            cJSON* a = cJSON_CreateObject();
            cJSON_AddStringToObject(a, "op", "screenshot");
            if (save[0]) {
                cJSON_AddStringToObject(a, "save", save);
                HAppend(summary, scap, "截图保存到 %s；", save);
            } else {
                HAppend(summary, scap, "截图；");
            }
            cJSON_AddItemToArray(steps, HNewStep("截图", "screenshot", a));
            joinedSomething = 1;
        }
    }
    /* 只读 shell 查询 */
    if ((strstr(goal, "执行命令") || strstr(goal, "运行命令") || strstr(goal, "shell")) &&
        (strstr(low, "ipconfig") || strstr(low, "systeminfo") || strstr(low, "whoami") || strstr(low, "tasklist") || strstr(low, "dir"))) {
        static const char* cmds[] = { "ipconfig", "systeminfo", "whoami", "tasklist", "dir", NULL };
        int i;
        for (i = 0; cmds[i]; i++) if (strstr(low, cmds[i])) {
            cJSON_AddItemToArray(steps, HNewStep("执行只读命令", "shell", HArgs1S("cmd", cmds[i])));
            HAppend(summary, scap, "执行只读命令 %s；", cmds[i]);
            joinedSomething = 1;
            break;
        }
    }
    /* 若打开应用后有后续交互步骤：在 open_app 之后插入等待 */
    if (appStepIdx > 0 && cJSON_GetArraySize(steps) > 1) {
        cJSON* waitA = cJSON_CreateObject();
        cJSON* waitStep;
        cJSON_AddNumberToObject(waitA, "ms", 900);
        waitStep = HNewStep("等待窗口就绪", "wait", waitA);
        /* 插入到 idx=appStepIdx 之后 */
        {
            cJSON* out = cJSON_CreateArray();
            int i, n = cJSON_GetArraySize(steps), inserted = 0;
            for (i = 0; i < n; i++) {
                cJSON* s = cJSON_GetArrayItem(steps, i);
                cJSON_AddItemToArray(out, cJSON_Duplicate(s, 1));
                if (i + 1 == appStepIdx && !inserted) {
                    cJSON_AddItemToArray(out, cJSON_Duplicate(waitStep, 1));
                    inserted = 1;
                }
            }
            cJSON_Delete(steps);
            cJSON_Delete(waitStep);
            steps = out;
        }
        /* appStepIdx 因插入 wait 往后移，关闭目标用原 idx 即可（$stepN 指原 open_app 步） */
    }
    /* 关闭应用/窗口（仅当明确要求关闭，且已有打开的应用时使用 $stepN.hwnd 精确目标） */
    if (strstr(goal, "关闭") || strstr(goal, "关掉") || strstr(goal, "退出")) {
        if (app && appStepIdx > 0 && strstr(low, "关闭") ) {
            cJSON* a = cJSON_CreateObject();
            cJSON* tg = cJSON_CreateObject();
            char hvar[32];
            _snprintf(hvar, sizeof(hvar), "$step%d.hwnd", appStepIdx);
            hvar[sizeof(hvar) - 1] = 0;
            cJSON_AddStringToObject(tg, "hwnd", hvar);
            cJSON_AddStringToObject(tg, "process", !strcmp(app, "notepad") ? "notepad.exe" : "");
            cJSON_AddStringToObject(a, "op", "window_close");
            cJSON_AddItemToObject(a, "target", tg);
            cJSON_AddBoolToObject(a, "discard", 1); /* 本次任务打开的窗口若弹保存确认，选择不保存 */
            {
                cJSON* w = cJSON_CreateObject();
                cJSON_AddNumberToObject(w, "ms", 350);
                cJSON_AddItemToArray(steps, HNewStep("等待窗口关闭前稳定", "wait", w));
            }
            cJSON_AddItemToArray(steps, HNewStep("关闭本次打开的窗口", "window_close", a));
            HAppend(summary, scap, "关闭本次打开的窗口；");
        }
    }
    (void)joinedSomething;
    if (cJSON_GetArraySize(steps) > 0 && summary[0] == 0) HCpy(summary, scap, "已生成操作步骤");
    return steps;
}

static char* HLLMPlan(const char* goal, int* okOut) {
    char* outJson = NULL;
    char out[32768];
    char err[256] = {0};
    const char* sys =
        "你是犀照桌面端宿主操控规划专家。只能输出一个合法 JSON 对象，不要 markdown、不要解释。"
        "格式：{\"summary\":\"简述\",\"steps\":[{\"title\":\"步骤名\",\"op\":\"操作\",\"args\":{...}}]}。"
        "可用 op 与参数："
        "open_app{app:notepad|calc|explorer|mspaint|settings|taskmgr|snipping|browser}；"
        "open_url{url}；open_path{path}；open_latest{kind:dir|file,keywords:[...],open:true}；"
        "type{text}；key{key}；hotkey{keys:\"ctrl+s\"}；click{x,y}；double_click；right_click{x,y}；"
        "move{x,y}；drag{from:{x,y},to:{x,y}}；scroll{dy}；wait{ms}；"
        "screenshot{save?}；window_maximize/window_minimize/window_restore/window_activate{target: foreground 或 {title|process|hwnd}}；"
        "window_move{target,x,y,w,h}；window_arrange{mode:tile_h|tile_v|cascade|minimize_others}；"
        "window_close{target}；clipboard_get；clipboard_set{text}；volume_get；volume_set{percent}；volume_up/volume_down/mute；media{action}；"
        "shell{cmd}(仅允许只读白名单命令如 dir/ipconfig/whoami/systeminfo/tasklist)。"
        "禁止生成删除/格式化/关机/杀进程/改注册表/关闭犀照等危险步骤。步骤不超过 8 个；"
        "打开应用后如需要输入请先加 wait{ms:900}；关闭本次打开的应用可用 target.hwnd=\"$step1.hwnd\"。";
    if (!AiHasDeepSeek()) { if (okOut) *okOut = 0; return NULL; }
    if (!AiJsonSimple(sys, goal, out, (int)sizeof(out), err, (int)sizeof(err))) {
        if (okOut) *okOut = 0;
        return NULL;
    }
    {
        char* b = strchr(out, '{');
        char* e = strrchr(out, '}');
        if (b && e && e > b) {
            int len = (int)(e - b + 1);
            outJson = (char*)malloc((size_t)len + 1);
            if (outJson) { memcpy(outJson, b, (size_t)len); outJson[len] = 0; }
        }
    }
    if (okOut) *okOut = outJson ? 1 : 0;
    return outJson;
}

/* 规划专家上下文与并行线程 */
typedef struct {
    const char* goal;
    int useLlm;
    char summary[600];
    char planner[32];
    int blocked;
    char warn[600];
    cJSON* steps;
    int failed;
    long long elapsed;
} HPlanPlannerArg;

static DWORD WINAPI HPlanPlannerProc(LPVOID p) {
    HPlanPlannerArg* a = (HPlanPlannerArg*)p;
    long long t0 = HTick();
    a->steps = HRulePlan(a->goal, a->summary, (int)sizeof(a->summary), a->planner, (int)sizeof(a->planner),
                         &a->blocked, a->warn, (int)sizeof(a->warn));
    if (!a->blocked && cJSON_GetArraySize(a->steps) == 0 && a->useLlm) {
        int lok = 0;
        char* js = HLLMPlan(a->goal, &lok);
        if (js) {
            cJSON* root = cJSON_Parse(js);
            if (root && cJSON_IsObject(root)) {
                cJSON* st = cJSON_GetObjectItemCaseSensitive(root, "steps");
                if (st && cJSON_IsArray(st) && cJSON_GetArraySize(st) > 0) {
                    cJSON* out = cJSON_CreateArray();
                    int i, n = cJSON_GetArraySize(st);
                    for (i = 0; i < n && i < 12; i++) {
                        cJSON* se = cJSON_GetArrayItem(st, i);
                        const char* title = HStr(se, "title");
                        const char* op = HStr(se, "op");
                        cJSON* args = cJSON_GetObjectItemCaseSensitive(se, "args");
                        if (!op[0]) continue;
                        if (args && cJSON_IsObject(args)) args = cJSON_Duplicate(args, 1);
                        else args = cJSON_CreateObject();
                        cJSON_AddItemToArray(out, HNewStep(title[0] ? title : op, op, args));
                    }
                    if (cJSON_GetArraySize(out) > 0) {
                        cJSON_Delete(a->steps);
                        a->steps = out;
                        HCpy(a->planner, (int)sizeof(a->planner), "llm");
                        HCpy(a->summary, (int)sizeof(a->summary), HStr(root, "summary"));
                        if (!a->summary[0]) HCpy(a->summary, (int)sizeof(a->summary), "大模型规划");
                    } else cJSON_Delete(out);
                }
            }
            if (root) cJSON_Delete(root);
            free(js);
        } else if (a->planner[0] && !strcmp(a->planner, "rule")) {
            HCpy(a->planner, (int)sizeof(a->planner), "rule");
            if (a->warn[0] == 0) HAppend(a->warn, (int)sizeof(a->warn), "本地规则未命中，且大模型规划不可用/失败。");
        }
    }
    a->elapsed = HTick() - t0;
    return 0;
}

typedef struct {
    cJSON* perception;
    long long elapsed;
} HPlanSenseArg;
static DWORD WINAPI HPlanSenseProc(LPVOID p) {
    HPlanSenseArg* a = (HPlanSenseArg*)p;
    long long t0 = HTick();
    cJSON* o = cJSON_CreateObject();
    HWND fg = GetForegroundWindow();
    if (fg) cJSON_AddItemToObject(o, "foreground", HWindowInfoJson(fg, fg));
    else cJSON_AddItemToObject(o, "foreground", cJSON_CreateNull());
    {
        cJSON* mons = cJSON_CreateArray();
        HMonitorsJson(mons);
        cJSON_AddItemToObject(o, "monitors", mons);
    }
    {
        cJSON* apps = cJSON_CreateArray();
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe;
            static const char* watchApps[] = { "notepad.exe", "explorer.exe", "msedge.exe", "chrome.exe",
                                               "mspaint.exe", "CalculatorApp.exe", "taskmgr.exe", NULL };
            int i;
            pe.dwSize = sizeof(pe);
            if (Process32FirstW(snap, &pe)) {
                do {
                    char* nm = HWU8(pe.szExeFile);
                    for (i = 0; watchApps[i]; i++) {
                        if (nm && !_stricmp(nm, watchApps[i])) {
                            int j, n = cJSON_GetArraySize(apps), dup = 0;
                            for (j = 0; j < n; j++) if (!_stricmp(HStr(cJSON_GetArrayItem(apps, j), "name"), nm)) dup = 1;
                            if (!dup) {
                                cJSON* ao = cJSON_CreateObject();
                                cJSON_AddStringToObject(ao, "name", nm);
                                cJSON_AddNumberToObject(ao, "pid", (double)pe.th32ProcessID);
                                cJSON_AddItemToArray(apps, ao);
                            }
                            break;
                        }
                    }
                    free(nm);
                } while (Process32NextW(snap, &pe));
            }
            CloseHandle(snap);
        }
        cJSON_AddItemToObject(o, "apps", apps);
    }
    {
        SYSTEM_INFO si;
        char* cpu = (char*)malloc(256);
        if (cpu) {
            HRegStr(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString", cpu, 256);
            GetSystemInfo(&si);
            cJSON_AddStringToObject(o, "cpu", cpu);
            cJSON_AddNumberToObject(o, "cores", (double)si.dwNumberOfProcessors);
            free(cpu);
        }
    }
    a->perception = o;
    a->elapsed = HTick() - t0;
    return 0;
}

/* 执行/验证/安全审查专家：基于计划草案独立产出，主线程合并 */
typedef struct {
    cJSON* steps; /* 只读 */
    cJSON* out;
    long long elapsed;
} HPlanReviewArg;

static const char* HDefaultVerifyType(const char* op) {
    if (!strcmp(op, "open_app")) return "window_appeared";
    if (!strcmp(op, "open_url")) return "url_opened";
    if (!strcmp(op, "open_path")) return "path_opened";
    if (!strcmp(op, "open_latest") || !strcmp(op, "find_file")) return "latest_found";
    if (!strcmp(op, "screenshot")) return "file_exists";
    if (!strcmp(op, "window_maximize") || !strcmp(op, "window_minimize") || !strcmp(op, "window_restore") ||
        !strcmp(op, "window_activate") || !strcmp(op, "window_move") || !strcmp(op, "window_resize"))
        return "window_state";
    if (!strcmp(op, "window_close")) return "window_closed";
    if (!strcmp(op, "clipboard_set")) return "clipboard_equals";
    if (!strcmp(op, "shell")) return "exit_code_zero";
    if (!strcmp(op, "volume_set") || !strcmp(op, "volume_up") || !strcmp(op, "volume_down") || !strcmp(op, "mute"))
        return "volume_changed";
    if (!strcmp(op, "type") || !strcmp(op, "key") || !strcmp(op, "hotkey") || !strcmp(op, "click") ||
        !strcmp(op, "double_click") || !strcmp(op, "right_click") || !strcmp(op, "move") || !strcmp(op, "drag") ||
        !strcmp(op, "scroll"))
        return "input_injected";
    return "execute";
}

static DWORD WINAPI HPlanExecProc(LPVOID p) {
    HPlanReviewArg* a = (HPlanReviewArg*)p;
    long long t0 = HTick();
    cJSON* out = cJSON_CreateObject();
    cJSON* notes = cJSON_CreateArray();
    int i, n = cJSON_GetArraySize(a->steps), okCount = 0;
    for (i = 0; i < n; i++) {
        cJSON* s = cJSON_GetArrayItem(a->steps, i);
        const char* op = HStr(s, "op");
        cJSON* args = cJSON_GetObjectItemCaseSensitive(s, "args");
        if (!args || !cJSON_IsObject(args)) args = cJSON_CreateObject();
        if (!op[0] && cJSON_GetObjectItemCaseSensitive(s, "args")) {
            op = HStr(args, "op");
        }
        if (op[0] && cJSON_GetObjectItemCaseSensitive(args, "op") == NULL) cJSON_AddStringToObject(args, "op", op);
        if (!op[0]) cJSON_AddItemToArray(notes, cJSON_CreateString("步骤缺少 op"));
        else okCount++;
    }
    cJSON_AddNumberToObject(out, "steps", n);
    cJSON_AddNumberToObject(out, "ok_steps", okCount);
    cJSON_AddItemToObject(out, "notes", notes);
    a->out = out;
    a->elapsed = HTick() - t0;
    return 0;
}
static DWORD WINAPI HPlanVerifyProc(LPVOID p) {
    HPlanReviewArg* a = (HPlanReviewArg*)p;
    long long t0 = HTick();
    cJSON* out = cJSON_CreateArray();
    int i, n = cJSON_GetArraySize(a->steps);
    for (i = 0; i < n; i++) {
        cJSON* s = cJSON_GetArrayItem(a->steps, i);
        const char* op = HStr(s, "op");
        cJSON* v = cJSON_CreateObject();
        cJSON_AddNumberToObject(v, "idx", i + 1);
        cJSON_AddStringToObject(v, "type", HDefaultVerifyType(op));
        cJSON_AddStringToObject(v, "policy", "strict_except_input");
        cJSON_AddItemToArray(out, v);
    }
    a->out = out;
    a->elapsed = HTick() - t0;
    return 0;
}
static DWORD WINAPI HPlanSafetyProc(LPVOID p) {
    HPlanReviewArg* a = (HPlanReviewArg*)p;
    long long t0 = HTick();
    cJSON* out = cJSON_CreateObject();
    cJSON* risks = cJSON_CreateArray();
    cJSON* warns = cJSON_CreateArray();
    int i, n = cJSON_GetArraySize(a->steps);
    int maxLvl = 0, blocked = 0, needs = 0;
    for (i = 0; i < n; i++) {
        cJSON* s = cJSON_GetArrayItem(a->steps, i);
        cJSON* args = cJSON_GetObjectItemCaseSensitive(s, "args");
        const char* op = HStr(s, "op");
        const char* rn = "low";
        char reason[256] = {0};
        int lvl;
        cJSON* r;
        if (!op[0] && args) { op = HStr(args, "op"); if (op[0]) cJSON_AddStringToObject(s, "op", op); }
        lvl = HOpRisk(op, args, &rn, reason, (int)sizeof(reason));
        r = cJSON_CreateObject();
        cJSON_AddNumberToObject(r, "idx", i + 1);
        cJSON_AddStringToObject(r, "risk", rn);
        cJSON_AddBoolToObject(r, "blocked", lvl == 3 ? 1 : 0);
        cJSON_AddStringToObject(r, "confirm", lvl >= 2 ? "required" : "auto");
        cJSON_AddStringToObject(r, "reason", reason);
        cJSON_AddItemToArray(risks, r);
        if (lvl == 3) { blocked = 1; cJSON_AddItemToArray(warns, cJSON_CreateString(reason[0] ? reason : "存在被安全策略拒绝的步骤")); }
        if (lvl == 2) needs = 1;
        if (lvl > maxLvl) maxLvl = lvl;
        {
            const char* op2 = HStr(s, "op");
            if (!strcmp(op2, "window_close")) cJSON_AddItemToArray(warns, cJSON_CreateString("含窗口关闭操作：将向目标窗口发送 WM_CLOSE（不强制结束进程），需二次确认"));
            if (!strcmp(op2, "window_arrange")) {
                const char* md = HStr(args, "mode");
                if (!strcmp(md, "minimize_others")) cJSON_AddItemToArray(warns, cJSON_CreateString("将最小化其他窗口（可还原，不关闭）"));
            }
            if (!strcmp(op2, "shell")) {
                char ft[64], rs[200];
                int cls = HShellClassify(HStr(args, "cmd"), ft, (int)sizeof(ft), rs, (int)sizeof(rs));
                if (cls == 1) cJSON_AddItemToArray(warns, cJSON_CreateString("含非只读 Shell 命令：需管理员在完全模式下确认"));
            }
        }
    }
    cJSON_AddItemToArray(risks, cJSON_CreateObject()); /* 占位避免空数组被误判 */
    cJSON_DeleteItemFromArray(risks, cJSON_GetArraySize(risks) - 1);
    cJSON_AddItemToObject(out, "risks", risks);
    cJSON_AddBoolToObject(out, "blocked", blocked);
    cJSON_AddBoolToObject(out, "needs_confirm", needs);
    cJSON_AddStringToObject(out, "overall", blocked ? "blocked" : (maxLvl == 2 ? "high" : (maxLvl == 1 ? "medium" : "low")));
    cJSON_AddItemToObject(out, "warnings", warns);
    a->out = out;
    a->elapsed = HTick() - t0;
    return 0;
}

/* 归一化用户传入的 steps：补全 idx/tool/risk/confirm/blocked/verify */
static int HNormalizeSteps(cJSON* steps, cJSON** outSteps, int* blockedOut, int* needsConfirmOut, char* warn, int wcap) {
    cJSON* out = cJSON_CreateArray();
    int i, n = cJSON_GetArraySize(steps);
    int blocked = 0, needs = 0;
    if (blockedOut) *blockedOut = 0;
    if (needsConfirmOut) *needsConfirmOut = 0;
    if (warn && wcap) warn[0] = 0;
    for (i = 0; i < n; i++) {
        cJSON* s = cJSON_GetArrayItem(steps, i);
        cJSON* ns = cJSON_CreateObject();
        const char* title = HStr(s, "title");
        const char* op = HStr(s, "op");
        cJSON* args = cJSON_GetObjectItemCaseSensitive(s, "args");
        const char* rn = "low";
        char reason[256] = {0};
        int lvl;
        const char* vt;
        if (!op[0] && args && cJSON_IsObject(args)) op = HStr(args, "op");
        if (!op[0]) { cJSON_Delete(ns); continue; }
        if (args && cJSON_IsObject(args)) args = cJSON_Duplicate(args, 1);
        else args = cJSON_CreateObject();
        if (!cJSON_GetObjectItemCaseSensitive(args, "op")) cJSON_AddStringToObject(args, "op", op);
        lvl = HOpRisk(op, args, &rn, reason, (int)sizeof(reason));
        if (lvl == 3) blocked = 1;
        if (lvl == 2) needs = 1;
        if (lvl == 3 && warn) {
            if (warn[0]) strncat(warn, "；", (size_t)wcap - strlen(warn) - 1);
            {
                char tmp[300];
                _snprintf(tmp, sizeof(tmp), "步骤%d「%s」：%s", i + 1, op, reason[0] ? reason : "被安全策略拒绝");
                strncat(warn, tmp, (size_t)wcap - strlen(warn) - 1);
            }
        }
        cJSON_AddNumberToObject(ns, "idx", i + 1);
        cJSON_AddStringToObject(ns, "title", title[0] ? title : op);
        cJSON_AddStringToObject(ns, "tool", "host.act");
        cJSON_AddStringToObject(ns, "op", op);
        cJSON_AddItemToObject(ns, "args", args);
        cJSON_AddStringToObject(ns, "risk", rn);
        cJSON_AddStringToObject(ns, "confirm", lvl >= 2 ? "required" : "auto");
        cJSON_AddBoolToObject(ns, "blocked", lvl == 3 ? 1 : 0);
        {
            cJSON* v = cJSON_CreateObject();
            vt = HDefaultVerifyType(op);
            cJSON_AddStringToObject(v, "type", vt);
            cJSON_AddItemToObject(ns, "verify", v);
        }
        cJSON_AddStringToObject(ns, "status", HBool(s, "skip", 0) ? "skipped" : "pending");
        if (HBool(s, "continue_on_error", 0)) cJSON_AddBoolToObject(ns, "continue_on_error", 1);
        if (HBool(s, "skip", 0)) cJSON_AddBoolToObject(ns, "skip", 1);
        cJSON_AddItemToArray(out, ns);
    }
    *outSteps = out;
    if (blockedOut) *blockedOut = blocked;
    if (needsConfirmOut) *needsConfirmOut = needs;
    return cJSON_GetArraySize(out);
}

/* 蜂群五专家规划：返回 malloc plan cJSON；不修改入参 */
static cJSON* HPlanBuild(const char* goal, int useLlm, const char* actor, const char* role) {
    HPlanPlannerArg pa;
    HPlanSenseArg sa;
    HPlanReviewArg ea, va, sfa;
    HANDLE thP = NULL, thS = NULL, thE = NULL, thV = NULL, thF = NULL;
    cJSON* plan;
    cJSON* experts;
    cJSON* mergedSteps;
    cJSON* safety = NULL;
    int i, n;
    memset(&pa, 0, sizeof(pa));
    memset(&sa, 0, sizeof(sa));
    memset(&ea, 0, sizeof(ea));
    memset(&va, 0, sizeof(va));
    memset(&sfa, 0, sizeof(sfa));
    pa.goal = goal ? goal : "";
    pa.useLlm = useLlm;
    HCpy(pa.planner, (int)sizeof(pa.planner), "rule");
    /* 规划 + 感知 并行 */
    thP = CreateThread(NULL, 0, HPlanPlannerProc, &pa, 0, NULL);
    thS = CreateThread(NULL, 0, HPlanSenseProc, &sa, 0, NULL);
    if (thP) WaitForSingleObject(thP, 60000);
    if (thS) WaitForSingleObject(thS, 10000);
    if (thP) CloseHandle(thP);
    if (thS) CloseHandle(thS);
    if (!pa.steps) pa.steps = cJSON_CreateArray();
    n = cJSON_GetArraySize(pa.steps);
    /* 执行/验证/安全审查 并行 */
    if (n > 0) {
        ea.steps = pa.steps; va.steps = pa.steps; sfa.steps = pa.steps;
        thE = CreateThread(NULL, 0, HPlanExecProc, &ea, 0, NULL);
        thV = CreateThread(NULL, 0, HPlanVerifyProc, &va, 0, NULL);
        thF = CreateThread(NULL, 0, HPlanSafetyProc, &sfa, 0, NULL);
        if (thE) WaitForSingleObject(thE, 5000);
        if (thV) WaitForSingleObject(thV, 5000);
        if (thF) WaitForSingleObject(thF, 5000);
        if (thE) CloseHandle(thE);
        if (thV) CloseHandle(thV);
        if (thF) CloseHandle(thF);
    }
    plan = cJSON_CreateObject();
    cJSON_AddStringToObject(plan, "goal", goal ? goal : "");
    cJSON_AddStringToObject(plan, "summary", pa.summary[0] ? pa.summary : "未生成有效步骤");
    cJSON_AddStringToObject(plan, "planner", pa.planner[0] ? pa.planner : "rule");
    mergedSteps = cJSON_CreateArray();
    if (pa.blocked) {
        cJSON_AddStringToObject(plan, "risk", "blocked");
        cJSON_AddBoolToObject(plan, "needs_confirm", 1);
    }
    safety = sfa.out;
    for (i = 0; i < n; i++) {
        cJSON* s = cJSON_GetArrayItem(pa.steps, i);
        cJSON* ns = cJSON_CreateObject();
        const char* op = HStr(s, "op");
        cJSON* args = cJSON_GetObjectItemCaseSensitive(s, "args");
        if (!op[0] && args) op = HStr(args, "op");
        cJSON_AddNumberToObject(ns, "idx", i + 1);
        cJSON_AddStringToObject(ns, "title", HStr(s, "title")[0] ? HStr(s, "title") : op);
        cJSON_AddStringToObject(ns, "tool", "host.act");
        cJSON_AddStringToObject(ns, "op", op);
        cJSON_AddItemToObject(ns, "args", args ? cJSON_Duplicate(args, 1) : cJSON_CreateObject());
        {
            const char* rn = "low";
            const char* conf = "auto";
            int blocked = 0;
            cJSON* risks = safety ? cJSON_GetObjectItemCaseSensitive(safety, "risks") : NULL;
            cJSON* rr = (risks && cJSON_IsArray(risks) && i < cJSON_GetArraySize(risks)) ? cJSON_GetArrayItem(risks, i) : NULL;
            if (rr) {
                rn = HStr(rr, "risk");
                conf = HStr(rr, "confirm");
                blocked = HBool(rr, "blocked", 0);
            } else {
                char reason[128];
                int lvl = HOpRisk(op, args, &rn, reason, (int)sizeof(reason));
                conf = lvl >= 2 ? "required" : "auto";
                blocked = lvl == 3 ? 1 : 0;
            }
            cJSON_AddStringToObject(ns, "risk", rn);
            cJSON_AddStringToObject(ns, "confirm", conf);
            cJSON_AddBoolToObject(ns, "blocked", blocked);
        }
        {
            cJSON* v = cJSON_CreateObject();
            const char* vt = HDefaultVerifyType(op);
            cJSON* varr = va.out;
            if (varr && cJSON_IsArray(varr) && i < cJSON_GetArraySize(varr)) vt = HStr(cJSON_GetArrayItem(varr, i), "type");
            cJSON_AddStringToObject(v, "type", vt);
            cJSON_AddStringToObject(v, "policy", "strict_except_input");
            cJSON_AddItemToObject(ns, "verify", v);
        }
        cJSON_AddStringToObject(ns, "status", "pending");
        cJSON_AddItemToArray(mergedSteps, ns);
    }
    cJSON_AddNumberToObject(plan, "step_count", n);
    cJSON_AddItemToObject(plan, "steps", mergedSteps);
    if (!pa.blocked) {
        cJSON_AddStringToObject(plan, "risk", safety ? HStr(safety, "overall") : "low");
        cJSON_AddBoolToObject(plan, "needs_confirm", safety ? HBool(safety, "needs_confirm", 0) : 0);
    }
    {
        cJSON* warns = cJSON_CreateArray();
        if (pa.warn[0]) cJSON_AddItemToArray(warns, cJSON_CreateString(pa.warn));
        if (safety) {
            cJSON* sw = cJSON_GetObjectItemCaseSensitive(safety, "warnings");
            cJSON* it;
            if (sw && cJSON_IsArray(sw)) cJSON_ArrayForEach(it, sw) {
                if (cJSON_IsString(it)) cJSON_AddItemToArray(warns, cJSON_CreateString(it->valuestring));
            }
        }
        cJSON_AddItemToObject(plan, "warnings", warns);
    }
    cJSON_AddItemToObject(plan, "perception", sa.perception ? sa.perception : cJSON_CreateObject());
    experts = cJSON_CreateArray();
    {
        cJSON* e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "role", "planner");
        cJSON_AddStringToObject(e, "status", !strcmp(pa.planner, "llm") ? "ok" : (pa.blocked ? "blocked" : (n > 0 ? "ok" : "fallback")));
        cJSON_AddNumberToObject(e, "elapsed_ms", (double)pa.elapsed);
        cJSON_AddStringToObject(e, "summary", pa.planner);
        cJSON_AddItemToArray(experts, e);
        e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "role", "sensor");
        cJSON_AddStringToObject(e, "status", sa.perception ? "ok" : "error");
        cJSON_AddNumberToObject(e, "elapsed_ms", (double)sa.elapsed);
        cJSON_AddStringToObject(e, "summary", "前台窗口/显示器/运行中应用");
        cJSON_AddItemToArray(experts, e);
        e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "role", "executor");
        cJSON_AddStringToObject(e, "status", ea.out ? "ok" : "skipped");
        cJSON_AddNumberToObject(e, "elapsed_ms", (double)ea.elapsed);
        cJSON_AddStringToObject(e, "summary", ea.out ? "已校验操作可执行性" : "无步骤");
        cJSON_AddItemToArray(experts, e);
        e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "role", "verifier");
        cJSON_AddStringToObject(e, "status", va.out ? "ok" : "skipped");
        cJSON_AddNumberToObject(e, "elapsed_ms", (double)va.elapsed);
        cJSON_AddStringToObject(e, "summary", va.out ? "已为每步生成验证规格" : "无步骤");
        cJSON_AddItemToArray(experts, e);
        e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "role", "safety");
        cJSON_AddStringToObject(e, "status", safety ? "ok" : "skipped");
        cJSON_AddNumberToObject(e, "elapsed_ms", (double)sfa.elapsed);
        cJSON_AddStringToObject(e, "summary", safety ? (HStr(safety, "overall")[0] ? HStr(safety, "overall") : "已审查") : "无步骤");
        cJSON_AddItemToArray(experts, e);
    }
    cJSON_AddItemToObject(plan, "experts", experts);
    {
        char ts[32];
        NowStr(ts, (int)sizeof(ts));
        cJSON_AddStringToObject(plan, "created_at", ts);
        cJSON_AddStringToObject(plan, "actor", actor ? actor : "");
        cJSON_AddStringToObject(plan, "role", role ? role : "");
    }
    cJSON_Delete(pa.steps);
    if (ea.out) cJSON_Delete(ea.out);
    if (va.out) cJSON_Delete(va.out);
    if (safety) cJSON_Delete(safety);
    return plan;
}

/* ================================================================== */
/* 5. 任务：数据库 / 执行调度 / 动作                                    */
/* ================================================================== */

typedef struct {
    int found;
    char id[80], goal[1024], title[256], status[32], risk[16], permission[16];
    char actor[80], role[16], case_id[80], planner[32];
    int steps_total, steps_done, approved;
    char created_at[32], started_at[32], finished_at[32], error[512];
    long long duration_ms;
    char* plan_json;
    char* result_json;
} HTaskRow;

static void HTaskRowFree(HTaskRow* r) {
    if (!r) return;
    if (r->plan_json) free(r->plan_json);
    if (r->result_json) free(r->result_json);
    memset(r, 0, sizeof(*r));
}
static const char* HColTxt(sqlite3_stmt* st, int i) {
    const unsigned char* u = S.column_text(st, i);
    return u ? (const char*)u : "";
}
static int HTaskLoadRow(const char* id, HTaskRow* r) {
    sqlite3_stmt* st = NULL;
    int ok = 0;
    memset(r, 0, sizeof(*r));
    DbLock();
    if (S.prepare_v2(g_db,
        "SELECT id,COALESCE(goal,''),COALESCE(title,''),COALESCE(status,''),COALESCE(risk,'low'),"
        "COALESCE(permission,'standard'),COALESCE(actor,''),COALESCE(role,''),COALESCE(case_id,''),"
        "COALESCE(planner,''),COALESCE(steps_total,0),COALESCE(steps_done,0),COALESCE(approved,0),"
        "COALESCE(created_at,''),COALESCE(started_at,''),COALESCE(finished_at,''),COALESCE(error,''),"
        "COALESCE(duration_ms,0),COALESCE(plan_json,''),COALESCE(result_json,'') "
        "FROM host_tasks WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, id ? id : "", -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            ok = 1;
            r->found = 1;
            HCpy(r->id, (int)sizeof(r->id), HColTxt(st, 0));
            HCpy(r->goal, (int)sizeof(r->goal), HColTxt(st, 1));
            HCpy(r->title, (int)sizeof(r->title), HColTxt(st, 2));
            HCpy(r->status, (int)sizeof(r->status), HColTxt(st, 3));
            HCpy(r->risk, (int)sizeof(r->risk), HColTxt(st, 4));
            HCpy(r->permission, (int)sizeof(r->permission), HColTxt(st, 5));
            HCpy(r->actor, (int)sizeof(r->actor), HColTxt(st, 6));
            HCpy(r->role, (int)sizeof(r->role), HColTxt(st, 7));
            HCpy(r->case_id, (int)sizeof(r->case_id), HColTxt(st, 8));
            HCpy(r->planner, (int)sizeof(r->planner), HColTxt(st, 9));
            r->steps_total = S.column_int(st, 10);
            r->steps_done = S.column_int(st, 11);
            r->approved = S.column_int(st, 12);
            HCpy(r->created_at, (int)sizeof(r->created_at), HColTxt(st, 13));
            HCpy(r->started_at, (int)sizeof(r->started_at), HColTxt(st, 14));
            HCpy(r->finished_at, (int)sizeof(r->finished_at), HColTxt(st, 15));
            HCpy(r->error, (int)sizeof(r->error), HColTxt(st, 16));
            r->duration_ms = S.column_int64(st, 17);
            r->plan_json = HDup(HColTxt(st, 18));
            r->result_json = HDup(HColTxt(st, 19));
        }
        S.finalize(st);
    }
    DbUnlock();
    return ok;
}

static cJSON* HTaskRowJson(const HTaskRow* r, int includePlan) {
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "id", r->id);
    cJSON_AddStringToObject(o, "goal", r->goal);
    cJSON_AddStringToObject(o, "title", r->title);
    cJSON_AddStringToObject(o, "status", r->status);
    cJSON_AddStringToObject(o, "risk", r->risk);
    cJSON_AddStringToObject(o, "permission", r->permission);
    cJSON_AddStringToObject(o, "actor", r->actor);
    cJSON_AddStringToObject(o, "role", r->role);
    cJSON_AddStringToObject(o, "case_id", r->case_id);
    cJSON_AddStringToObject(o, "planner", r->planner);
    cJSON_AddNumberToObject(o, "steps_total", r->steps_total);
    cJSON_AddNumberToObject(o, "steps_done", r->steps_done);
    cJSON_AddBoolToObject(o, "approved", r->approved ? 1 : 0);
    cJSON_AddStringToObject(o, "created_at", r->created_at);
    cJSON_AddStringToObject(o, "started_at", r->started_at);
    cJSON_AddStringToObject(o, "finished_at", r->finished_at);
    cJSON_AddNumberToObject(o, "duration_ms", (double)r->duration_ms);
    cJSON_AddStringToObject(o, "error", r->error);
    if (includePlan) {
        cJSON* pj = (r->plan_json && r->plan_json[0]) ? cJSON_Parse(r->plan_json) : NULL;
        if (pj) cJSON_AddItemToObject(o, "plan", pj); else cJSON_AddItemToObject(o, "plan", cJSON_CreateObject());
        {
            cJSON* rj = (r->result_json && r->result_json[0]) ? cJSON_Parse(r->result_json) : NULL;
            if (rj) cJSON_AddItemToObject(o, "result", rj); else cJSON_AddItemToObject(o, "result", cJSON_CreateObject());
        }
    }
    return o;
}

static cJSON* HTaskStepsJson(const char* taskId, int detail) {
    cJSON* arr = cJSON_CreateArray();
    sqlite3_stmt* st = NULL;
    DbLock();
    if (S.prepare_v2(g_db,
        "SELECT COALESCE(idx,0),COALESCE(title,''),COALESCE(tool,'host.act'),COALESCE(op,''),"
        "COALESCE(args_json,'{}'),COALESCE(status,'pending'),COALESCE(risk,'low'),"
        "COALESCE(confirm_state,'auto'),COALESCE(result_json,''),COALESCE(evidence_json,''),"
        "COALESCE(verify_json,''),COALESCE(error,''),COALESCE(attempts,0),"
        "COALESCE(started_at,''),COALESCE(finished_at,''),COALESCE(duration_ms,0) "
        "FROM host_task_steps WHERE task_id=? ORDER BY idx", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, taskId ? taskId : "", -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddNumberToObject(o, "idx", S.column_int(st, 0));
            cJSON_AddStringToObject(o, "title", HColTxt(st, 1));
            cJSON_AddStringToObject(o, "tool", HColTxt(st, 2));
            cJSON_AddStringToObject(o, "op", HColTxt(st, 3));
            cJSON_AddStringToObject(o, "status", HColTxt(st, 5));
            cJSON_AddStringToObject(o, "risk", HColTxt(st, 6));
            cJSON_AddStringToObject(o, "confirm", HColTxt(st, 7));
            cJSON_AddStringToObject(o, "error", HColTxt(st, 11));
            cJSON_AddNumberToObject(o, "attempts", S.column_int(st, 12));
            cJSON_AddNumberToObject(o, "duration_ms", (double)S.column_int64(st, 15));
            if (detail) {
                cJSON* a = cJSON_Parse(HColTxt(st, 4));
                cJSON* rj = cJSON_Parse(HColTxt(st, 8));
                cJSON* ev = cJSON_Parse(HColTxt(st, 9));
                cJSON* vf = cJSON_Parse(HColTxt(st, 10));
                cJSON_AddItemToObject(o, "args", a ? a : cJSON_CreateObject());
                cJSON_AddItemToObject(o, "result", rj ? rj : cJSON_CreateObject());
                cJSON_AddItemToObject(o, "evidence", ev ? ev : cJSON_CreateObject());
                cJSON_AddItemToObject(o, "verify", vf ? vf : cJSON_CreateObject());
                cJSON_AddStringToObject(o, "started_at", HColTxt(st, 13));
                cJSON_AddStringToObject(o, "finished_at", HColTxt(st, 14));
            }
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    DbUnlock();
    return arr;
}

static cJSON* HTaskDetailJson(const char* taskId, int detail) {
    HTaskRow r;
    cJSON* out;
    if (!HTaskLoadRow(taskId, &r)) return NULL;
    out = cJSON_CreateObject();
    cJSON_AddItemToObject(out, "task", HTaskRowJson(&r, 1));
    cJSON_AddItemToObject(out, "steps", HTaskStepsJson(taskId, detail));
    HTaskRowFree(&r);
    return out;
}

static void HTaskInsertSteps(const char* taskId, cJSON* steps) {
    int i, n = cJSON_GetArraySize(steps);
    DbRun("DELETE FROM host_task_steps WHERE task_id=?", (const char*[]){ taskId }, 1);
    for (i = 0; i < n; i++) {
        cJSON* s = cJSON_GetArrayItem(steps, i);
        cJSON* args = cJSON_GetObjectItemCaseSensitive(s, "args");
        cJSON* vf = cJSON_GetObjectItemCaseSensitive(s, "verify");
        char* aj = args ? HPrintKeep(args) : HDup("{}");
        char* vj = vf ? HPrintKeep(vf) : HDup("{}");
        char idxS[16];
        const char* st = HBool(s, "skip", 0) ? "skipped" : "pending";
        const char* tmpl = strcmp(HStr(s, "tool"), "") ? HStr(s, "tool") : "host.act";
        _snprintf(idxS, sizeof(idxS), "%d", i + 1);
        DbRun("INSERT INTO host_task_steps(task_id,idx,title,tool,op,args_json,status,risk,confirm_state,verify_json) "
              "VALUES(?,?,?,?,?,?,?,?,?,?)",
              (const char*[]){ taskId, idxS, HStr(s, "title"), tmpl, HStr(s, "op"), aj ? aj : "{}",
                               st, HStr(s, "risk"), !strcmp(HStr(s, "confirm"), "required") ? "required" : "auto",
                               vj ? vj : "{}" }, 10);
        if (aj) free(aj);
        if (vj) free(vj);
    }
}

static char* HTaskCreateFromPlan(cJSON* plan, const char* goal, const char* title, const char* actor,
                                 const char* role, const char* permEff, const char* caseId, int approved,
                                 const char* statusIn, int* okOut) {
    static char id[80];
    char ts[32], nS[16];
    cJSON* steps = cJSON_GetObjectItemCaseSensitive(plan, "steps");
    int n = cJSON_IsArray(steps) ? cJSON_GetArraySize(steps) : 0;
    char* planJs;
    NowStr(ts, (int)sizeof(ts));
    NewId("ht", id, (int)sizeof(id));
    _snprintf(nS, sizeof(nS), "%d", n);
    {
        cJSON* planCopy = cJSON_Duplicate(plan, 1);
        cJSON_ReplaceItemInObjectCaseSensitive(planCopy, "goal", cJSON_CreateString(goal ? goal : ""));
        planJs = HPrintKeep(planCopy);
        cJSON_Delete(planCopy);
    }
    DbRun("INSERT INTO host_tasks(id,goal,title,status,risk,permission,actor,role,case_id,planner,"
          "steps_total,steps_done,approved,plan_json,result_json,error,created_at,started_at,finished_at,duration_ms) "
          "VALUES(?,?,?,?,?,?,?,?,?,?,?,0,?,?,'',?,?,'','',0)",
          (const char*[]){ id, goal ? goal : "", title ? title : "", statusIn ? statusIn : "queued",
                           HStr(plan, "risk")[0] ? HStr(plan, "risk") : "low",
                           permEff ? permEff : "standard", actor ? actor : "", role ? role : "",
                           caseId ? caseId : "", HStr(plan, "planner")[0] ? HStr(plan, "planner") : "rule",
                           nS, approved ? "1" : "0", planJs ? planJs : "{}", "", ts, "" }, 14);
    if (planJs) free(planJs);
    HTaskInsertSteps(id, steps);
    if (okOut) *okOut = 1;
    return id;
}

/* 变量替换：$last.key / $stepN.key */
static void HSubstWalk(cJSON* node, cJSON* vars) {
    if (!node) return;
    if (cJSON_IsObject(node)) {
        cJSON* it = NULL;
        cJSON* next = NULL;
        for (it = node->child; it; it = next) {
            next = it->next;
            if (cJSON_IsString(it) && it->valuestring && it->valuestring[0] == '$') {
                const char* tok = it->valuestring + 1;
                const char* dot = strchr(tok, '.');
                if (dot) {
                    char scope[32], key[64];
                    size_t sl = (size_t)(dot - tok);
                    if (sl < sizeof(scope) && strlen(dot + 1) < sizeof(key)) {
                        cJSON* so;
                        cJSON* kv;
                        memcpy(scope, tok, sl); scope[sl] = 0;
                        HCpy(key, (int)sizeof(key), dot + 1);
                        so = cJSON_GetObjectItemCaseSensitive(vars, scope);
                        kv = so ? cJSON_GetObjectItemCaseSensitive(so, key) : NULL;
                        if (kv) {
                            cJSON* rep = cJSON_Duplicate(kv, 1);
                            cJSON_ReplaceItemViaPointer(node, it, rep);
                            continue;
                        } else if (so) {
                            cJSON_ReplaceItemInObjectCaseSensitive(node, it->string, cJSON_CreateString(""));
                            continue;
                        }
                    }
                }
            } else if (cJSON_IsObject(it) || cJSON_IsArray(it)) {
                HSubstWalk(it, vars);
            }
        }
    } else if (cJSON_IsArray(node)) {
        int i, n = cJSON_GetArraySize(node);
        for (i = 0; i < n; i++) {
            cJSON* it = cJSON_GetArrayItem(node, i);
            if (cJSON_IsString(it) && it->valuestring && it->valuestring[0] == '$') {
                const char* tok = it->valuestring + 1;
                const char* dot = strchr(tok, '.');
                if (dot) {
                    char scope[32], key[64];
                    size_t sl = (size_t)(dot - tok);
                    if (sl < sizeof(scope) && strlen(dot + 1) < sizeof(key)) {
                        cJSON* so;
                        cJSON* kv;
                        memcpy(scope, tok, sl); scope[sl] = 0;
                        HCpy(key, (int)sizeof(key), dot + 1);
                        so = cJSON_GetObjectItemCaseSensitive(vars, scope);
                        kv = so ? cJSON_GetObjectItemCaseSensitive(so, key) : NULL;
                        if (kv) {
                            cJSON* rep = cJSON_Duplicate(kv, 1);
                            cJSON_ReplaceItemInArray(node, i, rep);
                            continue;
                        } else if (so) {
                            cJSON_ReplaceItemInArray(node, i, cJSON_CreateString(""));
                            continue;
                        }
                    }
                }
            } else if (cJSON_IsObject(it) || cJSON_IsArray(it)) {
                HSubstWalk(it, vars);
            }
        }
    }
}

static int HTaskIsActiveStatus(const char* st) {
    return st && (!strcmp(st, "queued") || !strcmp(st, "running") || !strcmp(st, "paused"));
}
static const char* HTaskDbStatus(const char* taskId, char* buf, int cap) {
    char* v = NULL;
    buf[0] = 0;
    DbLock();
    v = DbScalar("SELECT COALESCE(status,'') FROM host_tasks WHERE id=?", (const char*[]){ taskId ? taskId : "" }, 1);
    DbUnlock();
    if (v) { HCpy(buf, cap, v); free(v); }
    return buf;
}

/* 评估步骤验证规格；detail 输出说明 */
static int HVfyEval(cJSON* spec, const char* op, cJSON* args, int exeOk, cJSON* res, cJSON* ev, char* detail, int dcap) {
    const char* type = HStr(spec, "type");
    int ok = exeOk;
    if (detail && dcap) detail[0] = 0;
    if (!type[0]) type = HDefaultVerifyType(op);
    if (!strcmp(type, "execute") || !strcmp(type, "input_injected")) {
        ok = exeOk ? 1 : 0;
        if (detail) HCpy(detail, dcap, !strcmp(type, "input_injected") ? "输入事件已注入（系统无控件回执）" : "执行状态");
        return ok;
    }
    if (!strcmp(type, "window_appeared")) {
        ok = exeOk && res && HBool(res, "launched", 0) && (HBool(res, "window_found", 0) || !strcmp(HStr(res, "app"), "settings"));
        if (detail) _snprintf(detail, (size_t)dcap, "window_found=%d", res ? HBool(res, "window_found", 0) : 0);
        return ok;
    }
    if (!strcmp(type, "url_opened") || !strcmp(type, "path_opened")) {
        ok = exeOk && res && HBool(res, "opened", 0);
        return ok;
    }
    if (!strcmp(type, "latest_found")) {
        int doOpen = HBool(args, "open", !strcmp(op, "open_latest") ? 1 : 0);
        ok = exeOk && res && HBool(res, "found", 0);
        if (ok && doOpen) ok = HBool(res, "opened", 0);
        return ok;
    }
    if (!strcmp(type, "file_exists")) {
        cJSON* sh = res ? cJSON_GetObjectItemCaseSensitive(res, "shot") : NULL;
        const char* path = HStr(sh, "path");
        wchar_t* pw;
        DWORD attr;
        if (!path[0] && res) path = HStr(res, "path");
        if (!path[0]) { ok = 0; return ok; }
        pw = HU8W(path);
        attr = GetFileAttributesW(pw);
        free(pw);
        ok = exeOk && attr != INVALID_FILE_ATTRIBUTES;
        if (detail) _snprintf(detail, (size_t)dcap, "文件%s", ok ? "存在" : "不存在");
        return ok;
    }
    if (!strcmp(type, "window_state") || !strcmp(type, "window_closed") || !strcmp(type, "clipboard_equals") ||
        !strcmp(type, "exit_code_zero") || !strcmp(type, "volume_changed")) {
        cJSON* vf = ev ? cJSON_GetObjectItemCaseSensitive(ev, "verify") : NULL;
        if (vf) {
            ok = HBool(vf, "ok", 0);
            if (detail) HCpy(detail, dcap, HStr(vf, "detail"));
            return ok;
        }
        if (!strcmp(type, "exit_code_zero")) return exeOk && res && HInt(res, "exit_code", 1) == 0;
        if (!strcmp(type, "window_closed")) return exeOk && res && HBool(res, "closed", 0);
        return exeOk;
    }
    {
        cJSON* vf = ev ? cJSON_GetObjectItemCaseSensitive(ev, "verify") : NULL;
        if (vf) return HBool(vf, "ok", exeOk);
    }
    return exeOk;
}

static void HTaskSetStatus(const char* taskId, const char* status, const char* error, int finish) {
    char ts[32];
    NowStr(ts, (int)sizeof(ts));
    if (finish) {
        DbRun("UPDATE host_tasks SET status=?, error=?, finished_at=? WHERE id=?",
              (const char*[]){ status, error ? error : "", ts, taskId }, 4);
    } else {
        DbRun("UPDATE host_tasks SET status=?, error=? WHERE id=?", (const char*[]){ status, error ? error : "", taskId }, 3);
    }
}

static DWORD WINAPI HSchedulerProc(LPVOID param) {
    (void)param;
    for (;;) {
        Sleep(220);
        {
            char id[80] = "";
            DbLock();
            {
                sqlite3_stmt* st = NULL;
                if (g_db && S.prepare_v2(g_db, "SELECT id FROM host_tasks WHERE status='queued' ORDER BY created_at ASC, rowid ASC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                    if (S.step(st) == SQLITE_ROW) HCpy(id, (int)sizeof(id), HColTxt(st, 0));
                    S.finalize(st);
                }
            }
            DbUnlock();
            if (id[0]) {
                /* 执行单个任务（内部自己管理状态） */
                {
                    extern void HostTaskExecuteInternal(const char* taskId);
                    HostTaskExecuteInternal(id);
                }
            }
        }
    }
    return 0;
}

void HostTaskExecuteInternal(const char* taskId) {
    HTaskRow row;
    HostPerm perm;
    cJSON* vars;
    long long tstart = HTick();
    int failed = 0, awaited = 0, canceled = 0, idx = 0;
    char errbuf[512] = "";
    char lastStatus[32];
    if (!taskId || !taskId[0]) return;
    if (!HTaskLoadRow(taskId, &row)) return;
    /* 再次确认仍是 queued（防止并发重复领取：单调度线程下不会） */
    HPermBuild(row.actor, row.role, &perm);
    g_host_confirm_ttl_cached = perm.confirm_ttl_s;
    {
        char ts[32];
        NowStr(ts, (int)sizeof(ts));
        DbRun("UPDATE host_tasks SET status='running', error='', finished_at='' WHERE id=?", (const char*[]){ taskId }, 1);
        if (!row.started_at[0]) DbRun("UPDATE host_tasks SET started_at=? WHERE id=?", (const char*[]){ ts, taskId }, 2);
    }
    vars = cJSON_CreateObject();
    cJSON_AddItemToObject(vars, "last", cJSON_CreateObject());
    for (idx = 1; idx <= 256; idx++) {
        int stepId = 0, attempts = 0;
        char title[256] = "", op[64] = "", argsJson[8192] = "", vfJson[1024] = "", confirmState[24] = "", srisk[16] = "";
        char stepStatus[24] = "";
        cJSON* args = NULL;
        cJSON* argsSub = NULL;
        cJSON* res = NULL;
        cJSON* ev = NULL;
        cJSON* vspec = NULL;
        char code[32] = "", msg[256] = "", vdetail[256] = "";
        int ok = 0, vok = 0, stepOk = 0;
        long long s0 = HTick();
        /* 加载步骤 */
        {
            int found = 0;
            sqlite3_stmt* st = NULL;
            DbLock();
            if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(title,''),COALESCE(op,''),COALESCE(args_json,'{}'),COALESCE(verify_json,'{}'),"
                "COALESCE(confirm_state,'auto'),COALESCE(status,'pending'),COALESCE(attempts,0),COALESCE(risk,'low') "
                "FROM host_task_steps WHERE task_id=? AND idx=?", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, taskId, -1, SQLITE_TRANSIENT);
                {
                    char ib[16];
                    _snprintf(ib, sizeof(ib), "%d", idx);
                    S.bind_text(st, 2, ib, -1, SQLITE_TRANSIENT);
                }
                if (S.step(st) == SQLITE_ROW) {
                    found = 1;
                    stepId = S.column_int(st, 0);
                    HCpy(title, (int)sizeof(title), HColTxt(st, 1));
                    HCpy(op, (int)sizeof(op), HColTxt(st, 2));
                    HCpy(argsJson, (int)sizeof(argsJson), HColTxt(st, 3));
                    HCpy(vfJson, (int)sizeof(vfJson), HColTxt(st, 4));
                    HCpy(confirmState, (int)sizeof(confirmState), HColTxt(st, 5));
                    HCpy(stepStatus, (int)sizeof(stepStatus), HColTxt(st, 6));
                    attempts = S.column_int(st, 7);
                    HCpy(srisk, (int)sizeof(srisk), HColTxt(st, 8));
                }
                S.finalize(st);
            }
            DbUnlock();
            if (!found) break;
        }
        if (!strcmp(stepStatus, "done") || !strcmp(stepStatus, "skipped")) continue;
        /* 检查任务状态（暂停/取消/急停） */
        {
            int stop = 0;
            for (;;) {
                char stbuf[32];
                HTaskDbStatus(taskId, stbuf, (int)sizeof(stbuf));
                if (!strcmp(stbuf, "canceled") || InterlockedCompareExchange(&g_host_estop, 0, 0) != 0) { canceled = 1; stop = 1; break; }
                if (!strcmp(stbuf, "paused")) { Sleep(160); continue; }
                break;
            }
            if (stop) break;
        }
        /* 确认策略 */
        if (!strcmp(confirmState, "required") && !row.approved) {
            {
                char ib[16], ts[32];
                NowStr(ts, (int)sizeof(ts));
                _snprintf(ib, sizeof(ib), "%d", idx);
                DbRun("UPDATE host_task_steps SET status='awaiting_confirm' WHERE task_id=? AND idx=?",
                      (const char*[]){ taskId, ib }, 2);
                DbRun("UPDATE host_tasks SET status='awaiting_confirm' WHERE id=?", (const char*[]){ taskId }, 1);
                awaited = 1;
                (void)ts;
            }
            break;
        }
        /* 任务超时 */
        if (perm.task_timeout_ms > 0 && (HTick() - tstart) > perm.task_timeout_ms) {
            failed = 1;
            HCpy(errbuf, (int)sizeof(errbuf), "任务执行超时");
            break;
        }
        args = cJSON_Parse(argsJson);
        if (!args || !cJSON_IsObject(args)) { if (args) cJSON_Delete(args); args = cJSON_CreateObject(); }
        if (!HStr(args, "op")[0] && op[0]) cJSON_AddStringToObject(args, "op", op);
        if (!op[0]) HCpy(op, (int)sizeof(op), HStr(args, "op"));
        argsSub = cJSON_Duplicate(args, 1);
        HSubstWalk(argsSub, vars);
        {
            char ts[32], ib[16], attS[16];
            NowStr(ts, (int)sizeof(ts));
            _snprintf(ib, sizeof(ib), "%d", idx);
            attempts++;
            _snprintf(attS, sizeof(attS), "%d", attempts);
            DbRun("UPDATE host_task_steps SET status='running', started_at=?, attempts=? WHERE task_id=? AND idx=?",
                  (const char*[]){ ts, attS, taskId, ib }, 4);
        }
        HActRunOne(op, argsSub, &perm, taskId, 1, 1, &res, &ev, code, (int)sizeof(code), msg, (int)sizeof(msg), &ok);
        vspec = cJSON_Parse(vfJson);
        vok = HVfyEval(vspec, op, argsSub, ok, res, ev, vdetail, (int)sizeof(vdetail));
        if (vspec) { cJSON_Delete(vspec); vspec = NULL; }
        /* 重试一次（非策略/权限类错误） */
        if ((!ok || !vok) && attempts < 2 && strcmp(code, "E_CANCELLED") && strcmp(code, "E_BLOCKED") &&
            strcmp(code, "E_READONLY") && strcmp(code, "E_PERMISSION_DENIED")) {
            char ib2[16];
            if (res) { cJSON_Delete(res); res = NULL; }
            if (ev) { cJSON_Delete(ev); ev = NULL; }
            Sleep(280);
            attempts++;
            _snprintf(ib2, sizeof(ib2), "%d", idx);
            {
                char attS[16], ts2[32];
                NowStr(ts2, (int)sizeof(ts2));
                _snprintf(attS, sizeof(attS), "%d", attempts);
                DbRun("UPDATE host_task_steps SET attempts=?, started_at=? WHERE task_id=? AND idx=?",
                      (const char*[]){ attS, ts2, taskId, ib2 }, 4);
            }
            code[0] = 0; msg[0] = 0;
            HActRunOne(op, argsSub, &perm, taskId, 1, 1, &res, &ev, code, (int)sizeof(code), msg, (int)sizeof(msg), &ok);
            vspec = cJSON_Parse(vfJson);
            vok = HVfyEval(vspec, op, argsSub, ok, res, ev, vdetail, (int)sizeof(vdetail));
            if (vspec) { cJSON_Delete(vspec); vspec = NULL; }
        }
        stepOk = ok && vok;
        {
            char ib[16], ts[32], attS[16], durS[32], stbuf[24];
            cJSON* ev2 = ev ? ev : cJSON_CreateObject();
            char* rj = res ? HPrintKeep(res) : HDup("{}");
            char* ej;
            NowStr(ts, (int)sizeof(ts));
            _snprintf(ib, sizeof(ib), "%d", idx);
            _snprintf(attS, sizeof(attS), "%d", attempts);
            _snprintf(durS, sizeof(durS), "%lld", HTick() - s0);
            HCpy(stbuf, (int)sizeof(stbuf), stepOk ? "done" : "failed");
            /* 附加验证摘要到证据 */
            {
                cJSON* vsum = cJSON_CreateObject();
                cJSON_AddBoolToObject(vsum, "ok", stepOk ? 1 : 0);
                cJSON_AddStringToObject(vsum, "op_ok", ok ? "1" : "0");
                cJSON_AddStringToObject(vsum, "detail", vdetail);
                cJSON_AddStringToObject(vsum, "code", code);
                cJSON_AddItemToObject(ev2, "step_verify", vsum);
                ej = HPrintKeep(ev2);
            }
            DbRun("UPDATE host_task_steps SET status=?, result_json=?, evidence_json=?, error=?, finished_at=?, duration_ms=?, attempts=? "
                  "WHERE task_id=? AND idx=?",
                  (const char*[]){ stbuf, rj ? rj : "{}", ej ? ej : "{}",
                                   stepOk ? "" : (msg[0] ? msg : (vdetail[0] ? vdetail : "步骤验证失败")),
                                   ts, durS, attS, taskId, ib }, 9);
            if (rj) free(rj);
            if (ej) free(ej);
            if (!ev) cJSON_Delete(ev2);
            (void)errbuf;
            /* 更新步骤完成计数 */
            {
                int done = DbInt("SELECT COUNT(*) FROM host_task_steps WHERE task_id=? AND status IN ('done','skipped')",
                                 (const char*[]){ taskId }, 1);
                char dn[16];
                _snprintf(dn, sizeof(dn), "%d", done);
                DbRun("UPDATE host_tasks SET steps_done=? WHERE id=?", (const char*[]){ dn, taskId }, 2);
            }
        }
        /* 变量记录 */
        if (res) {
            char scope[32];
            cJSON* existing;
            cJSON_DeleteItemFromObjectCaseSensitive(vars, "last");
            cJSON_AddItemToObject(vars, "last", cJSON_Duplicate(res, 1));
            _snprintf(scope, sizeof(scope), "step%d", idx);
            existing = cJSON_DetachItemFromObjectCaseSensitive(vars, scope);
            if (existing) cJSON_Delete(existing);
            cJSON_AddItemToObject(vars, scope, cJSON_Duplicate(res, 1));
        }
        if (args) cJSON_Delete(args);
        if (argsSub) cJSON_Delete(argsSub);
        if (res) cJSON_Delete(res);
        if (ev) cJSON_Delete(ev);
        if (!stepOk) {
            if (!strstr(argsJson, "\"continue_on_error\":true") && !strstr(argsJson, "\"continue_on_error\": true")) {
                failed = 1;
                if (msg[0]) HCpy(errbuf, (int)sizeof(errbuf), msg);
                else if (vdetail[0]) HCpy(errbuf, (int)sizeof(errbuf), vdetail);
                else HCpy(errbuf, (int)sizeof(errbuf), "步骤执行失败");
                break;
            }
        }
        if (InterlockedCompareExchange(&g_host_estop, 0, 0) != 0) { canceled = 1; break; }
        {
            char stbuf[32];
            HTaskDbStatus(taskId, stbuf, (int)sizeof(stbuf));
            if (!strcmp(stbuf, "canceled")) { canceled = 1; break; }
        }
    }
    cJSON_Delete(vars);
    HTaskDbStatus(taskId, lastStatus, (int)sizeof(lastStatus));
    if (awaited) {
        char msgj[256];
        _snprintf(msgj, sizeof(msgj), "高风险步骤等待人工确认");
        HostAuditInsert(row.actor, row.role, "TASK_AWAIT_CONFIRM", "task", taskId, row.risk, "", msgj, 1, "OK", HTick() - tstart);
        HTaskRowFree(&row);
        return;
    }
    {
        char finalSt[32];
        if (canceled || !strcmp(lastStatus, "canceled")) HCpy(finalSt, (int)sizeof(finalSt), "canceled");
        else if (failed) HCpy(finalSt, (int)sizeof(finalSt), "failed");
        else HCpy(finalSt, (int)sizeof(finalSt), "done");
        {
            char ts[32], durS[32];
            cJSON* rj = cJSON_CreateObject();
            int done = DbInt("SELECT COUNT(*) FROM host_task_steps WHERE task_id=? AND status='done'",
                             (const char*[]){ taskId }, 1);
            cJSON_AddNumberToObject(rj, "steps_done", done);
            cJSON_AddNumberToObject(rj, "steps_total", row.steps_total);
            cJSON_AddStringToObject(rj, "error", failed ? (errbuf[0] ? errbuf : "步骤失败") : (canceled ? "任务被取消/急停" : ""));
            NowStr(ts, (int)sizeof(ts));
            _snprintf(durS, sizeof(durS), "%lld", HTick() - tstart);
            {
                char* rjs = HPrintKeep(rj);
                DbRun("UPDATE host_tasks SET status=?, error=?, finished_at=?, duration_ms=COALESCE(duration_ms,0)+?, result_json=? WHERE id=?",
                      (const char*[]){ finalSt, failed ? errbuf : (canceled ? "任务被取消/急停" : ""), ts, durS,
                                       rjs ? rjs : "{}", taskId }, 6);
                if (rjs) free(rjs);
            }
            cJSON_Delete(rj);
        }
        /* 审计：任务结束 */
        {
            char sum[400];
            _snprintf(sum, sizeof(sum), "status=%s steps_total=%d error=%s", finalSt, row.steps_total,
                      failed ? (errbuf[0] ? errbuf : "步骤失败") : "");
            sum[sizeof(sum) - 1] = 0;
            HostAuditInsert(row.actor, row.role, "TASK_FINISH", "task", taskId, row.risk, row.goal, sum,
                            !strcmp(finalSt, "done"), !strcmp(finalSt, "done") ? "OK" : "E_STEP_FAILED", HTick() - tstart);
        }
    }
    HTaskRowFree(&row);
}

static void HostSchedulerEnsure(void) {
    if (InterlockedCompareExchange(&g_host_sched_started, 1, 0) == 0) {
        g_host_sched_thread = CreateThread(NULL, 0, HSchedulerProc, NULL, 0, NULL);
        if (!g_host_sched_thread) InterlockedExchange(&g_host_sched_started, 0);
        else CloseHandle(g_host_sched_thread);
    }
}

/* 等待任务到达终态/待确认（sync 模式） */
static void HTaskWaitSync(const char* taskId, int timeoutMs) {
    long long t0 = HTick();
    if (timeoutMs <= 0) timeoutMs = 60000;
    if (timeoutMs > 120000) timeoutMs = 120000;
    while (HTick() - t0 < timeoutMs) {
        char st[32];
        HTaskDbStatus(taskId, st, (int)sizeof(st));
        if (!strcmp(st, "done") || !strcmp(st, "failed") || !strcmp(st, "canceled") || !strcmp(st, "rejected") ||
            !strcmp(st, "awaiting_confirm") || !strcmp(st, "planned")) return;
        Sleep(120);
    }
}

/* ---------- host.act 动作包装（确认/证据/审计） ---------- */
static void HostActAction(cJSON* args, HostPerm* p, cJSON* env) {
    const char* op = HStr(args, "op");
    const char* rn = "low";
    char reason[256] = {0};
    int lvl;
    int ok = 0;
    char code[32] = "", msg[256] = "";
    cJSON* result = NULL;
    cJSON* evidence = NULL;
    cJSON* envRes = cJSON_GetObjectItemCaseSensitive(env, "result");
    cJSON* envEv = cJSON_GetObjectItemCaseSensitive(env, "evidence");
    if (!op[0]) op = HStr(args, "action");
    if (!op[0]) { HSetErr(env, "E_BAD_ARGS", "缺少 op（操作名）"); return; }
    lvl = HOpRisk(op, args, &rn, reason, (int)sizeof(reason));
    cJSON_ReplaceItemInObjectCaseSensitive(env, "risk", cJSON_CreateString(rn));
    if (lvl == 3) {
        int unknown = (!strcmp(op, "window_list") ? 0 : 0);
        /* 只有未知 op 才返回 E_UNSUPPORTED */
        {
            static const char* ops[] = { "move","click","double_click","right_click","drag","scroll","type","key","hotkey","wait",
                "screenshot","window_list","window_state","clipboard_get","clipboard_set","volume_get","volume_set","volume_up",
                "volume_down","mute","media","window_activate","window_minimize","window_restore","window_maximize","window_move",
                "window_resize","window_arrange","window_minimize_others","window_minimize_all_except_self","window_close",
                "window_wait","open_app","open_path","open_url","open_latest","find_file","shell", NULL };
            int i, known = 0;
            for (i = 0; ops[i]; i++) if (!strcmp(op, ops[i])) known = 1;
            unknown = !known;
        }
        HSetErr(env, unknown ? "E_UNSUPPORTED" : "E_BLOCKED", reason[0] ? reason : "操作被安全策略拒绝");
        return;
    }
    if (!strcmp(p->eff, "readonly") && !HOpIsReadOnly(op, args)) {
        HSetErr(env, "E_READONLY", "当前为只读权限/模式（readonly），不允许执行鼠标、键盘、窗口、文件或系统写操作");
        return;
    }
    if (!strcmp(op, "shell") && !p->allow_shell) {
        HSetErr(env, "E_BLOCKED", "Shell 执行已在配置中禁用（allow_shell=false）");
        return;
    }
    if (!strcmp(op, "shell") && lvl == 1) {
        /* 扩展白名单：仅 admin + full */
        if (!(p->admin && !strcmp(p->eff, "full"))) {
            HSetErr(env, "E_PERMISSION_DENIED", "非只读 Shell 命令仅限管理员在完全模式（full）下执行");
            return;
        }
    }
    g_host_confirm_ttl_cached = p->confirm_ttl_s;
    if (lvl == 2) {
        cJSON* cv = cJSON_GetObjectItemCaseSensitive(args, "confirm");
        int confirmed = 0;
        char actKey[96], argsHash[65], errc[128] = {0};
        _snprintf(actKey, sizeof(actKey), "host.act:%s", op);
        HCpy(argsHash, (int)sizeof(argsHash), HArgsHash(actKey, args));
        if (cv && cJSON_IsString(cv) && cv->valuestring && cv->valuestring[0]) {
            if (HConfirmUse(cv->valuestring, p->actor, actKey, argsHash, errc, (int)sizeof(errc))) confirmed = 1;
            else { HSetErr(env, "E_CONFIRM_INVALID", errc[0] ? errc : "确认令牌无效"); return; }
        } else if (cv && cJSON_IsTrue(cv)) {
            if (p->admin && !strcmp(p->eff, "full")) confirmed = 1;
        }
        if (!confirmed) {
            char tok[64] = "", detail[256];
            cJSON* preview = cJSON_CreateObject();
            _snprintf(detail, sizeof(detail), "op=%s risk=high reason=%s", op, reason);
            HConfirmCreate(p->actor, actKey, argsHash, "high", detail, p->confirm_ttl_s, tok, (int)sizeof(tok));
            cJSON_AddStringToObject(preview, "op", op);
            cJSON_AddStringToObject(preview, "risk", "high");
            cJSON_AddStringToObject(preview, "reason", reason[0] ? reason : "高风险操作需要二次确认");
            cJSON_AddStringToObject(preview, "confirm_action", "host.act");
            cJSON_AddStringToObject(preview, "confirm_token", tok);
            cJSON_AddNumberToObject(preview, "expires_in", p->confirm_ttl_s);
            {
                cJSON* pa = cJSON_Duplicate(args, 1);
                if (pa && cJSON_IsObject(pa)) {
                    cJSON_DeleteItemFromObjectCaseSensitive(pa, "confirm");
                    cJSON_DeleteItemFromObjectCaseSensitive(pa, "evidence");
                    cJSON_AddItemToObject(preview, "args", pa);
                } else if (pa) cJSON_Delete(pa);
            }
            cJSON_AddItemToObject(envRes, "preview", preview);
            cJSON_ReplaceItemInObjectCaseSensitive(env, "need_confirm", cJSON_CreateTrue());
            cJSON_ReplaceItemInObjectCaseSensitive(env, "confirm_token", cJSON_CreateString(tok));
            HSetErr(env, "E_CONFIRM_REQUIRED", reason[0] ? reason : "高风险操作需要二次确认");
            return;
        }
    }
    {
        int evMode = HBool(args, "evidence", 0);
        cJSON* evv = cJSON_GetObjectItemCaseSensitive(args, "evidence");
        if (evv && cJSON_IsString(evv) && evv->valuestring && strcmp(evv->valuestring, "none") != 0) evMode = 1;
        HActRunOne(op, args, p, "", lvl == 2 ? 1 : 0, evMode, &result, &evidence, code, (int)sizeof(code),
                   msg, (int)sizeof(msg), &ok);
    }
    if (result) {
        cJSON_DeleteItemFromObjectCaseSensitive(env, "result");
        cJSON_AddItemToObject(env, "result", result);
    }
    if (evidence) {
        cJSON* vgoal = cJSON_GetObjectItemCaseSensitive(env, "evidence");
        cJSON* v = cJSON_GetObjectItemCaseSensitive(evidence, "verify");
        if (vgoal && v) cJSON_AddItemToObject(vgoal, "verify", cJSON_Duplicate(v, 1));
        if (vgoal) {
            cJSON* shots = cJSON_GetObjectItemCaseSensitive(evidence, "shots");
            if (shots) cJSON_AddItemToObject(vgoal, "shots", cJSON_Duplicate(shots, 1));
            if (cJSON_GetObjectItemCaseSensitive(evidence, "before")) cJSON_AddItemToObject(vgoal, "before", cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(evidence, "before"), 1));
            if (cJSON_GetObjectItemCaseSensitive(evidence, "after")) cJSON_AddItemToObject(vgoal, "after", cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(evidence, "after"), 1));
            if (cJSON_GetObjectItemCaseSensitive(evidence, "diff_percent")) cJSON_AddItemToObject(vgoal, "diff_percent", cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(evidence, "diff_percent"), 1));
            if (cJSON_GetObjectItemCaseSensitive(evidence, "step_verify")) cJSON_AddItemToObject(vgoal, "step_verify", cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(evidence, "step_verify"), 1));
        }
        cJSON_Delete(evidence);
    }
    if (ok) {
        cJSON* resObj = cJSON_GetObjectItemCaseSensitive(env, "result");
        cJSON* vf = cJSON_GetObjectItemCaseSensitive(env, "evidence");
        cJSON* vfo = vf ? cJSON_GetObjectItemCaseSensitive(vf, "verify") : NULL;
        char m2[300];
        _snprintf(m2, sizeof(m2), "%s%s%s", op, " 执行成功", (vfo && !HBool(vfo, "ok", 1)) ? "（验证未通过，详见 evidence.verify）" : "");
        HSetOk(env, m2);
        if (vfo && !HBool(vfo, "ok", 1)) cJSON_ReplaceItemInObjectCaseSensitive(env, "message", cJSON_CreateString(HStr(vfo, "detail")));
        (void)resObj;
    } else {
        HSetErr(env, code[0] ? code : "E_INTERNAL", msg[0] ? msg : "操作失败");
    }
}

/* ---------- 任务动作实现 ---------- */
static void HSetNeedConfirmEnv(cJSON* env, const char* tok, const char* msg) {
    HSetErr(env, "E_CONFIRM_REQUIRED", msg ? msg : "需要二次确认");
    cJSON_ReplaceItemInObjectCaseSensitive(env, "need_confirm", cJSON_CreateTrue());
    cJSON_ReplaceItemInObjectCaseSensitive(env, "confirm_token", cJSON_CreateString(tok ? tok : ""));
}

static cJSON* HPlanNormalizeUser(cJSON* stepsIn, const char* goal, const char* actor, const char* role,
                                 int* blockedOut, int* needsOut, char* warn, int wcap) {
    cJSON* norm = NULL;
    int blocked = 0, needs = 0, n;
    cJSON* plan;
    char ts[32];
    n = HNormalizeSteps(stepsIn, &norm, &blocked, &needs, warn, wcap);
    plan = cJSON_CreateObject();
    cJSON_AddStringToObject(plan, "goal", goal ? goal : "");
    cJSON_AddStringToObject(plan, "summary", "用户编辑/传入的执行计划");
    cJSON_AddStringToObject(plan, "planner", "user");
    cJSON_AddStringToObject(plan, "risk", blocked ? "blocked" : (needs ? "high" : "low"));
    cJSON_AddBoolToObject(plan, "needs_confirm", needs ? 1 : 0);
    {
        cJSON* w = cJSON_CreateArray();
        if (warn && warn[0]) cJSON_AddItemToArray(w, cJSON_CreateString(warn));
        cJSON_AddItemToObject(plan, "warnings", w);
    }
    cJSON_AddNumberToObject(plan, "step_count", n);
    cJSON_AddItemToObject(plan, "steps", norm ? norm : cJSON_CreateArray());
    NowStr(ts, (int)sizeof(ts));
    cJSON_AddStringToObject(plan, "created_at", ts);
    cJSON_AddStringToObject(plan, "actor", actor ? actor : "");
    cJSON_AddStringToObject(plan, "role", role ? role : "");
    if (blockedOut) *blockedOut = blocked;
    if (needsOut) *needsOut = needs;
    return plan;
}

static void HostTaskCreateAndRespond(cJSON* plan, const char* goal, cJSON* args, HostPerm* p, cJSON* env,
                                     int preApproved, int syncDefault) {
    cJSON* envRes = cJSON_GetObjectItemCaseSensitive(env, "result");
    cJSON* steps = cJSON_GetObjectItemCaseSensitive(plan, "steps");
    int n = cJSON_IsArray(steps) ? cJSON_GetArraySize(steps) : 0;
    int needs = HBool(plan, "needs_confirm", 0);
    int approved = preApproved;
    int sync = HBool(args, "sync", syncDefault);
    char idbuf[80];
    char* id;
    const char* statusIn;
    if (n <= 0) {
        HSetErr(env, "E_UNSUPPORTED", "未生成可执行步骤（请补充更明确的目标，或检查 use_llm 配置）");
        cJSON_AddItemToObject(envRes, "plan", cJSON_Duplicate(plan, 1));
        return;
    }
    /* 步数上限裁剪 */
    if (p->max_steps > 0 && n > p->max_steps) {
        while (cJSON_GetArraySize(steps) > p->max_steps) cJSON_DeleteItemFromArray(steps, cJSON_GetArraySize(steps) - 1);
        cJSON_ReplaceItemInObjectCaseSensitive(plan, "step_count", cJSON_CreateNumber(cJSON_GetArraySize(steps)));
    }
    if (!cJSON_GetObjectItemCaseSensitive(plan, "goal")) cJSON_AddStringToObject(plan, "goal", goal ? goal : "");
    statusIn = (!needs || approved) ? "queued" : "awaiting_confirm";
    {
        int ok = 0;
        id = HTaskCreateFromPlan(plan, goal ? goal : HStr(plan, "goal"), HStr(args, "title"),
                                 p->actor, p->role, p->eff, HStr(args, "case_id"), approved, statusIn, &ok);
        HCpy(idbuf, (int)sizeof(idbuf), id ? id : "");
    }
    if (!strcmp(statusIn, "queued")) {
        InterlockedExchange(&g_host_estop, 0);
        HostSchedulerEnsure();
    }
    if (sync && strcmp(statusIn, "awaiting_confirm") != 0) {
        HTaskWaitSync(idbuf, HInt(args, "timeout_ms", 60000));
    }
    {
        cJSON* detail = HTaskDetailJson(idbuf, sync ? 1 : 0);
        HTaskRow r;
        if (!detail) {
            HSetErr(env, "E_INTERNAL", "任务已创建但读取失败");
            return;
        }
        cJSON_Delete(cJSON_DetachItemFromObjectCaseSensitive(envRes, "result"));
        cJSON_AddItemToObject(envRes, "task_id", cJSON_CreateString(idbuf));
        cJSON_AddItemToObject(envRes, "plan", cJSON_Duplicate(plan, 1));
        cJSON_AddItemToObject(envRes, "detail", detail);
        HTaskLoadRow(idbuf, &r);
        if (r.found) {
            cJSON_AddStringToObject(envRes, "status", r.status);
            cJSON_AddBoolToObject(envRes, "needs_confirm", (!strcmp(r.status, "awaiting_confirm")) ? 1 : 0);
            if (!strcmp(r.status, "awaiting_confirm")) {
                HSetNeedConfirmEnv(env, "", "计划包含高风险步骤，需确认后执行（调用 host.task.confirm）");
                cJSON_AddBoolToObject(envRes, "awaiting_confirm", 1);
            } else if (!strcmp(r.status, "done")) {
                HSetOk(env, "任务执行完成");
            } else if (!strcmp(r.status, "failed")) {
                HSetErr(env, "E_STEP_FAILED", r.error[0] ? r.error : "任务执行失败");
            } else if (!strcmp(r.status, "canceled") || !strcmp(r.status, "rejected")) {
                HSetErr(env, "E_CANCELLED", r.error[0] ? r.error : "任务已取消");
            } else if (sync) {
                HSetErr(env, "E_TIMEOUT", "等待任务完成超时（任务仍在后台运行，可查询 host.task.status）");
            } else {
                HSetOk(env, "任务已入队");
            }
            HTaskRowFree(&r);
        } else {
            HSetOk(env, "任务已创建");
        }
    }
}

static void HostPlanAction(cJSON* args, HostPerm* p, cJSON* env) {
    const char* goal = HStr(args, "goal");
    cJSON* envRes = cJSON_GetObjectItemCaseSensitive(env, "result");
    cJSON* plan;
    if (!goal[0]) { HSetErr(env, "E_BAD_ARGS", "缺少 goal（自然语言目标）"); return; }
    plan = HPlanBuild(goal, HBool(args, "use_llm", 1), p->actor, p->role);
    cJSON_DeleteItemFromObjectCaseSensitive(envRes, "x");
    cJSON_Delete(cJSON_DetachItemFromObjectCaseSensitive(envRes, "plan"));
    cJSON_AddItemToObject(envRes, "plan", cJSON_Duplicate(plan, 1));
    /* 同时把 plan 字段平铺到 result 便于直接使用 */
    {
        cJSON* it = NULL;
        cJSON_ArrayForEach(it, plan) {
            if (cJSON_GetObjectItemCaseSensitive(envRes, it->string)) cJSON_Delete(cJSON_DetachItemFromObjectCaseSensitive(envRes, it->string));
            cJSON_AddItemToObject(envRes, it->string, cJSON_Duplicate(it, 1));
        }
    }
    {
        const char* risk = HStr(plan, "risk");
        cJSON_ReplaceItemInObjectCaseSensitive(env, "risk", cJSON_CreateString(risk[0] ? risk : "low"));
        if (!strcmp(risk, "blocked")) {
            HSetErr(env, "E_BLOCKED", "目标涉及高风险/破坏性操作，已被安全审查拒绝");
        } else if (cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(plan, "steps")) == 0) {
            HSetErr(env, "E_UNSUPPORTED", "本地规则未命中且无法由大模型生成计划（请给出更具体的目标）");
        } else {
            HSetOk(env, HBool(plan, "needs_confirm", 0) ? "规划完成（含高风险步骤，需确认后执行）" : "规划完成");
        }
    }
    cJSON_Delete(plan);
}

static void HostTaskRunAction(const char* actionName, cJSON* args, HostPerm* p, cJSON* env) {
    const char* goal = HStr(args, "goal");
    const char* taskIdIn = HStr(args, "task_id");
    cJSON* planArg = cJSON_GetObjectItemCaseSensitive(args, "plan");
    cJSON* stepsArg = cJSON_GetObjectItemCaseSensitive(args, "steps");
    cJSON* envRes = cJSON_GetObjectItemCaseSensitive(env, "result");
    int confirmTrue = HBool(args, "confirm", 0);
    int canConfirmTrue = (confirmTrue && p->admin && !strcmp(p->eff, "full"));
    (void)actionName;
    if (p->viewer || !strcmp(p->eff, "readonly")) {
        HSetErr(env, "E_READONLY", "只读权限/模式下不允许创建或执行宿主操控任务");
        return;
    }
    if (taskIdIn[0]) {
        HTaskRow r;
        if (!HTaskLoadRow(taskIdIn, &r)) { HSetErr(env, "E_NOT_FOUND", "任务不存在"); return; }
        if (!strcmp(r.status, "planned") || !strcmp(r.status, "awaiting_confirm")) {
            int needs = 0;
            cJSON* pj = r.plan_json ? cJSON_Parse(r.plan_json) : NULL;
            if (pj) { needs = HBool(pj, "needs_confirm", 0); cJSON_Delete(pj); }
            if (needs && !r.approved) {
                if (canConfirmTrue) {
                    DbRun("UPDATE host_tasks SET approved=1, status='queued', error='', finished_at='' WHERE id=?",
                          (const char*[]){ r.id }, 1);
                } else {
                    DbRun("UPDATE host_tasks SET status='awaiting_confirm' WHERE id=?", (const char*[]){ r.id }, 1);
                    cJSON* d = HTaskDetailJson(r.id, 0);
                    cJSON_AddStringToObject(envRes, "task_id", r.id);
                    cJSON_AddStringToObject(envRes, "status", "awaiting_confirm");
                    cJSON_AddBoolToObject(envRes, "needs_confirm", 1);
                    if (d) cJSON_AddItemToObject(envRes, "detail", d);
                    HSetNeedConfirmEnv(env, "", "任务含高风险步骤，需先通过 host.task.confirm 确认");
                    HTaskRowFree(&r);
                    return;
                }
            } else if (!needs) {
                DbRun("UPDATE host_tasks SET status='queued', error='', finished_at='' WHERE id=?", (const char*[]){ r.id }, 1);
            } else if (r.approved) {
                DbRun("UPDATE host_tasks SET status='queued', error='', finished_at='' WHERE id=?", (const char*[]){ r.id }, 1);
            }
            InterlockedExchange(&g_host_estop, 0);
            HostSchedulerEnsure();
            if (HBool(args, "sync", 0)) HTaskWaitSync(r.id, HInt(args, "timeout_ms", 60000));
            {
                cJSON* d = HTaskDetailJson(r.id, HBool(args, "sync", 0) ? 1 : 0);
                HTaskRow r2;
                cJSON_AddStringToObject(envRes, "task_id", r.id);
                if (d) cJSON_AddItemToObject(envRes, "detail", d);
                if (HTaskLoadRow(r.id, &r2)) {
                    cJSON_AddStringToObject(envRes, "status", r2.status);
                    cJSON_AddBoolToObject(envRes, "needs_confirm", !strcmp(r2.status, "awaiting_confirm") ? 1 : 0);
                    if (!strcmp(r2.status, "done")) HSetOk(env, "任务执行完成");
                    else if (!strcmp(r2.status, "failed")) HSetErr(env, "E_STEP_FAILED", r2.error[0] ? r2.error : "任务执行失败");
                    else if (!strcmp(r2.status, "canceled") || !strcmp(r2.status, "rejected")) HSetErr(env, "E_CANCELLED", r2.error[0] ? r2.error : "任务已取消");
                    else HSetOk(env, !strcmp(r2.status, "queued") || !strcmp(r2.status, "running") ? "任务已入队执行" : "任务状态已更新");
                    HTaskRowFree(&r2);
                } else HSetOk(env, "任务已入队");
            }
            HTaskRowFree(&r);
            return;
        }
        if (!strcmp(r.status, "queued") || !strcmp(r.status, "running") || !strcmp(r.status, "paused")) {
            cJSON* d = HTaskDetailJson(r.id, 0);
            cJSON_AddStringToObject(envRes, "task_id", r.id);
            cJSON_AddStringToObject(envRes, "status", r.status);
            if (d) cJSON_AddItemToObject(envRes, "detail", d);
            HSetOk(env, "任务已在执行队列中");
            HTaskRowFree(&r);
            return;
        }
        /* 已结束任务：提示 rerun */
        {
            cJSON* d = HTaskDetailJson(r.id, 0);
            cJSON_AddStringToObject(envRes, "task_id", r.id);
            cJSON_AddStringToObject(envRes, "status", r.status);
            if (d) cJSON_AddItemToObject(envRes, "detail", d);
            HSetErr(env, "E_BUSY", "任务已结束，如需再次执行请使用 host.task.rerun");
            HTaskRowFree(&r);
            return;
        }
    }
    if (stepsArg || planArg) {
        cJSON* sin = NULL;
        const char* g = goal[0] ? goal : (planArg ? HStr(planArg, "goal") : "");
        int blocked = 0, needs = 0;
        char warn[600] = "";
        cJSON* plan;
        if (stepsArg && cJSON_IsArray(stepsArg)) sin = stepsArg;
        else if (planArg && cJSON_IsObject(planArg)) {
            sin = cJSON_GetObjectItemCaseSensitive(planArg, "steps");
            if (planArg && HStr(planArg, "goal")[0] && !goal[0]) g = HStr(planArg, "goal");
        } else if (planArg && cJSON_IsArray(planArg)) sin = planArg;
        if (!sin || !cJSON_IsArray(sin) || cJSON_GetArraySize(sin) == 0) {
            HSetErr(env, "E_BAD_ARGS", "plan/steps 为空或格式非法");
            return;
        }
        plan = HPlanNormalizeUser(sin, g, p->actor, p->role, &blocked, &needs, warn, (int)sizeof(warn));
        if (blocked) {
            HSetErr(env, "E_BLOCKED", warn[0] ? warn : "计划包含被安全策略拒绝的步骤");
            cJSON_AddItemToObject(envRes, "plan", cJSON_Duplicate(plan, 1));
            cJSON_Delete(plan);
            return;
        }
        cJSON_ReplaceItemInObjectCaseSensitive(env, "risk", cJSON_CreateString(HStr(plan, "risk")));
        HostTaskCreateAndRespond(plan, g, args, p, env, canConfirmTrue, 0);
        cJSON_Delete(plan);
        return;
    }
    if (!goal[0]) { HSetErr(env, "E_BAD_ARGS", "缺少 goal / plan / task_id 之一"); return; }
    {
        cJSON* plan = HPlanBuild(goal, HBool(args, "use_llm", 1), p->actor, p->role);
        const char* risk = HStr(plan, "risk");
        cJSON_ReplaceItemInObjectCaseSensitive(env, "risk", cJSON_CreateString(risk[0] ? risk : "low"));
        if (!strcmp(risk, "blocked")) {
            cJSON* warns = cJSON_GetObjectItemCaseSensitive(plan, "warnings");
            char m[512] = "目标涉及高风险/破坏性操作，已被安全审查拒绝";
            if (warns && cJSON_IsArray(warns) && cJSON_GetArraySize(warns) > 0) HCpy(m, (int)sizeof(m), HStr(cJSON_GetArrayItem(warns, 0), ""));
            HSetErr(env, "E_BLOCKED", m);
            cJSON_AddItemToObject(envRes, "plan", cJSON_Duplicate(plan, 1));
            cJSON_Delete(plan);
            return;
        }
        if (cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(plan, "steps")) == 0) {
            cJSON_AddItemToObject(envRes, "plan", cJSON_Duplicate(plan, 1));
            HSetErr(env, "E_UNSUPPORTED", "未能将目标转换为可执行步骤（本地规则未命中且大模型不可用）");
            cJSON_Delete(plan);
            return;
        }
        HostTaskCreateAndRespond(plan, goal, args, p, env, canConfirmTrue, 0);
        cJSON_Delete(plan);
    }
}

static void HostTaskOps(const char* name, cJSON* args, HostPerm* p, cJSON* env) {
    cJSON* envRes = cJSON_GetObjectItemCaseSensitive(env, "result");
    const char* taskId = HStr(args, "task_id");
    const char* sub = name + 5; /* task.xxx 去掉 host. */
    if (!strncmp(sub, "task.", 5)) sub += 5;
    if (!strcmp(sub, "list")) {
        int limit = HInt(args, "limit", 30);
        const char* fst = HStr(args, "status");
        const char* factor = HStr(args, "actor");
        char limS[16];
        cJSON* arr = cJSON_CreateArray();
        sqlite3_stmt* st = NULL;
        if (limit < 1) limit = 1;
        if (limit > 200) limit = 200;
        _snprintf(limS, sizeof(limS), "%d", limit);
        DbLock();
        if (S.prepare_v2(g_db,
            "SELECT id,COALESCE(goal,''),COALESCE(title,''),COALESCE(status,''),COALESCE(risk,'low'),"
            "COALESCE(actor,''),COALESCE(role,''),COALESCE(planner,''),COALESCE(steps_total,0),COALESCE(steps_done,0),"
            "COALESCE(approved,0),COALESCE(created_at,''),COALESCE(finished_at,''),COALESCE(duration_ms,0),COALESCE(error,'') "
            "FROM host_tasks WHERE (?='' OR status=?) AND (?='' OR actor=?) "
            "ORDER BY created_at DESC, rowid DESC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, fst, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, fst, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 3, factor, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 4, factor, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 5, limS, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                cJSON_AddStringToObject(o, "id", HColTxt(st, 0));
                cJSON_AddStringToObject(o, "goal", HColTxt(st, 1));
                cJSON_AddStringToObject(o, "title", HColTxt(st, 2));
                cJSON_AddStringToObject(o, "status", HColTxt(st, 3));
                cJSON_AddStringToObject(o, "risk", HColTxt(st, 4));
                cJSON_AddStringToObject(o, "actor", HColTxt(st, 5));
                cJSON_AddStringToObject(o, "role", HColTxt(st, 6));
                cJSON_AddStringToObject(o, "planner", HColTxt(st, 7));
                cJSON_AddNumberToObject(o, "steps_total", S.column_int(st, 8));
                cJSON_AddNumberToObject(o, "steps_done", S.column_int(st, 9));
                cJSON_AddBoolToObject(o, "approved", S.column_int(st, 10) ? 1 : 0);
                cJSON_AddStringToObject(o, "created_at", HColTxt(st, 11));
                cJSON_AddStringToObject(o, "finished_at", HColTxt(st, 12));
                cJSON_AddNumberToObject(o, "duration_ms", (double)S.column_int64(st, 13));
                cJSON_AddStringToObject(o, "error", HColTxt(st, 14));
                cJSON_AddItemToArray(arr, o);
            }
            S.finalize(st);
        }
        DbUnlock();
        cJSON_AddItemToObject(envRes, "tasks", arr);
        cJSON_AddNumberToObject(envRes, "count", cJSON_GetArraySize(arr));
        HSetOk(env, "任务列表");
        return;
    }
    if (!taskId[0]) { HSetErr(env, "E_BAD_ARGS", "缺少 task_id"); return; }
    if (!strcmp(sub, "status") || !strcmp(sub, "get") || !strcmp(sub, "replay") || !strcmp(sub, "export")) {
        int detail = strcmp(sub, "status") != 0;
        cJSON* d = HTaskDetailJson(taskId, detail);
        if (!d) { HSetErr(env, "E_NOT_FOUND", "任务不存在"); return; }
        cJSON_AddBoolToObject(envRes, "replay", !strcmp(sub, "replay") ? 1 : 0);
        cJSON_AddBoolToObject(envRes, "exported", !strcmp(sub, "export") ? 1 : 0);
        {
            cJSON* items[3] = { cJSON_DetachItemFromObjectCaseSensitive(d, "task"), cJSON_DetachItemFromObjectCaseSensitive(d, "steps"), NULL };
            cJSON_AddItemToObject(envRes, "task", items[0] ? items[0] : cJSON_CreateObject());
            cJSON_AddItemToObject(envRes, "steps", items[1] ? items[1] : cJSON_CreateArray());
            cJSON_AddStringToObject(envRes, "task_id", taskId);
            if (items[0]) cJSON_AddStringToObject(envRes, "status", HStr(items[0], "status"));
        }
        cJSON_Delete(d);
        if (!strcmp(sub, "replay")) HSetOk(env, "已返回任务记录（重放仅展示记录，不执行）");
        else HSetOk(env, "任务详情");
        return;
    }
    if (!strcmp(sub, "confirm") || !strcmp(sub, "approve")) {
        HTaskRow r;
        int approve = HBool(args, "approve", 1);
        if (p->viewer || !strcmp(p->eff, "readonly")) { HSetErr(env, "E_READONLY", "只读权限不允许确认/拒绝任务"); return; }
        if (!HTaskLoadRow(taskId, &r)) { HSetErr(env, "E_NOT_FOUND", "任务不存在"); return; }
        if (approve) {
            if (strcmp(r.status, "awaiting_confirm") != 0 && strcmp(r.status, "planned") != 0) {
                HSetErr(env, "E_BUSY", "任务当前状态无需确认（或已结束）");
                HTaskRowFree(&r);
                return;
            }
            DbRun("UPDATE host_tasks SET approved=1, status='queued', error='', finished_at='' WHERE id=?", (const char*[]){ r.id }, 1);
            DbRun("UPDATE host_task_steps SET status='pending' WHERE task_id=? AND status='awaiting_confirm'", (const char*[]){ r.id }, 1);
            InterlockedExchange(&g_host_estop, 0);
            HostSchedulerEnsure();
            cJSON_AddStringToObject(envRes, "task_id", r.id);
            cJSON_AddStringToObject(envRes, "status", "queued");
            cJSON_AddBoolToObject(envRes, "approved", 1);
            if (HBool(args, "sync", 0)) {
                HTaskWaitSync(r.id, HInt(args, "timeout_ms", 60000));
                {
                    HTaskRow r2;
                    if (HTaskLoadRow(r.id, &r2)) {
                        cJSON_ReplaceItemInObjectCaseSensitive(envRes, "status", cJSON_CreateString(r2.status));
                        if (!strcmp(r2.status, "done")) HSetOk(env, "任务已确认并执行完成");
                        else if (!strcmp(r2.status, "failed")) HSetErr(env, "E_STEP_FAILED", r2.error[0] ? r2.error : "任务执行失败");
                        else if (!strcmp(r2.status, "canceled")) HSetErr(env, "E_CANCELLED", "任务已取消");
                        else HSetOk(env, "任务已确认并继续执行");
                        HTaskRowFree(&r2);
                    } else HSetOk(env, "任务已确认");
                }
            } else {
                HSetOk(env, "已确认，任务重新入队执行");
            }
            HostAuditInsert(p->actor, p->role, "TASK_CONFIRM", "task", r.id, r.risk, r.goal, "approve=1", 1, "OK", 0);
            HTaskRowFree(&r);
            return;
        } else {
            char ts[32];
            NowStr(ts, (int)sizeof(ts));
            DbRun("UPDATE host_tasks SET approved=0, status='rejected', error='用户拒绝确认', finished_at=? WHERE id=?",
                  (const char*[]){ ts, r.id }, 2);
            cJSON_AddStringToObject(envRes, "task_id", r.id);
            cJSON_AddStringToObject(envRes, "status", "rejected");
            cJSON_AddBoolToObject(envRes, "approved", 0);
            HSetOk(env, "已拒绝该任务的高风险步骤");
            HostAuditInsert(p->actor, p->role, "TASK_CONFIRM", "task", r.id, r.risk, r.goal, "approve=0", 1, "OK", 0);
            HTaskRowFree(&r);
            return;
        }
    }
    if (!strcmp(sub, "cancel")) {
        HTaskRow r;
        char ts[32];
        if (p->viewer || !strcmp(p->eff, "readonly")) { HSetErr(env, "E_READONLY", "只读权限不允许取消任务"); return; }
        if (!HTaskLoadRow(taskId, &r)) { HSetErr(env, "E_NOT_FOUND", "任务不存在"); return; }
        if (!HTaskIsActiveStatus(r.status) && strcmp(r.status, "awaiting_confirm") != 0 && strcmp(r.status, "planned") != 0) {
            cJSON_AddStringToObject(envRes, "task_id", r.id);
            cJSON_AddStringToObject(envRes, "status", r.status);
            HSetErr(env, "E_BUSY", "任务不在可取消状态");
            HTaskRowFree(&r);
            return;
        }
        NowStr(ts, (int)sizeof(ts));
        DbRun("UPDATE host_tasks SET status='canceled', error='用户取消', finished_at=? WHERE id=?",
              (const char*[]){ ts, r.id }, 2);
        cJSON_AddStringToObject(envRes, "task_id", r.id);
        cJSON_AddStringToObject(envRes, "status", "canceled");
        HSetOk(env, "任务已取消");
        HTaskRowFree(&r);
        return;
    }
    if (!strcmp(sub, "pause") || !strcmp(sub, "resume")) {
        HTaskRow r;
        int pause = !strcmp(sub, "pause");
        if (p->viewer || !strcmp(p->eff, "readonly")) { HSetErr(env, "E_READONLY", "只读权限不允许暂停/恢复任务"); return; }
        if (!HTaskLoadRow(taskId, &r)) { HSetErr(env, "E_NOT_FOUND", "任务不存在"); return; }
        if (pause) {
            if (strcmp(r.status, "queued") != 0 && strcmp(r.status, "running") != 0) { HSetErr(env, "E_BUSY", "仅运行/排队中的任务可暂停"); HTaskRowFree(&r); return; }
            DbRun("UPDATE host_tasks SET status='paused' WHERE id=?", (const char*[]){ r.id }, 1);
            cJSON_AddStringToObject(envRes, "status", "paused");
            HSetOk(env, "任务已暂停");
        } else {
            const char* ns;
            if (strcmp(r.status, "paused") != 0) { HSetErr(env, "E_BUSY", "仅已暂停任务可恢复"); HTaskRowFree(&r); return; }
            ns = r.started_at[0] ? "running" : "queued";
            DbRun("UPDATE host_tasks SET status=? WHERE id=?", (const char*[]){ ns, r.id }, 2);
            cJSON_AddStringToObject(envRes, "status", ns);
            HSetOk(env, "任务已恢复");
            HostSchedulerEnsure();
        }
        cJSON_AddStringToObject(envRes, "task_id", r.id);
        HTaskRowFree(&r);
        return;
    }
    if (!strcmp(sub, "retry")) {
        HTaskRow r;
        int stepIdx = HInt(args, "step_idx", 0);
        if (p->viewer || !strcmp(p->eff, "readonly")) { HSetErr(env, "E_READONLY", "只读权限不允许重试任务"); return; }
        if (!HTaskLoadRow(taskId, &r)) { HSetErr(env, "E_NOT_FOUND", "任务不存在"); return; }
        if (strcmp(r.status, "failed") != 0 && strcmp(r.status, "canceled") != 0 && strcmp(r.status, "rejected") != 0) {
            HSetErr(env, "E_BUSY", "仅失败/取消/拒绝的任务可重试");
            HTaskRowFree(&r);
            return;
        }
        if (stepIdx > 0) {
            char ib[16];
            _snprintf(ib, sizeof(ib), "%d", stepIdx);
            DbRun("UPDATE host_task_steps SET status='pending', error='', result_json='', evidence_json='' WHERE task_id=? AND idx=?",
                  (const char*[]){ r.id, ib }, 2);
            /* 同时把其后失败步骤恢复为 pending */
            DbRun("UPDATE host_task_steps SET status='pending', error='' WHERE task_id=? AND idx>? AND status='failed'",
                  (const char*[]){ r.id, ib }, 2);
        } else {
            DbRun("UPDATE host_task_steps SET status='pending', error='', result_json='', evidence_json='' WHERE task_id=? AND status IN ('failed','awaiting_confirm')",
                  (const char*[]){ r.id }, 1);
        }
        DbRun("UPDATE host_tasks SET status='queued', error='', finished_at='' WHERE id=?", (const char*[]){ r.id }, 1);
        InterlockedExchange(&g_host_estop, 0);
        HostSchedulerEnsure();
        if (HBool(args, "sync", 0)) HTaskWaitSync(r.id, HInt(args, "timeout_ms", 60000));
        {
            cJSON* d = HTaskDetailJson(r.id, HBool(args, "sync", 0) ? 1 : 0);
            HTaskRow r2;
            cJSON_AddStringToObject(envRes, "task_id", r.id);
            if (d) cJSON_AddItemToObject(envRes, "detail", d);
            if (HTaskLoadRow(r.id, &r2)) {
                cJSON_AddStringToObject(envRes, "status", r2.status);
                if (!strcmp(r2.status, "done")) HSetOk(env, "任务重试完成");
                else if (!strcmp(r2.status, "failed")) HSetErr(env, "E_STEP_FAILED", r2.error[0] ? r2.error : "任务重试失败");
                else HSetOk(env, "任务已重新入队重试");
                HTaskRowFree(&r2);
            } else HSetOk(env, "任务已重新入队重试");
        }
        HTaskRowFree(&r);
        return;
    }
    if (!strcmp(sub, "update")) {
        HTaskRow r;
        cJSON* stepsIn = cJSON_GetObjectItemCaseSensitive(args, "steps");
        cJSON* planIn = cJSON_GetObjectItemCaseSensitive(args, "plan");
        const char* goalIn = HStr(args, "goal");
        if (p->viewer || !strcmp(p->eff, "readonly")) { HSetErr(env, "E_READONLY", "只读权限不允许编辑任务"); return; }
        if (!HTaskLoadRow(taskId, &r)) { HSetErr(env, "E_NOT_FOUND", "任务不存在"); return; }
        if (HTaskIsActiveStatus(r.status) || !strcmp(r.status, "done")) { HSetErr(env, "E_BUSY", "运行中或已完成的任务不可编辑"); HTaskRowFree(&r); return; }
        if (!stepsIn && planIn && cJSON_IsObject(planIn)) stepsIn = cJSON_GetObjectItemCaseSensitive(planIn, "steps");
        if (!stepsIn && planIn && cJSON_IsArray(planIn)) stepsIn = planIn;
        if (stepsIn && cJSON_IsArray(stepsIn)) {
            int blocked = 0, needs = 0;
            char warn[600] = "";
            cJSON* np = HPlanNormalizeUser(stepsIn, goalIn[0] ? goalIn : r.goal, p->actor, p->role, &blocked, &needs, warn, (int)sizeof(warn));
            cJSON* ns = cJSON_GetObjectItemCaseSensitive(np, "steps");
            if (blocked) {
                HSetErr(env, "E_BLOCKED", warn[0] ? warn : "编辑后的计划包含被安全策略拒绝的步骤");
                cJSON_Delete(np);
                HTaskRowFree(&r);
                return;
            }
            if (p->max_steps > 0) while (cJSON_GetArraySize(ns) > p->max_steps) cJSON_DeleteItemFromArray(ns, cJSON_GetArraySize(ns) - 1);
            cJSON_ReplaceItemInObjectCaseSensitive(np, "step_count", cJSON_CreateNumber(cJSON_GetArraySize(ns)));
            {
                char* pj = HPrintKeep(np);
                char nS[16];
                _snprintf(nS, sizeof(nS), "%d", cJSON_GetArraySize(ns));
                DbRun("UPDATE host_tasks SET plan_json=?, risk=?, steps_total=?, steps_done=0, approved=0, status='planned', error='', started_at='', finished_at='' WHERE id=?",
                      (const char*[]){ pj ? pj : "{}", HStr(np, "risk"), nS, r.id }, 4);
                if (pj) free(pj);
                HTaskInsertSteps(r.id, ns);
            }
            cJSON_Delete(np);
            cJSON_AddStringToObject(envRes, "task_id", r.id);
            cJSON_AddStringToObject(envRes, "status", "planned");
            HSetOk(env, "任务计划已更新，可调用 host.run/task.confirm 执行");
        } else if (goalIn[0]) {
            DbRun("UPDATE host_tasks SET goal=?, status='planned', approved=0 WHERE id=?", (const char*[]){ goalIn, r.id }, 2);
            cJSON_AddStringToObject(envRes, "task_id", r.id);
            cJSON_AddStringToObject(envRes, "status", "planned");
            HSetOk(env, "任务目标已更新");
        } else {
            HSetErr(env, "E_BAD_ARGS", "缺少 steps/plan/goal");
        }
        HTaskRowFree(&r);
        return;
    }
    if (!strcmp(sub, "delete")) {
        HTaskRow r;
        if (p->viewer || !strcmp(p->eff, "readonly")) { HSetErr(env, "E_READONLY", "只读权限不允许删除任务"); return; }
        if (!HTaskLoadRow(taskId, &r)) { HSetErr(env, "E_NOT_FOUND", "任务不存在"); return; }
        if (HTaskIsActiveStatus(r.status)) { HSetErr(env, "E_BUSY", "运行中的任务请先取消/急停后再删除"); HTaskRowFree(&r); return; }
        DbRun("DELETE FROM host_task_steps WHERE task_id=?", (const char*[]){ r.id }, 1);
        DbRun("DELETE FROM host_tasks WHERE id=?", (const char*[]){ r.id }, 1);
        cJSON_AddStringToObject(envRes, "task_id", r.id);
        cJSON_AddBoolToObject(envRes, "deleted", 1);
        HSetOk(env, "任务已删除");
        HTaskRowFree(&r);
        return;
    }
    if (!strcmp(sub, "rerun")) {
        HTaskRow r;
        cJSON* plan;
        cJSON* planDup;
        char* id;
        int ok = 0;
        int sync = HBool(args, "sync", 0);
        if (p->viewer || !strcmp(p->eff, "readonly")) { HSetErr(env, "E_READONLY", "只读权限不允许重新执行任务"); return; }
        if (!HTaskLoadRow(taskId, &r)) { HSetErr(env, "E_NOT_FOUND", "任务不存在"); return; }
        plan = cJSON_Parse(r.plan_json ? r.plan_json : "{}");
        if (!plan || !cJSON_IsObject(plan)) { if (plan) cJSON_Delete(plan); HSetErr(env, "E_NOT_FOUND", "原任务无有效计划"); HTaskRowFree(&r); return; }
        planDup = cJSON_Duplicate(plan, 1);
        plan = planDup;
        cJSON_DeleteItemFromObjectCaseSensitive(plan, "steps"); /* steps 从 host_task_steps 重建 */
        {
            cJSON* stepsArr = HTaskStepsJson(r.id, 1);
            cJSON* out = cJSON_CreateArray();
            int i, n = cJSON_GetArraySize(stepsArr);
            for (i = 0; i < n; i++) {
                cJSON* st = cJSON_GetArrayItem(stepsArr, i);
                cJSON* argsJ = cJSON_GetObjectItemCaseSensitive(st, "args");
                cJSON* ns = cJSON_CreateObject();
                cJSON* vf = cJSON_GetObjectItemCaseSensitive(st, "verify");
                cJSON_AddNumberToObject(ns, "idx", i + 1);
                cJSON_AddStringToObject(ns, "title", HStr(st, "title"));
                cJSON_AddStringToObject(ns, "tool", HStr(st, "tool")[0] ? HStr(st, "tool") : "host.act");
                cJSON_AddStringToObject(ns, "op", HStr(st, "op"));
                cJSON_AddItemToObject(ns, "args", argsJ ? cJSON_Duplicate(argsJ, 1) : cJSON_CreateObject());
                cJSON_AddStringToObject(ns, "risk", HStr(st, "risk"));
                cJSON_AddStringToObject(ns, "confirm", HStr(st, "confirm"));
                cJSON_AddBoolToObject(ns, "blocked", 0);
                cJSON_AddItemToObject(ns, "verify", vf ? cJSON_Duplicate(vf, 1) : cJSON_CreateObject());
                cJSON_AddStringToObject(ns, "status", HBool(st, "status", 0) ? "pending" : "pending");
                cJSON_AddItemToArray(out, ns);
            }
            cJSON_Delete(stepsArr);
            cJSON_AddItemToObject(plan, "steps", out);
        }
        {
            int blocked = 0, needs = 0;
            char warn[600] = "";
            cJSON* norm = NULL;
            cJSON* pjSteps = cJSON_GetObjectItemCaseSensitive(plan, "steps");
            int nn = HNormalizeSteps(pjSteps, &norm, &blocked, &needs, warn, (int)sizeof(warn));
            if (blocked) {
                HSetErr(env, "E_BLOCKED", warn[0] ? warn : "原计划包含被拒绝步骤");
                if (norm) cJSON_Delete(norm);
                cJSON_Delete(plan);
                HTaskRowFree(&r);
                return;
            }
            cJSON_ReplaceItemInObjectCaseSensitive(plan, "steps", norm ? norm : cJSON_CreateArray());
            cJSON_ReplaceItemInObjectCaseSensitive(plan, "needs_confirm", cJSON_CreateBool(needs ? 1 : 0));
            cJSON_ReplaceItemInObjectCaseSensitive(plan, "risk", cJSON_CreateString(needs ? "high" : "low"));
            cJSON_ReplaceItemInObjectCaseSensitive(plan, "step_count", cJSON_CreateNumber(nn));
        }
        {
            const char* statusIn = HBool(plan, "needs_confirm", 0) ? "awaiting_confirm" : "queued";
            id = HTaskCreateFromPlan(plan, r.goal, r.title, p->actor, p->role, p->eff, r.case_id, 0, statusIn, &ok);
            if (!strcmp(statusIn, "queued")) {
                InterlockedExchange(&g_host_estop, 0);
                HostSchedulerEnsure();
                if (sync) HTaskWaitSync(id, HInt(args, "timeout_ms", 60000));
            }
            cJSON_AddStringToObject(envRes, "task_id", id);
            cJSON_AddStringToObject(envRes, "source_task_id", r.id);
            cJSON_AddStringToObject(envRes, "status", statusIn);
            cJSON_AddBoolToObject(envRes, "needs_confirm", !strcmp(statusIn, "awaiting_confirm") ? 1 : 0);
            {
                cJSON* d = HTaskDetailJson(id, sync ? 1 : 0);
                if (d) cJSON_AddItemToObject(envRes, "detail", d);
            }
            {
                HTaskRow r2;
                if (HTaskLoadRow(id, &r2)) {
                    cJSON_ReplaceItemInObjectCaseSensitive(envRes, "status", cJSON_CreateString(r2.status));
                    if (!strcmp(r2.status, "done")) HSetOk(env, "重跑完成");
                    else if (!strcmp(r2.status, "failed")) HSetErr(env, "E_STEP_FAILED", r2.error[0] ? r2.error : "重跑失败");
                    else if (!strcmp(r2.status, "awaiting_confirm")) HSetNeedConfirmEnv(env, "", "重跑计划含高风险步骤，需确认");
                    else HSetOk(env, "已创建重跑任务");
                    HTaskRowFree(&r2);
                } else HSetOk(env, "已创建重跑任务");
            }
        }
        cJSON_Delete(plan);
        HTaskRowFree(&r);
        return;
    }
    HSetErr(env, "E_UNKNOWN_ACTION", "未知 host.task 动作");
}

static void HostEstopAction(cJSON* args, HostPerm* p, cJSON* env) {
    char ts[32];
    int count;
    const char* taskId = HStr(args, "task_id");
    NowStr(ts, (int)sizeof(ts));
    if (p->viewer || !strcmp(p->eff, "readonly")) { HSetErr(env, "E_READONLY", "只读权限不允许急停/取消"); return; }
    if (taskId[0]) {
        count = DbInt("SELECT COUNT(*) FROM host_tasks WHERE id=? AND status IN ('queued','running','paused','awaiting_confirm','planned')",
                      (const char*[]){ taskId }, 1);
        DbRun("UPDATE host_tasks SET status='canceled', error='急停/取消', finished_at=? WHERE id=? AND status IN ('queued','running','paused','awaiting_confirm','planned')",
              (const char*[]){ ts, taskId }, 2);
    } else {
        count = DbInt("SELECT COUNT(*) FROM host_tasks WHERE status IN ('queued','running','paused','awaiting_confirm')", NULL, 0);
        DbRun("UPDATE host_tasks SET status='canceled', error='急停', finished_at=? WHERE status IN ('queued','running','paused','awaiting_confirm')",
              (const char*[]){ ts }, 1);
        InterlockedExchange(&g_host_estop, 1);
    }
    {
        cJSON* envRes = cJSON_GetObjectItemCaseSensitive(env, "result");
        cJSON_AddNumberToObject(envRes, "cancelled", count);
        cJSON_AddBoolToObject(envRes, "estop", 1);
    }
    HSetOk(env, count > 0 ? "急停已生效：运行/排队任务已取消" : "当前没有运行中的任务");
}

/* ---------- host.config ---------- */
static void HostConfigAction(cJSON* args, HostPerm* p, cJSON* env) {
    cJSON* envRes = cJSON_GetObjectItemCaseSensitive(env, "result");
    const char* act = HStr(args, "action");
    cJSON* cfg;
    if (!act[0]) act = "get";
    if (!strcmp(act, "set") || !strcmp(act, "reset") || !strcmp(act, "save")) {
        if (!p->admin) { HSetErr(env, "E_PERMISSION_DENIED", "仅管理员可修改宿主操控配置"); return; }
        if (!strcmp(act, "reset")) {
            AiSetSetting("host_config", H_DEFAULT_CFG);
        } else {
            cJSON* src = cJSON_GetObjectItemCaseSensitive(args, "config");
            if (!src || !cJSON_IsObject(src)) src = args;
            cfg = HConfigLoad();
            if (!strcmp(HStr(src, "mode"), "") && cJSON_GetObjectItemCaseSensitive(src, "config") == NULL) {
                /* 无字段则不动 */
            }
            {
                static const char* keys[] = { "mode", "allow_shell", "confirm_ttl_s", "max_steps", "step_timeout_ms",
                                              "task_timeout_ms", "sense_min_interval_ms", "clipboard_redact", "vision_enabled",
                                              "watch_enabled", "whitelist_dirs", NULL };
                int i;
                for (i = 0; keys[i]; i++) {
                    cJSON* v = cJSON_GetObjectItemCaseSensitive(src, keys[i]);
                    if (!v) continue;
                    if (!strcmp(keys[i], "mode")) {
                        char m[16];
                        const char* ms = cJSON_IsString(v) ? v->valuestring : "";
                        HModeNorm(ms, m, (int)sizeof(m));
                        if (strcmp(ms, "readonly") && strcmp(ms, "standard") && strcmp(ms, "full") &&
                            strcmp(ms, "只读") && strcmp(ms, "完全")) {
                            HSetErr(env, "E_BAD_ARGS", "mode 仅支持 readonly/standard/full");
                            cJSON_Delete(cfg);
                            return;
                        }
                        cJSON_ReplaceItemInObjectCaseSensitive(cfg, "mode", cJSON_CreateString(m));
                    } else if (!strcmp(keys[i], "whitelist_dirs")) {
                        if (cJSON_IsArray(v)) {
                            cJSON* arr = cJSON_CreateArray();
                            cJSON* it;
                            cJSON_ArrayForEach(it, v) {
                                if (cJSON_IsString(it) && it->valuestring && it->valuestring[0]) {
                                    wchar_t* ww = HU8W(it->valuestring);
                                    if (ww && wcslen(ww) > 2 && wcschr(ww, L':')) cJSON_AddItemToArray(arr, cJSON_CreateString(it->valuestring));
                                    free(ww);
                                }
                            }
                            cJSON_ReplaceItemInObjectCaseSensitive(cfg, "whitelist_dirs", arr);
                        }
                    } else {
                        cJSON_ReplaceItemInObjectCaseSensitive(cfg, keys[i], cJSON_Duplicate(v, 1));
                    }
                }
            }
            {
                cJSON* tmp = cJSON_CreateObject();
                HConfigFillDefaults(tmp);
                /* 数值边界校验 */
                if (HInt(cfg, "confirm_ttl_s", 120) < 10 || HInt(cfg, "confirm_ttl_s", 120) > 3600) cJSON_ReplaceItemInObjectCaseSensitive(cfg, "confirm_ttl_s", cJSON_CreateNumber(120));
                if (HInt(cfg, "max_steps", 8) < 1 || HInt(cfg, "max_steps", 8) > 20) cJSON_ReplaceItemInObjectCaseSensitive(cfg, "max_steps", cJSON_CreateNumber(8));
                if (HInt(cfg, "step_timeout_ms", 15000) < 500 || HInt(cfg, "step_timeout_ms", 15000) > 180000) cJSON_ReplaceItemInObjectCaseSensitive(cfg, "step_timeout_ms", cJSON_CreateNumber(15000));
                if (HInt(cfg, "task_timeout_ms", 120000) < 1000 || HInt(cfg, "task_timeout_ms", 120000) > 900000) cJSON_ReplaceItemInObjectCaseSensitive(cfg, "task_timeout_ms", cJSON_CreateNumber(120000));
                if (HInt(cfg, "sense_min_interval_ms", 150) < 0 || HInt(cfg, "sense_min_interval_ms", 150) > 5000) cJSON_ReplaceItemInObjectCaseSensitive(cfg, "sense_min_interval_ms", cJSON_CreateNumber(150));
                cJSON_Delete(tmp);
            }
            HConfigSave(cfg);
            cJSON_Delete(cfg);
        }
    }
    cfg = HConfigLoad();
    cJSON_AddItemToObject(envRes, "config", cJSON_Duplicate(cfg, 1));
    {
        cJSON* eff = cJSON_CreateObject();
        HostPerm p2;
        HPermBuild(p->actor, p->role, &p2);
        cJSON_AddStringToObject(eff, "role", p2.role);
        cJSON_AddStringToObject(eff, "configured_mode", p2.cfg_mode);
        cJSON_AddStringToObject(eff, "effective", p2.eff);
        cJSON_AddItemToObject(envRes, "effective", eff);
        cJSON_AddStringToObject(envRes, "notes",
            "readonly=只读（仅感知/查询）；standard=标准（安全操作自动，高风险需确认）；full=完全（仅管理员，开放更多 Shell/路径能力，破坏性操作仍需确认且黑名单永不开放）。viewer 强制只读；operator 最高 standard。");
        if (!p->admin && !strcmp(act, "set")) { /* 不会到这里 */ }
    }
    cJSON_Delete(cfg);
    if (!strcmp(act, "set") || !strcmp(act, "reset") || !strcmp(act, "save")) HSetOk(env, "配置已更新");
    else HSetOk(env, "配置读取成功");
}

/* ================================================================== */
/* 6. 主动监控 host.watch.*                                            */
/* ================================================================== */

static long long HTimeToEpoch(const char* s) {
    int Y = 0, M = 0, D = 0, h = 0, m = 0, sec = 0;
    struct tm tmv;
    if (!s || sscanf(s, "%d-%d-%d %d:%d:%d", &Y, &M, &D, &h, &m, &sec) != 6) return 0;
    memset(&tmv, 0, sizeof(tmv));
    tmv.tm_year = Y - 1900; tmv.tm_mon = M - 1; tmv.tm_mday = D;
    tmv.tm_hour = h; tmv.tm_min = m; tmv.tm_sec = sec; tmv.tm_isdst = -1;
    return (long long)mktime(&tmv);
}

typedef struct {
    char id[80], name[160], kind[24], config[4096];
    int enabled, interval_s, cooldown_s;
    char last_check[32], last_fire[32], last_state[4096];
} HWatchRow;

static int HWatchLoadOne(const char* id, HWatchRow* r) {
    sqlite3_stmt* st = NULL;
    int ok = 0;
    memset(r, 0, sizeof(*r));
    DbLock();
    if (S.prepare_v2(g_db,
        "SELECT id,COALESCE(name,''),COALESCE(kind,''),COALESCE(config_json,'{}'),COALESCE(enabled,1),"
        "COALESCE(interval_s,30),COALESCE(cooldown_s,120),COALESCE(last_check_at,''),COALESCE(last_fire_at,''),COALESCE(last_state,'') "
        "FROM host_watches WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, id ? id : "", -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            ok = 1;
            HCpy(r->id, (int)sizeof(r->id), HColTxt(st, 0));
            HCpy(r->name, (int)sizeof(r->name), HColTxt(st, 1));
            HCpy(r->kind, (int)sizeof(r->kind), HColTxt(st, 2));
            HCpy(r->config, (int)sizeof(r->config), HColTxt(st, 3));
            r->enabled = S.column_int(st, 4);
            r->interval_s = S.column_int(st, 5);
            r->cooldown_s = S.column_int(st, 6);
            HCpy(r->last_check, (int)sizeof(r->last_check), HColTxt(st, 7));
            HCpy(r->last_fire, (int)sizeof(r->last_fire), HColTxt(st, 8));
            HCpy(r->last_state, (int)sizeof(r->last_state), HColTxt(st, 9));
        }
        S.finalize(st);
    }
    DbUnlock();
    return ok;
}
static cJSON* HWatchJson(const HWatchRow* r) {
    cJSON* o = cJSON_CreateObject();
    cJSON* cfg = cJSON_Parse(r->config);
    cJSON_AddStringToObject(o, "id", r->id);
    cJSON_AddStringToObject(o, "name", r->name);
    cJSON_AddStringToObject(o, "kind", r->kind);
    cJSON_AddItemToObject(o, "config", cfg ? cfg : cJSON_CreateObject());
    cJSON_AddBoolToObject(o, "enabled", r->enabled ? 1 : 0);
    cJSON_AddNumberToObject(o, "interval_s", r->interval_s);
    cJSON_AddNumberToObject(o, "cooldown_s", r->cooldown_s);
    cJSON_AddStringToObject(o, "last_check_at", r->last_check);
    cJSON_AddStringToObject(o, "last_fire_at", r->last_fire);
    return o;
}
static void HWatchFire(const HWatchRow* r, const char* title, const char* detail, cJSON* data, int disableAfter) {
    char ts[32], state[64];
    cJSON* payload;
    char* pj;
    NowStr(ts, (int)sizeof(ts));
    payload = cJSON_CreateObject();
    cJSON_AddStringToObject(payload, "watch_id", r->id);
    cJSON_AddStringToObject(payload, "kind", r->kind);
    cJSON_AddStringToObject(payload, "title", title ? title : "");
    cJSON_AddStringToObject(payload, "detail", detail ? detail : "");
    if (data) cJSON_AddItemToObject(payload, "data", cJSON_Duplicate(data, 1));
    pj = HPrintKeep(payload);
    cJSON_Delete(payload);
    DbRun("INSERT INTO host_watch_events(watch_id,at,kind,title,detail,data_json,acked) VALUES(?,?,?,?,?,?,0)",
          (const char*[]){ r->id, ts, r->kind, title ? title : "", detail ? detail : "", pj ? pj : "{}" }, 6);
    if (pj) free(pj);
    HCpy(state, (int)sizeof(state), disableAfter ? "fired" : "alert");
    if (disableAfter) {
        DbRun("UPDATE host_watches SET last_fire_at=?, last_state=?, last_check_at=?, enabled=0 WHERE id=?",
              (const char*[]){ ts, state, ts, r->id }, 4);
    } else {
        DbRun("UPDATE host_watches SET last_fire_at=?, last_state=?, last_check_at=? WHERE id=?",
              (const char*[]){ ts, state, ts, r->id }, 4);
    }
}

static void HWatchEvaluate(HWatchRow* r, const char* now) {
    long long nowEp = HTimeToEpoch(now);
    long long lastFireEp = HTimeToEpoch(r->last_fire);
    int inCooldown = (lastFireEp > 0 && nowEp > 0 && (nowEp - lastFireEp) < r->cooldown_s);
    cJSON* cfg = cJSON_Parse(r->config);
    if (!cfg) cfg = cJSON_CreateObject();
    if (!strcmp(r->kind, "resource")) {
        int hit = 0;
        char detail[512] = "";
        cJSON* data = cJSON_CreateObject();
        double cpuGt = HNum(cfg, "cpu_gt", 0);
        double memGt = HNum(cfg, "mem_percent_gt", 0);
        double diskLt = HNum(cfg, "disk_free_mb_lt", 0);
        if (memGt > 0) {
            MEMORYSTATUSEX ms;
            memset(&ms, 0, sizeof(ms));
            ms.dwLength = sizeof(ms);
            if (GlobalMemoryStatusEx(&ms)) {
                double pct = (double)ms.dwMemoryLoad;
                cJSON_AddNumberToObject(data, "mem_percent", pct);
                if (pct >= memGt) { hit = 1; HAppend(detail, (int)sizeof(detail), "内存占用 %.0f%% >= %.0f%%；", pct, memGt); }
            }
        }
        if (diskLt > 0) {
            ULARGE_INTEGER avail;
            wchar_t root[8];
            _snwprintf(root, 8, L"%c:\\", g_dataDir[0] && g_dataDir[1] == L':' ? g_dataDir[0] : L'C');
            if (GetDiskFreeSpaceExW(root, &avail, NULL, NULL)) {
                double mb = (double)avail.QuadPart / (1024.0 * 1024.0);
                cJSON_AddNumberToObject(data, "disk_free_mb", (double)((long long)(mb + 0.5)));
                if (mb < diskLt) { hit = 1; HAppend(detail, (int)sizeof(detail), "磁盘剩余 %.0fMB < %.0fMB；", mb, diskLt); }
            }
        }
        if (cpuGt > 0) {
            double cpu = 0;
            HSystemTimesCpu(&cpu);
            cJSON_AddNumberToObject(data, "cpu_percent", (double)((long long)(cpu * 10 + 0.5)) / 10.0);
            if (cpu >= cpuGt) { hit = 1; HAppend(detail, (int)sizeof(detail), "CPU占用 %.1f%% >= %.0f%%；", cpu, cpuGt); }
        }
        if (hit && strcmp(r->last_state, "alert") != 0 && !inCooldown) {
            HWatchFire(r, r->name[0] ? r->name : "资源异常", detail, data, 0);
        } else {
            DbRun("UPDATE host_watches SET last_state=?, last_check_at=? WHERE id=?",
                  (const char*[]){ hit ? "alert" : "ok", now, r->id }, 3);
            DbRun("UPDATE host_watches SET last_check_at=? WHERE id=?", (const char*[]){ now, r->id }, 2);
        }
        cJSON_Delete(data);
    } else if (!strcmp(r->kind, "window")) {
        HWND h = NULL;
        char err[128] = {0};
        int present = HResolveTarget(cfg, &h, err, (int)sizeof(err)) && h;
        int want = HBool(cfg, "present", 1);
        int hit = (present == want);
        if (hit && strcmp(r->last_state, "alert") != 0 && !inCooldown) {
            char title[256], detail[256];
            cJSON* data = cJSON_CreateObject();
            _snprintf(title, sizeof(title), "目标窗口%s", want ? "已出现" : "已消失");
            _snprintf(detail, sizeof(detail), "title=%s process=%s present=%d", HStr(cfg, "title"), HStr(cfg, "process"), present);
            cJSON_AddBoolToObject(data, "present", present);
            if (h) cJSON_AddItemToObject(data, "window", HWindowInfoJson(h, GetForegroundWindow()));
            HWatchFire(r, title, detail, data, 0);
            cJSON_Delete(data);
        } else {
            const char* ns = hit ? "alert" : "ok";
            DbRun("UPDATE host_watches SET last_state=?, last_check_at=? WHERE id=?", (const char*[]){ ns, now, r->id }, 3);
        }
    } else if (!strcmp(r->kind, "file")) {
        const char* dir = HStr(cfg, "dir");
        wchar_t* dirW = HU8W(dir);
        wchar_t full[MAX_PATH * 2];
        HFullPathW(dirW, full, MAX_PATH * 2);
        free(dirW);
        if (!HPathAllowedW(full)) {
            DbRun("UPDATE host_watches SET last_check_at=?, last_state='dir_not_allowed' WHERE id=?", (const char*[]){ now, r->id }, 2);
        } else {
            cJSON* cur = cJSON_CreateObject();
            cJSON* prev = r->last_state[0] ? cJSON_Parse(r->last_state) : NULL;
            cJSON* changed = cJSON_CreateArray();
            wchar_t pat[MAX_PATH * 2];
            WIN32_FIND_DATAW fd;
            HANDLE fh;
            _snwprintf(pat, sizeof(pat) / sizeof(pat[0]), L"%s\\*", full);
            pat[sizeof(pat) / sizeof(pat[0]) - 1] = 0;
            fh = FindFirstFileW(pat, &fd);
            if (fh != INVALID_HANDLE_VALUE) {
                do {
                    char* nm;
                    unsigned long long mt;
                    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                    if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
                    if (HSensitiveNameW(fd.cFileName)) continue;
                    nm = HWU8(fd.cFileName);
                    mt = ((unsigned long long)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime;
                    if (nm && nm[0]) {
                        cJSON* oldv = prev ? cJSON_GetObjectItemCaseSensitive(prev, nm) : NULL;
                        cJSON_AddNumberToObject(cur, nm, (double)(mt / 10000000ULL));
                        if (!oldv) {
                            cJSON* ci = cJSON_CreateObject();
                            cJSON_AddStringToObject(ci, "name", nm);
                            cJSON_AddStringToObject(ci, "change", prev ? "new" : "baseline");
                            if (prev) cJSON_AddItemToArray(changed, cJSON_Duplicate(ci, 1));
                            cJSON_Delete(ci);
                        } else if ((unsigned long long)oldv->valuedouble != mt / 10000000ULL) {
                            cJSON* ci = cJSON_CreateObject();
                            cJSON_AddStringToObject(ci, "name", nm);
                            cJSON_AddStringToObject(ci, "change", "modified");
                            cJSON_AddItemToArray(changed, ci);
                        }
                    }
                    free(nm);
                } while (FindNextFileW(fh, &fd));
                FindClose(fh);
            }
            if (cJSON_GetArraySize(changed) > 0 && !inCooldown) {
                char title[160], detail[300];
                cJSON* data = cJSON_CreateObject();
                _snprintf(title, sizeof(title), "目录文件变化（%d 项）", cJSON_GetArraySize(changed));
                _snprintf(detail, sizeof(detail), "dir=%s", dir);
                cJSON_AddStringToObject(data, "dir", dir);
                cJSON_AddItemToObject(data, "changed", cJSON_Duplicate(changed, 1));
                HWatchFire(r, title, detail, data, 0);
                cJSON_Delete(data);
            }
            {
                char* cj = HPrintKeep(cur);
                DbRun("UPDATE host_watches SET last_state=?, last_check_at=? WHERE id=?",
                      (const char*[]){ cj ? cj : "{}", now, r->id }, 3);
                if (cj) free(cj);
            }
            if (prev) cJSON_Delete(prev);
            cJSON_Delete(cur);
            cJSON_Delete(changed);
        }
    } else if (!strcmp(r->kind, "reminder")) {
        const char* at = HStr(cfg, "at");
        int every = HInt(cfg, "every_s", 0);
        const char* text = HStr(cfg, "text");
        int fire = 0, disableAfter = 0;
        if (at[0]) {
            if (nowEp >= HTimeToEpoch(at) && HTimeToEpoch(at) > 0 && strcmp(r->last_state, "fired") != 0) { fire = 1; disableAfter = 1; }
        } else if (every >= 5) {
            if (lastFireEp <= 0 || (nowEp - lastFireEp) >= every) fire = 1;
        }
        if (fire) {
            HWatchFire(r, r->name[0] ? r->name : "提醒", text[0] ? text : "定时提醒触发", NULL, disableAfter);
        } else {
            DbRun("UPDATE host_watches SET last_check_at=? WHERE id=?", (const char*[]){ now, r->id }, 2);
        }
    } else {
        DbRun("UPDATE host_watches SET last_check_at=? WHERE id=?", (const char*[]){ now, r->id }, 2);
    }
    cJSON_Delete(cfg);
}

static DWORD WINAPI HWatchProc(LPVOID param) {
    (void)param;
    for (;;) {
        Sleep(1000);
        {
            char ids[32][80];
            int n = 0, i;
            DbLock();
            {
                sqlite3_stmt* st = NULL;
                if (g_db && S.prepare_v2(g_db, "SELECT id FROM host_watches WHERE enabled=1 LIMIT 32", -1, &st, NULL) == SQLITE_OK) {
                    while (S.step(st) == SQLITE_ROW && n < 32) {
                        HCpy(ids[n], (int)sizeof(ids[n]), HColTxt(st, 0));
                        n++;
                    }
                    S.finalize(st);
                }
            }
            DbUnlock();
            for (i = 0; i < n; i++) {
                HWatchRow r;
                char ts[32];
                long long nowEp, lastChkEp;
                if (!HWatchLoadOne(ids[i], &r)) continue;
                if (!r.enabled) continue;
                NowStr(ts, (int)sizeof(ts));
                nowEp = HTimeToEpoch(ts);
                lastChkEp = HTimeToEpoch(r.last_check);
                if (lastChkEp > 0 && nowEp >= 0 && (nowEp - lastChkEp) < r.interval_s) continue;
                DbRun("UPDATE host_watches SET last_check_at=? WHERE id=?", (const char*[]){ ts, r.id }, 2);
                HWatchEvaluate(&r, ts);
            }
        }
    }
    return 0;
}
static void HostWatchEnsure(void) {
    if (InterlockedCompareExchange(&g_host_watch_started, 1, 0) == 0) {
        g_host_watch_thread = CreateThread(NULL, 0, HWatchProc, NULL, 0, NULL);
        if (!g_host_watch_thread) InterlockedExchange(&g_host_watch_started, 0);
        else CloseHandle(g_host_watch_thread);
    }
}

static cJSON* HWatchConfigFromArgs(cJSON* args) {
    cJSON* cfg = cJSON_GetObjectItemCaseSensitive(args, "config");
    if (cfg && cJSON_IsObject(cfg)) return cJSON_Duplicate(cfg, 1);
    cfg = cJSON_CreateObject();
    {
        static const char* keys[] = { "cpu_gt", "mem_percent_gt", "disk_free_mb_lt", "title", "process", "present",
                                      "dir", "pattern", "event", "at", "every_s", "text", NULL };
        int i;
        for (i = 0; keys[i]; i++) {
            cJSON* v = cJSON_GetObjectItemCaseSensitive(args, keys[i]);
            if (v) cJSON_AddItemToObject(cfg, keys[i], cJSON_Duplicate(v, 1));
        }
    }
    return cfg;
}
static void HostWatchAction(const char* name, cJSON* args, HostPerm* p, cJSON* env) {
    cJSON* envRes = cJSON_GetObjectItemCaseSensitive(env, "result");
    const char* sub = name + strlen("host.watch.");
    if (!strcmp(sub, "list") || !strcmp(sub, "get")) {
        const char* id = HStr(args, "id");
        if (!strcmp(sub, "get") && id[0]) {
            HWatchRow r;
            if (!HWatchLoadOne(id, &r)) { HSetErr(env, "E_NOT_FOUND", "监控项不存在"); return; }
            cJSON_AddItemToObject(envRes, "watch", HWatchJson(&r));
            HSetOk(env, "监控项详情");
            return;
        }
        {
            cJSON* arr = cJSON_CreateArray();
            sqlite3_stmt* st = NULL;
            DbLock();
            if (g_db && S.prepare_v2(g_db,
                "SELECT id,COALESCE(name,''),COALESCE(kind,''),COALESCE(config_json,'{}'),COALESCE(enabled,1),"
                "COALESCE(interval_s,30),COALESCE(cooldown_s,120),COALESCE(last_check_at,''),COALESCE(last_fire_at,''),COALESCE(last_state,'') "
                "FROM host_watches ORDER BY created_at DESC", -1, &st, NULL) == SQLITE_OK) {
                while (S.step(st) == SQLITE_ROW) {
                    HWatchRow r;
                    memset(&r, 0, sizeof(r));
                    HCpy(r.id, (int)sizeof(r.id), HColTxt(st, 0));
                    HCpy(r.name, (int)sizeof(r.name), HColTxt(st, 1));
                    HCpy(r.kind, (int)sizeof(r.kind), HColTxt(st, 2));
                    HCpy(r.config, (int)sizeof(r.config), HColTxt(st, 3));
                    r.enabled = S.column_int(st, 4);
                    r.interval_s = S.column_int(st, 5);
                    r.cooldown_s = S.column_int(st, 6);
                    HCpy(r.last_check, (int)sizeof(r.last_check), HColTxt(st, 7));
                    HCpy(r.last_fire, (int)sizeof(r.last_fire), HColTxt(st, 8));
                    HCpy(r.last_state, (int)sizeof(r.last_state), HColTxt(st, 9));
                    cJSON_AddItemToArray(arr, HWatchJson(&r));
                }
                S.finalize(st);
            }
            DbUnlock();
            cJSON_AddItemToObject(envRes, "watches", arr);
            cJSON_AddNumberToObject(envRes, "count", cJSON_GetArraySize(arr));
            HSetOk(env, "监控项列表");
        }
        return;
    }
    if (!strcmp(sub, "set")) {
        const char* kind = HStr(args, "kind");
        const char* idIn = HStr(args, "id");
        char id[80];
        cJSON* cfg;
        cJSON* cfgJson;
        char* cfgStr;
        int interval = HInt(args, "interval_s", 30);
        int cooldown = HInt(args, "cooldown_s", 120);
        int enabled = HBool(args, "enabled", 1);
        char ts[32];
        if (p->viewer || !strcmp(p->eff, "readonly")) { HSetErr(env, "E_READONLY", "只读权限不允许设置主动监控"); return; }
        if (!p->watch_enabled) { HSetErr(env, "E_BLOCKED", "主动监控已在配置中禁用（watch_enabled=false）"); return; }
        if (strcmp(kind, "resource") && strcmp(kind, "window") && strcmp(kind, "file") && strcmp(kind, "reminder")) {
            HSetErr(env, "E_BAD_ARGS", "kind 仅支持 resource/window/file/reminder");
            return;
        }
        if (interval < 5) interval = 5;
        if (interval > 86400) interval = 86400;
        if (cooldown < 5) cooldown = 5;
        if (cooldown > 86400) cooldown = 86400;
        cfg = HWatchConfigFromArgs(args);
        if (!strcmp(kind, "file")) {
            const char* dir = HStr(cfg, "dir");
            wchar_t* dw;
            wchar_t full[MAX_PATH * 2];
            if (!dir[0]) { cJSON_Delete(cfg); HSetErr(env, "E_BAD_ARGS", "file 监控需要 config.dir"); return; }
            dw = HU8W(dir);
            HFullPathW(dw, full, MAX_PATH * 2);
            free(dw);
            if (!HPathAllowedW(full)) { cJSON_Delete(cfg); HSetErr(env, "E_BLOCKED", "监控目录不在允许范围内"); return; }
        }
        cfgJson = cJSON_CreateObject();
        cJSON_AddStringToObject(cfgJson, "kind", kind);
        cfgStr = HPrintKeep(cfg);
        cJSON_Delete(cfgJson);
        NowStr(ts, (int)sizeof(ts));
        if (idIn[0]) HCpy(id, (int)sizeof(id), idIn);
        else NewId("hw", id, (int)sizeof(id));
        {
            int exists = DbInt("SELECT COUNT(*) FROM host_watches WHERE id=?", (const char*[]){ id }, 1);
            char isS[8], enS[8], ivS[16], cdS[16];
            _snprintf(isS, sizeof(isS), "%d", interval);
            _snprintf(enS, sizeof(enS), "%d", enabled ? 1 : 0);
            _snprintf(ivS, sizeof(ivS), "%d", interval);
            _snprintf(cdS, sizeof(cdS), "%d", cooldown);
            if (exists) {
                DbRun("UPDATE host_watches SET name=?, kind=?, config_json=?, enabled=?, interval_s=?, cooldown_s=?, last_state='' WHERE id=?",
                      (const char*[]){ HStr(args, "name")[0] ? HStr(args, "name") : kind, kind, cfgStr ? cfgStr : "{}",
                                       enS, ivS, cdS, id }, 7);
            } else {
                DbRun("INSERT INTO host_watches(id,name,kind,config_json,enabled,interval_s,cooldown_s,actor,created_at,last_check_at,last_fire_at,last_state) "
                      "VALUES(?,?,?,?,?,?,?,?,?,'','','')",
                      (const char*[]){ id, HStr(args, "name")[0] ? HStr(args, "name") : kind, kind,
                                       cfgStr ? cfgStr : "{}", enS, ivS, cdS, p->actor, ts }, 9);
            }
        }
        if (cfgStr) free(cfgStr);
        {
            HWatchRow r;
            if (HWatchLoadOne(id, &r)) cJSON_AddItemToObject(envRes, "watch", HWatchJson(&r));
            cJSON_AddStringToObject(envRes, "id", id);
        }
        HostWatchEnsure();
        HSetOk(env, "监控项已保存");
        return;
    }
    if (!strcmp(sub, "delete") || !strcmp(sub, "remove")) {
        const char* id = HStr(args, "id");
        if (p->viewer || !strcmp(p->eff, "readonly")) { HSetErr(env, "E_READONLY", "只读权限不允许删除监控"); return; }
        if (!id[0]) { HSetErr(env, "E_BAD_ARGS", "缺少 id"); return; }
        {
            int n = DbInt("SELECT COUNT(*) FROM host_watches WHERE id=?", (const char*[]){ id }, 1);
            if (n <= 0) { HSetErr(env, "E_NOT_FOUND", "监控项不存在"); return; }
            DbRun("DELETE FROM host_watches WHERE id=?", (const char*[]){ id }, 1);
            cJSON_AddStringToObject(envRes, "id", id);
            cJSON_AddBoolToObject(envRes, "deleted", 1);
            HSetOk(env, "监控项已删除");
        }
        return;
    }
    if (!strcmp(sub, "events")) {
        long long since = 0;
        int limit = HInt(args, "limit", 50);
        const char* wid = HStr(args, "watch_id");
        cJSON* arr = cJSON_CreateArray();
        cJSON* cv = cJSON_GetObjectItemCaseSensitive(args, "since");
        char limS[16], sinceS[32];
        sqlite3_stmt* st = NULL;
        if (cv) {
            if (cJSON_IsNumber(cv)) since = (long long)cv->valuedouble;
            else if (cJSON_IsString(cv) && cv->valuestring) since = atoll(cv->valuestring);
        }
        if (limit < 1) limit = 1;
        if (limit > 200) limit = 200;
        _snprintf(limS, sizeof(limS), "%d", limit);
        _snprintf(sinceS, sizeof(sinceS), "%lld", since);
        DbLock();
        if (g_db && S.prepare_v2(g_db,
            "SELECT seq,watch_id,at,kind,title,detail,data_json,acked FROM host_watch_events "
            "WHERE seq>CAST(? AS INTEGER) AND (?='' OR watch_id=?) ORDER BY seq DESC LIMIT CAST(? AS INTEGER)",
            -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, sinceS, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, wid, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 3, wid, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 4, limS, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                cJSON_AddNumberToObject(o, "seq", (double)S.column_int64(st, 0));
                cJSON_AddStringToObject(o, "watch_id", HColTxt(st, 1));
                cJSON_AddStringToObject(o, "at", HColTxt(st, 2));
                cJSON_AddStringToObject(o, "kind", HColTxt(st, 3));
                cJSON_AddStringToObject(o, "title", HColTxt(st, 4));
                cJSON_AddStringToObject(o, "detail", HColTxt(st, 5));
                {
                    cJSON* dj = cJSON_Parse(HColTxt(st, 6));
                    cJSON_AddItemToObject(o, "data", dj ? dj : cJSON_CreateObject());
                }
                cJSON_AddBoolToObject(o, "acked", S.column_int(st, 7) ? 1 : 0);
                cJSON_AddItemToArray(arr, o);
            }
            S.finalize(st);
        }
        DbUnlock();
        cJSON_AddItemToObject(envRes, "events", arr);
        cJSON_AddNumberToObject(envRes, "count", cJSON_GetArraySize(arr));
        HSetOk(env, "监控事件");
        return;
    }
    HSetErr(env, "E_UNKNOWN_ACTION", "未知监控动作");
}

/* ================================================================== */
/* 7. 审计 / 导出 / 截图读取 / 分发                                    */
/* ================================================================== */

static void HostAuditAction(cJSON* args, cJSON* env) {
    cJSON* envRes = cJSON_GetObjectItemCaseSensitive(env, "result");
    int limit = HInt(args, "limit", 50);
    const char* tid = HStr(args, "task_id");
    char limS[16];
    cJSON* arr = cJSON_CreateArray();
    sqlite3_stmt* st = NULL;
    if (limit < 1) limit = 1;
    if (limit > 500) limit = 500;
    _snprintf(limS, sizeof(limS), "%d", limit);
    DbLock();
    if (g_db && S.prepare_v2(g_db,
        "SELECT seq,COALESCE(at,''),COALESCE(actor,''),COALESCE(role,''),COALESCE(action,''),COALESCE(op,''),"
        "COALESCE(task_id,''),COALESCE(params,''),COALESCE(result,''),COALESCE(code,''),COALESCE(ok,0),COALESCE(duration_ms,0),COALESCE(risk,'') "
        "FROM host_audit WHERE (?='' OR task_id=?) ORDER BY seq DESC LIMIT CAST(? AS INTEGER)",
        -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, tid, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, tid, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 3, limS, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddNumberToObject(o, "seq", (double)S.column_int64(st, 0));
            cJSON_AddStringToObject(o, "at", HColTxt(st, 1));
            cJSON_AddStringToObject(o, "actor", HColTxt(st, 2));
            cJSON_AddStringToObject(o, "role", HColTxt(st, 3));
            cJSON_AddStringToObject(o, "action", HColTxt(st, 4));
            cJSON_AddStringToObject(o, "op", HColTxt(st, 5));
            cJSON_AddStringToObject(o, "task_id", HColTxt(st, 6));
            cJSON_AddStringToObject(o, "params", HColTxt(st, 7));
            cJSON_AddStringToObject(o, "result", HColTxt(st, 8));
            cJSON_AddStringToObject(o, "code", HColTxt(st, 9));
            cJSON_AddBoolToObject(o, "ok", S.column_int(st, 10) ? 1 : 0);
            cJSON_AddNumberToObject(o, "duration_ms", (double)S.column_int64(st, 11));
            cJSON_AddStringToObject(o, "risk", HColTxt(st, 12));
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    DbUnlock();
    cJSON_AddItemToObject(envRes, "events", arr);
    cJSON_AddNumberToObject(envRes, "count", cJSON_GetArraySize(arr));
    HSetOk(env, "宿主审计记录");
}

static void HostExportAction(cJSON* args, HostPerm* p, cJSON* env) {
    cJSON* envRes = cJSON_GetObjectItemCaseSensitive(env, "result");
    const char* tid = HStr(args, "task_id");
    int limit = HInt(args, "limit", 50);
    cJSON* root = cJSON_CreateObject();
    char ts[32], fname[128], dirU8[MAX_PATH * 2];
    wchar_t dirW[MAX_PATH * 2], pathW[MAX_PATH * 2], *fw;
    char* pathU8;
    int len = 0;
    NowStr(ts, (int)sizeof(ts));
    cJSON_AddStringToObject(root, "app", "xizhao-host");
    cJSON_AddNumberToObject(root, "contract_version", 1);
    cJSON_AddStringToObject(root, "exported_at", ts);
    cJSON_AddStringToObject(root, "exported_by", p->actor);
    {
        cJSON* tasks = cJSON_CreateArray();
        if (tid[0]) {
            cJSON* d = HTaskDetailJson(tid, 1);
            if (d) cJSON_AddItemToArray(tasks, d);
        } else {
            sqlite3_stmt* st = NULL;
            char limS[16];
            if (limit < 1) limit = 1;
            if (limit > 500) limit = 500;
            _snprintf(limS, sizeof(limS), "%d", limit);
            DbLock();
            if (g_db && S.prepare_v2(g_db, "SELECT id FROM host_tasks ORDER BY created_at DESC LIMIT CAST(? AS INTEGER)", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, limS, -1, SQLITE_TRANSIENT);
                while (S.step(st) == SQLITE_ROW) {
                    char idb[80];
                    cJSON* d;
                    HCpy(idb, (int)sizeof(idb), HColTxt(st, 0));
                    /* 不能在持锁时调用 HTaskDetailJson（其内部 DbLock 同线程可重入，安全） */
                    d = HTaskDetailJson(idb, 1);
                    if (d) cJSON_AddItemToArray(tasks, d);
                }
                S.finalize(st);
            }
            DbUnlock();
        }
        cJSON_AddItemToObject(root, "tasks", tasks);
    }
    {
        cJSON* audit = cJSON_CreateArray();
        sqlite3_stmt* st = NULL;
        DbLock();
        if (g_db && S.prepare_v2(g_db,
            "SELECT seq,at,actor,role,action,op,task_id,params,result,code,ok,duration_ms,risk FROM host_audit "
            "WHERE (?='' OR task_id=?) ORDER BY seq DESC LIMIT 500", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, tid, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, tid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                cJSON_AddNumberToObject(o, "seq", (double)S.column_int64(st, 0));
                cJSON_AddStringToObject(o, "at", HColTxt(st, 1));
                cJSON_AddStringToObject(o, "actor", HColTxt(st, 2));
                cJSON_AddStringToObject(o, "role", HColTxt(st, 3));
                cJSON_AddStringToObject(o, "action", HColTxt(st, 4));
                cJSON_AddStringToObject(o, "op", HColTxt(st, 5));
                cJSON_AddStringToObject(o, "task_id", HColTxt(st, 6));
                cJSON_AddStringToObject(o, "params", HColTxt(st, 7));
                cJSON_AddStringToObject(o, "result", HColTxt(st, 8));
                cJSON_AddStringToObject(o, "code", HColTxt(st, 9));
                cJSON_AddBoolToObject(o, "ok", S.column_int(st, 10) ? 1 : 0);
                cJSON_AddNumberToObject(o, "duration_ms", (double)S.column_int64(st, 11));
                cJSON_AddStringToObject(o, "risk", HColTxt(st, 12));
                cJSON_AddItemToArray(audit, o);
            }
            S.finalize(st);
        }
        DbUnlock();
        cJSON_AddItemToObject(root, "audit", audit);
    }
    {
        char* js = HPrintKeep(root);
        cJSON_Delete(root);
        HHostDirW(dirW, (int)(sizeof(dirW) / sizeof(dirW[0])), L"exports");
        HMakeDirW(dirW);
        {
            char rnd[17];
            RandomHex(5, rnd, (int)sizeof(rnd));
            _snprintf(fname, sizeof(fname), "host_export_%08lx_%s.json", (unsigned long)time(NULL), rnd);
            fname[sizeof(fname) - 1] = 0;
        }
        fw = HU8W(fname);
        _snwprintf(pathW, sizeof(pathW) / sizeof(pathW[0]), L"%s\\%s", dirW, fw ? fw : L"host_export.json");
        free(fw);
        pathW[sizeof(pathW) / sizeof(pathW[0]) - 1] = 0;
        len = js ? (int)strlen(js) : 0;
        if (js && HWriteFileW(pathW, (const unsigned char*)js, len)) {
            pathU8 = HWU8(pathW);
            cJSON_AddStringToObject(envRes, "path", pathU8 ? pathU8 : "");
            cJSON_AddNumberToObject(envRes, "bytes", len);
            cJSON_AddStringToObject(envRes, "file", fname);
            free(pathU8);
            HSetOk(env, "已导出宿主任务与审计记录");
        } else {
            HSetErr(env, "E_INTERNAL", "导出文件写入失败");
        }
        if (js) free(js);
    }
    (void)dirU8;
}

static void HostShotAction(cJSON* args, cJSON* env) {
    cJSON* envRes = cJSON_GetObjectItemCaseSensitive(env, "result");
    const char* id = HStr(args, "id");
    const char* pathIn = HStr(args, "path");
    int thumb = HBool(args, "thumb", 0);
    wchar_t fullW[MAX_PATH * 2] = {0};
    char widthS[16] = "0", heightS[16] = "0";
    int found = 0;
    if (id[0]) {
        sqlite3_stmt* st = NULL;
        DbLock();
        if (g_db && S.prepare_v2(g_db, "SELECT COALESCE(path,''),COALESCE(thumb_path,''),COALESCE(width,0),COALESCE(height,0) FROM host_shots WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                const char* p = HColTxt(st, 0);
                const char* tp = HColTxt(st, 1);
                const char* use = (thumb && tp[0]) ? tp : p;
                wchar_t* w = HU8W(use);
                if (w && w[0]) { _snwprintf(fullW, sizeof(fullW) / sizeof(fullW[0]), L"%s", w); found = 1; }
                free(w);
                _snprintf(widthS, sizeof(widthS), "%d", S.column_int(st, 2));
                _snprintf(heightS, sizeof(heightS), "%d", S.column_int(st, 3));
            }
            S.finalize(st);
        }
        DbUnlock();
        if (!found) { HSetErr(env, "E_NOT_FOUND", "截图不存在"); return; }
    } else if (pathIn[0]) {
        wchar_t* pw;
        wchar_t cand[MAX_PATH * 2];
        if (HIsAbsPathU8(pathIn)) {
            pw = HU8W(pathIn);
            HFullPathW(pw, cand, MAX_PATH * 2);
        } else {
            char tmp[1024];
            wchar_t* rw;
            size_t i;
            HCpy(tmp, (int)sizeof(tmp), pathIn);
            for (i = 0; tmp[i]; i++) if (tmp[i] == '/') tmp[i] = '\\';
            rw = HU8W(tmp);
            _snwprintf(cand, sizeof(cand) / sizeof(cand[0]), L"%s\\%s", g_dataDir[0] ? g_dataDir : L"data", rw ? rw : L"");
            cand[sizeof(cand) / sizeof(cand[0]) - 1] = 0;
            free(rw);
        }
        if (pw) free(pw);
        /* 仅允许 host 截图/文件目录 */
        {
            wchar_t shotsDir[MAX_PATH * 2], filesDir[MAX_PATH * 2];
            HHostDirW(shotsDir, MAX_PATH * 2, L"shots");
            HHostDirW(filesDir, MAX_PATH * 2, L"files");
            if (!HPathHasPrefixI(cand, shotsDir) && !HPathHasPrefixI(cand, filesDir)) {
                HSetErr(env, "E_BLOCKED", "仅允许读取宿主截图/输出目录内的图片");
                return;
            }
        }
        _snwprintf(fullW, sizeof(fullW) / sizeof(fullW[0]), L"%s", cand);
        found = 1;
    } else {
        HSetErr(env, "E_BAD_ARGS", "缺少 id 或 path");
        return;
    }
    {
        unsigned char* data;
        int len = 0;
        char* b64;
        data = HReadFileW(fullW, &len);
        if (!data) { HSetErr(env, "E_NOT_FOUND", "截图文件读取失败"); return; }
        if (len > 12 * 1024 * 1024) { free(data); HSetErr(env, "E_TOO_LARGE", "截图超过 12MB 限制"); return; }
        b64 = HB64Encode(data, len);
        free(data);
        if (!b64) { HSetErr(env, "E_INTERNAL", "base64 编码失败"); return; }
        {
            char* pu8 = HWU8(fullW);
            cJSON_AddStringToObject(envRes, "mime", "image/png");
            cJSON_AddNumberToObject(envRes, "bytes", len);
            cJSON_AddStringToObject(envRes, "base64", b64);
            cJSON_AddStringToObject(envRes, "path", pu8 ? pu8 : "");
            cJSON_AddNumberToObject(envRes, "width", atoi(widthS));
            cJSON_AddNumberToObject(envRes, "height", atoi(heightS));
            free(pu8);
        }
        free(b64);
        HSetOk(env, "截图读取成功");
    }
}

static void HActShortName(const char* name, char* out, int cap) {
    const char* s = (name && !strncmp(name, "host.", 5)) ? name + 5 : (name ? name : "");
    int i = 0;
    while (*s && i < cap - 1) {
        char c = *s++;
        if (c == '.') c = '_';
        else c = (char)toupper((unsigned char)c);
        out[i++] = c;
    }
    out[i] = 0;
}

/* 宿主执行回调注入（见 xz_host.h）：桌面端不注册，XzHostActionEx 仍走下方 Win32 实现，行为不变 */
static XzHostDispatchFn g_host_dispatch = NULL;
void XzHostSetDispatch(XzHostDispatchFn fn) { g_host_dispatch = fn; }

void XzHostEnsureInit(void) {
    if (InterlockedCompareExchange(&g_host_inited, 1, 0) == 0) {
        if (g_db) {
            HostEnsureTables();
            HostRecoverStale();
        }
        g_host_confirm_ttl_cached = 120;
        HostSchedulerEnsure();
        HostWatchEnsure();
    }
}

char* XzHostActionEx(const char* name, cJSON* args, const char* user, const char* role) {
    HostPerm perm;
    cJSON* env;
    cJSON* envRes;
    int createdArgs = 0;
    long long t0 = HTick();
    char shortAct[64], taskIdBuf[80] = "";
    char* paramsRed = NULL;
    if (!name || strncmp(name, "host.", 5) != 0) return NULL;
    /* 外部宿主回调（如鸿蒙端 ArkTS HostBridge 桥）优先；桌面端未注册时跳过，保持原 Win32 路径 */
    if (g_host_dispatch) {
        char* ext = g_host_dispatch(name, args, user, role);
        if (ext) return ext;
    }
    if (!g_db) {
        cJSON* e = cJSON_CreateObject();
        cJSON_AddBoolToObject(e, "ok", 0);
        cJSON_AddStringToObject(e, "code", "E_INTERNAL");
        cJSON_AddStringToObject(e, "message", "数据库未就绪");
        return HPrint(e);
    }
    XzHostEnsureInit();
    HPermBuild(user, role, &perm);
    g_host_confirm_ttl_cached = perm.confirm_ttl_s;
    if (!args || !cJSON_IsObject(args)) {
        args = cJSON_CreateObject();
        createdArgs = 1;
    }
    env = HEnv(name, &perm, "low");
    envRes = cJSON_GetObjectItemCaseSensitive(env, "result");
    if (!strcmp(name, "host.sense") || !strcmp(name, "host.snapshot")) {
        HSenseAction(name, args, &perm, env);
    } else if (!strcmp(name, "host.act")) {
        HostActAction(args, &perm, env);
    } else if (!strcmp(name, "host.plan")) {
        HostPlanAction(args, &perm, env);
    } else if (!strcmp(name, "host.run") || !strcmp(name, "host.task.run")) {
        HostTaskRunAction(name, args, &perm, env);
    } else if (!strcmp(name, "host.estop") || !strcmp(name, "host.task.estop")) {
        HostEstopAction(args, &perm, env);
    } else if (!strcmp(name, "host.config")) {
        HostConfigAction(args, &perm, env);
    } else if (!strcmp(name, "host.audit")) {
        HostAuditAction(args, env);
    } else if (!strcmp(name, "host.export")) {
        HostExportAction(args, &perm, env);
    } else if (!strcmp(name, "host.shot")) {
        HostShotAction(args, env);
    } else if (!strncmp(name, "host.watch.", 11)) {
        HostWatchAction(name, args, &perm, env);
    } else if (!strncmp(name, "host.task.", 10)) {
        HostTaskOps(name, args, &perm, env);
    } else {
        HSetErr(env, "E_UNKNOWN_ACTION", "未知 host 动作");
    }
    /* 任务 ID 提取：优先 result.task_id */
    {
        const char* tj = HStr(args, "task_id");
        cJSON* r = cJSON_GetObjectItemCaseSensitive(env, "result");
        const char* rt = HStr(r, "task_id");
        if (rt[0]) HCpy(taskIdBuf, (int)sizeof(taskIdBuf), rt);
        else if (tj[0]) HCpy(taskIdBuf, (int)sizeof(taskIdBuf), tj);
    }
    /* 审计 */
    HActShortName(name, shortAct, (int)sizeof(shortAct));
    paramsRed = HParamsRedacted(name, args);
    {
        char sum[420];
        const char* op = !strcmp(name, "host.act") ? HStr(args, "op") : "";
        _snprintf(sum, sizeof(sum), "ok=%d code=%s status=%s msg=%s",
                  HBool(env, "ok", 0), HStr(env, "code"), HStr(cJSON_GetObjectItemCaseSensitive(env, "result"), "status"),
                  HStr(env, "message"));
        sum[sizeof(sum) - 1] = 0;
        HostAuditInsert(perm.actor, perm.role, shortAct, op, taskIdBuf, HStr(env, "risk"),
                        paramsRed ? paramsRed : "{}", sum, HBool(env, "ok", 0), HStr(env, "code"), HTick() - t0);
    }
    if (paramsRed) free(paramsRed);
    if (createdArgs) cJSON_Delete(args);
    return HPrint(env);
    (void)envRes;
}






