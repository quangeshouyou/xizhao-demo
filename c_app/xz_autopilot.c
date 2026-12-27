/* xz_autopilot.c - 犀照「Auto-Pilot 跨模块编排」（一句话 -> 大模型规划多步 -> 真实调用只读能力 -> 汇总报告 + 审计）
 *
 * 入口：
 *   char* XzAutopilotPlan(const char* req_json, char* err, int err_cap);  （只读规划，建议 POST /autopilot/plan）
 *   char* XzAutopilotRun(const char* req_json, char* err, int err_cap);   （执行 + 写审计，建议 POST /autopilot/run）
 *
 * 详细契约见 xz_autopilot.h。要点：
 *   - 白名单 10 个只读能力（见 AP_CAPS 表）：全部真实调用既有 C 模块入口，失败如实标 error 并继续。
 *   - 规划/汇总均真实调用 AiJsonSimpleRoleMax；解析失败/截断时以 8192 + 更严格提示重试 1 次。
 *   - 汇总失败由 C 侧拼装客观报告并标记 ai_summary_used=false，不编造。
 *   - 审计：Audit(actor, "AUTOPILOT_RUN", "autopilot", case_id或"global", detail) 真实写 audit_events。
 *   - 只编排只读能力，不执行写入类操作；不调用本模块自身。
 *
 * 兼容：C99 / OHOS clang（不出现多字节字符常量；仅普通 UTF-8 字符串字面量；
 *       Windows 专属 API 均以 #ifdef _WIN32 保护；除两个入口外所有辅助函数均为 static）。 */

#define _CRT_SECURE_NO_WARNINGS
#ifndef _WIN32
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include "db.h"
#include "cJSON.h"
#include "ai.h"
#include "xz_autopilot.h"
#include "xz_deadlinewatch.h"
#include "xz_reconqa.h"
#include "xz_proactive.h"
#include "xz_memkg.h"
#include "xz_clues.h"
#include "xz_caseaudit.h"
#include "xz_casefile.h"
#include "xz_evidgaps.h"
#include "xz_casebrief.h"
#include "xz_actionsuggest.h"
#include "xz_portrait.h"

#define AP_MODEL_OUT_CAP   (64 * 1024)
#define AP_MAX_STEPS_HARD  4
#define AP_DEFAULT_STEPS   3
#define AP_TEXT_MAX        500
#define AP_CASE_MAX        128
#define AP_ACTOR_MAX       64
#define AP_EXCERPT_MAX     300
#define AP_REPORT_MAX      6000
#define AP_MAX_LIST        6
#define AP_SUMMARY_INPUT_MAX 10000

/* ================= 能力白名单（只读） ================= */
typedef char* (*ApCapFn)(const char*, char*, int);

/* 模拟画像台账（只读 SQL，不含 AI 生成/写库） */
static char* ApPortraitList(const char* req, char* err, int ecap) {
    return XzPortraitAction("list", req ? req : "{}", err, ecap);
}
/* 画像详情：读取后剥离图片 base64，避免大图片进入步骤结果/汇总输入 */
static char* ApPortraitGet(const char* req, char* err, int ecap) {
    char* out = XzPortraitAction("get", req ? req : "{}", err, ecap);
    cJSON* o;
    cJSON* po;
    char* s;
    if (!out) return NULL;
    o = cJSON_Parse(out);
    free(out);
    if (!o) return _strdup("{\"ok\":false,\"message\":\"画像详情返回不是合法 JSON\"}");
    po = cJSON_GetObjectItemCaseSensitive(o, "portrait");
    if (po && cJSON_IsObject(po)) {
        cJSON_DeleteItemFromObjectCaseSensitive(po, "png_b64");
        cJSON_AddBoolToObject(po, "png_stripped", 1);
    }
    s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s ? s : _strdup("{\"ok\":false,\"message\":\"画像详情序列化失败\"}");
}
/* 口述抽取画像结构化特征（只调用大模型抽取，不写库） */
static char* ApPortraitFeatures(const char* req, char* err, int ecap) {
    return XzPortraitAction("ai_features", req ? req : "{}", err, ecap);
}
/* 画像图像生成配置只读查看（强制空请求，不写入配置/密钥） */
static char* ApPortraitConfig(const char* req, char* err, int ecap) {
    (void)req;
    return XzPortraitAction("config", "{}", err, ecap);
}

typedef struct {
    const char* name;
    const char* label;
    const char* desc;
    const char* args_hint;
    ApCapFn fn;
    const char* str_keys;      /* 顶层字符串参数白名单（空格分隔） */
    const char* num_keys;      /* 顶层数字参数白名单 */
    const char* bool_keys;     /* 顶层布尔参数白名单 */
    const char* opt_num_keys;  /* options 对象内数字参数白名单 */
    const char* opt_bool_keys; /* options 对象内布尔参数白名单 */
} ApCap;

static const ApCap AP_CAPS[] = {
    { "deadline_watch", "期限督办",
      "法定期限督办：只读检查案件期限节点，按逾期/紧急程度分级并给出清单。",
      "可选 horizon_hours(数字,默认168) include_done(布尔) use_ai(布尔,设 false 更快)",
      XzDeadlineWatch, "", "horizon_hours", "include_done use_ai", "", "" },
    { "recon_qa", "重建质检",
      "现场重建/扫描/照片建模质量检查与补拍建议（确定性）。",
      "可选 options.use_ai(布尔,默认 false) options.include_fragments(布尔)",
      XzReconQa, "", "", "", "", "use_ai include_fragments" },
    { "proactive_scan", "主动提醒扫描",
      "主动扫描期限/待办/冲突/证据/文书/重建等风险提醒（纯确定性，最快）。",
      "可选 limit(数字) options.horizon_hours(数字) options.todo_timeout_hours(数字) options.include_acked(布尔)",
      XzProactiveScan, "", "limit", "", "horizon_hours todo_timeout_hours", "include_acked" },
    { "mem_search", "记忆检索",
      "按关键词检索案件长期记忆库（纯 SQL，不调用大模型）。",
      "可选 q(字符串关键词) kind(字符串) source(字符串) limit(数字)",
      XzMemSearch, "q kind source", "limit", "", "", "" },
    { "clues_list", "线索列表",
      "列出案件询问线索时间线（纯 SQL）。",
      "可选 limit(数字) offset(数字) modality(字符串) kind(字符串) q(字符串) order(字符串 asc或desc) since(字符串) until(字符串) session_id(字符串)",
      XzCluesList, "modality kind q order since until session_id", "limit offset", "", "", "" },
    { "case_audit", "案件终检",
      "案件终检清单：证据/保管链/期限/冲突/文书/时间线/讯问质量等分维度体检与整改建议。",
      "可选 options.use_ai(布尔,设 false 只做确定性终检更快)",
      XzCaseAudit, "", "", "", "", "use_ai" },
    { "case_file", "卷宗组卷体检",
      "卷宗一键组卷与归档缺项体检。",
      "可选 options.use_ai(布尔,设 false 更快) options.include_pages(布尔)",
      XzCaseFile, "", "", "", "", "use_ai include_pages" },
    { "evidence_gaps", "待补证据清单",
      "基于真实案件数据生成待补证据清单（调用大模型，含可核对引用）。",
      "可选 focus(字符串,关注方向)",
      XzEvidGaps, "focus", "", "", "", "" },
    { "case_brief", "案件一页纸简报",
      "生成案件一页纸简报（调用大模型，含可核对引用）。",
      "可选 focus(字符串,关注重点)",
      XzCaseBrief, "focus", "", "", "", "" },
    { "actions_suggest", "今日行动建议",
      "汇总期限/待办/问题/线索给出排序后的今日行动建议（调用大模型）。",
      "可选 limit(数字,1-15)",
      XzActionSuggest, "", "limit", "", "", "" },
    { "portrait_list", "画像与还原图台账",
      "列出案件已保存的模拟画像/现场还原图（嫌疑人、车辆、物证、现场还原；纯 SQL，不调用大模型）。",
      "可选 target_type(字符串 suspect/vehicle/evidence/scene) limit(数字)",
      ApPortraitList, "target_type", "limit", "", "", "" },
    { "portrait_get", "画像详情",
      "读取一张已保存模拟画像/还原图的类型、名称、特征 JSON、备注、SHA-256 与证据关联（不含图片 base64；纯 SQL）。",
      "必填 id(字符串，来自 portrait_list 或请求上下文 case_portraits)",
      ApPortraitGet, "id", "", "", "", "" },
    { "portrait_ai_features", "口述抽取画像特征",
      "按目击者/群众口述抽取模拟画像结构化特征（调用已配置大模型抽取，只抽取不编造，不写库）。",
      "必填 text(字符串，口述原文) 可选 target_type(字符串 suspect/vehicle/evidence/scene)",
      ApPortraitFeatures, "text target_type", "", "", "", "" },
    { "portrait_config", "画像图像配置状态",
      "只读查看模拟画像图像生成配置状态（has_key/model/base/edit_model/local_engine，不返回也不修改密钥）。",
      "无参数（仅只读查看）",
      ApPortraitConfig, "", "", "", "", "" }
};
#define AP_CAP_N ((int)(sizeof(AP_CAPS) / sizeof(AP_CAPS[0])))

/* ================= 通用工具 ================= */
static void set_err(char* err, int err_cap, const char* msg) {
    if (err && err_cap > 0) snprintf(err, (size_t)err_cap, "%s", msg ? msg : "");
}

static char* ap_err_json(const char* tool, const char* code, const char* msg, char* err, int err_cap) {
    cJSON* r;
    char* out;
    set_err(err, err_cap, msg);
    r = cJSON_CreateObject();
    if (!r) return NULL;
    cJSON_AddBoolToObject(r, "ok", 0);
    cJSON_AddStringToObject(r, "tool", tool ? tool : "autopilot");
    cJSON_AddStringToObject(r, "code", code ? code : "ERROR");
    cJSON_AddStringToObject(r, "message", msg ? msg : "未知错误");
    out = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return out;
}

static cJSON* ap_obj_get(cJSON* o, const char* k) {
    return (o && cJSON_IsObject(o)) ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
}

static const char* ap_jstr(cJSON* o, const char* k) {
    cJSON* v = ap_obj_get(o, k);
    if (v && cJSON_IsString(v) && v->valuestring) return v->valuestring;
    return "";
}

static int ap_is_blank(const char* s) {
    if (!s) return 1;
    while (*s) {
        if (*s != ' ' && *s != '\t' && *s != '\r' && *s != '\n') return 0;
        s++;
    }
    return 1;
}

/* UTF-8 安全截断 + 控制字符清洗：最多写 max_bytes 字节（保证不切坏汉字） */
static void clip_utf8(char* dst, size_t cap, const char* src, size_t max_bytes) {
    size_t i = 0, j = 0;
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src) return;
    if (max_bytes > cap - 1) max_bytes = cap - 1;
    while (src[i] && j < max_bytes) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x20 || c == 0x7f) {
            dst[j++] = ' ';
            i++;
            continue;
        }
        if (c < 0x80) {
            dst[j++] = (char)c;
            i++;
            continue;
        }
        {
            size_t need = 0, k;
            if ((c & 0xE0) == 0xC0) need = 2;
            else if ((c & 0xF0) == 0xE0) need = 3;
            else if ((c & 0xF8) == 0xF0) need = 4;
            else { i++; continue; }
            if (j + need > max_bytes) break;
            for (k = 1; k < need; k++) {
                unsigned char cc = (unsigned char)src[i + k];
                if (cc == 0 || (cc & 0xC0) != 0x80) break;
            }
            if (k < need) { i++; continue; }
            memcpy(dst + j, src + i, need);
            j += need;
            i += need;
        }
    }
    dst[j] = '\0';
}

/* 去首尾空白后按 UTF-8 边界截断到 max_bytes；*clipped 置 1 表示源串超过上限发生截断 */
static int trim_clip(const char* src, size_t max_bytes, char* dst, size_t cap, int* clipped) {
    char pre[4096];
    char buff[4096];
    char* p;
    size_t n;
    if (clipped) *clipped = 0;
    if (!dst || cap == 0) return 0;
    dst[0] = '\0';
    if (!src) return 0;
    if (max_bytes > sizeof(pre) - 2) max_bytes = sizeof(pre) - 2;
    clip_utf8(pre, sizeof(pre), src, max_bytes + 1);
    p = pre;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    n = strlen(p);
    while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t' || p[n - 1] == '\r' || p[n - 1] == '\n')) p[--n] = '\0';
    if (!n) return 0;
    if (n > max_bytes) {
        if (clipped) *clipped = 1;
        clip_utf8(buff, sizeof(buff), p, max_bytes);
        n = strlen(buff);
        while (n > 0 && (buff[n - 1] == ' ' || buff[n - 1] == '\t' || buff[n - 1] == '\r' || buff[n - 1] == '\n')) buff[--n] = '\0';
        snprintf(dst, cap, "%s", buff);
    } else {
        snprintf(dst, cap, "%s", p);
    }
    return dst[0] ? 1 : 0;
}

/* 字符串追加（带长度保护） */
static void sappend(char* buf, size_t cap, const char* s) {
    size_t n;
    if (!buf || cap == 0 || !s || !s[0]) return;
    n = strlen(buf);
    if (n + 1 >= cap) return;
    snprintf(buf + n, cap - n, "%s", s);
}

static void ap_warn_add(cJSON* warnings, const char* fmt, ...) {
    char buf[400];
    va_list ap;
    if (!warnings || !cJSON_IsArray(warnings) || !fmt) return;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    buf[sizeof(buf) - 1] = '\0';
    cJSON_AddItemToArray(warnings, cJSON_CreateString(buf));
}

/* 毫秒计时：Windows 用 GetTickCount64；其他平台用 CLOCK_MONOTONIC */
static long long ap_now_ms(void) {
#ifdef _WIN32
    return (long long)GetTickCount64();
#else
    {
        struct timespec ts;
        if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
            return (long long)ts.tv_sec * 1000LL + (long long)ts.tv_nsec / 1000000LL;
        return (long long)time(NULL) * 1000LL;
    }
#endif
}

static void ap_fail(char* code_out, int code_cap, char* msg_out, int msg_cap, const char* code, const char* msg) {
    if (code_out && code_cap > 0) snprintf(code_out, (size_t)code_cap, "%s", code ? code : "LLM_ERROR");
    if (msg_out && msg_cap > 0) snprintf(msg_out, (size_t)msg_cap, "%s", msg ? msg : "");
}

/* 剥离 ``` / ```json 代码块围栏与首尾空白（原地修改） */
static char* ap_trim_ws(char* s) {
    size_t n;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) s[--n] = '\0';
    return s;
}

static char* ap_strip_code_fence(char* s) {
    char* p = ap_trim_ws(s);
    if (strncmp(p, "```", 3) == 0) {
        char* nl = strchr(p, '\n');
        if (nl) p = nl + 1;
        else p = p + 3;
        p = ap_trim_ws(p);
        {
            size_t n = strlen(p);
            if (n >= 3 && strcmp(p + n - 3, "```") == 0) {
                p[n - 3] = '\0';
                p = ap_trim_ws(p);
            } else {
                char* last = NULL;
                char* q = p;
                while ((q = strstr(q, "```")) != NULL) { last = q; q += 3; }
                if (last) { *last = '\0'; p = ap_trim_ws(p); }
            }
        }
    }
    return p;
}

/* 容错解析：先直接解析，失败则提取首 { 到末 } 的子串再解析 */
static cJSON* ap_parse_model_json(char* cleaned) {
    cJSON* p = cJSON_Parse(cleaned);
    if (p && cJSON_IsObject(p)) return p;
    if (p) cJSON_Delete(p);
    {
        char* a = strchr(cleaned, '{');
        char* b = strrchr(cleaned, '}');
        if (a && b && b > a) {
            char save = b[1];
            b[1] = '\0';
            p = cJSON_Parse(a);
            b[1] = save;
            if (p && cJSON_IsObject(p)) return p;
            if (p) cJSON_Delete(p);
        }
    }
    return NULL;
}

/* ================= 白名单与 args 过滤 ================= */
static const ApCap* ap_find_cap(const char* name) {
    char low[48];
    size_t n, k;
    int i;
    if (!name || !name[0]) return NULL;
    n = strlen(name);
    if (n >= sizeof(low)) n = sizeof(low) - 1;
    for (k = 0; k < n; k++) {
        char c = name[k];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c == '.' || c == '-') c = '_';
        low[k] = c;
    }
    low[n] = '\0';
    for (i = 0; i < AP_CAP_N; i++) {
        if (strcmp(AP_CAPS[i].name, low) == 0) return &AP_CAPS[i];
    }
    return NULL;
}

static int ap_key_in(const char* list, const char* key) {
    const char* p = list;
    size_t klen;
    if (!list || !key || !key[0]) return 0;
    klen = strlen(key);
    while (*p) {
        const char* q = p;
        size_t n;
        while (*q && *q != ' ') q++;
        n = (size_t)(q - p);
        if (n == klen && strncmp(p, key, n) == 0) return 1;
        p = *q ? q + 1 : q;
    }
    return 0;
}

static int ap_bool_val(cJSON* v, int* out) {
    if (!v) return 0;
    if (cJSON_IsBool(v)) { *out = cJSON_IsTrue(v) ? 1 : 0; return 1; }
    if (cJSON_IsNumber(v)) { *out = (v->valuedouble != 0) ? 1 : 0; return 1; }
    return 0;
}

/* 按 capability 白名单过滤 args 并强制/保留 case_id：
 *   - forced_case_id 非空 -> 覆盖为本次案件；
 *   - forced_case_id 为空 -> 若 args 中有字符串 case_id 则保留（供直接传 steps 的场景）。 */
static cJSON* ap_sanitize_args(const ApCap* cap, cJSON* in_args, const char* forced_case_id) {
    cJSON* out;
    char cid[160];
    cJSON* ch;
    if (!cap) return cJSON_CreateObject();
    out = cJSON_CreateObject();
    if (!out) return NULL;
    cid[0] = '\0';
    if (forced_case_id && forced_case_id[0]) {
        trim_clip(forced_case_id, AP_CASE_MAX, cid, sizeof(cid), NULL);
    } else if (in_args && cJSON_IsObject(in_args)) {
        cJSON* jc = cJSON_GetObjectItemCaseSensitive(in_args, "case_id");
        if (jc && cJSON_IsString(jc) && jc->valuestring) trim_clip(jc->valuestring, AP_CASE_MAX, cid, sizeof(cid), NULL);
    }
    if (cid[0]) cJSON_AddStringToObject(out, "case_id", cid);
    if (!in_args || !cJSON_IsObject(in_args)) return out;

    for (ch = in_args->child; ch; ch = ch->next) {
        const char* key = ch->string;
        if (!key || !key[0] || strcmp(key, "case_id") == 0) continue;
        if (strcmp(key, "options") == 0) {
            cJSON* opt = NULL;
            cJSON* och;
            if (!cJSON_IsObject(ch)) continue;
            for (och = ch->child; och; och = och->next) {
                const char* ok = och->string;
                int bv = 0;
                if (!ok || !ok[0]) continue;
                if (ap_key_in(cap->opt_bool_keys, ok) && ap_bool_val(och, &bv)) {
                    if (!opt) { opt = cJSON_CreateObject(); if (!opt) continue; }
                    cJSON_AddBoolToObject(opt, ok, bv ? 1 : 0);
                } else if (ap_key_in(cap->opt_num_keys, ok) && cJSON_IsNumber(och)) {
                    if (!opt) { opt = cJSON_CreateObject(); if (!opt) continue; }
                    cJSON_AddNumberToObject(opt, ok, och->valuedouble);
                }
            }
            if (opt) cJSON_AddItemToObject(out, "options", opt);
        } else if (ap_key_in(cap->str_keys, key) && cJSON_IsString(ch) && ch->valuestring) {
            char sb[400];
            if (trim_clip(ch->valuestring, 360, sb, sizeof(sb), NULL)) cJSON_AddStringToObject(out, key, sb);
        } else if (ap_key_in(cap->num_keys, key) && cJSON_IsNumber(ch)) {
            cJSON_AddNumberToObject(out, key, ch->valuedouble);
        } else if (ap_key_in(cap->bool_keys, key)) {
            int bv = 0;
            if (ap_bool_val(ch, &bv)) cJSON_AddBoolToObject(out, key, bv ? 1 : 0);
        }
        /* 其余字段一律丢弃 */
    }
    return out;
}

/* 由模型/请求的原始步骤对象构造规范化步骤 {capability,label,args,reason} */
static cJSON* ap_make_step(const ApCap* cap, cJSON* in_obj, const char* case_id) {
    cJSON* o = cJSON_CreateObject();
    cJSON* args;
    char lab[200];
    char rsn[400];
    if (!o || !cap) { if (o) cJSON_Delete(o); return NULL; }
    cJSON_AddStringToObject(o, "capability", cap->name);
    trim_clip(ap_jstr(in_obj, "label"), 60, lab, sizeof(lab), NULL);
    cJSON_AddStringToObject(o, "label", lab[0] ? lab : cap->label);
    args = ap_sanitize_args(cap, ap_obj_get(in_obj, "args"), case_id);
    if (!args) args = cJSON_CreateObject();
    if (args) cJSON_AddItemToObject(o, "args", args);
    trim_clip(ap_jstr(in_obj, "reason"), 200, rsn, sizeof(rsn), NULL);
    cJSON_AddStringToObject(o, "reason", rsn);
    return o;
}

/* 校验并规范化步骤数组：非法 capability 丢弃并记 warning；截断到 max_steps */
static cJSON* ap_sanitize_step_list(cJSON* in_steps, const char* case_id, int max_steps, cJSON* warnings) {
    cJSON* out = cJSON_CreateArray();
    int n, i, added = 0, truncated = 0;
    char capbuf[64];
    if (!out) return NULL;
    n = (in_steps && cJSON_IsArray(in_steps)) ? cJSON_GetArraySize(in_steps) : 0;
    for (i = 0; i < n; i++) {
        cJSON* it = cJSON_GetArrayItem(in_steps, i);
        const ApCap* cap;
        if (!it || !cJSON_IsObject(it)) {
            ap_warn_add(warnings, "忽略第 %d 个格式非法的步骤（不是 JSON 对象）", i + 1);
            continue;
        }
        trim_clip(ap_jstr(it, "capability"), 40, capbuf, sizeof(capbuf), NULL);
        cap = ap_find_cap(capbuf);
        if (!cap) {
            if (capbuf[0]) ap_warn_add(warnings, "忽略未知能力（不在白名单）：%s", capbuf);
            else ap_warn_add(warnings, "忽略第 %d 个缺少 capability 的步骤", i + 1);
            continue;
        }
        if (added >= max_steps) { truncated = 1; continue; }
        {
            cJSON* st = ap_make_step(cap, it, case_id);
            if (!st) continue;
            cJSON_AddItemToArray(out, st);
            added++;
        }
    }
    if (truncated) ap_warn_add(warnings, "步骤数超过 max_steps=%d，已截断", max_steps);
    return out;
}

/* 收集案件模拟画像/现场还原图摘要（不含 png_b64），供规划上下文参考；无画像或无表返回空数组 */
static cJSON* ap_collect_portraits(const char* case_id) {
    cJSON* arr = cJSON_CreateArray();
    char cid[160] = "";
    char fb[420];
    sqlite3_stmt* st = NULL;
    if (!arr) return NULL;
    if (!case_id || !case_id[0]) return arr;
    trim_clip(case_id, AP_CASE_MAX, cid, sizeof(cid), NULL);
    DbLock();
    if (g_db && S.prepare_v2(g_db, "SELECT COALESCE(id,'') FROM cases WHERE id=? OR case_no=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, cid, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            const unsigned char* v = S.column_text(st, 0);
            if (v && v[0]) trim_clip((const char*)v, 150, cid, sizeof(cid), NULL);
        }
        S.finalize(st);
        st = NULL;
    }
    if (g_db && cid[0] && S.prepare_v2(g_db,
            "SELECT id,COALESCE(target_type,''),COALESCE(name,''),COALESCE(substr(features,1,240),''),"
            "COALESCE(substr(note,1,160),''),COALESCE(updated_at,created_at,'') FROM portrait_sketches "
            "WHERE case_id=? ORDER BY COALESCE(updated_at,created_at,'') DESC, rowid DESC LIMIT 8",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            const unsigned char* v;
            if (!o) continue;
            v = S.column_text(st, 0); trim_clip(v ? (const char*)v : "", 80, fb, sizeof(fb), NULL);
            cJSON_AddStringToObject(o, "id", fb);
            v = S.column_text(st, 1); trim_clip(v ? (const char*)v : "", 24, fb, sizeof(fb), NULL);
            cJSON_AddStringToObject(o, "target_type", fb);
            v = S.column_text(st, 2); trim_clip(v ? (const char*)v : "", 160, fb, sizeof(fb), NULL);
            cJSON_AddStringToObject(o, "name", fb);
            v = S.column_text(st, 3); trim_clip(v ? (const char*)v : "", 300, fb, sizeof(fb), NULL);
            cJSON_AddStringToObject(o, "features", fb);
            v = S.column_text(st, 4); trim_clip(v ? (const char*)v : "", 200, fb, sizeof(fb), NULL);
            cJSON_AddStringToObject(o, "note", fb);
            v = S.column_text(st, 5); trim_clip(v ? (const char*)v : "", 24, fb, sizeof(fb), NULL);
            cJSON_AddStringToObject(o, "updated_at", fb);
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    DbUnlock();
    return arr;
}

/* ================= 规划（真实大模型 + 校验 + 重试） ================= */
static void ap_build_plan_system(char* buf, size_t cap, int max_steps, int attempt) {
    int i;
    char line[1024];
    if (!buf || cap == 0) return;
    buf[0] = '\0';
    sappend(buf, cap, "你是犀照刑侦办案系统的任务规划器。用户会用一句话提出需求，你必须把它拆解为只读能力调用步骤。\n");
    sappend(buf, cap, "可用能力（capability 只能从下列名称中选择，不得虚构）：\n");
    for (i = 0; i < AP_CAP_N; i++) {
        snprintf(line, sizeof(line), "- %s（%s）：%s 可传参数：%s\n",
                 AP_CAPS[i].name, AP_CAPS[i].label, AP_CAPS[i].desc, AP_CAPS[i].args_hint);
        line[sizeof(line) - 1] = '\0';
        sappend(buf, cap, line);
    }
    sappend(buf, cap, "规则：\n");
    sappend(buf, cap, "1) 只输出一个严格 JSON 对象，不要任何解释、Markdown 或代码围栏。\n");
    sappend(buf, cap, "2) 输出格式：{\"steps\":[{\"capability\":\"能力名\",\"label\":\"中文短标签\",\"args\":{...},\"reason\":\"选择理由\"}],\"summary\":\"一句话计划说明\"}\n");
    snprintf(line, sizeof(line), "3) steps 数量为 1 到 %d 步；args 只能使用该能力列出的参数，未列出的字段会被丢弃；case_id 由系统自动填入，无需填写。\n", max_steps);
    sappend(buf, cap, line);
    sappend(buf, cap, "4) 优先选择确定性、低耗时能力；仅在用户明确要求时才选用调用大模型的耗时能力，并可用 use_ai=false 加快。\n");
    sappend(buf, cap, "5) 若用户需求与任何只读能力都不匹配，输出 {\"steps\":[],\"summary\":\"无法匹配只读能力\"}。\n");
    sappend(buf, cap, "补充：请求 JSON 的 case_portraits 是本案已保存的模拟画像/现场还原图摘要（真实数据，可能为空）；需要画像细节时可用 portrait_get（按 id），需要从口述抽取画像特征可用 portrait_ai_features；不得编造画像内容。\n");
    if (attempt > 0) sappend(buf, cap, "6) 上一次输出无法解析。本次务必只输出严格 JSON（双引号、无注释、无结尾逗号），不要任何额外文字。\n");
}

/* 规划核心：返回规范化 steps 数组（每项 {capability,label,args,reason}）；
 * 失败返回 NULL 并写 code_out/msg_out。成功后 summary_out 为一句话计划说明。 */
static cJSON* ap_plan_core(const char* text, const char* case_id, int max_steps,
                           cJSON* warnings, char* summary_out, int summary_cap,
                           char* code_out, int code_cap, char* msg_out, int msg_cap) {
    char* sys = NULL;
    char* user = NULL;
    char* model_out = NULL;
    char merr[512];
    char last_snip[240];
    cJSON* steps = NULL;
    int attempt;

    if (code_out && code_cap > 0) code_out[0] = '\0';
    if (msg_out && msg_cap > 0) msg_out[0] = '\0';
    if (summary_out && summary_cap > 0) summary_out[0] = '\0';
    last_snip[0] = '\0';

    if (!AiHasDeepSeek()) {
        ap_fail(code_out, code_cap, msg_out, msg_cap, "LLM_UNAVAILABLE",
                "大模型未配置：未配置 DeepSeek API Key，请在设置中配置大模型/DeepSeek 后重试。");
        return NULL;
    }
    sys = (char*)malloc(16384);
    model_out = (char*)malloc(AP_MODEL_OUT_CAP);
    if (!sys || !model_out) {
        ap_fail(code_out, code_cap, msg_out, msg_cap, "LLM_ERROR", "内存不足，无法构造规划请求");
        goto fail;
    }
    {
        cJSON* u = cJSON_CreateObject();
        if (u) {
            cJSON_AddStringToObject(u, "text", text ? text : "");
            if (case_id && case_id[0]) {
                cJSON* pas = ap_collect_portraits(case_id);
                cJSON_AddStringToObject(u, "case_id", case_id);
                if (pas) cJSON_AddItemToObject(u, "case_portraits", pas);
            }
            cJSON_AddNumberToObject(u, "max_steps", max_steps);
            user = cJSON_PrintUnformatted(u);
            cJSON_Delete(u);
        }
    }
    if (!user) {
        ap_fail(code_out, code_cap, msg_out, msg_cap, "LLM_ERROR", "内存不足，无法序列化规划请求");
        goto fail;
    }

    for (attempt = 0; attempt < 2 && !steps; attempt++) {
        int max_tokens = (attempt == 0) ? 4096 : 8192;
        char* cleaned;
        cJSON* parsed = NULL;
        ap_build_plan_system(sys, 16384, max_steps, attempt);
        model_out[0] = '\0';
        merr[0] = '\0';
        if (!AiJsonSimpleRoleMax("chat", case_id ? case_id : "", sys, user, max_tokens,
                                 model_out, AP_MODEL_OUT_CAP, merr, (int)sizeof(merr))) {
            if (!AiHasDeepSeek() || strstr(merr, "未配置")) {
                char mb[640];
                snprintf(mb, sizeof(mb), "大模型未配置：%s（请在设置中配置大模型/DeepSeek 后重试）",
                         merr[0] ? merr : "未配置 DeepSeek API Key");
                ap_fail(code_out, code_cap, msg_out, msg_cap, "LLM_UNAVAILABLE", mb);
            } else {
                char mb[640];
                snprintf(mb, sizeof(mb), "调用大模型失败：%s（请检查网络连接，并在设置中配置大模型/DeepSeek 后重试）",
                         merr[0] ? merr : "未知错误");
                ap_fail(code_out, code_cap, msg_out, msg_cap, "LLM_ERROR", mb);
            }
            goto fail;
        }
        cleaned = ap_strip_code_fence(model_out);
        if (cleaned[0]) parsed = ap_parse_model_json(cleaned);
        if (parsed && cJSON_IsArray(ap_obj_get(parsed, "steps"))) {
            /* 合法结构：按白名单规范化 */
            cJSON* jsteps = ap_obj_get(parsed, "steps");
            int i, n = cJSON_GetArraySize(jsteps);
            int added = 0, truncated = 0;
            steps = cJSON_CreateArray();
            if (steps) {
                for (i = 0; i < n; i++) {
                    cJSON* it = cJSON_GetArrayItem(jsteps, i);
                    cJSON* mc;
                    char capbuf[64];
                    const ApCap* cap;
                    if (!it || !cJSON_IsObject(it)) {
                        ap_warn_add(warnings, "忽略第 %d 个格式非法的规划步骤", i + 1);
                        continue;
                    }
                    trim_clip(ap_jstr(it, "capability"), 40, capbuf, sizeof(capbuf), NULL);
                    cap = ap_find_cap(capbuf);
                    if (!cap) {
                        if (capbuf[0]) ap_warn_add(warnings, "忽略未知能力（不在白名单）：%s", capbuf);
                        else ap_warn_add(warnings, "忽略第 %d 个缺少 capability 的规划步骤", i + 1);
                        continue;
                    }
                    if (added >= max_steps) { truncated = 1; continue; }
                    mc = ap_make_step(cap, it, case_id);
                    if (!mc) continue;
                    cJSON_AddItemToArray(steps, mc);
                    added++;
                }
                if (truncated) ap_warn_add(warnings, "模型规划步骤数超过 max_steps=%d，已截断", max_steps);
            }
            trim_clip(ap_jstr(parsed, "summary"), 400, summary_out, (size_t)(summary_cap > 0 ? summary_cap : 1), NULL);
            cJSON_Delete(parsed);
            parsed = NULL;
            break;
        }
        if (parsed) {
            /* 结构不符（缺 steps 或非数组）：记录摘要后重试 */
            cJSON_Delete(parsed);
            parsed = NULL;
        }
        if (cleaned[0] && !last_snip[0]) trim_clip(cleaned, 160, last_snip, sizeof(last_snip), NULL);
        if (!cleaned[0] && !last_snip[0]) snprintf(last_snip, sizeof(last_snip), "（空）");
    }

    if (!steps) {
        char mb[640];
        snprintf(mb, sizeof(mb),
                 "大模型返回内容无法解析为合法规划 JSON（可能被截断或格式不符，已重试 1 次）。返回摘要：%s",
                 last_snip[0] ? last_snip : "（空）");
        ap_fail(code_out, code_cap, msg_out, msg_cap, "LLM_INVALID_JSON", mb);
        goto fail;
    }
    if (cJSON_GetArraySize(steps) == 0) {
        ap_fail(code_out, code_cap, msg_out, msg_cap, "NO_STEPS",
                "大模型未规划出可执行步骤：未命中白名单只读能力。请换个说法或明确要督办/质检/终检等任务后重试。");
        cJSON_Delete(steps);
        steps = NULL;
        goto fail;
    }
    free(sys);
    free(user);
    free(model_out);
    return steps;

fail:
    free(sys);
    free(user);
    free(model_out);
    return NULL;
}

/* ================= 入口 1：XzAutopilotPlan ================= */
char* XzAutopilotPlan(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* warnings = NULL;
    cJSON* steps = NULL;
    cJSON* out_obj = NULL;
    cJSON* jt, *jc, *jo, *jm;
    char text[1024];
    char case_id[160];
    char summary[512];
    char code[32], pmsg[700];
    int max_steps = AP_DEFAULT_STEPS;
    int clipped = 0;
    char* out = NULL;

    if (!req_json || ap_is_blank(req_json))
        return ap_err_json("autopilot_plan", "NO_INPUT", "请求体为空：请提供 text（用户一句话需求）", err, err_cap);
    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return ap_err_json("autopilot_plan", "BAD_REQUEST", "请求体不是合法 JSON 对象", err, err_cap);
    }
    warnings = cJSON_CreateArray();
    if (!warnings) {
        cJSON_Delete(root);
        return ap_err_json("autopilot_plan", "LLM_ERROR", "内存不足", err, err_cap);
    }

    text[0] = '\0';
    case_id[0] = '\0';

    jt = ap_obj_get(root, "text");
    if (!jt) {
        cJSON_Delete(warnings); cJSON_Delete(root);
        return ap_err_json("autopilot_plan", "NO_INPUT", "缺少 text：请用一句话描述要编排的任务", err, err_cap);
    }
    if (!cJSON_IsString(jt)) {
        cJSON_Delete(warnings); cJSON_Delete(root);
        return ap_err_json("autopilot_plan", "BAD_REQUEST", "text 必须是字符串", err, err_cap);
    }
    if (!trim_clip(jt->valuestring, AP_TEXT_MAX, text, sizeof(text), &clipped)) {
        cJSON_Delete(warnings); cJSON_Delete(root);
        return ap_err_json("autopilot_plan", "NO_INPUT", "text 不能为空：请用一句话描述要编排的任务", err, err_cap);
    }
    if (clipped) ap_warn_add(warnings, "text 超过 %d 字节，已按 UTF-8 边界截断", AP_TEXT_MAX);

    jc = ap_obj_get(root, "case_id");
    if (jc) {
        if (!cJSON_IsString(jc)) {
            cJSON_Delete(warnings); cJSON_Delete(root);
            return ap_err_json("autopilot_plan", "BAD_REQUEST", "case_id 必须是字符串", err, err_cap);
        }
        trim_clip(jc->valuestring, AP_CASE_MAX, case_id, sizeof(case_id), NULL);
    }

    jo = ap_obj_get(root, "options");
    if (jo) {
        if (!cJSON_IsObject(jo)) {
            cJSON_Delete(warnings); cJSON_Delete(root);
            return ap_err_json("autopilot_plan", "BAD_REQUEST", "options 必须是对象", err, err_cap);
        }
        jm = ap_obj_get(jo, "max_steps");
        if (jm) {
            if (!cJSON_IsNumber(jm)) {
                cJSON_Delete(warnings); cJSON_Delete(root);
                return ap_err_json("autopilot_plan", "BAD_REQUEST", "options.max_steps 必须是数字", err, err_cap);
            }
            max_steps = jm->valueint;
            if (max_steps < 1) max_steps = 1;
            if (max_steps > AP_MAX_STEPS_HARD) max_steps = AP_MAX_STEPS_HARD;
        }
    }

    steps = ap_plan_core(text, case_id, max_steps, warnings, summary, (int)sizeof(summary),
                         code, (int)sizeof(code), pmsg, (int)sizeof(pmsg));
    if (!steps) {
        cJSON_Delete(warnings);
        cJSON_Delete(root);
        return ap_err_json("autopilot_plan", code[0] ? code : "LLM_ERROR", pmsg[0] ? pmsg : "规划失败", err, err_cap);
    }

    out_obj = cJSON_CreateObject();
    if (!out_obj) {
        cJSON_Delete(steps); cJSON_Delete(warnings); cJSON_Delete(root);
        return ap_err_json("autopilot_plan", "LLM_ERROR", "内存不足", err, err_cap);
    }
    {
        int i, n = cJSON_GetArraySize(steps);
        for (i = 0; i < n; i++) {
            cJSON* it = cJSON_GetArrayItem(steps, i);
            if (it) cJSON_AddNumberToObject(it, "step", (double)(i + 1));
        }
    }
    cJSON_AddBoolToObject(out_obj, "ok", 1);
    cJSON_AddStringToObject(out_obj, "tool", "autopilot_plan");
    cJSON_AddStringToObject(out_obj, "text", text);
    cJSON_AddStringToObject(out_obj, "case_id", case_id);
    cJSON_AddItemToObject(out_obj, "steps", steps);
    steps = NULL;
    cJSON_AddStringToObject(out_obj, "summary", summary);
    {
        cJSON* arr = cJSON_CreateArray();
        int i;
        if (arr) {
            for (i = 0; i < AP_CAP_N; i++) cJSON_AddItemToArray(arr, cJSON_CreateString(AP_CAPS[i].name));
            cJSON_AddItemToObject(out_obj, "allowed_capabilities", arr);
        }
    }
    cJSON_AddItemToObject(out_obj, "warnings", warnings);
    warnings = NULL;
    cJSON_AddBoolToObject(out_obj, "requires_human_review", 1);
    out = cJSON_PrintUnformatted(out_obj);
    cJSON_Delete(out_obj);
    cJSON_Delete(root);
    if (!out) return ap_err_json("autopilot_plan", "LLM_ERROR", "结果序列化失败（内存不足）", err, err_cap);
    return out;
}

/* ================= 执行 ================= */
static void ap_excerpt_from(cJSON* resobj, char* dst, size_t cap) {
    static const char* const keys[] = {
        "summary_text", "summary", "report", "overview", "message",
        "answer", "ai_summary", "markdown", "text"
    };
    int i;
    if (dst && cap > 0) dst[0] = '\0';
    if (!resobj || !cJSON_IsObject(resobj) || !dst || cap == 0) return;
    for (i = 0; i < (int)(sizeof(keys) / sizeof(keys[0])); i++) {
        cJSON* v = cJSON_GetObjectItemCaseSensitive(resobj, keys[i]);
        if (v && cJSON_IsString(v) && v->valuestring && v->valuestring[0]) {
            if (trim_clip(v->valuestring, AP_EXCERPT_MAX, dst, cap, NULL)) return;
        }
    }
}

static cJSON* ap_result_keys(cJSON* resobj) {
    cJSON* arr = cJSON_CreateArray();
    cJSON* ch;
    int n = 0;
    if (!arr) return NULL;
    if (!resobj || !cJSON_IsObject(resobj)) return arr;
    for (ch = resobj->child; ch; ch = ch->next) {
        if (ch->string && ch->string[0] && n < 40) {
            cJSON_AddItemToArray(arr, cJSON_CreateString(ch->string));
            n++;
        }
    }
    return arr;
}

static cJSON* ap_extract_citations(cJSON* resobj) {
    cJSON* arr = cJSON_CreateArray();
    cJSON* jc;
    int i, n;
    if (!arr) return NULL;
    if (!resobj || !cJSON_IsObject(resobj)) return arr;
    jc = cJSON_GetObjectItemCaseSensitive(resobj, "citations");
    if (!jc || !cJSON_IsArray(jc)) return arr;
    n = cJSON_GetArraySize(jc);
    for (i = 0; i < n && i < 5; i++) {
        cJSON* c = cJSON_GetArrayItem(jc, i);
        cJSON* o;
        char ref[200], typ[64], tit[200], snip[320];
        if (!c || !cJSON_IsObject(c)) continue;
        if (!trim_clip(ap_jstr(c, "ref_id"), 120, ref, sizeof(ref), NULL)) continue;
        o = cJSON_CreateObject();
        if (!o) continue;
        cJSON_AddStringToObject(o, "ref_id", ref);
        trim_clip(ap_jstr(c, "type"), 30, typ, sizeof(typ), NULL);
        cJSON_AddStringToObject(o, "type", typ);
        trim_clip(ap_jstr(c, "title"), 120, tit, sizeof(tit), NULL);
        cJSON_AddStringToObject(o, "title", tit[0] ? tit : ref);
        trim_clip(ap_jstr(c, "snippet"), 200, snip, sizeof(snip), NULL);
        cJSON_AddStringToObject(o, "snippet", snip);
        cJSON_AddItemToArray(arr, o);
    }
    return arr;
}

/* 顺序执行每个 step（真实调用模块入口），返回结果数组；失败步骤如实标 error 并继续 */
static cJSON* ap_exec_steps(cJSON* steps, const char* case_id, int* ok_count, int* err_count) {
    cJSON* results = cJSON_CreateArray();
    int i, n;
    if (!results) return NULL;
    *ok_count = 0;
    *err_count = 0;
    n = cJSON_GetArraySize(steps);
    for (i = 0; i < n; i++) {
        cJSON* st = cJSON_GetArrayItem(steps, i);
        const ApCap* cap = NULL;
        cJSON* args2 = NULL;
        cJSON* res = NULL;
        cJSON* keys = NULL;
        cJSON* cits = NULL;
        cJSON* rs = NULL;
        cJSON* in_args = NULL;
        char* args_str = NULL;
        char* js = NULL;
        char serr[512];
        char capbuf[64];
        char ecode[80];
        char msg[600];
        char excerpt[420];
        int is_ok = 0;
        long long t0, elapsed;

        serr[0] = '\0';
        capbuf[0] = '\0';
        ecode[0] = '\0';
        msg[0] = '\0';
        excerpt[0] = '\0';

        if (st && cJSON_IsObject(st)) {
            trim_clip(ap_jstr(st, "capability"), 40, capbuf, sizeof(capbuf), NULL);
            cap = ap_find_cap(capbuf);
            in_args = ap_obj_get(st, "args");
        }
        args2 = cap ? ap_sanitize_args(cap, in_args, case_id) : cJSON_CreateObject();
        if (!args2) args2 = cJSON_CreateObject();
        args_str = args2 ? cJSON_PrintUnformatted(args2) : NULL;

        t0 = ap_now_ms();
        if (cap && args_str) {
            js = cap->fn(args_str, serr, (int)sizeof(serr));
        } else {
            snprintf(serr, sizeof(serr), "%s", cap ? "参数序列化失败（内存不足）" : "未知或缺失的 capability");
        }
        elapsed = ap_now_ms() - t0;
        if (elapsed < 0) elapsed = 0;

        if (!cap) {
            snprintf(ecode, sizeof(ecode), "UNKNOWN_CAPABILITY");
            trim_clip(serr, AP_EXCERPT_MAX, msg, sizeof(msg), NULL);
        } else if (!js) {
            snprintf(ecode, sizeof(ecode), "NO_RESULT");
            trim_clip(serr, AP_EXCERPT_MAX, msg, sizeof(msg), NULL);
            if (!msg[0]) snprintf(msg, sizeof(msg), "模块未返回结果");
        } else {
            res = cJSON_Parse(js);
            if (!res || !cJSON_IsObject(res)) {
                if (res) { cJSON_Delete(res); res = NULL; }
                snprintf(ecode, sizeof(ecode), "INVALID_RESULT");
                trim_clip(js, AP_EXCERPT_MAX, msg, sizeof(msg), NULL);
                if (!msg[0]) snprintf(msg, sizeof(msg), "模块返回不是合法 JSON 对象");
            } else {
                cJSON* okj = cJSON_GetObjectItemCaseSensitive(res, "ok");
                is_ok = (cJSON_IsTrue(okj) || (cJSON_IsNumber(okj) && okj->valueint != 0)) ? 1 : 0;
                if (!is_ok) {
                    trim_clip(ap_jstr(res, "code"), 60, ecode, sizeof(ecode), NULL);
                    if (!ecode[0]) snprintf(ecode, sizeof(ecode), "ERROR");
                    trim_clip(ap_jstr(res, "message"), AP_EXCERPT_MAX, msg, sizeof(msg), NULL);
                    if (!msg[0]) trim_clip(ap_jstr(res, "error"), AP_EXCERPT_MAX, msg, sizeof(msg), NULL);
                    if (!msg[0] && serr[0]) trim_clip(serr, AP_EXCERPT_MAX, msg, sizeof(msg), NULL);
                }
            }
        }

        if (is_ok) {
            ap_excerpt_from(res, excerpt, sizeof(excerpt));
            (*ok_count)++;
        } else {
            trim_clip(msg, AP_EXCERPT_MAX, excerpt, sizeof(excerpt), NULL);
            (*err_count)++;
        }

        keys = ap_result_keys(res);
        if (!keys) keys = cJSON_CreateArray();
        cits = (is_ok && res) ? ap_extract_citations(res) : cJSON_CreateArray();
        if (!cits) cits = cJSON_CreateArray();

        rs = cJSON_CreateObject();
        if (rs) {
            cJSON_AddNumberToObject(rs, "step", (double)(i + 1));
            cJSON_AddStringToObject(rs, "capability", cap ? cap->name : "");
            cJSON_AddStringToObject(rs, "label", ap_jstr(st, "label"));
            cJSON_AddItemToObject(rs, "args", args2);
            args2 = NULL;
            cJSON_AddStringToObject(rs, "status", is_ok ? "ok" : "error");
            cJSON_AddNumberToObject(rs, "elapsed_ms", (double)elapsed);
            cJSON_AddStringToObject(rs, "result_excerpt", excerpt);
            cJSON_AddItemToObject(rs, "result_keys", keys);
            keys = NULL;
            cJSON_AddStringToObject(rs, "error_code", is_ok ? "" : ecode);
            cJSON_AddItemToObject(rs, "citations", cits);
            cits = NULL;
            cJSON_AddItemToArray(results, rs);
        } else {
            if (keys) cJSON_Delete(keys);
            if (cits) cJSON_Delete(cits);
        }
        if (res) cJSON_Delete(res);
        free(js);
        free(args_str);
        if (args2) cJSON_Delete(args2);
    }
    return results;
}

/* ================= 汇总报告 ================= */
static void ap_build_summary_system(char* buf, size_t cap, int attempt) {
    if (!buf || cap == 0) return;
    buf[0] = '\0';
    sappend(buf, cap, "你是犀照刑侦办案系统的综合报告撰写器。系统已按计划依次调用若干只读能力，并给出每一步的真实调用结果摘要。\n");
    sappend(buf, cap, "请只依据这些真实步骤结果，用中文撰写综合报告。\n规则：\n");
    sappend(buf, cap, "1) 只输出一个严格 JSON 对象，不要任何解释、Markdown 或代码围栏。\n");
    sappend(buf, cap, "2) 输出格式：{\"report\":\"综合报告\",\"highlights\":[\"要点\"],\"next_actions\":[\"建议下一步\"]}\n");
    sappend(buf, cap, "3) report 分要点（可用 1) 2) 编号），必须引用步骤编号或能力名（如 [步骤1 deadline_watch]）；只写真实返回的内容，禁止编造未返回的数据、日期、法条或结论；失败步骤要如实说明失败及错误码。\n");
    sappend(buf, cap, "4) highlights 最多 6 条、next_actions 最多 6 条，每条不超过 120 字且为可操作的中文建议。\n");
    sappend(buf, cap, "5) 结果仅作办案辅助，须人工复核；不要给出定罪或量刑结论。\n");
    if (attempt > 0) sappend(buf, cap, "6) 上一次输出无法解析。本次务必只输出严格 JSON（双引号、无注释、无结尾逗号），不要任何额外文字。\n");
}

static char* ap_build_summary_user(cJSON* results, int excerpt_cap) {
    cJSON* u = cJSON_CreateObject();
    cJSON* arr;
    char* out;
    int i, n = cJSON_GetArraySize(results);
    if (!u) return NULL;
    arr = cJSON_CreateArray();
    if (!arr) { cJSON_Delete(u); return NULL; }
    for (i = 0; i < n; i++) {
        cJSON* st = cJSON_GetArrayItem(results, i);
        cJSON* o;
        char ebuf[420];
        if (!st) continue;
        o = cJSON_CreateObject();
        if (!o) continue;
        cJSON_AddNumberToObject(o, "step", (double)(i + 1));
        cJSON_AddStringToObject(o, "capability", ap_jstr(st, "capability"));
        cJSON_AddStringToObject(o, "label", ap_jstr(st, "label"));
        cJSON_AddStringToObject(o, "status", ap_jstr(st, "status"));
        {
            cJSON* ej = cJSON_GetObjectItemCaseSensitive(st, "elapsed_ms");
            if (ej && cJSON_IsNumber(ej)) cJSON_AddNumberToObject(o, "elapsed_ms", ej->valuedouble);
        }
        cJSON_AddStringToObject(o, "error_code", ap_jstr(st, "error_code"));
        trim_clip(ap_jstr(st, "result_excerpt"), (size_t)excerpt_cap, ebuf, sizeof(ebuf), NULL);
        cJSON_AddStringToObject(o, "result_excerpt", ebuf);
        {
            cJSON* rk = cJSON_GetObjectItemCaseSensitive(st, "result_keys");
            cJSON* na = cJSON_CreateArray();
            int k, kn = (rk && cJSON_IsArray(rk)) ? cJSON_GetArraySize(rk) : 0;
            if (na) {
                for (k = 0; k < kn && k < 40; k++) {
                    cJSON* kv = cJSON_GetArrayItem(rk, k);
                    if (kv && cJSON_IsString(kv) && kv->valuestring)
                        cJSON_AddItemToArray(na, cJSON_CreateString(kv->valuestring));
                }
                cJSON_AddItemToObject(o, "result_keys", na);
            }
        }
        {
            cJSON* cits = cJSON_GetObjectItemCaseSensitive(st, "citations");
            cJSON* ca = cJSON_CreateArray();
            int k, kn = (cits && cJSON_IsArray(cits)) ? cJSON_GetArraySize(cits) : 0;
            if (ca) {
                for (k = 0; k < kn && k < 5; k++) {
                    cJSON* cv = cJSON_GetArrayItem(cits, k);
                    const char* ref = cv ? ap_jstr(cv, "ref_id") : "";
                    if (ref[0]) cJSON_AddItemToArray(ca, cJSON_CreateString(ref));
                }
                cJSON_AddItemToObject(o, "citations", ca);
            }
        }
        cJSON_AddItemToArray(arr, o);
    }
    cJSON_AddItemToObject(u, "steps", arr);
    out = cJSON_PrintUnformatted(u);
    cJSON_Delete(u);
    return out;
}

static void ap_fill_str_array(cJSON* model, const char* key, cJSON* dst, int max_n, size_t max_bytes) {
    cJSON* arr = ap_obj_get(model, key);
    int n, i, added = 0;
    char buf[1024];
    if (!arr || !cJSON_IsArray(arr) || !dst || !cJSON_IsArray(dst)) return;
    n = cJSON_GetArraySize(arr);
    for (i = 0; i < n && added < max_n; i++) {
        cJSON* it = cJSON_GetArrayItem(arr, i);
        const char* s = NULL;
        if (cJSON_IsString(it) && it->valuestring) s = it->valuestring;
        else if (cJSON_IsObject(it)) {
            s = ap_jstr(it, "text");
            if (!s[0]) s = ap_jstr(it, "content");
            if (!s[0]) s = ap_jstr(it, "action");
        }
        if (!s || !s[0]) continue;
        if (!trim_clip(s, max_bytes, buf, sizeof(buf), NULL)) continue;
        cJSON_AddItemToArray(dst, cJSON_CreateString(buf));
        added++;
    }
}

/* 调用大模型生成综合报告；成功返回 1（report/highlights/next_actions 已填）；
 * 失败返回 0 并写 ai_error（LLM_UNAVAILABLE / LLM_INVALID_JSON / LLM_ERROR），不编造。 */
static int ap_llm_summary(const char* case_id, cJSON* results, char* report, int report_cap,
                          cJSON* highlights, cJSON* next_actions, char* ai_error, int ai_error_cap) {
    char* sys = NULL;
    char* user = NULL;
    char* model_out = NULL;
    char merr[512];
    char snip[240];
    int attempt, ok = 0;

    if (ai_error && ai_error_cap > 0) ai_error[0] = '\0';
    if (report && report_cap > 0) report[0] = '\0';
    snip[0] = '\0';

    if (!AiHasDeepSeek()) {
        snprintf(ai_error, (size_t)ai_error_cap,
                 "LLM_UNAVAILABLE: 未配置 DeepSeek API Key，未生成 AI 综合总结（已改为客观步骤摘要）");
        return 0;
    }
    sys = (char*)malloc(4096);
    model_out = (char*)malloc(AP_MODEL_OUT_CAP);
    if (!sys || !model_out) {
        snprintf(ai_error, (size_t)ai_error_cap, "LLM_ERROR: 内存不足");
        goto done;
    }
    user = ap_build_summary_user(results, AP_EXCERPT_MAX);
    if (!user) {
        snprintf(ai_error, (size_t)ai_error_cap, "LLM_ERROR: 内存不足，无法构造汇总请求");
        goto done;
    }
    if (strlen(user) > (size_t)AP_SUMMARY_INPUT_MAX) {
        free(user);
        user = ap_build_summary_user(results, 120);
        if (!user) {
            snprintf(ai_error, (size_t)ai_error_cap, "LLM_ERROR: 内存不足，无法构造压缩汇总请求");
            goto done;
        }
    }

    for (attempt = 0; attempt < 2 && !ok; attempt++) {
        int max_tokens = (attempt == 0) ? 4096 : 8192;
        char* compact = NULL;
        const char* u = user;
        if (attempt == 1) {
            compact = ap_build_summary_user(results, 120);
            if (compact) u = compact;
        }
        ap_build_summary_system(sys, 4096, attempt);
        model_out[0] = '\0';
        merr[0] = '\0';
        if (!AiJsonSimpleRoleMax("chat", case_id ? case_id : "", sys, u, max_tokens,
                                 model_out, AP_MODEL_OUT_CAP, merr, (int)sizeof(merr))) {
            free(compact);
            if (!AiHasDeepSeek() || strstr(merr, "未配置")) {
                snprintf(ai_error, (size_t)ai_error_cap, "LLM_UNAVAILABLE: %s",
                         merr[0] ? merr : "未配置 DeepSeek API Key");
            } else {
                snprintf(ai_error, (size_t)ai_error_cap, "LLM_ERROR: %s",
                         merr[0] ? merr : "调用大模型失败");
            }
            goto done;
        }
        free(compact);
        {
            char* cleaned = ap_strip_code_fence(model_out);
            cJSON* parsed = cleaned[0] ? ap_parse_model_json(cleaned) : NULL;
            if (parsed) {
                char rep[AP_REPORT_MAX + 64];
                rep[0] = '\0';
                {
                    cJSON* jrep = ap_obj_get(parsed, "report");
                    if (jrep && cJSON_IsString(jrep) && jrep->valuestring)
                        trim_clip(jrep->valuestring, AP_REPORT_MAX, rep, sizeof(rep), NULL);
                }
                if (rep[0]) {
                    snprintf(report, (size_t)report_cap, "%s", rep);
                    ap_fill_str_array(parsed, "highlights", highlights, AP_MAX_LIST, 300);
                    ap_fill_str_array(parsed, "next_actions", next_actions, AP_MAX_LIST, 300);
                    ok = 1;
                } else if (cleaned[0] && !snip[0]) {
                    trim_clip(cleaned, 160, snip, sizeof(snip), NULL);
                }
                cJSON_Delete(parsed);
            } else if (cleaned[0] && !snip[0]) {
                trim_clip(cleaned, 160, snip, sizeof(snip), NULL);
            }
        }
    }
    if (!ok) {
        snprintf(ai_error, (size_t)ai_error_cap,
                 "LLM_INVALID_JSON: 大模型返回内容无法解析为综合报告 JSON（已重试 1 次）。返回摘要：%s",
                 snip[0] ? snip : "（空）");
    }

done:
    free(sys);
    free(user);
    free(model_out);
    return ok;
}

/* C 侧客观兜底报告：逐步骤状态 + 真实摘要，不编造 */
static void ap_build_fallback_report(char* dst, size_t cap, cJSON* results, const char* overall, const char* ai_error) {
    int i, n = cJSON_GetArraySize(results);
    int okc = 0, errc = 0;
    char line[900];
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    for (i = 0; i < n; i++) {
        cJSON* st = cJSON_GetArrayItem(results, i);
        if (st && strcmp(ap_jstr(st, "status"), "ok") == 0) okc++;
        else errc++;
    }
    snprintf(line, sizeof(line), "自动执行完成（overall=%s）：共 %d 步，成功 %d 步，失败 %d 步。\n",
             overall ? overall : "unknown", n, okc, errc);
    sappend(dst, cap, line);
    for (i = 0; i < n; i++) {
        cJSON* st = cJSON_GetArrayItem(results, i);
        const char* status;
        const char* ex;
        const char* ec;
        cJSON* ej;
        long long ms = 0;
        char mbuf[520];
        if (!st) continue;
        status = ap_jstr(st, "status");
        ex = ap_jstr(st, "result_excerpt");
        ec = ap_jstr(st, "error_code");
        ej = cJSON_GetObjectItemCaseSensitive(st, "elapsed_ms");
        if (ej && cJSON_IsNumber(ej)) ms = (long long)ej->valuedouble;
        if (!ex[0]) ex = "（无摘要字段）";
        if (strcmp(status, "ok") == 0) {
            snprintf(mbuf, sizeof(mbuf), "%d) [步骤%d %s] 状态 %s（耗时 %lldms）：%s\n",
                     i + 1, i + 1, ap_jstr(st, "capability"), status, ms, ex);
        } else {
            snprintf(mbuf, sizeof(mbuf), "%d) [步骤%d %s] 状态 %s（错误码 %s，耗时 %lldms）：%s\n",
                     i + 1, i + 1, ap_jstr(st, "capability"), status, ec[0] ? ec : "ERROR", ms, ex);
        }
        mbuf[sizeof(mbuf) - 1] = '\0';
        sappend(dst, cap, mbuf);
    }
    if (ai_error && ai_error[0]) {
        snprintf(line, sizeof(line), "\nAI 综合总结未生成（%s）。以上为各步骤真实调用摘要，须人工复核。", ai_error);
        sappend(dst, cap, line);
    } else {
        sappend(dst, cap, "\n以上为各步骤真实调用摘要（未启用 AI 综合总结），须人工复核。");
    }
}

static char* ap_build_audit_detail(const char* text, const char* case_id, cJSON* results, const char* overall, int ai_used) {
    cJSON* d = cJSON_CreateObject();
    cJSON* arr;
    char tclip[200];
    char* s;
    int i, n = cJSON_GetArraySize(results);
    if (!d) return NULL;
    trim_clip(text ? text : "", 120, tclip, sizeof(tclip), NULL);
    cJSON_AddStringToObject(d, "text", tclip);
    if (case_id && case_id[0]) cJSON_AddStringToObject(d, "case_id", case_id);
    cJSON_AddStringToObject(d, "overall", overall ? overall : "unknown");
    arr = cJSON_CreateArray();
    if (arr) {
        for (i = 0; i < n; i++) {
            cJSON* st = cJSON_GetArrayItem(results, i);
            cJSON* o;
            if (!st) continue;
            o = cJSON_CreateObject();
            if (!o) continue;
            cJSON_AddNumberToObject(o, "step", (double)(i + 1));
            cJSON_AddStringToObject(o, "capability", ap_jstr(st, "capability"));
            cJSON_AddStringToObject(o, "status", ap_jstr(st, "status"));
            {
                cJSON* ej = cJSON_GetObjectItemCaseSensitive(st, "elapsed_ms");
                if (ej && cJSON_IsNumber(ej))
                    cJSON_AddNumberToObject(o, "elapsed_ms", (double)(long long)ej->valuedouble);
            }
            cJSON_AddStringToObject(o, "error_code", ap_jstr(st, "error_code"));
            cJSON_AddItemToArray(arr, o);
        }
        cJSON_AddItemToObject(d, "steps", arr);
    }
    cJSON_AddNumberToObject(d, "step_count", n);
    cJSON_AddBoolToObject(d, "ai_summary_used", ai_used ? 1 : 0);
    s = cJSON_PrintUnformatted(d);
    cJSON_Delete(d);
    return s;
}

/* ================= 入口 2：XzAutopilotRun ================= */
char* XzAutopilotRun(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* warnings = NULL;
    cJSON* steps = NULL;
    cJSON* results = NULL;
    cJSON* highlights = NULL;
    cJSON* next_actions = NULL;
    cJSON* out_obj = NULL;
    cJSON* jt, *jc, *ja, *jo, *jm, *js;
    char text[1024];
    char case_id[160];
    char actor[120];
    char code[32], pmsg[700];
    char summary_text[512];
    char ai_error[700];
    char report[AP_REPORT_MAX + 1400];
    const char* overall;
    int max_steps = AP_DEFAULT_STEPS;
    int use_llm_summary = 1;
    int ok_count = 0, err_count = 0;
    int ai_used = 0;
    int audited = 0;
    int clipped = 0;
    char* out = NULL;

    if (!req_json || ap_is_blank(req_json))
        return ap_err_json("autopilot_run", "NO_INPUT", "请求体为空：请提供 text 或 steps", err, err_cap);
    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return ap_err_json("autopilot_run", "BAD_REQUEST", "请求体不是合法 JSON 对象", err, err_cap);
    }
    if (!g_db) {
        cJSON_Delete(root);
        return ap_err_json("autopilot_run", "DB_UNAVAILABLE",
                           "数据库未就绪：Auto-Pilot 执行需要写入审计（audit_events），无法执行", err, err_cap);
    }

    warnings = cJSON_CreateArray();
    highlights = cJSON_CreateArray();
    next_actions = cJSON_CreateArray();
    if (!warnings || !highlights || !next_actions) {
        if (warnings) cJSON_Delete(warnings);
        if (highlights) cJSON_Delete(highlights);
        if (next_actions) cJSON_Delete(next_actions);
        cJSON_Delete(root);
        return ap_err_json("autopilot_run", "LLM_ERROR", "内存不足", err, err_cap);
    }
    text[0] = '\0';
    case_id[0] = '\0';
    actor[0] = '\0';
    summary_text[0] = '\0';
    ai_error[0] = '\0';
    report[0] = '\0';

    jt = ap_obj_get(root, "text");
    if (jt) {
        if (!cJSON_IsString(jt)) {
            cJSON_Delete(warnings); cJSON_Delete(highlights); cJSON_Delete(next_actions); cJSON_Delete(root);
            return ap_err_json("autopilot_run", "BAD_REQUEST", "text 必须是字符串", err, err_cap);
        }
        trim_clip(jt->valuestring, AP_TEXT_MAX, text, sizeof(text), &clipped);
        if (clipped) ap_warn_add(warnings, "text 超过 %d 字节，已按 UTF-8 边界截断", AP_TEXT_MAX);
    }
    jc = ap_obj_get(root, "case_id");
    if (jc) {
        if (!cJSON_IsString(jc)) {
            cJSON_Delete(warnings); cJSON_Delete(highlights); cJSON_Delete(next_actions); cJSON_Delete(root);
            return ap_err_json("autopilot_run", "BAD_REQUEST", "case_id 必须是字符串", err, err_cap);
        }
        trim_clip(jc->valuestring, AP_CASE_MAX, case_id, sizeof(case_id), NULL);
    }
    ja = ap_obj_get(root, "actor");
    if (ja) {
        if (!cJSON_IsString(ja)) {
            cJSON_Delete(warnings); cJSON_Delete(highlights); cJSON_Delete(next_actions); cJSON_Delete(root);
            return ap_err_json("autopilot_run", "BAD_REQUEST", "actor 必须是字符串", err, err_cap);
        }
        trim_clip(ja->valuestring, AP_ACTOR_MAX, actor, sizeof(actor), NULL);
    }
    if (!actor[0]) snprintf(actor, sizeof(actor), "system");

    jo = ap_obj_get(root, "options");
    if (jo) {
        if (!cJSON_IsObject(jo)) {
            cJSON_Delete(warnings); cJSON_Delete(highlights); cJSON_Delete(next_actions); cJSON_Delete(root);
            return ap_err_json("autopilot_run", "BAD_REQUEST", "options 必须是对象", err, err_cap);
        }
        jm = ap_obj_get(jo, "max_steps");
        if (jm) {
            if (!cJSON_IsNumber(jm)) {
                cJSON_Delete(warnings); cJSON_Delete(highlights); cJSON_Delete(next_actions); cJSON_Delete(root);
                return ap_err_json("autopilot_run", "BAD_REQUEST", "options.max_steps 必须是数字", err, err_cap);
            }
            max_steps = jm->valueint;
            if (max_steps < 1) max_steps = 1;
            if (max_steps > AP_MAX_STEPS_HARD) max_steps = AP_MAX_STEPS_HARD;
        }
        jm = ap_obj_get(jo, "use_llm_summary");
        if (jm) {
            if (cJSON_IsBool(jm)) use_llm_summary = cJSON_IsTrue(jm) ? 1 : 0;
            else if (cJSON_IsNumber(jm)) use_llm_summary = (jm->valuedouble != 0) ? 1 : 0;
            else {
                cJSON_Delete(warnings); cJSON_Delete(highlights); cJSON_Delete(next_actions); cJSON_Delete(root);
                return ap_err_json("autopilot_run", "BAD_REQUEST", "options.use_llm_summary 必须是布尔值", err, err_cap);
            }
        }
    }

    js = ap_obj_get(root, "steps");
    if (js && cJSON_IsNull(js)) js = NULL;
    if (js && !cJSON_IsArray(js)) {
        cJSON_Delete(warnings); cJSON_Delete(highlights); cJSON_Delete(next_actions); cJSON_Delete(root);
        return ap_err_json("autopilot_run", "BAD_REQUEST", "steps 必须是数组（[{capability,args,label}]）", err, err_cap);
    }
    if (js && cJSON_GetArraySize(js) > 0) {
        steps = ap_sanitize_step_list(js, case_id, max_steps, warnings);
    } else {
        if (!text[0]) {
            cJSON_Delete(warnings); cJSON_Delete(highlights); cJSON_Delete(next_actions); cJSON_Delete(root);
            return ap_err_json("autopilot_run", "NO_INPUT", "缺少 text：未提供 steps 时必须提供一句话需求用于规划", err, err_cap);
        }
        steps = ap_plan_core(text, case_id, max_steps, warnings, summary_text, (int)sizeof(summary_text),
                             code, (int)sizeof(code), pmsg, (int)sizeof(pmsg));
        if (!steps) {
            cJSON_Delete(warnings); cJSON_Delete(highlights); cJSON_Delete(next_actions); cJSON_Delete(root);
            return ap_err_json("autopilot_run", code[0] ? code : "LLM_ERROR", pmsg[0] ? pmsg : "规划失败", err, err_cap);
        }
    }
    if (!steps) {
        cJSON_Delete(warnings); cJSON_Delete(highlights); cJSON_Delete(next_actions); cJSON_Delete(root);
        return ap_err_json("autopilot_run", "LLM_ERROR", "内存不足", err, err_cap);
    }
    if (cJSON_GetArraySize(steps) == 0) {
        cJSON_Delete(steps); cJSON_Delete(warnings); cJSON_Delete(highlights); cJSON_Delete(next_actions); cJSON_Delete(root);
        return ap_err_json("autopilot_run", "NO_STEPS", "没有可执行的步骤：未命中白名单只读能力", err, err_cap);
    }

    results = ap_exec_steps(steps, case_id, &ok_count, &err_count);
    if (!results) {
        cJSON_Delete(steps); cJSON_Delete(warnings); cJSON_Delete(highlights); cJSON_Delete(next_actions); cJSON_Delete(root);
        return ap_err_json("autopilot_run", "LLM_ERROR", "内存不足，无法执行步骤", err, err_cap);
    }
    overall = (err_count == 0) ? "ok" : ((ok_count == 0) ? "error" : "partial");

    if (use_llm_summary && ok_count > 0) {
        ai_used = ap_llm_summary(case_id, results, report, (int)sizeof(report),
                                 highlights, next_actions, ai_error, (int)sizeof(ai_error));
        if (!ai_used) ap_build_fallback_report(report, sizeof(report), results, overall, ai_error);
    } else {
        if (use_llm_summary && ok_count == 0)
            snprintf(ai_error, sizeof(ai_error), "LLM_SKIPPED: 所有步骤均失败，未调用大模型生成综合总结");
        ap_build_fallback_report(report, sizeof(report), results, overall, ai_error);
    }

    /* 审计（真实写 audit_events；失败不回滚已执行的只读步骤，如实 audited=false + warning） */
    {
        char* detail = ap_build_audit_detail(text, case_id, results, overall, ai_used);
        audited = Audit(actor, "AUTOPILOT_RUN", "autopilot", case_id[0] ? case_id : "global",
                        detail ? detail : "");
        free(detail);
        if (!audited) ap_warn_add(warnings, "审计写入失败：未能写入 audit_events（请检查数据库），已执行的步骤未回滚");
    }

    out_obj = cJSON_CreateObject();
    if (!out_obj) {
        cJSON_Delete(results); cJSON_Delete(steps); cJSON_Delete(warnings);
        cJSON_Delete(highlights); cJSON_Delete(next_actions); cJSON_Delete(root);
        return ap_err_json("autopilot_run", "LLM_ERROR", "内存不足", err, err_cap);
    }
    cJSON_AddBoolToObject(out_obj, "ok", 1);
    cJSON_AddStringToObject(out_obj, "tool", "autopilot_run");
    cJSON_AddStringToObject(out_obj, "text", text);
    cJSON_AddStringToObject(out_obj, "case_id", case_id);
    cJSON_AddItemToObject(out_obj, "steps", results);
    results = NULL;
    cJSON_AddStringToObject(out_obj, "overall", overall);
    cJSON_AddStringToObject(out_obj, "report", report);
    cJSON_AddItemToObject(out_obj, "highlights", highlights);
    highlights = NULL;
    cJSON_AddItemToObject(out_obj, "next_actions", next_actions);
    next_actions = NULL;
    cJSON_AddBoolToObject(out_obj, "ai_summary_used", ai_used ? 1 : 0);
    cJSON_AddStringToObject(out_obj, "ai_error", ai_error);
    cJSON_AddBoolToObject(out_obj, "audited", audited ? 1 : 0);
    cJSON_AddItemToObject(out_obj, "warnings", warnings);
    warnings = NULL;
    cJSON_AddBoolToObject(out_obj, "requires_human_review", 1);
    out = cJSON_PrintUnformatted(out_obj);
    cJSON_Delete(out_obj);
    cJSON_Delete(steps);
    cJSON_Delete(root);
    if (!out) return ap_err_json("autopilot_run", "LLM_ERROR", "结果序列化失败（内存不足）", err, err_cap);
    return out;
}
