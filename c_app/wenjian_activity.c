/* wenjian_activity.c - 闻简全步骤接收 / 智能关联 / 汇总（8766 HTTP 接口共用实现）
 *
 * 要点：
 *   - wenjian_steps 以 step_id 为主键幂等去重；批量最多 200 条。
 *   - 智能关联：case_id 可解析(cases.id/case_no)直接关联；否则按 case_title 精确匹配
 *     cases.title/case_no；仍无则核对 refs 中 captureId/evidenceRef/taskId 的归属案件；
 *     全部失败时 linked=0 保留待关联，可通过 /wenjian/steps/link 手动关联。
 *   - 写入/关联后通过 AgentApiPushEvent 写 event_stream(type=wenjian.step) 供业务 Agent 感知；
 *     已登记 presence 的设备同步触发 PresenceEnqueueEvaluate（不持锁调用 LLM）。
 *   - 摘要优先 AiJsonSimple(DeepSeek)，未配置/失败/异常时按真实数据规则聚合，绝不编造。
 */
#define _CRT_SECURE_NO_WARNINGS
#include "wenjian_activity.h"
#include "db.h"
#include "ai.h"
#include "presence.h"
#include "agent_api.h"
#include "care_mem.h"
#include "care_guard.h"
#include "kg.h"
#include "harness.h"
#include "cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>

#define WJ_MAX_BATCH       200
#define WJ_MAX_LINK_IDS    500
#define WJ_MAX_REF_IDS     8

#define WJ_STEPID_CAP      128
#define WJ_DEV_CAP         160
#define WJ_DEVNAME_CAP     128
#define WJ_SESSION_CAP     128
#define WJ_CASE_CAP        160
#define WJ_CASETITLE_CAP   256
#define WJ_FEATURE_CAP     80
#define WJ_STEP_CAP        200
#define WJ_STATUS_CAP      32
#define WJ_DETAIL_CAP      8192
#define WJ_REFS_CAP        4096
#define WJ_TIME_CAP        32

/* ---- 基础辅助 ------------------------------------------------------------ */

typedef struct { char* p; int len; int cap; } WjSb;

static void WjSbInit(WjSb* b, char* buf, int cap) {
    b->p = buf;
    b->len = 0;
    b->cap = cap;
    if (buf && cap > 0) buf[0] = 0;
}

static void WjSbAdd(WjSb* b, const char* fmt, ...) {
    va_list ap;
    int n, old, end, k, need;
    unsigned char c;
    if (!b || !b->p || b->cap <= 0 || b->len >= b->cap - 1) return;
    old = b->len;
    va_start(ap, fmt);
    n = vsnprintf(b->p + old, (size_t)(b->cap - old), fmt, ap);
    va_end(ap);
    if (n < 0) { b->p[old] = 0; return; }
    if (old + n >= b->cap) {
        /* 截断：C99 vsnprintf 已写入结尾 NUL；回退不完整的 UTF-8 尾字符 */
        end = b->cap - 1;
        k = end - 1;
        while (k > old && ((unsigned char)b->p[k] & 0xC0) == 0x80) k--;
        c = (unsigned char)b->p[k];
        need = 1;
        if ((c & 0xE0) == 0xC0) need = 2;
        else if ((c & 0xF0) == 0xE0) need = 3;
        else if ((c & 0xF8) == 0xF0) need = 4;
        if (k + need > end) { b->p[k] = 0; b->len = k; }
        else { b->p[end] = 0; b->len = end; }
        return;
    }
    b->len = old + n;
}

static void WjClipUtf8(char* d, int cap, const char* s) {
    int n;
    if (!d || cap <= 0) return;
    if (!s) { d[0] = 0; return; }
    n = (int)strlen(s);
    if (n > cap - 1) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
    }
    memcpy(d, s, (size_t)n);
    d[n] = 0;
}

/* 清理字段：去首尾空白/控制字符；flat=1 时折叠换行/制表为空格；UTF-8 安全截断 */
static void WjCleanField(const char* in, char* out, int cap, int flat) {
    size_t len, i = 0, j = 0;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!in) return;
    len = strlen(in);
    while (i < len) {
        unsigned char c = (unsigned char)in[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            char rep;
            if (j == 0) { i++; continue; }
            rep = flat ? ' ' : (char)c;
            if (flat && c == '\r') { i++; continue; }
            if (flat && rep == ' ' && j > 0 && out[j - 1] == ' ') { i++; continue; }
            if (j + 1 < (size_t)cap) out[j++] = rep;
            i++;
            continue;
        }
        if (c < 0x20) { i++; continue; }
        if (j + 1 >= (size_t)cap) break;
        out[j++] = (char)c;
        i++;
    }
    while (j > 0 && (out[j - 1] == ' ' || out[j - 1] == '\t' || out[j - 1] == '\r' || out[j - 1] == '\n')) j--;
    out[j] = 0;
    {
        int k = (int)j - 1;
        while (k > 0 && ((unsigned char)out[k] & 0xC0) == 0x80) k--;
        if (k >= 0) {
            unsigned char c = (unsigned char)out[k];
            int need = 1;
            if ((c & 0xE0) == 0xC0) need = 2;
            else if ((c & 0xF0) == 0xE0) need = 3;
            else if ((c & 0xF8) == 0xF0) need = 4;
            if (k + need > (int)j) out[k] = 0;
        }
    }
}

static const char* WjTxt(sqlite3_stmt* st, int i) {
    const unsigned char* t = S.column_text(st, i);
    return t ? (const char*)t : "";
}

/* 前向声明：摘要 LLM 输出解析（定义位于文件后部） */
static int WjExtractSummaryFromLlm(const char* raw, char* out, int cap);

static char* WjErrJson(const char* code, const char* msg, int status, int* http_status) {
    cJSON* o;
    char* out;
    if (http_status) *http_status = status;
    o = cJSON_CreateObject();
    if (!o) return _strdup("{\"ok\":false,\"code\":\"E_INTERNAL\",\"message\":\"内存不足\"}");
    cJSON_AddBoolToObject(o, "ok", 0);
    if (code && code[0]) cJSON_AddStringToObject(o, "code", code);
    cJSON_AddStringToObject(o, "message", msg ? msg : "请求失败");
    out = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return out ? out : _strdup("{\"ok\":false,\"code\":\"E_INTERNAL\",\"message\":\"请求失败\"}");
}

/* 取文本字段（字符串/数字/布尔统一转文本并清理） */
static void WjJText(cJSON* obj, const char* key, char* out, int cap, int flat) {
    cJSON* v;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!obj) return;
    v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!v) return;
    if (cJSON_IsString(v) && v->valuestring) {
        WjCleanField(v->valuestring, out, cap, flat);
        return;
    }
    if (cJSON_IsNumber(v)) {
        char tmp[64];
        double d = v->valuedouble;
        if (d > -9e15 && d < 9e15 && d == (double)(long long)d)
            _snprintf(tmp, sizeof(tmp), "%lld", (long long)d);
        else
            _snprintf(tmp, sizeof(tmp), "%.6g", d);
        tmp[sizeof(tmp) - 1] = 0;
        WjCleanField(tmp, out, cap, flat);
        return;
    }
    if (cJSON_IsBool(v)) {
        WjCleanField(cJSON_IsTrue(v) ? "true" : "false", out, cap, flat);
    }
}

/* 取 JSON 字段（对象/数组序列化为紧凑 JSON，字符串原样保留并截断） */
static void WjJJson(cJSON* obj, const char* key, char* out, int cap) {
    cJSON* v;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!obj) return;
    v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!v || cJSON_IsNull(v)) return;
    if (cJSON_IsString(v) && v->valuestring) {
        WjClipUtf8(out, cap, v->valuestring);
        return;
    }
    {
        char* js = cJSON_PrintUnformatted(v);
        if (js) {
            WjClipUtf8(out, cap, js);
            free(js);
        }
    }
}

/* 时间归一为 'YYYY-MM-DD HH:MM:SS'（本地时间）；非法/空则取当前时间 */
static void WjTimeNorm(const char* in, char* out, int cap) {
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (in && in[0]) {
        char tmp[64];
        int n = 0;
        for (int i = 0; in[i] && n < 63; i++) {
            char c = in[i];
            if (c == '\r' || c == '\n' || c == '\t') break;
            if (c == 'T' && n == 10) c = ' ';
            if (c == '.') break;
            if (c == 'Z' && n >= 19) break;
            if ((unsigned char)c < 0x20) break;
            tmp[n++] = c;
        }
        tmp[n] = 0;
        if (n >= 19 && tmp[4] == '-' && tmp[7] == '-' && (tmp[10] == ' ' || tmp[10] == 'T') &&
            tmp[13] == ':' && tmp[16] == ':') {
            int digits_ok = 1;
            for (int i = 0; i < 19; i++) {
                if (i == 4 || i == 7 || i == 10 || i == 13 || i == 16) continue;
                if (tmp[i] < '0' || tmp[i] > '9') { digits_ok = 0; break; }
            }
            if (digits_ok) {
                tmp[19] = 0;
                WjClipUtf8(out, cap, tmp);
                return;
            }
        }
    }
    NowStr(out, cap);
}

/* ---- 建表 ---------------------------------------------------------------- */

void WenjianEnsureTables(void) {
    static sqlite3* done_for = NULL;
    if (!g_db) return;
    if (done_for == g_db) return;
    DbRun("CREATE TABLE IF NOT EXISTS wenjian_steps("
          "step_id TEXT PRIMARY KEY, device_id TEXT, device_name TEXT, session_id TEXT, "
          "case_id TEXT, case_title TEXT, feature TEXT, step TEXT, status TEXT, "
          "detail_json TEXT, refs_json TEXT, created_at TEXT, received_at TEXT, "
          "linked_case_id TEXT, linked INTEGER DEFAULT 0)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_wenjian_steps_case ON wenjian_steps(case_id, created_at)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_wenjian_steps_dev ON wenjian_steps(device_id, created_at)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_wenjian_steps_feature ON wenjian_steps(feature)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_wenjian_steps_linked ON wenjian_steps(linked_case_id, created_at)", NULL, 0);
    /* 闻简步骤节流聚合状态：按案件记录已整理的最大 rowid 与最近聚合时间 */
    DbRun("CREATE TABLE IF NOT EXISTS case_wenjian_digest_state("
          "case_id TEXT PRIMARY KEY, last_rowid INTEGER DEFAULT 0, last_at INTEGER DEFAULT 0, "
          "digest_count INTEGER DEFAULT 0, updated_at TEXT DEFAULT '')", NULL, 0);
    done_for = g_db;
}

/* ---- 案件解析 / refs 归属核对 -------------------------------------------- */

static char* WjResolveCase(const char* val) {
    char* r;
    if (!val || !val[0]) return NULL;
    r = DbScalar("SELECT id FROM cases WHERE id=? LIMIT 1", (const char*[]){ val }, 1);
    if (r && r[0]) return r;
    free(r);
    r = DbScalar("SELECT id FROM cases WHERE case_no=? ORDER BY created_at DESC LIMIT 1",
                 (const char*[]){ val }, 1);
    if (r && r[0]) return r;
    free(r);
    return NULL;
}

static char* WjMatchCaseTitle(const char* title) {
    char* r;
    if (!title || !title[0]) return NULL;
    r = DbScalar("SELECT id FROM cases WHERE title=? ORDER BY created_at DESC LIMIT 1",
                 (const char*[]){ title }, 1);
    if (r && r[0]) return r;
    free(r);
    /* 兼容标题字段里填了案号的情况 */
    return WjResolveCase(title);
}

static int WjKeyEq(const char* a, const char* b) {
    return a && b && _stricmp(a, b) == 0;
}

/* 0=capture 1=evidence 2=task，返回 -1 表示非引用键 */
static int WjKeyKind(const char* k) {
    if (!k) return -1;
    if (WjKeyEq(k, "captureId") || WjKeyEq(k, "capture_id") ||
        WjKeyEq(k, "captureIds") || WjKeyEq(k, "capture_ids")) return 0;
    if (WjKeyEq(k, "evidenceRef") || WjKeyEq(k, "evidence_ref") ||
        WjKeyEq(k, "evidenceId") || WjKeyEq(k, "evidence_id") ||
        WjKeyEq(k, "evidenceIds") || WjKeyEq(k, "evidence_ids")) return 1;
    if (WjKeyEq(k, "taskId") || WjKeyEq(k, "task_id") ||
        WjKeyEq(k, "taskIds") || WjKeyEq(k, "task_ids")) return 2;
    return -1;
}

/* 按引用 ID 查询归属案件；返回 1 表示找到并写入 out */
static int WjRefLookupCase(int kind, const char* idval, char* out, int cap) {
    char* cid = NULL;
    if (!idval || !idval[0] || !g_db || !out || cap <= 0) return 0;
    if (kind == 0) {
        cid = DbScalar("SELECT COALESCE(case_id,'') FROM mobile_captures WHERE id=? LIMIT 1",
                       (const char*[]){ idval }, 1);
    } else if (kind == 1) {
        cid = DbScalar("SELECT COALESCE(case_id,'') FROM evidence WHERE id=? LIMIT 1",
                       (const char*[]){ idval }, 1);
    } else {
        cid = DbScalar("SELECT COALESCE(case_id,'') FROM capture_tasks "
                       "WHERE (id=? OR task_id=?) AND COALESCE(case_id,'')<>'' LIMIT 1",
                       (const char*[]){ idval, idval }, 2);
    }
    if (cid && cid[0]) {
        char* canon = WjResolveCase(cid);
        if (canon && canon[0]) {
            WjClipUtf8(out, cap, canon);
            free(canon);
            free(cid);
            return 1;
        }
        free(canon);
    }
    free(cid);
    return 0;
}

static void WjRefValueLookup(cJSON* v, int kind, char* out, int cap) {
    if (!v || (out && out[0])) return;
    if (cJSON_IsString(v)) {
        if (v->valuestring && v->valuestring[0]) WjRefLookupCase(kind, v->valuestring, out, cap);
        return;
    }
    if (cJSON_IsNumber(v)) {
        char tmp[64];
        _snprintf(tmp, sizeof(tmp), "%lld", (long long)v->valuedouble);
        tmp[sizeof(tmp) - 1] = 0;
        WjRefLookupCase(kind, tmp, out, cap);
        return;
    }
    if (cJSON_IsArray(v)) {
        cJSON* ch;
        cJSON_ArrayForEach(ch, v) {
            WjRefValueLookup(ch, kind, out, cap);
            if (out && out[0]) return;
        }
    }
}

static void WjScanRefsNode(cJSON* node, char* out, int cap, int depth) {
    if (!node || depth > 4 || (out && out[0])) return;
    if (cJSON_IsArray(node)) {
        cJSON* ch;
        cJSON_ArrayForEach(ch, node) {
            WjScanRefsNode(ch, out, cap, depth + 1);
            if (out && out[0]) return;
        }
        return;
    }
    if (!cJSON_IsObject(node)) return;
    /* 兼容 {"type":"capture"/"evidence"/"task","id":"..."} 结构 */
    {
        cJSON* t = cJSON_GetObjectItemCaseSensitive(node, "type");
        cJSON* idv = cJSON_GetObjectItemCaseSensitive(node, "id");
        if (!t) t = cJSON_GetObjectItemCaseSensitive(node, "kind");
        if (!idv) idv = cJSON_GetObjectItemCaseSensitive(node, "ref_id");
        if (t && cJSON_IsString(t) && t->valuestring && idv) {
            const char* ts = t->valuestring;
            int kind = -1;
            if (strstr(ts, "capture") || strstr(ts, "Capture")) kind = 0;
            else if (strstr(ts, "evidence") || strstr(ts, "Evidence")) kind = 1;
            else if (strstr(ts, "task") || strstr(ts, "Task")) kind = 2;
            if (kind >= 0) {
                WjRefValueLookup(idv, kind, out, cap);
                if (out && out[0]) return;
            }
        }
    }
    {
        cJSON* ch;
        cJSON_ArrayForEach(ch, node) {
            const char* k = ch->string ? ch->string : "";
            int kind;
            if (out && out[0]) return;
            kind = WjKeyKind(k);
            if (kind >= 0) WjRefValueLookup(ch, kind, out, cap);
            else if (cJSON_IsObject(ch) || cJSON_IsArray(ch)) WjScanRefsNode(ch, out, cap, depth + 1);
        }
    }
}

static void WjResolveRefsCase(const char* refs_json, char* out, int cap) {
    cJSON* root;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!refs_json || !refs_json[0]) return;
    root = cJSON_Parse(refs_json);
    if (!root) return;
    WjScanRefsNode(root, out, cap, 0);
    cJSON_Delete(root);
}

/* ---- 手动关联时同步 refs 中 capture/task 的空案件归属（谨慎：仅在为空时补） */

typedef struct {
    char cap_ids[WJ_MAX_REF_IDS][WJ_CASE_CAP];
    int n_cap;
    char task_ids[WJ_MAX_REF_IDS][WJ_CASE_CAP];
    int n_task;
} WjRefIds;

static void WjIdsAdd(char ids[][WJ_CASE_CAP], int* n, const char* val) {
    int i;
    if (!val || !val[0] || !n || *n >= WJ_MAX_REF_IDS) return;
    for (i = 0; i < *n; i++) {
        if (strcmp(ids[i], val) == 0) return;
    }
    WjClipUtf8(ids[*n], WJ_CASE_CAP, val);
    if (ids[*n][0]) (*n)++;
}

static void WjRefValueCollect(cJSON* v, int kind, WjRefIds* r) {
    if (!v || !r) return;
    if (cJSON_IsString(v)) {
        if (v->valuestring && v->valuestring[0]) {
            if (kind == 0) WjIdsAdd(r->cap_ids, &r->n_cap, v->valuestring);
            else if (kind == 2) WjIdsAdd(r->task_ids, &r->n_task, v->valuestring);
        }
        return;
    }
    if (cJSON_IsNumber(v)) {
        char tmp[64];
        _snprintf(tmp, sizeof(tmp), "%lld", (long long)v->valuedouble);
        tmp[sizeof(tmp) - 1] = 0;
        if (kind == 0) WjIdsAdd(r->cap_ids, &r->n_cap, tmp);
        else if (kind == 2) WjIdsAdd(r->task_ids, &r->n_task, tmp);
        return;
    }
    if (cJSON_IsArray(v)) {
        cJSON* ch;
        cJSON_ArrayForEach(ch, v) WjRefValueCollect(ch, kind, r);
    }
}

static void WjCollectRefsNode(cJSON* node, WjRefIds* r, int depth) {
    if (!node || depth > 4) return;
    if (cJSON_IsArray(node)) {
        cJSON* ch;
        cJSON_ArrayForEach(ch, node) WjCollectRefsNode(ch, r, depth + 1);
        return;
    }
    if (!cJSON_IsObject(node)) return;
    {
        cJSON* ch;
        cJSON_ArrayForEach(ch, node) {
            const char* k = ch->string ? ch->string : "";
            int kind = WjKeyKind(k);
            if (kind == 0 || kind == 2) WjRefValueCollect(ch, kind, r);
            else if (cJSON_IsObject(ch) || cJSON_IsArray(ch)) WjCollectRefsNode(ch, r, depth + 1);
        }
    }
}

static void WjSyncRefsCaseEmpty(const char* refs_json, const char* cid) {
    cJSON* root;
    WjRefIds r;
    int ch = 0;
    if (!refs_json || !refs_json[0] || !cid || !cid[0] || !g_db) return;
    root = cJSON_Parse(refs_json);
    if (!root) return;
    memset(&r, 0, sizeof(r));
    WjCollectRefsNode(root, &r, 0);
    cJSON_Delete(root);
    for (int i = 0; i < r.n_cap; i++) {
        DbRunEx("UPDATE mobile_captures SET case_id=? WHERE id=? AND COALESCE(case_id,'')=''",
                (const char*[]){ cid, r.cap_ids[i] }, 2, &ch);
    }
    for (int i = 0; i < r.n_task; i++) {
        DbRunEx("UPDATE capture_tasks SET case_id=? WHERE (id=? OR task_id=?) AND COALESCE(case_id,'')=''",
                (const char*[]){ cid, r.task_ids[i], r.task_ids[i] }, 3, &ch);
    }
}

/* ---- 闻简步骤 -> 案件智能整理（高价值步骤节流聚合 / 记忆 / KG / 待办联动） ---- */

static int WjContainsCI(const char* hay, const char* needle) {
    size_t nl;
    if (!hay || !needle) return 0;
    nl = strlen(needle);
    if (!nl) return 1;
    for (const char* p = hay; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i]) {
            char a = p[i], b = needle[i];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a != b) break;
            i++;
        }
        if (i == nl) return 1;
    }
    return 0;
}

static void WjLowerClip(char* out, int cap, const char* in) {
    int n;
    WjClipUtf8(out, cap, in ? in : "");
    n = (int)strlen(out);
    for (int i = 0; i < n; i++) {
        if (out[i] >= 'A' && out[i] <= 'Z') out[i] = (char)(out[i] - 'A' + 'a');
    }
}

static int WjStatusDoneLike(const char* status) {
    char st[64];
    WjLowerClip(st, (int)sizeof(st), status);
    if (!st[0]) return 0;
    return strstr(st, "done") || strstr(st, "finish") || strstr(st, "complete") ||
           strstr(st, "success") || !strcmp(st, "ok") || strstr(st, "完成") || strstr(st, "成功");
}

/* 高价值步骤判定：按 feature+step(+status) 规则判断，避免每步触发 LLM */
static int WjHighValueStep(const char* feature, const char* step, const char* status) {
    static const char* kws[] = {
        "capture", "meeting", "scan", "sketch", "measure", "checklist", "task", "evidence",
        "identify", "handover", "group", "upload",
        "上传", "组照", "草图", "测量", "交接", "辨认", "任务卡", "清单", "会议", "纪要",
        "现场采集", "采集", "拍照", "扫描", "导出"
    };
    char f[160], s[260];
    int done = 0;
    WjLowerClip(f, (int)sizeof(f), feature);
    WjLowerClip(s, (int)sizeof(s), step);
    if (WjStatusDoneLike(status)) done = 1;
    if (!done && (strstr(s, "完成") || strstr(s, "成功") || strstr(s, "finished") ||
                  strstr(s, "completed") || strstr(s, "success") || strstr(s, "done"))) done = 1;
    if (!done) return 0;
    for (int i = 0; i < (int)(sizeof(kws) / sizeof(kws[0])); i++) {
        if (strstr(f, kws[i]) || strstr(s, kws[i])) return 1;
    }
    return 0;
}

static void WjFeatureLabel(const char* feature, char* out, int cap) {
    char f[80];
    WjLowerClip(f, (int)sizeof(f), feature);
    if (strstr(f, "capture")) WjClipUtf8(out, cap, "现场采集");
    else if (strstr(f, "meeting")) WjClipUtf8(out, cap, "会议");
    else if (strstr(f, "scan")) WjClipUtf8(out, cap, "现场扫描");
    else if (strstr(f, "sketch")) WjClipUtf8(out, cap, "草图");
    else if (strstr(f, "measure")) WjClipUtf8(out, cap, "测量");
    else if (strstr(f, "identify")) WjClipUtf8(out, cap, "辨认");
    else if (strstr(f, "handover")) WjClipUtf8(out, cap, "交接");
    else if (strstr(f, "checklist")) WjClipUtf8(out, cap, "清单检查");
    else if (strstr(f, "task")) WjClipUtf8(out, cap, "任务卡");
    else if (strstr(f, "evidence")) WjClipUtf8(out, cap, "证据");
    else WjClipUtf8(out, cap, f[0] ? f : "现场工作");
}

/* 闻简步骤 refs.taskId 对应 capture_tasks 已完成时，规则性把明确关联的 todo 置 done。
 * 仅当 meta.task_id/taskId 精确等于任务 id，或 todo 标题精确/包含任务标题时才自动更新。 */
static int WjAutoDoneTodosLocked(const char* cid, const char* refs_json) {
    cJSON* root;
    WjRefIds r;
    int done_cnt = 0;
    if (!cid || !cid[0] || !refs_json || !refs_json[0] || !g_db) return 0;
    root = cJSON_Parse(refs_json);
    if (!root) return 0;
    memset(&r, 0, sizeof(r));
    WjCollectRefsNode(root, &r, 0);
    cJSON_Delete(root);
    if (r.n_task <= 0) return 0;
    HarnessEnsureTables();
    for (int ti = 0; ti < r.n_task; ti++) {
        char task_id[WJ_CASE_CAP] = "", task_case[WJ_CASE_CAP] = "", task_title[300] = "", task_status[32] = "";
        int found = 0;
        sqlite3_stmt* st = NULL;
        const char* tid = r.task_ids[ti];
        if (S.prepare_v2(g_db,
                "SELECT COALESCE(id,''),COALESCE(case_id,''),COALESCE(title,''),COALESCE(status,'') "
                "FROM capture_tasks WHERE id=? OR (task_id<>'' AND task_id=?) LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, tid, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, tid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                WjClipUtf8(task_id, (int)sizeof(task_id), WjTxt(st, 0));
                WjClipUtf8(task_case, (int)sizeof(task_case), WjTxt(st, 1));
                WjClipUtf8(task_title, (int)sizeof(task_title), WjTxt(st, 2));
                WjClipUtf8(task_status, (int)sizeof(task_status), WjTxt(st, 3));
                found = 1;
            }
            S.finalize(st);
        }
        if (!found) continue;
        if (!WjStatusDoneLike(task_status)) continue;
        if (task_case[0] && strcmp(task_case, cid) != 0) continue;
        {
            sqlite3_stmt* ts = NULL;
            if (S.prepare_v2(g_db,
                    "SELECT id,COALESCE(title,''),COALESCE(meta_json,'{}') FROM agent_todos "
                    "WHERE case_id=? AND COALESCE(status,'')<>'done' LIMIT 200", -1, &ts, NULL) == SQLITE_OK) {
                S.bind_text(ts, 1, cid, -1, SQLITE_TRANSIENT);
                while (S.step(ts) == SQLITE_ROW) {
                    const char* todo_id = WjTxt(ts, 0);
                    const char* todo_title = WjTxt(ts, 1);
                    const char* meta = WjTxt(ts, 2);
                    int match = 0;
                    if (meta && meta[0]) {
                        cJSON* mo = cJSON_Parse(meta);
                        if (mo) {
                            WjRefIds mr;
                            memset(&mr, 0, sizeof(mr));
                            WjCollectRefsNode(mo, &mr, 0);
                            cJSON_Delete(mo);
                            for (int k = 0; k < mr.n_task; k++) {
                                if (strcmp(mr.task_ids[k], tid) == 0 || (task_id[0] && strcmp(mr.task_ids[k], task_id) == 0)) {
                                    match = 1;
                                    break;
                                }
                            }
                        }
                    }
                    if (!match && task_title[0] && strlen(task_title) >= 2 && todo_title[0]) {
                        if (strcmp(todo_title, task_title) == 0 || strstr(todo_title, task_title)) match = 1;
                    }
                    if (match) {
                        int ch = 0;
                        char at[32];
                        NowStr(at, (int)sizeof(at));
                        if (DbRunEx("UPDATE agent_todos SET status='done',updated_at=? WHERE id=? AND COALESCE(status,'')<>'done'",
                                    (const char*[]){ at, todo_id }, 2, &ch) && ch > 0) {
                            char det[260];
                            _snprintf(det, sizeof(det), "task_id=%s", tid);
                            det[sizeof(det) - 1] = 0;
                            Audit("wenjian", "TODO_AUTO_DONE", "agent_todo", todo_id, det);
                            done_cnt++;
                        }
                    }
                }
                S.finalize(ts);
            }
        }
    }
    return done_cnt;
}

typedef struct {
    char step_id[WJ_STEPID_CAP];
    char feature[WJ_FEATURE_CAP];
    char step[WJ_STEP_CAP];
    char status[WJ_STATUS_CAP];
    char label[40];
    char at[WJ_TIME_CAP];
} WjDigestItem;

/* 案件节流聚合：每案每 N 秒（默认 60s，环境变量 XIZHAO_WENJIAN_AGG_SEC 可覆盖）最多一次；
 * 规则生成动态摘要写 case_memory(source=wenjian) 并把明确事实写 kg_facts；可选一次 LLM 精简（不持锁）。 */
static void WjDigestCase(const char* cid) {
    int interval = 60;
    long long now_epoch = (long long)time(NULL);
    long long last_rowid = 0, last_at = 0, max_rowid = 0, processed_max = 0;
    int high_cnt = 0, total_new = 0;
    char* rule_text = NULL;
    char* prompt = NULL;
    char* meta_json = NULL;
    WjDigestItem items[8];
    int nitems = 0;
    char ref_id[80] = "";
    char title_b[200] = "";
    char* final_text = NULL;
    char memid[64] = "";
    int llm_used = 0;
    const char* env = getenv("XIZHAO_WENJIAN_AGG_SEC");

    if (!cid || !cid[0]) return;
    if (env && env[0]) {
        int v = atoi(env);
        if (v >= 0) interval = v;
    }
    memset(items, 0, sizeof(items));
    DbLock();
    WenjianEnsureTables();
    if (!g_db) { DbUnlock(); return; }
    CareMemEnsureTables();
    max_rowid = DbInt("SELECT COALESCE(MAX(rowid),0) FROM wenjian_steps WHERE linked=1 AND linked_case_id=?",
                      (const char*[]){ cid }, 1);
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(last_rowid,0),COALESCE(last_at,0) FROM case_wenjian_digest_state WHERE case_id=? LIMIT 1",
                         -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                last_rowid = S.column_int64(st, 0);
                last_at = S.column_int64(st, 1);
            }
            S.finalize(st);
        }
    }
    if (max_rowid <= last_rowid) { DbUnlock(); return; }
    if (interval > 0 && last_at > 0 && now_epoch - last_at < interval) { DbUnlock(); return; }
    processed_max = last_rowid;

    rule_text = (char*)malloc(4096);
    prompt = (char*)malloc(16000);
    if (!rule_text || !prompt) { free(rule_text); free(prompt); DbUnlock(); return; }
    rule_text[0] = 0;
    prompt[0] = 0;
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT step_id,COALESCE(feature,''),COALESCE(step,''),COALESCE(status,''),COALESCE(created_at,''),"
                "COALESCE(device_name,''),COALESCE(detail_json,''),rowid FROM wenjian_steps "
                "WHERE linked=1 AND linked_case_id=? AND rowid>? ORDER BY rowid ASC LIMIT 100",
                -1, &st, NULL) == SQLITE_OK) {
            WjSb rb, pb;
            WjSbInit(&rb, rule_text, 4096);
            WjSbInit(&pb, prompt, 16000);
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            S.bind_int64(st, 2, last_rowid);
            WjSbAdd(&pb, "案件 ID：%s\n以下为闻简设备上报的一批办案步骤（按时间顺序）：\n", cid);
            while (S.step(st) == SQLITE_ROW) {
                const char* sid = WjTxt(st, 0);
                const char* feat = WjTxt(st, 1);
                const char* stp = WjTxt(st, 2);
                const char* stat = WjTxt(st, 3);
                const char* at = WjTxt(st, 4);
                const char* dn = WjTxt(st, 5);
                const char* dj = WjTxt(st, 6);
                long long rid = (long long)S.column_int64(st, 7);
                if (rid > processed_max) processed_max = rid;
                total_new++;
                WjSbAdd(&pb, "- [%s] %s/%s（%s）设备=%s 详情=%.200s\n",
                        at[0] ? at : "-", feat, stp, stat, dn[0] ? dn : "-", dj[0] ? dj : "-");
                if (WjHighValueStep(feat, stp, stat)) {
                    high_cnt++;
                    if (nitems < 8) {
                        WjDigestItem* it = &items[nitems++];
                        WjClipUtf8(it->step_id, (int)sizeof(it->step_id), sid);
                        WjClipUtf8(it->feature, (int)sizeof(it->feature), feat);
                        WjClipUtf8(it->step, (int)sizeof(it->step), stp);
                        WjClipUtf8(it->status, (int)sizeof(it->status), stat);
                        WjClipUtf8(it->at, (int)sizeof(it->at), at);
                        WjFeatureLabel(feat, it->label, (int)sizeof(it->label));
                    }
                }
            }
            S.finalize(st);
            if (high_cnt > 0) {
                WjSbAdd(&rb, "闻简办案动态：本批新增步骤 %d 条，其中高价值完成项 %d 条。", total_new, high_cnt);
                for (int i = 0; i < nitems; i++) {
                    WjSbAdd(&rb, "%s%s：%s（%s）", i ? "；" : " ", items[i].label, items[i].step,
                            items[i].status[0] ? items[i].status : "完成");
                }
                WjSbAdd(&rb, "。");
            }
        }
    }
    /* 先占位更新状态（last_rowid/last_at），避免并发批次重复聚合/风暴 */
    {
        char at[32], lr[32], la[32];
        NowStr(at, (int)sizeof(at));
        _snprintf(lr, sizeof(lr), "%lld", processed_max);
        lr[sizeof(lr) - 1] = 0;
        _snprintf(la, sizeof(la), "%lld", now_epoch);
        la[sizeof(la) - 1] = 0;
        DbRun("INSERT INTO case_wenjian_digest_state(case_id,last_rowid,last_at,digest_count,updated_at) "
              "VALUES(?,?,?,1,?) ON CONFLICT(case_id) DO UPDATE SET last_rowid=excluded.last_rowid,"
              "last_at=excluded.last_at,digest_count=COALESCE(case_wenjian_digest_state.digest_count,0)+?",
              (const char*[]){ cid, lr, la, at, (high_cnt > 0) ? "1" : "0" }, 5);
    }
    DbUnlock();

    if (high_cnt <= 0 || nitems <= 0) {
        free(rule_text);
        free(prompt);
        return;
    }
    _snprintf(ref_id, sizeof(ref_id), "wjdigest_%lld", processed_max);
    ref_id[sizeof(ref_id) - 1] = 0;
    _snprintf(title_b, sizeof(title_b), "闻简办案动态（%d 项）", high_cnt);
    title_b[sizeof(title_b) - 1] = 0;

    /* 可选 LLM 精简为 1-2 条简短摘要；不持锁，失败/护栏拦截回退规则文本（绝不编造） */
    final_text = NULL;
    {
        int try_llm = 0;
        char envv[16] = "";
        if (GetEnvironmentVariableA("XIZHAO_WENJIAN_NO_LLM", envv, sizeof(envv)) > 0 &&
            envv[0] && strcmp(envv, "0") != 0) {
            try_llm = 0;
        } else if (AiHasDeepSeek()) {
            try_llm = 1;
        }
        if (try_llm) {
            static const char* SYS =
                "你是公安机关办案辅助系统的信息整理助手。请仅根据用户提供的闻简步骤记录，"
                "用不超过160字的中文总结本批已完成的办案动作（1-2条要点）；"
                "严禁编造输入中未出现的事实、人员、证据、时间或结论。"
                "只输出严格 JSON 对象：{\"summary_text\":\"简短办案摘要\"}。";
            char* out = (char*)malloc(16384);
            char err[256] = "";
            if (out) {
                out[0] = 0;
                if (AiJsonSimpleRole("summary", cid, SYS, prompt, out, 16384, err, (int)sizeof(err))) {
                    char tmp[1024];
                    if (WjExtractSummaryFromLlm(out, tmp, (int)sizeof(tmp)) && tmp[0]) {
                        int gact = 0;
                        char* gj = CareGuardEvaluateJson(tmp, "output", 0, &gact);
                        if (gact >= 2) {
                            Audit("agent", "GUARD_BLOCK", "wenjian_digest", cid, "llm digest blocked");
                        } else {
                            if (gact == 1) Audit("agent", "GUARD_FLAG", "wenjian_digest", cid, "llm digest flagged");
                            final_text = _strdup(tmp);
                            if (final_text) llm_used = 1;
                        }
                        if (gj) free(gj);
                    }
                }
                free(out);
            }
        }
    }
    if (!final_text) final_text = _strdup(rule_text);

    /* 构造 meta_json（步骤 ID / 规则文本 / 来源标记） */
    {
        cJSON* m = cJSON_CreateObject();
        cJSON* sids = cJSON_CreateArray();
        if (m) {
            for (int i = 0; i < nitems; i++) cJSON_AddItemToArray(sids, cJSON_CreateString(items[i].step_id));
            cJSON_AddItemToObject(m, "step_ids", sids);
            cJSON_AddNumberToObject(m, "steps_in_batch", total_new);
            cJSON_AddNumberToObject(m, "high_value", high_cnt);
            cJSON_AddBoolToObject(m, "llm", llm_used);
            cJSON_AddStringToObject(m, "rule_text", rule_text);
            meta_json = cJSON_PrintUnformatted(m);
            cJSON_Delete(m);
        } else if (sids) cJSON_Delete(sids);
    }
    CareMemSave(cid, "summary", title_b, final_text ? final_text : "", "wenjian", ref_id, 0.65,
                "闻简,办案动态", meta_json ? meta_json : "{}", memid, (int)sizeof(memid));

    /* KG 明确事实：任务卡稳定主体（任务卡:<名>/状态=已完成），其他动态按 digest ref 稳定去重 */
    for (int i = 0; i < nitems && i < 4; i++) {
        char obj[400];
        char* js = NULL;
        if (strstr(items[i].label, "任务卡")) {
            char subj[260];
            _snprintf(subj, sizeof(subj), "任务卡:%.200s", items[i].step[0] ? items[i].step : items[i].step_id);
            subj[sizeof(subj) - 1] = 0;
            _snprintf(obj, sizeof(obj), "已完成");
            KgFactUpsert(cid, subj, "状态", obj, 0.85, "wenjian", 0, &js);
        } else {
            char pred[140];
            char h[65] = "";
            _snprintf(obj, sizeof(obj), "%s完成：%s（%s）", items[i].label, items[i].step,
                      items[i].at[0] ? items[i].at : "时间未知");
            obj[sizeof(obj) - 1] = 0;
            Sha256Hex(obj, h);
            _snprintf(pred, sizeof(pred), "事件:%s:%.8s", ref_id, h);
            pred[sizeof(pred) - 1] = 0;
            KgFactUpsert(cid, "闻简动态", pred, obj, 0.8, "wenjian", 0, &js);
        }
        if (js) free(js);
    }

    {
        char detail[200];
        _snprintf(detail, sizeof(detail), "steps=%d high=%d llm=%d memory=%s", total_new, high_cnt, llm_used,
                  memid[0] ? memid : "-");
        detail[sizeof(detail) - 1] = 0;
        Audit("wenjian", "WENJIAN_DIGEST", "case", cid, detail);
    }
    {
        cJSON* ep = cJSON_CreateObject();
        if (ep) {
            char* js;
            cJSON_AddStringToObject(ep, "case_id", cid);
            cJSON_AddStringToObject(ep, "memory_id", memid);
            cJSON_AddStringToObject(ep, "title", title_b);
            cJSON_AddBoolToObject(ep, "llm", llm_used);
            cJSON_AddStringToObject(ep, "ref_id", ref_id);
            cJSON_AddNumberToObject(ep, "high_value", high_cnt);
            js = cJSON_PrintUnformatted(ep);
            cJSON_Delete(ep);
            if (js) { AgentApiPushEvent("wenjian.digest", js); free(js); }
        }
    }
    free(final_text);
    free(meta_json);
    free(rule_text);
    free(prompt);
}

/* ---- 行数据 -> JSON ------------------------------------------------------ */

#define WJ_SELECT_COLS \
    "step_id,COALESCE(device_id,''),COALESCE(device_name,''),COALESCE(session_id,'')," \
    "COALESCE(case_id,''),COALESCE(case_title,''),COALESCE(feature,''),COALESCE(step,'')," \
    "COALESCE(status,''),COALESCE(detail_json,''),COALESCE(refs_json,'')," \
    "COALESCE(created_at,''),COALESCE(received_at,''),COALESCE(linked_case_id,''),COALESCE(linked,0)"

static cJSON* WjStepRowJson(sqlite3_stmt* st) {
    cJSON* o = cJSON_CreateObject();
    const char* dj;
    const char* rj;
    if (!o) return NULL;
    cJSON_AddStringToObject(o, "step_id", WjTxt(st, 0));
    cJSON_AddStringToObject(o, "device_id", WjTxt(st, 1));
    cJSON_AddStringToObject(o, "device_name", WjTxt(st, 2));
    cJSON_AddStringToObject(o, "session_id", WjTxt(st, 3));
    cJSON_AddStringToObject(o, "case_id", WjTxt(st, 4));
    cJSON_AddStringToObject(o, "case_title", WjTxt(st, 5));
    cJSON_AddStringToObject(o, "feature", WjTxt(st, 6));
    cJSON_AddStringToObject(o, "step", WjTxt(st, 7));
    cJSON_AddStringToObject(o, "status", WjTxt(st, 8));
    dj = WjTxt(st, 9);
    cJSON_AddStringToObject(o, "detail_json", dj);
    {
        cJSON* p = dj[0] ? cJSON_Parse(dj) : NULL;
        if (p) cJSON_AddItemToObject(o, "detail", p);
        else cJSON_AddStringToObject(o, "detail", dj);
    }
    rj = WjTxt(st, 10);
    cJSON_AddStringToObject(o, "refs_json", rj);
    {
        cJSON* p = rj[0] ? cJSON_Parse(rj) : NULL;
        if (p) cJSON_AddItemToObject(o, "refs", p);
        else cJSON_AddStringToObject(o, "refs", rj);
    }
    cJSON_AddStringToObject(o, "created_at", WjTxt(st, 11));
    cJSON_AddStringToObject(o, "received_at", WjTxt(st, 12));
    cJSON_AddStringToObject(o, "linked_case_id", WjTxt(st, 13));
    cJSON_AddBoolToObject(o, "linked", S.column_int(st, 14) != 0);
    return o;
}

/* ---- POST /wenjian/steps ------------------------------------------------- */

typedef struct {
    char step_id[WJ_STEPID_CAP];
    char device_id[WJ_DEV_CAP];
    char device_name[WJ_DEVNAME_CAP];
    char session_id[WJ_SESSION_CAP];
    char case_id[WJ_CASE_CAP];
    char case_title[WJ_CASETITLE_CAP];
    char feature[WJ_FEATURE_CAP];
    char step[WJ_STEP_CAP];
    char status[WJ_STATUS_CAP];
    char detail[WJ_DETAIL_CAP];
    char refs[WJ_REFS_CAP];
    char created_at[WJ_TIME_CAP];
    char linked_case_id[WJ_CASE_CAP];
    int linked;
} WjStepIn;

static volatile LONG g_wj_last_audit_tick = 0;

static void WjAuditInsertThrottled(int accepted, int duplicates, int linked, const char* dev) {
    LONG t = (LONG)GetTickCount();
    LONG prev = g_wj_last_audit_tick;
    if (prev != 0 && (LONG)(t - prev) <= 60000) return;
    if (InterlockedCompareExchange(&g_wj_last_audit_tick, t, prev) != prev) return;
    {
        char detail[256];
        _snprintf(detail, sizeof(detail), "accepted=%d duplicates=%d linked=%d device=%s",
                  accepted, duplicates, linked, dev ? dev : "");
        detail[sizeof(detail) - 1] = 0;
        Audit("wenjian", "WENJIAN_STEPS_BATCH", "wenjian_step", dev ? dev : "", detail);
    }
}

char* WenjianStepsPostJson(cJSON* req, int* http_status) {
    cJSON* arr = NULL;
    int own_arr = 0;
    int nreq;
    int accepted = 0, duplicates = 0, linked_cnt = 0, valid_seen = 0;
    char* evs[WJ_MAX_BATCH];
    int ne = 0;
    char devs[16][WJ_DEV_CAP];
    int ndev = 0;
    char rx[WJ_TIME_CAP];
    char first_dev[WJ_DEV_CAP] = "";
    char agg_cases[16][WJ_CASE_CAP];
    int n_agg = 0;
    int todos_done = 0;

    if (http_status) *http_status = 200;
    if (!req) return WjErrJson("E_BAD_REQUEST", "请求体必须是 JSON 对象", 400, http_status);
    if (cJSON_IsArray(req)) {
        arr = req;
    } else if (cJSON_IsObject(req)) {
        cJSON* s = cJSON_GetObjectItemCaseSensitive(req, "steps");
        if (s && cJSON_IsArray(s)) {
            arr = s;
        } else {
            arr = cJSON_CreateArray();
            if (!arr) return WjErrJson("E_INTERNAL", "内存不足", 500, http_status);
            own_arr = 1;
            {
                cJSON* dup = cJSON_Duplicate(s && cJSON_IsObject(s) ? s : req, 1);
                if (!dup) { cJSON_Delete(arr); return WjErrJson("E_INTERNAL", "内存不足", 500, http_status); }
                cJSON_AddItemToArray(arr, dup);
            }
        }
    } else {
        return WjErrJson("E_BAD_REQUEST", "请求体必须是 JSON 对象或数组", 400, http_status);
    }
    nreq = cJSON_GetArraySize(arr);
    if (nreq <= 0) {
        if (own_arr) cJSON_Delete(arr);
        return WjErrJson("E_BAD_REQUEST", "缺少 steps", 400, http_status);
    }
    if (nreq > WJ_MAX_BATCH) {
        if (own_arr) cJSON_Delete(arr);
        return WjErrJson("E_TOO_MANY", "单批最多 200 条步骤", 400, http_status);
    }

    memset(evs, 0, sizeof(evs));
    NowStr(rx, sizeof(rx));

    DbLock();
    WenjianEnsureTables();
    if (!g_db) {
        DbUnlock();
        if (own_arr) cJSON_Delete(arr);
        return WjErrJson("E_INTERNAL", "数据库未就绪", 500, http_status);
    }
    if (S.exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
        DbUnlock();
        if (own_arr) cJSON_Delete(arr);
        return WjErrJson("E_INTERNAL", "数据库忙，请稍后重试", 500, http_status);
    }
    for (int idx = 0; idx < nreq; idx++) {
        cJSON* item = cJSON_GetArrayItem(arr, idx);
        WjStepIn s;
        char tbuf[64];
        int ch = 0;
        if (!item || !cJSON_IsObject(item)) continue;
        memset(&s, 0, sizeof(s));
        WjJText(item, "step_id", s.step_id, (int)sizeof(s.step_id), 1);
        if (!s.step_id[0]) continue;
        valid_seen++;
        WjJText(item, "device_id", s.device_id, (int)sizeof(s.device_id), 1);
        WjJText(item, "device_name", s.device_name, (int)sizeof(s.device_name), 1);
        WjJText(item, "session_id", s.session_id, (int)sizeof(s.session_id), 1);
        WjJText(item, "case_id", s.case_id, (int)sizeof(s.case_id), 1);
        WjJText(item, "case_title", s.case_title, (int)sizeof(s.case_title), 1);
        WjJText(item, "feature", s.feature, (int)sizeof(s.feature), 1);
        WjJText(item, "step", s.step, (int)sizeof(s.step), 1);
        WjJText(item, "status", s.status, (int)sizeof(s.status), 1);
        WjJJson(item, "detail", s.detail, (int)sizeof(s.detail));
        if (!s.detail[0]) WjJJson(item, "detail_json", s.detail, (int)sizeof(s.detail));
        WjJJson(item, "refs", s.refs, (int)sizeof(s.refs));
        if (!s.refs[0]) WjJJson(item, "refs_json", s.refs, (int)sizeof(s.refs));
        WjJText(item, "created_at", tbuf, (int)sizeof(tbuf), 1);
        WjTimeNorm(tbuf, s.created_at, (int)sizeof(s.created_at));

        /* 幂等去重：step_id 已存在则跳过 */
        {
            char* ex = DbScalar("SELECT step_id FROM wenjian_steps WHERE step_id=? LIMIT 1",
                                (const char*[]){ s.step_id }, 1);
            if (ex && ex[0]) { free(ex); duplicates++; continue; }
            free(ex);
        }

        /* 智能关联 1：case_id 可解析为真实案件（id 或 case_no） */
        if (s.case_id[0]) {
            char* cid = WjResolveCase(s.case_id);
            if (cid && cid[0]) {
                WjClipUtf8(s.linked_case_id, (int)sizeof(s.linked_case_id), cid);
                s.linked = 1;
            }
            free(cid);
        }
        /* 智能关联 2：case_title 精确匹配案件标题/案号 */
        if (!s.linked && s.case_title[0]) {
            char* cid = WjMatchCaseTitle(s.case_title);
            if (cid && cid[0]) {
                WjClipUtf8(s.linked_case_id, (int)sizeof(s.linked_case_id), cid);
                s.linked = 1;
            }
            free(cid);
        }
        /* 智能关联 3：refs 中 captureId/evidenceRef/taskId 核对归属案件 */
        if (!s.linked && s.refs[0]) {
            char rb[WJ_CASE_CAP];
            WjResolveRefsCase(s.refs, rb, (int)sizeof(rb));
            if (rb[0]) {
                WjClipUtf8(s.linked_case_id, (int)sizeof(s.linked_case_id), rb);
                s.linked = 1;
            }
        }
        /* 已关联但未带标题时补齐案件标题，便于展示/摘要 */
        if (s.linked && !s.case_title[0] && s.linked_case_id[0]) {
            char* tt = DbScalar("SELECT COALESCE(title,'') FROM cases WHERE id=? LIMIT 1",
                                (const char*[]){ s.linked_case_id }, 1);
            if (tt && tt[0]) WjCleanField(tt, s.case_title, (int)sizeof(s.case_title), 1);
            free(tt);
        }

        {
            const char* ps[15];
            ps[0] = s.step_id; ps[1] = s.device_id; ps[2] = s.device_name; ps[3] = s.session_id;
            ps[4] = s.case_id; ps[5] = s.case_title; ps[6] = s.feature; ps[7] = s.step;
            ps[8] = s.status; ps[9] = s.detail; ps[10] = s.refs; ps[11] = s.created_at;
            ps[12] = rx; ps[13] = s.linked_case_id; ps[14] = s.linked ? "1" : "0";
            if (!DbRunEx("INSERT OR IGNORE INTO wenjian_steps(step_id,device_id,device_name,session_id,"
                         "case_id,case_title,feature,step,status,detail_json,refs_json,created_at,"
                         "received_at,linked_case_id,linked) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
                         ps, 15, &ch) || ch < 1) {
                continue;
            }
        }
        accepted++;
        if (s.linked) linked_cnt++;
        /* 闻简步骤 -> 待办联动 + 高价值步骤聚合（批次结束后节流整理） */
        if (s.linked && s.linked_case_id[0]) {
            if (s.refs[0]) todos_done += WjAutoDoneTodosLocked(s.linked_case_id, s.refs);
            if (WjHighValueStep(s.feature, s.step, s.status)) {
                int seen = 0;
                for (int i = 0; i < n_agg; i++) {
                    if (strcmp(agg_cases[i], s.linked_case_id) == 0) { seen = 1; break; }
                }
                if (!seen && n_agg < 16) WjClipUtf8(agg_cases[n_agg++], WJ_CASE_CAP, s.linked_case_id);
            }
        }

        if (s.device_id[0]) {
            int seen = 0;
            for (int i = 0; i < ndev; i++) {
                if (strcmp(devs[i], s.device_id) == 0) { seen = 1; break; }
            }
            if (!seen && ndev < 16) WjClipUtf8(devs[ndev++], WJ_DEV_CAP, s.device_id);
            if (!first_dev[0]) WjClipUtf8(first_dev, WJ_DEV_CAP, s.device_id);
        }
        /* 供业务 Agent 感知的事件载荷（解锁后推送） */
        if (ne < WJ_MAX_BATCH) {
            cJSON* eo = cJSON_CreateObject();
            if (eo) {
                char* js;
                cJSON_AddStringToObject(eo, "step_id", s.step_id);
                cJSON_AddStringToObject(eo, "device_id", s.device_id);
                cJSON_AddStringToObject(eo, "case_id", (s.linked && s.linked_case_id[0]) ? s.linked_case_id : s.case_id);
                cJSON_AddStringToObject(eo, "case_title", s.case_title);
                cJSON_AddStringToObject(eo, "feature", s.feature);
                cJSON_AddStringToObject(eo, "step", s.step);
                cJSON_AddStringToObject(eo, "status", s.status);
                cJSON_AddBoolToObject(eo, "linked", s.linked);
                cJSON_AddStringToObject(eo, "created_at", s.created_at);
                js = cJSON_PrintUnformatted(eo);
                cJSON_Delete(eo);
                if (js) evs[ne++] = js;
            }
        }
    }
    {
        int commit_ok = 0;
        if (S.exec(g_db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK) commit_ok = 1;
        else S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
        DbUnlock();
        if (own_arr) cJSON_Delete(arr);
        if (!commit_ok) {
            for (int i = 0; i < ne; i++) free(evs[i]);
            return WjErrJson("E_INTERNAL", "步骤写入提交失败", 500, http_status);
        }
    }

    if (valid_seen == 0) {
        for (int i = 0; i < ne; i++) free(evs[i]);
        return WjErrJson("E_BAD_REQUEST", "没有有效步骤（缺少 step_id）", 400, http_status);
    }

    /* 事件推送与推送引擎唤醒均在锁外执行 */
    for (int i = 0; i < ne; i++) {
        AgentApiPushEvent("wenjian.step", evs[i]);
        free(evs[i]);
    }
    for (int i = 0; i < ndev; i++) {
        char* has = DbScalar("SELECT device_id FROM device_presence WHERE device_id=? LIMIT 1",
                             (const char*[]){ devs[i] }, 1);
        if (has && has[0]) PresenceEnqueueEvaluate(devs[i]);
        free(has);
    }
    if (accepted > 0) WjAuditInsertThrottled(accepted, duplicates, linked_cnt, first_dev);

    /* 批次结束：对涉及的高价值步骤案件做节流聚合（每案每 60s 最多一次，异常不影响上报结果） */
    for (int i = 0; i < n_agg; i++) WjDigestCase(agg_cases[i]);

    {
        cJSON* o = cJSON_CreateObject();
        char* out;
        if (!o) return WjErrJson("E_INTERNAL", "内存不足", 500, http_status);
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddNumberToObject(o, "accepted", accepted);
        cJSON_AddNumberToObject(o, "duplicates", duplicates);
        cJSON_AddNumberToObject(o, "linked", linked_cnt);
        cJSON_AddNumberToObject(o, "todos_done", todos_done);
        out = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
        return out ? out : WjErrJson("E_INTERNAL", "序列化失败", 500, http_status);
    }
}

/* ---- GET /wenjian/steps -------------------------------------------------- */

char* WenjianStepsListJson(const char* case_id, const char* device_id, const char* feature,
                           int limit, int unassigned, int* http_status) {
    char where[1024] = "";
    const char* params[8];
    int np = 0;
    int total = 0;
    cJSON* arr = NULL;
    cJSON* o = NULL;
    char* out = NULL;
    char* resolved_case = NULL;

    if (http_status) *http_status = 200;
    if (limit <= 0) limit = 100;
    if (limit > 500) limit = 500;

    DbLock();
    WenjianEnsureTables();
    if (!g_db) { DbUnlock(); return WjErrJson("E_INTERNAL", "数据库未就绪", 500, http_status); }
    if (case_id && case_id[0]) {
        resolved_case = WjResolveCase(case_id);
        if (resolved_case && resolved_case[0]) {
            strncat(where, where[0] ? " AND " : " WHERE ",
                    sizeof(where) - strlen(where) - 1);
            strncat(where, "(COALESCE(linked_case_id,'')=? OR COALESCE(case_id,'')=?)",
                    sizeof(where) - strlen(where) - 1);
            params[np++] = resolved_case;
            params[np++] = case_id;
        } else {
            strncat(where, where[0] ? " AND " : " WHERE ",
                    sizeof(where) - strlen(where) - 1);
            strncat(where, "COALESCE(case_id,'')=?", sizeof(where) - strlen(where) - 1);
            params[np++] = case_id;
        }
    }
    if (device_id && device_id[0]) {
        strncat(where, where[0] ? " AND " : " WHERE ",
                sizeof(where) - strlen(where) - 1);
        strncat(where, "COALESCE(device_id,'')=?", sizeof(where) - strlen(where) - 1);
        params[np++] = device_id;
    }
    if (feature && feature[0]) {
        strncat(where, where[0] ? " AND " : " WHERE ",
                sizeof(where) - strlen(where) - 1);
        strncat(where, "COALESCE(feature,'')=?", sizeof(where) - strlen(where) - 1);
        params[np++] = feature;
    }
    if (unassigned) {
        strncat(where, where[0] ? " AND " : " WHERE ",
                sizeof(where) - strlen(where) - 1);
        strncat(where, "COALESCE(linked,0)=0", sizeof(where) - strlen(where) - 1);
    }

    {
        char sql[1200];
        _snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM wenjian_steps%s", where);
        sql[sizeof(sql) - 1] = 0;
        total = DbInt(sql, params, np);
    }

    arr = cJSON_CreateArray();
    if (arr) {
        char sql[1600];
        sqlite3_stmt* st = NULL;
        _snprintf(sql, sizeof(sql), "SELECT %s FROM wenjian_steps%s "
                  "ORDER BY datetime(COALESCE(NULLIF(created_at,''),received_at)) DESC, rowid DESC LIMIT ?",
                  WJ_SELECT_COLS, where);
        sql[sizeof(sql) - 1] = 0;
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            for (int i = 0; i < np; i++) S.bind_text(st, i + 1, params[i], -1, SQLITE_TRANSIENT);
            S.bind_int64(st, np + 1, limit);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* row = WjStepRowJson(st);
                if (row) cJSON_AddItemToArray(arr, row);
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    free(resolved_case);

    o = cJSON_CreateObject();
    if (!o) {
        if (arr) cJSON_Delete(arr);
        return WjErrJson("E_INTERNAL", "内存不足", 500, http_status);
    }
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddItemToObject(o, "steps", arr ? arr : cJSON_CreateArray());
    cJSON_AddNumberToObject(o, "total", total);
    out = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return out ? out : WjErrJson("E_INTERNAL", "序列化失败", 500, http_status);
}

/* ---- 摘要 ---------------------------------------------------------------- */

/* 规则聚合摘要：只使用真实统计与真实步骤字段，不编造 */
static char* WjBuildRuleSummary(const char* case_title, const char* case_no, int total,
                                cJSON* features, cJSON* steps) {
    int cap = 4096;
    char* buf = (char*)malloc((size_t)cap);
    WjSb b;
    int nfeat, nstep, max_step;
    if (!buf) return _strdup("");
    WjSbInit(&b, buf, cap);
    if (case_title && case_title[0]) {
        WjSbAdd(&b, "案件《%s》", case_title);
        if (case_no && case_no[0]) WjSbAdd(&b, "（编号 %s）", case_no);
        WjSbAdd(&b, "共收到闻简步骤 %d 条", total);
    } else {
        WjSbAdd(&b, "共收到闻简步骤 %d 条", total);
    }
    nfeat = features ? cJSON_GetArraySize(features) : 0;
    if (nfeat > 0) {
        int maxf = nfeat > 10 ? 10 : nfeat;
        WjSbAdd(&b, "，功能分布：");
        for (int i = 0; i < maxf; i++) {
            cJSON* f = cJSON_GetArrayItem(features, i);
            const char* name = "";
            int cnt = 0;
            cJSON* fv;
            cJSON* cv;
            if (!f) continue;
            fv = cJSON_GetObjectItemCaseSensitive(f, "feature");
            cv = cJSON_GetObjectItemCaseSensitive(f, "count");
            if (fv && cJSON_IsString(fv) && fv->valuestring) name = fv->valuestring;
            if (cv && cJSON_IsNumber(cv)) cnt = (int)cv->valuedouble;
            WjSbAdd(&b, "%s%s %d 条", i ? "、" : "", name[0] ? name : "未知功能", cnt);
        }
    }
    nstep = steps ? cJSON_GetArraySize(steps) : 0;
    if (nstep > 0) {
        max_step = nstep > 6 ? 6 : nstep;
        WjSbAdd(&b, "。最近步骤：");
        for (int i = 0; i < max_step; i++) {
            cJSON* s = cJSON_GetArrayItem(steps, i);
            const char* feat = "";
            const char* stp = "";
            const char* status = "";
            const char* at = "";
            const char* dev = "";
            cJSON* v;
            if (!s) continue;
            v = cJSON_GetObjectItemCaseSensitive(s, "feature");
            if (v && cJSON_IsString(v) && v->valuestring) feat = v->valuestring;
            v = cJSON_GetObjectItemCaseSensitive(s, "step");
            if (v && cJSON_IsString(v) && v->valuestring) stp = v->valuestring;
            v = cJSON_GetObjectItemCaseSensitive(s, "status");
            if (v && cJSON_IsString(v) && v->valuestring) status = v->valuestring;
            v = cJSON_GetObjectItemCaseSensitive(s, "created_at");
            if (v && cJSON_IsString(v) && v->valuestring) at = v->valuestring;
            v = cJSON_GetObjectItemCaseSensitive(s, "device_name");
            if (v && cJSON_IsString(v) && v->valuestring) dev = v->valuestring;
            WjSbAdd(&b, "%s%d) [%s] %s/%s（%s）%s%s", i ? "；" : "",
                    i + 1, at[0] ? at : "时间未知", feat[0] ? feat : "未分类",
                    stp[0] ? stp : "未命名步骤", status[0] ? status : "状态未知",
                    dev[0] ? "，设备：" : "", dev[0] ? dev : "");
        }
    }
    if (nstep == 0 && total == 0) {
        WjSbAdd(&b, "，暂无步骤记录。");
    } else {
        WjSbAdd(&b, "。");
    }
    return buf;
}

static int WjExtractSummaryFromLlm(const char* raw, char* out, int cap) {
    cJSON* root = NULL;
    int ok = 0;
    if (!raw || !raw[0] || !out || cap <= 0) return 0;
    out[0] = 0;
    root = cJSON_Parse(raw);
    if (!root) {
        const char* a = strchr(raw, '{');
        const char* b = strrchr(raw, '}');
        if (a && b && b > a) {
            int n = (int)(b - a + 1);
            char* tmp = (char*)malloc((size_t)n + 1);
            if (tmp) {
                memcpy(tmp, a, (size_t)n);
                tmp[n] = 0;
                root = cJSON_Parse(tmp);
                free(tmp);
            }
        }
    }
    if (root && cJSON_IsObject(root)) {
        cJSON* v = cJSON_GetObjectItemCaseSensitive(root, "summary_text");
        if (!v) v = cJSON_GetObjectItemCaseSensitive(root, "summary");
        if (!v) v = cJSON_GetObjectItemCaseSensitive(root, "text");
        if (v && cJSON_IsString(v) && v->valuestring && v->valuestring[0]) {
            WjCleanField(v->valuestring, out, cap, 0);
            ok = out[0] ? 1 : 0;
        }
    }
    if (root) cJSON_Delete(root);
    return ok;
}

char* WenjianSummaryJson(const char* case_in, int limit, int* http_status) {
    char cid[WJ_CASE_CAP] = "";
    char ctitle[WJ_CASETITLE_CAP] = "";
    char cno[128] = "";
    int total = 0;
    int has_case = 0;
    cJSON* features = NULL;
    cJSON* steps = NULL;
    char* rule_text = NULL;
    char* final_text = NULL;
    int llm_used = 0;
    char gen_at[WJ_TIME_CAP];
    cJSON* o = NULL;
    char* out = NULL;

    if (http_status) *http_status = 200;
    if (limit <= 0) limit = 20;
    if (limit > 100) limit = 100;

    DbLock();
    WenjianEnsureTables();
    if (!g_db) { DbUnlock(); return WjErrJson("E_INTERNAL", "数据库未就绪", 500, http_status); }
    if (case_in && case_in[0]) {
        char* rc = WjResolveCase(case_in);
        if (!rc || !rc[0]) {
            free(rc);
            DbUnlock();
            return WjErrJson("E_CASE_NOT_FOUND", "案件不存在", 404, http_status);
        }
        WjClipUtf8(cid, (int)sizeof(cid), rc);
        free(rc);
        has_case = 1;
        {
            char* tt = DbScalar("SELECT COALESCE(title,'') FROM cases WHERE id=? LIMIT 1",
                                (const char*[]){ cid }, 1);
            if (tt) WjCleanField(tt, ctitle, (int)sizeof(ctitle), 1);
            free(tt);
            tt = DbScalar("SELECT COALESCE(case_no,'') FROM cases WHERE id=? LIMIT 1",
                          (const char*[]){ cid }, 1);
            if (tt) WjCleanField(tt, cno, (int)sizeof(cno), 1);
            free(tt);
        }
    }

    {
        const char* ps[1];
        int np = 0;
        if (has_case) { ps[0] = cid; np = 1; }
        total = has_case
            ? DbInt("SELECT COUNT(*) FROM wenjian_steps WHERE COALESCE(linked_case_id,'')=?", ps, np)
            : DbInt("SELECT COUNT(*) FROM wenjian_steps", NULL, 0);
    }

    features = cJSON_CreateArray();
    if (features) {
        sqlite3_stmt* st = NULL;
        const char* sql = has_case
            ? "SELECT COALESCE(feature,''),COUNT(*) FROM wenjian_steps WHERE COALESCE(linked_case_id,'')=? "
              "GROUP BY COALESCE(feature,'') ORDER BY COUNT(*) DESC, COALESCE(feature,'') ASC LIMIT 50"
            : "SELECT COALESCE(feature,''),COUNT(*) FROM wenjian_steps "
              "GROUP BY COALESCE(feature,'') ORDER BY COUNT(*) DESC, COALESCE(feature,'') ASC LIMIT 50";
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            if (has_case) S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* fo = cJSON_CreateObject();
                if (!fo) continue;
                cJSON_AddStringToObject(fo, "feature", WjTxt(st, 0));
                cJSON_AddNumberToObject(fo, "count", S.column_int(st, 1));
                cJSON_AddItemToArray(features, fo);
            }
            S.finalize(st);
        }
    }

    steps = cJSON_CreateArray();
    if (steps) {
        char sql[1200];
        sqlite3_stmt* st = NULL;
        if (has_case) {
            _snprintf(sql, sizeof(sql), "SELECT %s FROM wenjian_steps "
                      "WHERE COALESCE(linked_case_id,'')=? "
                      "ORDER BY datetime(COALESCE(NULLIF(created_at,''),received_at)) DESC, rowid DESC LIMIT ?",
                      WJ_SELECT_COLS);
        } else {
            _snprintf(sql, sizeof(sql), "SELECT %s FROM wenjian_steps "
                      "ORDER BY datetime(COALESCE(NULLIF(created_at,''),received_at)) DESC, rowid DESC LIMIT ?",
                      WJ_SELECT_COLS);
        }
        sql[sizeof(sql) - 1] = 0;
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            int p = 1;
            if (has_case) { S.bind_text(st, p++, cid, -1, SQLITE_TRANSIENT); }
            S.bind_int64(st, p, limit);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* row = WjStepRowJson(st);
                if (row) cJSON_AddItemToArray(steps, row);
            }
            S.finalize(st);
        }
    }
    DbUnlock();

    /* 规则摘要：始终先基于真实数据构建，作为 LLM 不可用/失败时的可靠回退 */
    rule_text = WjBuildRuleSummary(ctitle, cno, total, features, steps);

    /* LLM 摘要：不持 DbLock；仅在配置 DeepSeek 且未设置测试开关时尝试 */
    {
        int try_llm = 0;
        char envv[16] = "";
        if (GetEnvironmentVariableA("XIZHAO_WENJIAN_NO_LLM", envv, sizeof(envv)) > 0 &&
            envv[0] && strcmp(envv, "0") != 0) {
            try_llm = 0;
        } else if (AiHasDeepSeek()) {
            try_llm = 1;
        }
        if (try_llm && total > 0) {
            static const char* WJ_LLM_SYS =
                "你是公安机关办案辅助系统的信息整理助手。请仅根据用户提供的闻简设备操作步骤记录，"
                "生成客观简洁的中文摘要：必须包含案件名称、步骤总数、主要功能模块和最近关键操作；"
                "严禁编造输入中未出现的事实、人员、证据、时间或结论。"
                "只输出严格 JSON 对象：{\"summary_text\":\"不超过400字的中文摘要\"}。";
            int pcap = 16000;
            char* prompt = (char*)malloc((size_t)pcap);
            char* llm_out = (char*)malloc(32768);
            if (prompt) {
                WjSb pb;
                int nstep, max_use;
                WjSbInit(&pb, prompt, pcap);
                WjSbAdd(&pb, "案件：%s", ctitle[0] ? ctitle : "（未指定案件）");
                if (cno[0]) WjSbAdd(&pb, "（案号：%s）", cno);
                WjSbAdd(&pb, "\n步骤总数：%d\n", total);
                WjSbAdd(&pb, "功能分布：\n");
                nstep = features ? cJSON_GetArraySize(features) : 0;
                for (int i = 0; i < nstep && i < 20; i++) {
                    cJSON* f = cJSON_GetArrayItem(features, i);
                    cJSON* fv = f ? cJSON_GetObjectItemCaseSensitive(f, "feature") : NULL;
                    cJSON* cv = f ? cJSON_GetObjectItemCaseSensitive(f, "count") : NULL;
                    WjSbAdd(&pb, "- %s：%d 条\n",
                            (fv && cJSON_IsString(fv) && fv->valuestring) ? fv->valuestring : "未分类",
                            (cv && cJSON_IsNumber(cv)) ? (int)cv->valuedouble : 0);
                }
                WjSbAdd(&pb, "最近步骤（按时间倒序，共 %d 条）：\n", steps ? cJSON_GetArraySize(steps) : 0);
                nstep = steps ? cJSON_GetArraySize(steps) : 0;
                max_use = nstep > 30 ? 30 : nstep;
                for (int i = 0; i < max_use; i++) {
                    cJSON* s = cJSON_GetArrayItem(steps, i);
                    cJSON* v;
                    const char* sid = ""; const char* feat = ""; const char* stp = "";
                    const char* st = ""; const char* at = ""; const char* dn = ""; const char* dj = "";
                    char dbuf[240];
                    if (!s) continue;
                    v = cJSON_GetObjectItemCaseSensitive(s, "step_id");
                    if (v && cJSON_IsString(v) && v->valuestring) sid = v->valuestring;
                    v = cJSON_GetObjectItemCaseSensitive(s, "feature");
                    if (v && cJSON_IsString(v) && v->valuestring) feat = v->valuestring;
                    v = cJSON_GetObjectItemCaseSensitive(s, "step");
                    if (v && cJSON_IsString(v) && v->valuestring) stp = v->valuestring;
                    v = cJSON_GetObjectItemCaseSensitive(s, "status");
                    if (v && cJSON_IsString(v) && v->valuestring) st = v->valuestring;
                    v = cJSON_GetObjectItemCaseSensitive(s, "created_at");
                    if (v && cJSON_IsString(v) && v->valuestring) at = v->valuestring;
                    v = cJSON_GetObjectItemCaseSensitive(s, "device_name");
                    if (v && cJSON_IsString(v) && v->valuestring) dn = v->valuestring;
                    v = cJSON_GetObjectItemCaseSensitive(s, "detail_json");
                    if (v && cJSON_IsString(v) && v->valuestring) dj = v->valuestring;
                    WjClipUtf8(dbuf, (int)sizeof(dbuf), dj);
                    WjSbAdd(&pb, "%d) step_id=%s 时间=%s 设备=%s 功能=%s 步骤=%s 状态=%s 详情=%s\n",
                            i + 1, sid[0] ? sid : "-", at[0] ? at : "-", dn[0] ? dn : "-",
                            feat[0] ? feat : "-", stp[0] ? stp : "-", st[0] ? st : "-",
                            dbuf[0] ? dbuf : "-");
                }
            }
            if (prompt && llm_out) {
                char err[256] = "";
                llm_out[0] = 0;
                if (AiJsonSimpleRole("summary", "", WJ_LLM_SYS, prompt, llm_out, 32768, err, (int)sizeof(err))) {
                    char tmp[2048];
                    if (WjExtractSummaryFromLlm(llm_out, tmp, (int)sizeof(tmp)) && tmp[0]) {
                        final_text = _strdup(tmp);
                        if (final_text) llm_used = 1;
                    }
                }
            }
            free(prompt);
            free(llm_out);
        }
    }
    if (!final_text) final_text = rule_text ? _strdup(rule_text) : _strdup("");
    free(rule_text);

    NowStr(gen_at, sizeof(gen_at));
    o = cJSON_CreateObject();
    if (!o) {
        free(final_text);
        if (features) cJSON_Delete(features);
        if (steps) cJSON_Delete(steps);
        return WjErrJson("E_INTERNAL", "内存不足", 500, http_status);
    }
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddStringToObject(o, "case_id", cid);
    if (ctitle[0]) cJSON_AddStringToObject(o, "case_title", ctitle);
    if (cno[0]) cJSON_AddStringToObject(o, "case_no", cno);
    cJSON_AddNumberToObject(o, "total", total);
    cJSON_AddItemToObject(o, "features", features ? features : cJSON_CreateArray());
    cJSON_AddItemToObject(o, "steps", steps ? steps : cJSON_CreateArray());
    cJSON_AddStringToObject(o, "summary_text", final_text ? final_text : "");
    cJSON_AddStringToObject(o, "generated_at", gen_at);
    cJSON_AddBoolToObject(o, "llm", llm_used);
    free(final_text);
    out = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return out ? out : WjErrJson("E_INTERNAL", "序列化失败", 500, http_status);
}

/* ---- POST /wenjian/steps/link -------------------------------------------- */

char* WenjianStepsLinkJson(cJSON* req, int* http_status) {
    char case_in[WJ_CASE_CAP] = "";
    char cid[WJ_CASE_CAP] = "";
    char ids[WJ_MAX_LINK_IDS][WJ_STEPID_CAP];
    int n = 0;
    int linked = 0;
    cJSON* arr;
    char first_step[WJ_STEPID_CAP] = "";

    if (http_status) *http_status = 200;
    if (!req || !cJSON_IsObject(req))
        return WjErrJson("E_BAD_REQUEST", "请求体必须是 JSON 对象", 400, http_status);
    WjJText(req, "case_id", case_in, (int)sizeof(case_in), 1);
    if (!case_in[0]) return WjErrJson("E_BAD_REQUEST", "缺少 case_id", 400, http_status);

    arr = cJSON_GetObjectItemCaseSensitive(req, "step_ids");
    if (!arr) arr = cJSON_GetObjectItemCaseSensitive(req, "stepIds");
    if (!arr || !cJSON_IsArray(arr) || cJSON_GetArraySize(arr) <= 0)
        return WjErrJson("E_BAD_REQUEST", "缺少 step_ids", 400, http_status);
    if (cJSON_GetArraySize(arr) > WJ_MAX_LINK_IDS)
        return WjErrJson("E_TOO_MANY", "单次最多关联 500 条步骤", 400, http_status);

    for (int i = 0; i < cJSON_GetArraySize(arr) && n < WJ_MAX_LINK_IDS; i++) {
        cJSON* it = cJSON_GetArrayItem(arr, i);
        char tmp[WJ_STEPID_CAP];
        tmp[0] = 0;
        if (it && cJSON_IsString(it) && it->valuestring) {
            WjCleanField(it->valuestring, tmp, (int)sizeof(tmp), 1);
        } else if (it && cJSON_IsNumber(it)) {
            _snprintf(tmp, sizeof(tmp), "%lld", (long long)it->valuedouble);
            tmp[sizeof(tmp) - 1] = 0;
        }
        if (!tmp[0]) continue;
        {
            int dup = 0;
            for (int k = 0; k < n; k++) if (strcmp(ids[k], tmp) == 0) { dup = 1; break; }
            if (dup) continue;
        }
        WjClipUtf8(ids[n], WJ_STEPID_CAP, tmp);
        if (ids[n][0]) n++;
    }
    if (n == 0) return WjErrJson("E_BAD_REQUEST", "step_ids 无效", 400, http_status);

    DbLock();
    WenjianEnsureTables();
    if (!g_db) { DbUnlock(); return WjErrJson("E_INTERNAL", "数据库未就绪", 500, http_status); }
    {
        char* rc = WjResolveCase(case_in);
        if (!rc || !rc[0]) {
            free(rc);
            DbUnlock();
            return WjErrJson("E_CASE_NOT_FOUND", "案件不存在", 404, http_status);
        }
        WjClipUtf8(cid, (int)sizeof(cid), rc);
        free(rc);
    }
    for (int i = 0; i < n; i++) {
        int ch = 0;
        if (!DbRunEx("UPDATE wenjian_steps SET linked_case_id=?, linked=1 WHERE step_id=?",
                     (const char*[]){ cid, ids[i] }, 2, &ch)) continue;
        if (ch > 0) {
            char* rj;
            linked++;
            if (!first_step[0]) WjClipUtf8(first_step, WJ_STEPID_CAP, ids[i]);
            rj = DbScalar("SELECT COALESCE(refs_json,'') FROM wenjian_steps WHERE step_id=? LIMIT 1",
                          (const char*[]){ ids[i] }, 1);
            if (rj) {
                if (rj[0]) {
                    WjSyncRefsCaseEmpty(rj, cid);
                    WjAutoDoneTodosLocked(cid, rj);
                }
                free(rj);
            }
        }
    }
    if (linked > 0) {
        /* 重新聚合该案步骤（含刚关联的步骤；由 digest_ref 去重更新同一记忆） */
        DbRun("UPDATE case_wenjian_digest_state SET last_rowid=0,last_at=0 WHERE case_id=?",
              (const char*[]){ cid }, 1);
    }
    DbUnlock();
    if (linked > 0) WjDigestCase(cid);

    {
        char detail[256];
        _snprintf(detail, sizeof(detail), "linked=%d step_id=%s", linked, first_step);
        detail[sizeof(detail) - 1] = 0;
        Audit("wenjian", "WENJIAN_STEPS_LINK", "wenjian_step", cid, detail);
        {
            cJSON* ep = cJSON_CreateObject();
            if (ep) {
                char* js;
                cJSON_AddStringToObject(ep, "case_id", cid);
                cJSON_AddNumberToObject(ep, "linked", linked);
                js = cJSON_PrintUnformatted(ep);
                cJSON_Delete(ep);
                if (js) { AgentApiPushEvent("wenjian.steps_linked", js); free(js); }
            }
        }
    }
    {
        cJSON* o = cJSON_CreateObject();
        char* out;
        if (!o) return WjErrJson("E_INTERNAL", "内存不足", 500, http_status);
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddNumberToObject(o, "linked", linked);
        out = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
        return out ? out : WjErrJson("E_INTERNAL", "序列化失败", 500, http_status);
    }
}

/* ---- 态势快照文本辅助 ---------------------------------------------------- */

void WenjianRecentStepsText(const char* device_id, const char* case_id, char* out, int cap, int max_steps) {
    WjSb b;
    int n = 0;
    sqlite3_stmt* st = NULL;
    (void)case_id;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!g_db || !device_id || !device_id[0]) return;
    if (max_steps <= 0) max_steps = 5;
    if (max_steps > 20) max_steps = 20;

    DbLock();
    WenjianEnsureTables();
    if (S.prepare_v2(g_db,
            "SELECT COALESCE(created_at,''),COALESCE(feature,''),COALESCE(step,''),"
            "COALESCE(status,''),COALESCE(linked_case_id,''),COALESCE(case_title,'') "
            "FROM wenjian_steps WHERE device_id=? "
            "ORDER BY datetime(COALESCE(NULLIF(created_at,''),received_at)) DESC, rowid DESC LIMIT ?",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, device_id, -1, SQLITE_TRANSIENT);
        S.bind_int64(st, 2, max_steps);
        WjSbInit(&b, out, cap);
        while (S.step(st) == SQLITE_ROW) {
            char feat[80], stp[160], at[32], cidb[80], ct[120];
            const char* status = WjTxt(st, 3);
            if (n == 0) WjSbAdd(&b, "[闻简最近步骤]\n");
            WjClipUtf8(at, (int)sizeof(at), WjTxt(st, 0));
            WjClipUtf8(feat, (int)sizeof(feat), WjTxt(st, 1));
            WjClipUtf8(stp, (int)sizeof(stp), WjTxt(st, 2));
            WjClipUtf8(cidb, (int)sizeof(cidb), WjTxt(st, 4));
            WjClipUtf8(ct, (int)sizeof(ct), WjTxt(st, 5));
            WjSbAdd(&b, "  - %s [%s] %s (%s)%s%s%s\n",
                    at[0] ? at : "时间未知", feat[0] ? feat : "未分类",
                    stp[0] ? stp : "未命名步骤", (status && status[0]) ? status : "unknown",
                    cidb[0] ? " case_id=" : "", cidb[0] ? cidb : "",
                    ct[0] ? ct : "");
            n++;
        }
        S.finalize(st);
    }
    DbUnlock();
}

/* ---- GET /case/wenjian-timeline：按时间倒序合并步骤与整理摘要 ------------ */

static const char* WjJsonAt(cJSON* o) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, "at") : NULL;
    if (v && cJSON_IsString(v) && v->valuestring) return v->valuestring;
    return "";
}

char* WenjianTimelineJson(const char* case_in, int limit, int* http_status) {
    char cid[WJ_CASE_CAP] = "";
    cJSON* root = NULL;
    cJSON* arr = NULL;
    char* out = NULL;
    if (http_status) *http_status = 200;
    if (!case_in || !case_in[0])
        return WjErrJson("E_BAD_REQUEST", "缺少 case_id", 400, http_status);
    if (limit <= 0) limit = 100;
    if (limit > 500) limit = 500;

    DbLock();
    WenjianEnsureTables();
    if (!g_db) { DbUnlock(); return WjErrJson("E_INTERNAL", "数据库未就绪", 500, http_status); }
    {
        char* rc = WjResolveCase(case_in);
        if (!rc || !rc[0]) {
            free(rc);
            DbUnlock();
            return WjErrJson("E_CASE_NOT_FOUND", "案件不存在", 404, http_status);
        }
        WjClipUtf8(cid, (int)sizeof(cid), rc);
        free(rc);
    }
    arr = cJSON_CreateArray();
    if (!arr) { DbUnlock(); return WjErrJson("E_INTERNAL", "内存不足", 500, http_status); }
    /* 闻简步骤 */
    {
        sqlite3_stmt* st = NULL;
        char sql[1200];
        _snprintf(sql, sizeof(sql),
                  "SELECT %s FROM wenjian_steps WHERE linked=1 AND linked_case_id=? "
                  "ORDER BY datetime(COALESCE(NULLIF(created_at,''),received_at)) DESC, rowid DESC LIMIT ?",
                  WJ_SELECT_COLS);
        sql[sizeof(sql) - 1] = 0;
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            S.bind_int64(st, 2, limit);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* row = WjStepRowJson(st);
                if (!row) continue;
                cJSON_AddStringToObject(row, "type", "step");
                {
                    const char* ca = WjTxt(st, 11);
                    const char* ra = WjTxt(st, 12);
                    cJSON_AddStringToObject(row, "at", ca[0] ? ca : ra);
                }
                cJSON_AddItemToArray(arr, row);
            }
            S.finalize(st);
        }
    }
    /* 整理摘要（case_memory source=wenjian kind=summary） */
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(title,''),COALESCE(content,''),COALESCE(ref_id,''),"
                "COALESCE(CAST(importance AS TEXT),'0.5'),COALESCE(tags,''),"
                "COALESCE(created_at,''),COALESCE(updated_at,''),COALESCE(access_count,0) "
                "FROM case_memory WHERE case_id=? AND source='wenjian' AND kind='summary' "
                "ORDER BY updated_at DESC, created_at DESC, rowid DESC LIMIT ?",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            S.bind_int64(st, 2, limit);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                if (!o) continue;
                cJSON_AddStringToObject(o, "type", "digest");
                cJSON_AddStringToObject(o, "id", WjTxt(st, 0));
                cJSON_AddStringToObject(o, "title", WjTxt(st, 1));
                cJSON_AddStringToObject(o, "content", WjTxt(st, 2));
                cJSON_AddStringToObject(o, "ref_id", WjTxt(st, 3));
                cJSON_AddNumberToObject(o, "importance", atof(WjTxt(st, 4)));
                cJSON_AddStringToObject(o, "tags", WjTxt(st, 5));
                cJSON_AddStringToObject(o, "created_at", WjTxt(st, 6));
                cJSON_AddStringToObject(o, "updated_at", WjTxt(st, 7));
                cJSON_AddNumberToObject(o, "access_count", S.column_int(st, 8));
                cJSON_AddStringToObject(o, "source", "wenjian");
                {
                    const char* ua = WjTxt(st, 7);
                    const char* ca = WjTxt(st, 6);
                    cJSON_AddStringToObject(o, "at", ua[0] ? ua : ca);
                }
                cJSON_AddItemToArray(arr, o);
            }
            S.finalize(st);
        }
    }
    DbUnlock();

    /* 按 at 倒序排序（插入排序，稳定；时间格式统一 YYYY-MM-DD HH:MM:SS）。
     * 先摘出当前元素，再在已排序前缀中找到插入位置，直接插回；避免反复移动导致顺序错乱/丢项。 */
    {
        int n = cJSON_GetArraySize(arr);
        for (int i = 1; i < n; i++) {
            cJSON* key = cJSON_DetachItemFromArray(arr, i);
            const char* kat;
            int pos;
            if (!key) continue;
            kat = WjJsonAt(key);
            pos = i;
            while (pos > 0) {
                cJSON* cur = cJSON_GetArrayItem(arr, pos - 1);
                if (strcmp(WjJsonAt(cur), kat) >= 0) break;
                pos--;
            }
            if (!cJSON_InsertItemInArray(arr, pos, key)) cJSON_Delete(key);
        }
    }

    root = cJSON_CreateObject();
    if (!root) { cJSON_Delete(arr); return WjErrJson("E_INTERNAL", "内存不足", 500, http_status); }
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddStringToObject(root, "case_id", cid);
    cJSON_AddNumberToObject(root, "count", cJSON_GetArraySize(arr));
    cJSON_AddNumberToObject(root, "limit", limit);
    cJSON_AddItemToObject(root, "timeline", arr);
    out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out ? out : WjErrJson("E_INTERNAL", "序列化失败", 500, http_status);
}
