/* xz_interview.c - 犀照「大模型询问/讯问提纲生成」核心实现（C99 + cJSON + ai.h）
 *
 * 建议 HTTP 路由：POST /interview/outline -> XzInterviewOutline(body, err, sizeof(err))
 *
 * 设计目标：
 *  1) 纯输入 + 大模型：不读 DB、不访问文件/网络（除 ai.c 内部的大模型 HTTP 调用）；
 *     请求 JSON：{"case_id":"可选","goal":"...","focus":[...],"case_context":{...}}；
 *  2) 通过 AiJsonSimpleRoleMax("chat", case_id, system, user, 2600, out, 64KB, err, ecap)
 *     同步调用已配置大模型；system 设定角色、严格 JSON 输出契约与合法合规护栏；
 *     user 只传（精简/截断后的）输入 JSON，不附加任何本地词表内容；
 *  3) 解析模型返回（剥离 ```json 代码块、容错截取 {...}）后仅做结构规范化：
 *     补全数组/字段、seq 连续编号、保留模型内容不按关键字改写；
 *     输出恒带 requires_human_review:true、ok:true、tool:"interview_outline"；
 *  4) 失败透明：模型未配置 / 调用失败 / 返回非法 JSON 时返回 ok:false + code + 中文 message
 *     并写 err，绝不降级为本地模板假装成功；
 *  5) 仅作询问/讯问思路辅助，不构成事实认定或法律意见，所有内容须人工审核。
 */
#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "ai.h"
#include "xz_interview.h"

#define IV_MODEL_OUT_CAP (64 * 1024)
#define IV_MSG_CAP       1024

/* ================= 基础工具 ================= */

static void iv_set_err(char* err, int err_cap, const char* msg) {
    if (err && err_cap > 0) snprintf(err, (size_t)err_cap, "%s", msg ? msg : "");
}

static cJSON* iv_obj_get(cJSON* o, const char* k) {
    if (!o || !cJSON_IsObject(o) || !k) return NULL;
    return cJSON_GetObjectItemCaseSensitive(o, k);
}

static const char* iv_jstr(cJSON* o, const char* k) {
    cJSON* it = iv_obj_get(o, k);
    if (it && cJSON_IsString(it) && it->valuestring) return it->valuestring;
    return NULL;
}

/* 失败契约 JSON：{"ok":false,"tool":"interview_outline","code":...,"message":...} */
static char* iv_fail(const char* code, const char* msg, char* err, int err_cap) {
    cJSON* r;
    char* out;
    iv_set_err(err, err_cap, msg);
    r = cJSON_CreateObject();
    if (!r) {
        char* fb = (char*)malloc(160);
        if (fb) strcpy(fb, "{\"ok\":false,\"tool\":\"interview_outline\",\"code\":\"LLM_ERROR\",\"message\":\"内存不足\"}");
        return fb;
    }
    cJSON_AddBoolToObject(r, "ok", 0);
    cJSON_AddStringToObject(r, "tool", "interview_outline");
    cJSON_AddStringToObject(r, "code", code ? code : "LLM_ERROR");
    cJSON_AddStringToObject(r, "message", msg ? msg : "询问/讯问提纲生成失败");
    out = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return out;
}

/* 按 UTF-8 字符边界截断并复制到新分配的缓冲区（调用者 free），绝不切坏多字节汉字 */
static char* iv_clip_new(const char* src, size_t max_bytes) {
    size_t len;
    char* dst;
    if (!src) return NULL;
    len = strlen(src);
    if (len > max_bytes) {
        len = max_bytes;
        while (len > 0 && (((unsigned char)src[len]) & 0xC0) == 0x80) len--;
    }
    dst = (char*)malloc(len + 1);
    if (!dst) return NULL;
    if (len > 0) memcpy(dst, src, len);
    dst[len] = '\0';
    return dst;
}

static void iv_add_clipped(cJSON* obj, const char* key, const char* val, size_t max_bytes) {
    char* tmp;
    if (!obj || !key || !val || !val[0]) return;
    tmp = iv_clip_new(val, max_bytes);
    if (!tmp) return;
    cJSON_AddStringToObject(obj, key, tmp);
    free(tmp);
}

/* 清洗字符串摘要用于错误信息展示（去控制字符、修正 UTF-8 尾部） */
static void iv_snippet(const char* src, char* dst, int cap) {
    int i = 0, j = 0, k, back = 0, need, have;
    unsigned char lead;
    if (!dst || cap <= 0) return;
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
    if (j <= 0) return;
    k = j - 1;
    while (k >= 0 && back < 4 && ((unsigned char)dst[k] & 0xC0) == 0x80) { k--; back++; }
    if (k < 0) { dst[0] = '\0'; return; }
    lead = (unsigned char)dst[k];
    if (lead < 0x80) need = 1;
    else if (lead >= 0xF0) need = 4;
    else if (lead >= 0xE0) need = 3;
    else if (lead >= 0xC0) need = 2;
    else need = 1;
    have = j - k;
    if (have < need) dst[k] = '\0';
}

/* ================= 系统提示词（角色 + 契约 + 护栏） ================= */

static const char* IV_SYSTEM =
    "你是「犀照」刑侦询问/讯问提纲辅助生成器，仅作办案辅助，所有内容须人工审核。\n"
    "你的任务：根据用户提供的询问目标、关注点以及案件背景、证言、矛盾线索、多模态线索，"
    "生成结构化、可回溯、合法合规的询问/讯问提纲。\n"
    "\n"
    "【合规与安全护栏（必须严格遵守）】\n"
    "1. 本提纲仅作询问/讯问思路辅助，不构成事实认定、法律意见或证据结论；不得把任何线索直接表述为已认定事实。\n"
    "2. 不得生成诱导性、威胁、欺骗、承诺从宽或侵犯人身/诉讼权利的问题；问题应中立、开放、可核实。\n"
    "3. 不得基于表情/微表情、面部、手势等线索推断“说谎”“紧张”“情绪”或真伪结论；"
    "若输入含此类线索，只能以“客观观察线索，需核实”的方式列入 verification_items（或作为 basis/caution 中的待核实观察线索），"
    "不得把表情/微表情线索作为问题中的说谎依据。\n"
    "4. 每条问题的 basis 尽量引用输入中真实存在的证言/证据/矛盾/线索；无依据或依据不足时写“待核实”。"
    "不得编造证据编号、法条、时间、人名或事实。\n"
    "5. 涉及未成年人、律师在场、同步录音录像、通知监护人或合适成年人等程序性提醒，"
    "按通用规范提示“按当地规范执行，待核实”，不得臆造具体条款。\n"
    "6. 不得输出与提纲无关的内容，不得输出任何 JSON 之外的文字。\n"
    "\n"
    "【输出格式】\n"
    "只输出一个严格 JSON 对象（不要 Markdown 代码块，不要解释文字，不要注释），结构必须为：\n"
    "{\"outline\":{\"objectives\":[\"本次询问要查明的核心问题\"],"
    "\"questions\":[{\"seq\":1,\"question\":\"...\",\"purpose\":\"...\","
    "\"basis\":\"依据（引用输入中的证言/证据/矛盾/线索或注明‘待核实’）\","
    "\"followups\":[\"可能的追问\"],\"evidence\":[\"相关证据/线索\"],\"caution\":\"注意事项（可选）\"}],"
    "\"verification_items\":[\"需核实/待补证事项\"],"
    "\"legal_reminders\":[\"合法性/程序提醒\"],"
    "\"summary\":\"提纲摘要\"},\"requires_human_review\":true}\n"
    "\n"
    "【字段要求】\n"
    "1. objectives：本次询问/讯问要查明的核心问题，3-5 条。\n"
    "2. questions：按建议提问顺序排列，seq 从 1 连续递增，3-6 条（精简）；由易到难、先开放后具体；"
    "每条包含 question、purpose、basis、followups（可为空数组）、evidence（相关证据/线索，可为空数组）、caution（可为空字符串）。\n"
    "3. verification_items：需核实/待补证事项；输入中的表情/微表情等观察线索只能列在此处并标注“客观观察线索，需核实”。\n"
    "4. legal_reminders：合法性/程序提醒；按通用规范提示“按当地规范执行，待核实”。\n"
    "5. summary：用中文概括提纲思路，并注明仅供办案辅助、须人工审核。\n"
    "6. requires_human_review 必须为 true。\n"
    "7. 所有字段齐全；没有内容时用空数组或空字符串；输出必须紧凑（不要缩进与多余换行），各字段文字简短，确保 JSON 括号完整闭合、不超长。";

/* ================= 用户提示词：只传精简后的输入 JSON ================= */

/* 截断式复制数组：字符串条目按 max_item 截断；对象/数组条目序列化后按 max_item 截断为文本，保留语义 */
static cJSON* iv_clip_array(cJSON* src, int max_items, size_t max_item) {
    cJSON* arr = cJSON_CreateArray();
    int i, n;
    if (!arr) return NULL;
    if (!src || !cJSON_IsArray(src)) return arr;
    n = cJSON_GetArraySize(src);
    if (n > max_items) n = max_items;
    for (i = 0; i < n; i++) {
        cJSON* it = cJSON_GetArrayItem(src, i);
        char* tmp = NULL;
        if (!it) continue;
        if (cJSON_IsString(it) && it->valuestring && it->valuestring[0]) {
            tmp = iv_clip_new(it->valuestring, max_item);
        } else if (cJSON_IsObject(it) || cJSON_IsArray(it)) {
            char* raw = cJSON_PrintUnformatted(it);
            if (raw) {
                tmp = iv_clip_new(raw, max_item);
                free(raw);
            }
        }
        if (tmp) {
            if (tmp[0]) cJSON_AddItemToArray(arr, cJSON_CreateString(tmp));
            free(tmp);
        }
    }
    return arr;
}

static cJSON* iv_build_llm_input(cJSON* root) {
    cJSON* u = cJSON_CreateObject();
    cJSON* ctx = iv_obj_get(root, "case_context");
    cJSON* focus = iv_obj_get(root, "focus");
    const char* s;
    if (!u) return NULL;

    s = iv_jstr(root, "case_id");
    if (s && s[0]) iv_add_clipped(u, "case_id", s, 128);
    s = iv_jstr(root, "goal");
    if (s && s[0]) iv_add_clipped(u, "goal", s, 4000);
    if (focus && cJSON_IsArray(focus)) {
        cJSON* fa = iv_clip_array(focus, 20, 200);
        if (fa && cJSON_GetArraySize(fa) > 0) cJSON_AddItemToObject(u, "focus", fa);
        else if (fa) cJSON_Delete(fa);
    }
    if (ctx && cJSON_IsObject(ctx)) {
        cJSON* co = cJSON_CreateObject();
        if (co) {
            s = iv_jstr(ctx, "title");
            if (s && s[0]) iv_add_clipped(co, "title", s, 300);
            s = iv_jstr(ctx, "summary");
            if (s && s[0]) iv_add_clipped(co, "summary", s, 1500);
            s = iv_jstr(ctx, "extra");
            if (s && s[0]) iv_add_clipped(co, "extra", s, 3000);
            {
                static const char* const arr_keys[] = { "evidence", "statements", "conflicts", "clues" };
                int i;
                for (i = 0; i < (int)(sizeof(arr_keys) / sizeof(arr_keys[0])); i++) {
                    cJSON* src = iv_obj_get(ctx, arr_keys[i]);
                    if (src && cJSON_IsArray(src)) {
                        cJSON* a = iv_clip_array(src, 30, 400);
                        if (a && cJSON_GetArraySize(a) > 0) cJSON_AddItemToObject(co, arr_keys[i], a);
                        else if (a) cJSON_Delete(a);
                    }
                }
            }
            if (cJSON_GetArraySize(co) > 0) cJSON_AddItemToObject(u, "case_context", co);
            else cJSON_Delete(co);
        }
    }
    return u;
}

/* ================= 模型输出解析与规范化 ================= */

/* 容错提取 JSON 对象：跳过可能的 ```json 代码块围栏/前后缀文字，取第一个 { 到最后一个 } 之间内容解析 */
static cJSON* iv_extract_json(const char* raw) {
    const char* p;
    const char* start = NULL;
    const char* end = NULL;
    const char* q;
    char* buf;
    size_t len;
    cJSON* root;
    if (!raw) return NULL;
    p = raw;
    while (*p) {
        if (*p == '{') { start = p; break; }
        p++;
    }
    if (!start) return NULL;
    q = start;
    while (*q) {
        if (*q == '}') end = q;
        q++;
    }
    if (!end || end < start) return NULL;
    len = (size_t)(end - start + 1);
    buf = (char*)malloc(len + 1);
    if (!buf) return NULL;
    memcpy(buf, start, len);
    buf[len] = '\0';
    root = cJSON_Parse(buf);
    free(buf);
    return root;
}

/* 字符串数组规范化：仅保留非空字符串，按 UTF-8 边界截断，最多 max_items 条 */
static cJSON* iv_norm_str_array(cJSON* src, int max_items, size_t max_len) {
    cJSON* arr = cJSON_CreateArray();
    int i, n;
    if (!arr) return NULL;
    if (!src || !cJSON_IsArray(src)) return arr;
    n = cJSON_GetArraySize(src);
    for (i = 0; i < n && cJSON_GetArraySize(arr) < max_items; i++) {
        cJSON* it = cJSON_GetArrayItem(src, i);
        char* tmp;
        if (!it || !cJSON_IsString(it) || !it->valuestring || !it->valuestring[0]) continue;
        tmp = iv_clip_new(it->valuestring, max_len);
        if (!tmp) continue;
        cJSON_AddItemToArray(arr, cJSON_CreateString(tmp));
        free(tmp);
    }
    return arr;
}

static const char* iv_str_or_empty(cJSON* src, const char* key) {
    const char* s = iv_jstr(src, key);
    return (s && s[0]) ? s : "";
}

/* questions 规范化：保留模型内容不改写；缺失字段补空；seq 连续编号 1..N；缺少 question 的条目跳过 */
static cJSON* iv_norm_questions(cJSON* src) {
    cJSON* arr = cJSON_CreateArray();
    int i, n;
    if (!arr) return NULL;
    if (!src || !cJSON_IsArray(src)) return arr;
    n = cJSON_GetArraySize(src);
    for (i = 0; i < n; i++) {
        cJSON* it = cJSON_GetArrayItem(src, i);
        const char* question;
        cJSON* o;
        if (!it || !cJSON_IsObject(it)) continue;
        question = iv_jstr(it, "question");
        if (!question || !question[0]) continue;
        o = cJSON_CreateObject();
        if (!o) continue;
        cJSON_AddNumberToObject(o, "seq", cJSON_GetArraySize(arr) + 1);
        cJSON_AddStringToObject(o, "question", question);
        cJSON_AddStringToObject(o, "purpose", iv_str_or_empty(it, "purpose"));
        cJSON_AddStringToObject(o, "basis", iv_str_or_empty(it, "basis"));
        cJSON_AddItemToObject(o, "followups", iv_norm_str_array(iv_obj_get(it, "followups"), 8, 300));
        cJSON_AddItemToObject(o, "evidence", iv_norm_str_array(iv_obj_get(it, "evidence"), 12, 300));
        cJSON_AddStringToObject(o, "caution", iv_str_or_empty(it, "caution"));
        cJSON_AddItemToArray(arr, o);
    }
    return arr;
}

/* 规范化模型返回的 outline 对象并封装为最终契约 JSON */
static char* iv_normalize(cJSON* model) {
    cJSON* outline;
    cJSON* out;
    char* s;
    if (!model || !cJSON_IsObject(model)) return NULL;
    outline = iv_obj_get(model, "outline");
    if (!outline || !cJSON_IsObject(outline)) {
        /* 兼容模型直接输出平铺字段（未包 outline） */
        if (iv_obj_get(model, "questions") || iv_obj_get(model, "objectives")) {
            outline = model;
        } else {
            return NULL;
        }
    }
    out = cJSON_CreateObject();
    if (!out) return NULL;
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "tool", "interview_outline");
    {
        cJSON* o = cJSON_CreateObject();
        if (!o) { cJSON_Delete(out); return NULL; }
        cJSON_AddItemToObject(o, "objectives", iv_norm_str_array(iv_obj_get(outline, "objectives"), 12, 400));
        cJSON_AddItemToObject(o, "questions", iv_norm_questions(iv_obj_get(outline, "questions")));
        cJSON_AddItemToObject(o, "verification_items", iv_norm_str_array(iv_obj_get(outline, "verification_items"), 30, 500));
        cJSON_AddItemToObject(o, "legal_reminders", iv_norm_str_array(iv_obj_get(outline, "legal_reminders"), 20, 500));
        cJSON_AddStringToObject(o, "summary", iv_str_or_empty(outline, "summary"));
        cJSON_AddItemToObject(out, "outline", o);
    }
    cJSON_AddBoolToObject(out, "requires_human_review", 1);
    s = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    return s;
}

/* ================= 主入口 ================= */

char* XzInterviewOutline(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* jgoal = NULL;
    cJSON* jctx = NULL;
    const char* goal;
    char case_id[160] = "";
    char* user_prompt = NULL;
    char* model_out = NULL;
    char* result = NULL;
    char llm_err[512] = "";
    char msg[IV_MSG_CAP];
    int has_ctx = 0;

    if (err && err_cap > 0) err[0] = '\0';

    if (!req_json || !req_json[0]) {
        return iv_fail("NO_INPUT", "请求为空：未提供询问目标（goal）与案件背景（case_context）", err, err_cap);
    }
    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return iv_fail("BAD_REQUEST", "请求体不是合法 JSON 对象", err, err_cap);
    }

    jgoal = iv_obj_get(root, "goal");
    goal = (jgoal && cJSON_IsString(jgoal) && jgoal->valuestring) ? jgoal->valuestring : "";
    jctx = iv_obj_get(root, "case_context");
    if (jctx && cJSON_IsObject(jctx) && cJSON_GetArraySize(jctx) > 0) has_ctx = 1;
    if (!goal[0] && !has_ctx) {
        cJSON_Delete(root);
        return iv_fail("NO_INPUT", "未提供询问目标（goal）且无案件背景（case_context），无法生成提纲", err, err_cap);
    }
    {
        const char* cid = iv_jstr(root, "case_id");
        if (cid && cid[0]) {
            size_t n = strlen(cid);
            if (n >= sizeof(case_id)) n = sizeof(case_id) - 1;
            memcpy(case_id, cid, n);
            case_id[n] = '\0';
        }
    }

    /* 1) 模型配置检查：未配置时透明失败，不降级为模板 */
    if (!AiHasDeepSeek()) {
        cJSON_Delete(root);
        return iv_fail("LLM_UNAVAILABLE",
                       "大模型未配置（未配置 DeepSeek API Key），无法生成询问/讯问提纲；请在设置中配置大模型后重试",
                       err, err_cap);
    }

    /* 2) 构造 user prompt：仅传精简后的输入 JSON，不附加任何本地词表解释 */
    {
        cJSON* u = iv_build_llm_input(root);
        cJSON_Delete(root);
        root = NULL;
        if (!u) {
            return iv_fail("LLM_ERROR", "构造大模型请求失败（内存不足）", err, err_cap);
        }
        user_prompt = cJSON_PrintUnformatted(u);
        cJSON_Delete(u);
        if (!user_prompt) {
            return iv_fail("LLM_ERROR", "构造大模型请求失败（内存不足）", err, err_cap);
        }
    }

    /* 3) 调用大模型（JSON 模式，role=chat，max_tokens=2600，按案件归属记录用量） */
    model_out = (char*)malloc(IV_MODEL_OUT_CAP);
    if (!model_out) {
        free(user_prompt);
        return iv_fail("LLM_ERROR", "内存不足", err, err_cap);
    }
    model_out[0] = '\0';
    if (!AiJsonSimpleRoleMax("chat", case_id, IV_SYSTEM, user_prompt, 4096,
                             model_out, IV_MODEL_OUT_CAP, llm_err, (int)sizeof(llm_err))) {
        const char* em = llm_err[0] ? llm_err : "未知错误";
        int unavail = (!AiHasDeepSeek()) || strstr(em, "未配置") != NULL || strstr(em, "API Key") != NULL;
        if (unavail) {
            snprintf(msg, sizeof(msg), "大模型未配置：%s（请在设置中配置大模型/DeepSeek 后重试）", em);
        } else {
            snprintf(msg, sizeof(msg), "调用大模型失败：%s（请检查网络连接并在设置中配置大模型后重试）", em);
        }
        free(model_out);
        free(user_prompt);
        return iv_fail(unavail ? "LLM_UNAVAILABLE" : "LLM_ERROR", msg, err, err_cap);
    }
    free(user_prompt);
    user_prompt = NULL;

    /* 4) 解析模型返回：容错截取 JSON 对象 */
    {
        cJSON* model = iv_extract_json(model_out);
        if (!model || !cJSON_IsObject(model)) {
            char snip[200] = "";
            iv_snippet(model_out, snip, (int)sizeof(snip));
            if (model) cJSON_Delete(model);
            free(model_out);
            snprintf(msg, sizeof(msg),
                     "大模型返回内容不是合法 JSON 对象，无法解析（可能输出被截断或格式不符）；返回摘要：%s",
                     snip[0] ? snip : "（空）");
            return iv_fail("LLM_INVALID_JSON", msg, err, err_cap);
        }
        result = iv_normalize(model);
        cJSON_Delete(model);
        free(model_out);
        if (!result) {
            return iv_fail("LLM_INVALID_JSON",
                           "大模型返回的 JSON 缺少 outline/questions/objectives 结构，无法生成提纲", err, err_cap);
        }
    }
    return result;
}
