/* xz_nlu.c - 犀照「大模型语义理解编排器」（C99 / cJSON + ai）
 *
 * 入口：char* XzNluParse(const char* req_json, char* err, int err_cap);
 * 请求（契约保持不变）：
 *   { "text":"...", "context":{"case_id","page","case_no",...}, "commands":[{"id","title","keywords"}] }
 * 响应（成功，malloc 字符串，调用方 free）：
 *   { ok:true, tool:"nlu_parse", text, sentences[], overall_intent, plan[], slots,
 *     requires_confirm, clarifications[], explanation }
 * 失败：
 *   { ok:false, tool:"nlu_parse", code:"LLM_UNAVAILABLE|LLM_INVALID_JSON|LLM_ERROR", message, error }
 *
 * 设计原则：
 *   1) 本文件不再包含任何意图词典 / 关键词规则 / 规则兜底匹配；所有语义理解交给大模型；
 *   2) 通过 AiJsonSimpleRole("chat", case_id, system, user, ...) 同步调用已配置大模型；
 *      system 给出角色、可完成领域、可用命令清单与严格 JSON 输出契约；
 *      user 只传原始 text + context + commands 的 JSON，不附加任何本地词典解释；
 *   3) 解析模型返回：剥离 ```json 代码块与首尾空白后 cJSON_Parse，仅做结构规范化
 *      （缺失数组补 []、confidence 截断到 0~1、缺失布尔按保守值补齐、补 ok/tool/text），
 *      保留模型给出的意图/槽位/动作内容，不按关键词改写意图；
 *   4) 失败透明：模型未配置 / 调用失败 / 返回非法 JSON 时返回真实错误码与中文消息并写 err，
 *      绝不退回规则词典假装成功。
 */

#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "cJSON.h"
#include "ai.h"
#include "xz_nlu.h"

#define MODEL_OUT_CAP   (64 * 1024)
#define SYS_CAP         (32 * 1024)
#define USER_CAP        (96 * 1024)
#define MSG_CAP         1024

/* ================= 小型字符串缓冲 ================= */
typedef struct {
    char* p;
    size_t len;
    size_t cap;
    int oom;
} Buf;

static int buf_reserve(Buf* b, size_t extra) {
    size_t need, nc;
    char* np;
    if (b->oom) return 0;
    need = b->len + extra + 1;
    if (need <= b->cap) return 1;
    nc = b->cap ? b->cap : 4096;
    while (nc < need) nc *= 2;
    np = (char*)realloc(b->p, nc);
    if (!np) { b->oom = 1; return 0; }
    b->p = np;
    b->cap = nc;
    return 1;
}

static void buf_init(Buf* b) { b->p = NULL; b->len = 0; b->cap = 0; b->oom = 0; }
static void buf_free(Buf* b) { free(b->p); b->p = NULL; b->len = b->cap = 0; b->oom = 0; }

static void buf_puts(Buf* b, const char* s) {
    size_t n;
    if (!s || b->oom) return;
    n = strlen(s);
    if (!buf_reserve(b, n)) return;
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = '\0';
}

static void buf_printf(Buf* b, const char* fmt, ...) {
    va_list ap, ap2;
    int n;
    if (b->oom) return;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) { va_end(ap2); return; }
    if (!buf_reserve(b, (size_t)n)) { va_end(ap2); return; }
    vsnprintf(b->p + b->len, b->cap - b->len, fmt, ap2);
    va_end(ap2);
    b->len += (size_t)n;
    b->p[b->len] = '\0';
}

/* ================= 通用工具 ================= */
static void set_err(char* err, int err_cap, const char* msg) {
    if (err && err_cap > 0) snprintf(err, (size_t)err_cap, "%s", msg ? msg : "");
}

static char* err_json(const char* code, const char* msg, char* err, int err_cap) {
    cJSON* r;
    char* out;
    set_err(err, err_cap, msg);
    r = cJSON_CreateObject();
    if (!r) return NULL;
    cJSON_AddBoolToObject(r, "ok", 0);
    cJSON_AddStringToObject(r, "tool", "nlu_parse");
    cJSON_AddStringToObject(r, "code", code ? code : "LLM_ERROR");
    cJSON_AddStringToObject(r, "message", msg ? msg : "未知错误");
    /* 兼容旧前端读取 error 字段 */
    cJSON_AddStringToObject(r, "error", msg ? msg : "未知错误");
    out = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return out;
}

static cJSON* obj_get(cJSON* o, const char* k) {
    return o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
}

static void set_bool(cJSON* o, const char* k, int v) {
    cJSON_DeleteItemFromObjectCaseSensitive(o, k);
    cJSON_AddBoolToObject(o, k, v ? 1 : 0);
}

static void set_str(cJSON* o, const char* k, const char* v) {
    cJSON_DeleteItemFromObjectCaseSensitive(o, k);
    cJSON_AddStringToObject(o, k, v ? v : "");
}

static void set_num(cJSON* o, const char* k, double v) {
    cJSON_DeleteItemFromObjectCaseSensitive(o, k);
    cJSON_AddNumberToObject(o, k, v);
}

static void ensure_str(cJSON* o, const char* k, const char* def) {
    cJSON* it = obj_get(o, k);
    if (it && cJSON_IsString(it)) return;
    set_str(o, k, def ? def : "");
}

static void ensure_bool(cJSON* o, const char* k, int def) {
    cJSON* it = obj_get(o, k);
    if (it && cJSON_IsBool(it)) return;
    set_bool(o, k, def);
}

static cJSON* ensure_obj(cJSON* o, const char* k) {
    cJSON* it = obj_get(o, k);
    if (it && cJSON_IsObject(it)) return it;
    if (it) cJSON_DeleteItemFromObjectCaseSensitive(o, k);
    it = cJSON_CreateObject();
    if (it) cJSON_AddItemToObject(o, k, it);
    return it;
}

static cJSON* ensure_arr(cJSON* o, const char* k) {
    cJSON* it = obj_get(o, k);
    if (it && cJSON_IsArray(it)) return it;
    if (it) cJSON_DeleteItemFromObjectCaseSensitive(o, k);
    it = cJSON_CreateArray();
    if (it) cJSON_AddItemToObject(o, k, it);
    return it;
}

static void clamp_conf(cJSON* intent) {
    cJSON* c = obj_get(intent, "confidence");
    double v;
    if (!c || !cJSON_IsNumber(c)) { set_num(intent, "confidence", 0.0); return; }
    v = c->valuedouble;
    if (v != v) v = 0.0;           /* NaN */
    if (v < 0.0) v = 0.0;
    if (v > 1.0) v = 1.0;
    if (v != c->valuedouble) set_num(intent, "confidence", v);
}

/* 规范化意图对象：id/label 为字符串，confidence 在 0~1；缺失补 unknown */
static void normalize_intent(cJSON* parent, const char* key) {
    cJSON* it = obj_get(parent, key);
    if (!it || !cJSON_IsObject(it)) {
        if (it) cJSON_DeleteItemFromObjectCaseSensitive(parent, key);
        it = cJSON_CreateObject();
        if (!it) return;
        cJSON_AddStringToObject(it, "id", "unknown");
        cJSON_AddStringToObject(it, "label", "");
        cJSON_AddNumberToObject(it, "confidence", 0.0);
        cJSON_AddItemToObject(parent, key, it);
        return;
    }
    ensure_str(it, "id", "unknown");
    ensure_str(it, "label", "");
    clamp_conf(it);
}

/* 数组内的条目若为 null/非对象则删除；仅对象保留 */
static void drop_non_object_items(cJSON* arr) {
    int i;
    if (!arr || !cJSON_IsArray(arr)) return;
    for (i = 0; i < cJSON_GetArraySize(arr); ) {
        cJSON* it = cJSON_GetArrayItem(arr, i);
        if (!it || !cJSON_IsObject(it)) { cJSON_DeleteItemFromArray(arr, i); continue; }
        i++;
    }
}

/* 字符串数组：非字符串条目转为 JSON 文本字符串；null 直接删除 */
static void normalize_str_array(cJSON* arr) {
    int i;
    if (!arr || !cJSON_IsArray(arr)) return;
    for (i = 0; i < cJSON_GetArraySize(arr); ) {
        cJSON* it = cJSON_GetArrayItem(arr, i);
        if (it && cJSON_IsString(it)) { i++; continue; }
        if (!it || cJSON_IsNull(it)) { cJSON_DeleteItemFromArray(arr, i); continue; }
        {
            char* txt = cJSON_PrintUnformatted(it);
            cJSON* ns = cJSON_CreateString(txt ? txt : "");
            free(txt);
            if (ns) cJSON_ReplaceItemInArray(arr, i, ns);
            else cJSON_DeleteItemFromArray(arr, i);
            i++;
        }
    }
}

static void normalize_actions(cJSON* parent) {
    cJSON* arr = ensure_arr(parent, "actions");
    int i;
    if (!arr) return;
    drop_non_object_items(arr);
    for (i = 0; i < cJSON_GetArraySize(arr); i++) {
        cJSON* a = cJSON_GetArrayItem(arr, i);
        ensure_str(a, "action", "");
        ensure_obj(a, "params");
        /* 缺失 requires_confirm 时保守按 true 处理（写/执行类需确认） */
        ensure_bool(a, "requires_confirm", 1);
        ensure_str(a, "command_id", "");
    }
}

/* 规范化模型返回对象（原地修改，保留模型给出的全部内容与额外字段） */
static void normalize_result(cJSON* root, const char* orig_text) {
    cJSON* sents;
    cJSON* plan;
    int i;
    int any_confirm = 0;

    /* sentences */
    sents = ensure_arr(root, "sentences");
    if (sents) {
        drop_non_object_items(sents);
        for (i = 0; i < cJSON_GetArraySize(sents); i++) {
            cJSON* s = cJSON_GetArrayItem(sents, i);
            cJSON* idx = obj_get(s, "index");
            if (!idx || !cJSON_IsNumber(idx)) set_num(s, "index", (double)(i + 1));
            ensure_str(s, "text", "");
            normalize_intent(s, "intent");
            ensure_obj(s, "slots");
            normalize_actions(s);
            ensure_bool(s, "negated", 0);
            normalize_str_array(ensure_arr(s, "clarify"));
            /* 条件/指代字段若存在则规范为字符串 */
            if (obj_get(s, "condition") && !cJSON_IsString(obj_get(s, "condition")) && !cJSON_IsNull(obj_get(s, "condition")))
                ensure_str(s, "condition", "");
            if (obj_get(s, "ref_resolved") && !cJSON_IsString(obj_get(s, "ref_resolved")) && !cJSON_IsNull(obj_get(s, "ref_resolved")))
                ensure_str(s, "ref_resolved", "");
        }
    }

    /* overall_intent */
    normalize_intent(root, "overall_intent");

    /* plan */
    plan = ensure_arr(root, "plan");
    if (plan) {
        drop_non_object_items(plan);
        for (i = 0; i < cJSON_GetArraySize(plan); i++) {
            cJSON* p = cJSON_GetArrayItem(plan, i);
            cJSON* st = obj_get(p, "step");
            if (!st || !cJSON_IsNumber(st)) set_num(p, "step", (double)(i + 1));
            ensure_str(p, "action", "");
            ensure_obj(p, "params");
            ensure_bool(p, "requires_confirm", 1);
        }
    }

    /* slots / clarifications / explanation */
    ensure_obj(root, "slots");
    normalize_str_array(ensure_arr(root, "clarifications"));
    ensure_str(root, "explanation", "");

    /* requires_confirm：模型给出布尔则保留；缺失则按 action/plan 汇总 */
    {
        cJSON* rc = obj_get(root, "requires_confirm");
        if (!rc || !cJSON_IsBool(rc)) {
            if (sents && cJSON_IsArray(sents)) {
                int si, ai;
                for (si = 0; si < cJSON_GetArraySize(sents); si++) {
                    cJSON* s = cJSON_GetArrayItem(sents, si);
                    cJSON* acts = s ? obj_get(s, "actions") : NULL;
                    if (!acts || !cJSON_IsArray(acts)) continue;
                    for (ai = 0; ai < cJSON_GetArraySize(acts); ai++) {
                        cJSON* a = cJSON_GetArrayItem(acts, ai);
                        cJSON* f = a ? obj_get(a, "requires_confirm") : NULL;
                        if (f && cJSON_IsBool(f) && cJSON_IsTrue(f)) any_confirm = 1;
                    }
                }
            }
            if (plan && cJSON_IsArray(plan)) {
                for (i = 0; i < cJSON_GetArraySize(plan); i++) {
                    cJSON* p = cJSON_GetArrayItem(plan, i);
                    cJSON* f = p ? obj_get(p, "requires_confirm") : NULL;
                    if (f && cJSON_IsBool(f) && cJSON_IsTrue(f)) any_confirm = 1;
                }
            }
            set_bool(root, "requires_confirm", any_confirm);
        }
    }

    /* overall_intent.confidence 缺失时避免恒为 0：若模型只给了句级置信度则不臆造，保持原值 */

    set_bool(root, "ok", 1);
    set_str(root, "tool", "nlu_parse");
    set_str(root, "text", orig_text ? orig_text : "");
}

/* 去掉首尾空白；返回移动后的起点（原地修改） */
static char* trim_ws(char* s) {
    size_t n;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) s[--n] = '\0';
    return s;
}

/* 剥离 ``` / ```json 代码块围栏与首尾空白 */
static char* strip_code_fence(char* s) {
    char* p = trim_ws(s);
    if (strncmp(p, "```", 3) == 0) {
        char* nl = strchr(p, '\n');
        if (nl) p = nl + 1;
        else {
            /* 单行围栏如 ```json {...}```：跳过语言标记直到 JSON 起始字符或空白 */
            p += 3;
            while (*p && *p != '{' && *p != '[' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
        }
        p = trim_ws(p);
        {
            size_t n = strlen(p);
            if (n >= 3 && strcmp(p + n - 3, "```") == 0) {
                p[n - 3] = '\0';
                p = trim_ws(p);
            } else {
                /* 末尾可能带语言标记后残留的 ```：找最后一个 ``` 并截断 */
                char* last = NULL;
                char* q = p;
                while ((q = strstr(q, "```")) != NULL) { last = q; q += 3; }
                if (last) { *last = '\0'; p = trim_ws(p); }
            }
        }
    }
    return p;
}

/* 让摘要为合法 UTF-8 且不含控制字符（用于错误信息里展示模型原始返回） */
static void utf8_fix_tail(char* d, int* jp) {
    int j = *jp;
    int k, back = 0, need, have;
    unsigned char lead;
    if (j <= 0) return;
    k = j - 1;
    while (k >= 0 && back < 4 && ((unsigned char)d[k] & 0xC0) == 0x80) { k--; back++; }
    if (k < 0) { d[0] = '\0'; *jp = 0; return; }
    lead = (unsigned char)d[k];
    if (lead < 0x80) need = 1;
    else if (lead >= 0xF0) need = 4;
    else if (lead >= 0xE0) need = 3;
    else if (lead >= 0xC0) need = 2;
    else need = 1;
    have = j - k;
    if (have < need) { d[k] = '\0'; *jp = k; }
}

static void snippet_sanitize(const char* src, char* dst, int cap) {
    int i = 0, j = 0;
    if (cap <= 0) return;
    dst[0] = '\0';
    if (!src) return;
    while (src[i] && j < cap - 1 && j < 160) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x20) { dst[j++] = ' '; i++; continue; }
        if (c == 0x7f) { i++; continue; }
        dst[j++] = (char)c;
        i++;
    }
    dst[j] = '\0';
    utf8_fix_tail(dst, &j);
}

/* ================= 提示词 ================= */
static const char* const SYS_PROMPT_HEAD =
    "你是「犀照」刑侦全流程办案智能体的大模型语义理解层。你的唯一任务是根据用户输入与上下文，真正理解其语义意图，并输出严格 JSON。\n"
    "不要依赖任何本地词典或关键词匹配；请充分结合语境、指代、省略、否定、条件与多意图进行语义理解。\n"
    "\n"
    "可完成的业务领域包括：案件管理与查询、证据管理与哈希校验、法律文书起草/审查/补正、法定期限计算与预警、"
    "审查合规与审计链校验、人员与财物管理、关系图谱与串并研判、会议与审讯纪要整理、卷宗与推理链导出、"
    "检索与案件记忆、智能研判与建议、监控视频分析、现场扫描与重建、现场3D与场景操控、系统设置与配置、"
    "宿主/设备与桌面操作、无障碍与多模态理解等。\n"
    "\n"
    "输出必须是且仅是一个严格 JSON 对象（不要 Markdown 代码块，不要解释文字，不要注释，不要任何 JSON 之外的字符），schema 如下：\n"
    "{\n"
    "  \"sentences\": [\n"
    "    {\n"
    "      \"index\": 1,\n"
    "      \"text\": \"该句原文\",\n"
    "      \"intent\": {\"id\": \"英文点分意图id\", \"label\": \"中文简短意图名\", \"confidence\": 0.0},\n"
    "      \"slots\": {},\n"
    "      \"actions\": [{\"action\": \"动作标识\", \"params\": {}, \"requires_confirm\": false, \"command_id\": \"\"}],\n"
    "      \"negated\": false,\n"
    "      \"clarify\": [],\n"
    "      \"ref_resolved\": \"(可选)结合上下文解析的指代\",\n"
    "      \"condition\": \"(可选)条件原文\"\n"
    "    }\n"
    "  ],\n"
    "  \"overall_intent\": {\"id\": \"...\", \"label\": \"...\", \"confidence\": 0.0},\n"
    "  \"plan\": [{\"step\": 1, \"action\": \"...\", \"params\": {}, \"requires_confirm\": true}],\n"
    "  \"slots\": {},\n"
    "  \"requires_confirm\": true,\n"
    "  \"clarifications\": [\"需要向用户澄清的中文问题\"],\n"
    "  \"explanation\": \"用一两句中文说明你的理解\"\n"
    "}\n"
    "\n"
    "约束：\n"
    "1. 按真实语义单元拆分句子（不要机械按标点切分），index 从 1 递增，text 保留该句原文；无法识别的句子 intent.id 用 \"unknown\"。\n"
    "2. intent.id 与 action 使用英文点分或蛇形标识（如 review.sixdim、evidence.list、deadline.list、export.dossier 等）；intent.label 用中文。confidence 取 0~1。\n"
    "3. slots 放按语义抽出的信息（如 case_no、case_id、date_range、documents、evidence、persons、amounts、condition、target 等）；不要编造用户未提及的案号、日期、人名或名称，缺失就不填或填 null。\n"
    "4. 涉及写入、修改、导出、删除、审查、执行、发送等有副作用的动作，action.requires_confirm=true；只读查询类为 false。\n"
    "5. 多意图：一句话含多个意图时拆成多个 sentences，并在 plan 中按语义先后给出步骤（step 从 1 递增，只收录未被否定的可执行步骤）。\n"
    "6. 否定：如“不要导出卷宗”“别删除”等，对应 sentence 的 negated=true，不要把它作为可执行写入步骤放进 plan。\n"
    "7. 指代与省略：结合 context（case_id、case_no、page、last_intent 等）解析“它/这个案件/刚才那个”等，可在 sentence 的 ref_resolved 说明解析结果。\n"
    "8. 条件：如“如果超期就提醒我”，把条件原文保留在 condition 字段，并在 params 中体现。\n"
    "9. 缺少关键信息（如案件编号、对象、时间不明确）时，在 clarifications 和对应 sentence 的 clarify 中提出简明中文问题，并降低 confidence；不要自行假定具体案号或日期。\n"
    "10. 整体字段：overall_intent 概括整体目标；plan 汇总可执行步骤；slots 汇总各句槽位；只要存在任意 requires_confirm=true 的 action 或 plan 步骤，整体 requires_confirm 即为 true，否则 false；explanation 用一两句中文说明理解。\n"
    "11. 可用命令：如果下方给出可用命令清单（id | title），当用户意图匹配某条命令时，在对应动作中填写 command_id 为该命令 id；不要编造清单中不存在的 command_id，无法匹配时留空字符串。\n"
    "12. 只输出严格 JSON 对象；不要输出 Markdown 代码块、不要输出 JSON 以外的任何文字。\n";

static void build_cmd_list(Buf* b, cJSON* commands) {
    int i, n = (commands && cJSON_IsArray(commands)) ? cJSON_GetArraySize(commands) : 0;
    if (n <= 0) { buf_puts(b, "（本次请求未提供可用命令清单）\n"); return; }
    if (n > 200) n = 200;
    for (i = 0; i < n; i++) {
        cJSON* c = cJSON_GetArrayItem(commands, i);
        cJSON* id;
        cJSON* title;
        if (!c || !cJSON_IsObject(c)) continue;
        id = obj_get(c, "id");
        title = obj_get(c, "title");
        if (!id || !cJSON_IsString(id) || !id->valuestring || !id->valuestring[0]) continue;
        buf_printf(b, "- %s | %s\n", id->valuestring,
                   (title && cJSON_IsString(title) && title->valuestring) ? title->valuestring : id->valuestring);
    }
}

static char* build_system_prompt(cJSON* commands) {
    Buf b;
    buf_init(&b);
    buf_puts(&b, SYS_PROMPT_HEAD);
    buf_puts(&b, "\n可用命令清单（id | title）：\n");
    build_cmd_list(&b, commands);
    if (b.oom || !b.p) { buf_free(&b); return NULL; }
    if (b.len > SYS_CAP) b.p[SYS_CAP - 1] = '\0';
    return b.p;
}

/* user prompt：只传原始 text + context + commands 的 JSON，不添加任何本地词典解释 */
static char* build_user_prompt(const char* text, cJSON* context, cJSON* commands) {
    cJSON* u = cJSON_CreateObject();
    char* s;
    if (!u) return NULL;
    cJSON_AddStringToObject(u, "text", text ? text : "");
    if (context && cJSON_IsObject(context)) cJSON_AddItemToObject(u, "context", cJSON_Duplicate(context, 1));
    else cJSON_AddItemToObject(u, "context", cJSON_CreateObject());
    if (commands && cJSON_IsArray(commands)) cJSON_AddItemToObject(u, "commands", cJSON_Duplicate(commands, 1));
    else cJSON_AddItemToObject(u, "commands", cJSON_CreateArray());
    s = cJSON_PrintUnformatted(u);
    cJSON_Delete(u);
    if (s && strlen(s) > USER_CAP) {
        /* 过长的请求会超预算：保持原样返回，由模型调用侧报错（不静默截断乱改） */
    }
    return s;
}

/* ================= 入口 ================= */
char* XzNluParse(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* jtext = NULL;
    cJSON* jctx = NULL;
    cJSON* jcmds = NULL;
    const char* text = NULL;
    char case_id[160] = "";
    char* sys_prompt = NULL;
    char* user_prompt = NULL;
    char* model_out = NULL;
    char* cleaned = NULL;
    char* result = NULL;
    char merr[512] = "";
    char msg[MSG_CAP];
    int rc = 0;

    if (err && err_cap > 0) err[0] = '\0';

    if (!req_json || !req_json[0])
        return err_json("BAD_REQUEST", "请求体为空", err, err_cap);
    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return err_json("BAD_REQUEST", "请求体不是合法 JSON 对象", err, err_cap);
    }
    jtext = obj_get(root, "text");
    if (!jtext || !cJSON_IsString(jtext) || !jtext->valuestring || !jtext->valuestring[0]) {
        cJSON_Delete(root);
        return err_json("BAD_REQUEST", "缺少 text 字段或内容为空", err, err_cap);
    }
    text = jtext->valuestring;
    jctx = obj_get(root, "context");
    if (jctx && !cJSON_IsObject(jctx)) jctx = NULL;
    jcmds = obj_get(root, "commands");
    if (jcmds && !cJSON_IsArray(jcmds)) jcmds = NULL;
    if (jctx) {
        cJSON* cid = obj_get(jctx, "case_id");
        if (cid && cJSON_IsString(cid) && cid->valuestring)
            snprintf(case_id, sizeof(case_id), "%s", cid->valuestring);
    }

    /* 1) 检查模型配置，未配置直接透明失败 */
    if (!AiHasDeepSeek()) {
        snprintf(msg, sizeof(msg),
                 "大模型未配置：未配置 DeepSeek API Key，请在设置中配置大模型/DeepSeek 后重试。");
        cJSON_Delete(root);
        return err_json("LLM_UNAVAILABLE", msg, err, err_cap);
    }

    /* 2) 构造提示词 */
    sys_prompt = build_system_prompt(jcmds);
    user_prompt = build_user_prompt(text, jctx, jcmds);
    if (!sys_prompt || !user_prompt) {
        free(sys_prompt);
        free(user_prompt);
        cJSON_Delete(root);
        return err_json("LLM_ERROR", "构造大模型请求失败（内存不足）", err, err_cap);
    }

    /* 3) 调用大模型（同步，JSON 模式，role=chat，按案件归属记用量） */
    model_out = (char*)malloc(MODEL_OUT_CAP);
    if (!model_out) {
        free(sys_prompt);
        free(user_prompt);
        cJSON_Delete(root);
        return err_json("LLM_ERROR", "内存不足", err, err_cap);
    }
    model_out[0] = '\0';
    rc = AiJsonSimpleRoleMax("chat", case_id, sys_prompt, user_prompt, 2400, model_out, MODEL_OUT_CAP, merr, (int)sizeof(merr));
    free(sys_prompt);
    free(user_prompt);
    if (!rc) {
        if (!AiHasDeepSeek() || strstr(merr, "未配置")) {
            snprintf(msg, sizeof(msg),
                     "大模型未配置：%s（请在设置中配置大模型/DeepSeek 后重试）",
                     merr[0] ? merr : "未配置 DeepSeek API Key");
            free(model_out);
            cJSON_Delete(root);
            return err_json("LLM_UNAVAILABLE", msg, err, err_cap);
        }
        snprintf(msg, sizeof(msg),
                 "调用大模型失败：%s（请检查网络连接，并在设置中配置大模型/DeepSeek 后重试）",
                 merr[0] ? merr : "未知错误");
        free(model_out);
        cJSON_Delete(root);
        return err_json("LLM_ERROR", msg, err, err_cap);
    }

    /* 4) 解析模型返回：剥离代码块围栏/空白后 cJSON_Parse */
    cleaned = strip_code_fence(model_out);
    if (!cleaned[0]) {
        snprintf(msg, sizeof(msg),
                 "大模型返回内容为空，无法解析为语义结果（请在设置中配置大模型/DeepSeek 后重试）");
        free(model_out);
        cJSON_Delete(root);
        return err_json("LLM_INVALID_JSON", msg, err, err_cap);
    }
    {
        cJSON* parsed = cJSON_Parse(cleaned);
        if (!parsed || !cJSON_IsObject(parsed)) {
            char snip[200] = "";
            snippet_sanitize(cleaned, snip, (int)sizeof(snip));
            if (parsed) cJSON_Delete(parsed);
            snprintf(msg, sizeof(msg),
                     "大模型返回内容不是合法 JSON 对象，无法解析（可能在输出中被截断或格式不符）；"
                     "请在设置中确认大模型/DeepSeek 可用。返回摘要：%s",
                     snip[0] ? snip : "（空）");
            free(model_out);
            cJSON_Delete(root);
            return err_json("LLM_INVALID_JSON", msg, err, err_cap);
        }

        /* 5) 规范化（保留模型给出的意图/槽位/动作内容，不按关键词改写） */
        normalize_result(parsed, text);
        result = cJSON_PrintUnformatted(parsed);
        cJSON_Delete(parsed);
    }

    free(model_out);
    cJSON_Delete(root);
    if (!result) {
        return err_json("LLM_ERROR", "语义结果序列化失败（内存不足）", err, err_cap);
    }
    return result;
}
