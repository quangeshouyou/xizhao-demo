/* xz_qtree.c - 犀照「大模型案件追问树」核心实现（C99 + cJSON + ai.h）
 *
 * 建议 HTTP 路由：POST /qtree/build -> XzQuestionTree(body, err, sizeof(err))
 *
 * 设计目标：
 *  1) 纯输入 + 大模型：不读 DB、不访问文件/网络（除 ai.c 内部大模型 HTTP 调用）；
 *     请求 JSON：{"case_id":"可选","topic":"必填","context":"可选文本",
 *                "depth":1-3,"max_nodes":3-30}；
 *  2) 通过 AiJsonSimpleRoleMax("chat", case_id, system, user, 3000, out, 64KB, err, ecap)
 *     同步调用已配置大模型；system 设定角色、严格 JSON 契约与合规护栏；
 *  3) 解析模型返回（剥 ```json 围栏 / 容错提取第一个可解析的 {...}）后仅做结构规范化：
 *     严格截断深度 <= depth 与前序节点总数 <= max_nodes（超出丢弃并置 truncated:true），
 *     补全缺失字段/数组，丢弃 question 为空的节点，恒带 requires_human_review:true；
 *  4) 失败透明：未配置 / 调用失败 / 返回非法 JSON 时返回 ok:false + code + 中文 message，
 *     绝不降级为规则模板假装成功；
 *  5) 仅作办案思路辅助，不构成事实认定或法律意见，所有内容须人工审核。
 */
#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "ai.h"
#include "xz_qtree.h"

#define QT_TOOL_NAME        "question_tree"
#define QT_MODEL_OUT_CAP    (64 * 1024)
#define QT_MSG_CAP          1024
#define QT_LLM_MAX_TOKENS   3000
#define QT_TOPIC_MAX        4000
#define QT_CONTEXT_MAX      6000
#define QT_QUESTION_MAX     600
#define QT_PURPOSE_MAX      600
#define QT_BASIS_MAX        800
#define QT_SUMMARY_MAX      2000
#define QT_EVIDENCE_MAX     8
#define QT_EVIDENCE_ITEM    300
#define QT_DEPTH_DEFAULT    2
#define QT_NODES_DEFAULT    12

/* ================= 基础工具 ================= */

static void qt_set_err(char* err, int err_cap, const char* msg) {
    if (err && err_cap > 0) snprintf(err, (size_t)err_cap, "%s", msg ? msg : "");
}

static cJSON* qt_obj_get(cJSON* o, const char* k) {
    if (!o || !cJSON_IsObject(o) || !k) return NULL;
    return cJSON_GetObjectItemCaseSensitive(o, k);
}

static const char* qt_jstr(cJSON* o, const char* k) {
    cJSON* it = qt_obj_get(o, k);
    if (it && cJSON_IsString(it) && it->valuestring) return it->valuestring;
    return NULL;
}

/* 失败契约 JSON：{"ok":false,"tool":"question_tree","code":...,"message":...} */
static char* qt_fail(const char* code, const char* msg, char* err, int err_cap) {
    cJSON* r;
    char* out;
    qt_set_err(err, err_cap, msg);
    r = cJSON_CreateObject();
    if (!r) {
        char* fb = (char*)malloc(160);
        if (fb) strcpy(fb, "{\"ok\":false,\"tool\":\"question_tree\",\"code\":\"LLM_ERROR\",\"message\":\"内存不足\"}");
        return fb;
    }
    cJSON_AddBoolToObject(r, "ok", 0);
    cJSON_AddStringToObject(r, "tool", QT_TOOL_NAME);
    cJSON_AddStringToObject(r, "code", code ? code : "LLM_ERROR");
    cJSON_AddStringToObject(r, "message", msg ? msg : "案件追问树生成失败");
    out = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return out;
}

/* 按 UTF-8 字符边界截断并复制到新缓冲区（调用者 free），不切坏多字节汉字 */
static char* qt_clip_new(const char* src, size_t max_bytes) {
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

/* 去首尾空白后复制（topic 规范化用），调用者 free */
static char* qt_trim_new(const char* src) {
    const char* b;
    const char* e;
    size_t n;
    char* dst;
    if (!src) return NULL;
    b = src;
    while (*b == ' ' || *b == '\t' || *b == '\r' || *b == '\n') b++;
    e = b + strlen(b);
    while (e > b && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) e--;
    n = (size_t)(e - b);
    dst = (char*)malloc(n + 1);
    if (!dst) return NULL;
    if (n > 0) memcpy(dst, b, n);
    dst[n] = '\0';
    return dst;
}

static void qt_add_clipped(cJSON* obj, const char* key, const char* val, size_t max_bytes) {
    char* tmp;
    if (!obj || !key) return;
    if (!val) val = "";
    tmp = qt_clip_new(val, max_bytes);
    if (!tmp) return;
    cJSON_AddStringToObject(obj, key, tmp);
    free(tmp);
}

/* 清洗字符串摘要用于错误信息展示（去控制字符、修正 UTF-8 尾部） */
static void qt_snippet(const char* src, char* dst, int cap) {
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

/* 读取整数参数：兼容数字与数字字符串；缺失或非法时返回默认值 */
static int qt_get_int(cJSON* o, const char* k, int defv) {
    cJSON* it = qt_obj_get(o, k);
    if (!it) return defv;
    if (cJSON_IsNumber(it)) return it->valueint;
    if (cJSON_IsString(it) && it->valuestring && it->valuestring[0]) {
        char* endp = NULL;
        long v = strtol(it->valuestring, &endp, 10);
        if (endp && endp != it->valuestring) return (int)v;
    }
    return defv;
}

/* ================= 系统提示词（角色 + 契约 + 护栏） ================= */

static const char* QT_SYSTEM =
    "你是「犀照」办案追问树辅助生成器。你的输出仅作办案思路辅助，所有内容须人工复核，不构成事实认定、法律意见或证据结论。\n"
    "任务：围绕用户给出的追问主题（topic），结合背景/已有问答/矛盾/线索（context），生成层级式追问树："
    "主问题（root）→ 子追问（children）→ 更深层追问，由宽到窄、开放式优先；每个节点必须给出 purpose（追问目的）与 basis（依据）。\n"
    "\n"
    "【合规与安全护栏（必须严格遵守）】\n"
    "1. 不得编造事实、证据编号、法条、时间、人名、地点；basis 只能引用 context 中真实存在的内容，无依据或依据不足时必须写“待核实”。\n"
    "2. evidence 只能列出 context 中出现的相关证据或线索；没有则输出空数组 []。\n"
    "3. 不得生成诱导性、威胁、欺骗、承诺从宽或侵犯人身/诉讼权利的问题；问题应中立、开放、可核实。\n"
    "4. 表情、微表情、面部、手势等观察线索只能作为“待核实”的客观观察线索，不得据此推断说谎、紧张、情绪或真伪结论。\n"
    "5. 每条问题都必须包含 purpose 与 basis；问题由宽到窄、开放式优先，层层追问关键细节与矛盾点。\n"
    "6. 只输出一个严格 JSON 对象，不得输出 JSON 之外的任何文字、Markdown 代码块或注释。\n"
    "\n"
    "【层级与数量】\n"
    "- 最多 depth 层：root 为第 1 层，其 children 为第 2 层，依此类推；不得超过用户输入中的 depth。\n"
    "- 节点总数（含 root）不超过用户输入中的 max_nodes；请优先保证主线完整、表述精炼。\n"
    "- 无子追问时 children 为空数组 []。\n"
    "\n"
    "【输出格式】只输出一个严格 JSON 对象，结构必须为：\n"
    "{\"summary\":\"总述\",\"root\":{\"question\":\"主问题\",\"purpose\":\"目的\","
    "\"basis\":\"依据（引用 context 或写 待核实）\",\"evidence\":[\"相关证据/线索（可为空）\"],"
    "\"children\":[{\"question\":\"子追问\",\"purpose\":\"...\",\"basis\":\"...\",\"evidence\":[],\"children\":[...]}]},"
    "\"requires_human_review\":true}\n"
    "字段要求：question 非空字符串；purpose、basis 为简短中文；evidence 为字符串数组（可为空）；"
    "requires_human_review 必须为 true；输出紧凑、括号完整闭合、不超长。";

/* ================= 用户提示词：仅传精简后的输入 JSON ================= */

static cJSON* qt_build_llm_input(const char* topic, const char* context, int depth, int max_nodes) {
    cJSON* u = cJSON_CreateObject();
    if (!u) return NULL;
    qt_add_clipped(u, "topic", topic, QT_TOPIC_MAX);
    if (context && context[0]) qt_add_clipped(u, "context", context, QT_CONTEXT_MAX);
    else cJSON_AddStringToObject(u, "context", "");
    cJSON_AddNumberToObject(u, "depth", depth);
    cJSON_AddNumberToObject(u, "max_nodes", max_nodes);
    cJSON_AddStringToObject(u, "depth_note",
        "root 为第 1 层，最多 depth 层；节点总数（含 root）不超过 max_nodes；无依据写 待核实。");
    return u;
}

/* ================= 模型输出解析与规范化 ================= */

/* 容错提取 JSON 对象：跳过 ```json 围栏/前后说明文字，从每个 { 起找平衡的 }
 * （忽略字符串内括号与转义），尝试解析并返回第一个成功的对象 */
static cJSON* qt_extract_json(const char* raw) {
    const char* p;
    int tried = 0;
    if (!raw) return NULL;
    for (p = raw; *p && tried < 64; p++) {
        const char* q;
        int depth = 0;
        int in_str = 0;
        int esc = 0;
        if (*p != '{') continue;
        tried++;
        for (q = p; *q; q++) {
            char c = *q;
            if (in_str) {
                if (esc) esc = 0;
                else if (c == '\\') esc = 1;
                else if (c == '"') in_str = 0;
                continue;
            }
            if (c == '"') { in_str = 1; continue; }
            if (c == '{') { depth++; continue; }
            if (c == '}') {
                depth--;
                if (depth == 0) {
                    size_t len = (size_t)(q - p + 1);
                    char* buf = (char*)malloc(len + 1);
                    cJSON* root;
                    if (!buf) return NULL;
                    memcpy(buf, p, len);
                    buf[len] = '\0';
                    root = cJSON_Parse(buf);
                    free(buf);
                    if (root) return root;
                    break; /* 该起点解析失败，继续尝试下一个 { */
                }
            }
        }
    }
    return NULL;
}

/* evidence 规范化：仅保留非空字符串，按 UTF-8 边界截断，最多 QT_EVIDENCE_MAX 条；兼容单个字符串 */
static cJSON* qt_norm_evidence(cJSON* src) {
    cJSON* arr = cJSON_CreateArray();
    int i, n;
    if (!arr) return NULL;
    if (!src) return arr;
    if (cJSON_IsString(src)) {
        if (src->valuestring && src->valuestring[0]) {
            char* tmp = qt_clip_new(src->valuestring, QT_EVIDENCE_ITEM);
            if (tmp) {
                cJSON_AddItemToArray(arr, cJSON_CreateString(tmp));
                free(tmp);
            }
        }
        return arr;
    }
    if (!cJSON_IsArray(src)) return arr;
    n = cJSON_GetArraySize(src);
    for (i = 0; i < n && cJSON_GetArraySize(arr) < QT_EVIDENCE_MAX; i++) {
        cJSON* it = cJSON_GetArrayItem(src, i);
        char* tmp;
        if (!it || !cJSON_IsString(it) || !it->valuestring || !it->valuestring[0]) continue;
        tmp = qt_clip_new(it->valuestring, QT_EVIDENCE_ITEM);
        if (!tmp) continue;
        cJSON_AddItemToArray(arr, cJSON_CreateString(tmp));
        free(tmp);
    }
    return arr;
}

/* 节点规范化（前序遍历，root 为第 1 层）：
 *  - question 缺失或为空：丢弃该节点（返回 NULL）；
 *  - 超过 depth_limit 或节点总数已达 max_nodes：丢弃并置 *truncated = 1；
 *  - 缺失 purpose/evidence/children 补全；basis 缺失或为空补“待核实”。 */
static cJSON* qt_norm_node(cJSON* raw, int depth, int depth_limit, int max_nodes,
                           int* count, int* max_depth_reached, int* truncated) {
    const char* question;
    const char* purpose;
    const char* basis;
    cJSON* node;
    cJSON* ch_src;
    cJSON* ch_out;
    if (!raw || !cJSON_IsObject(raw)) return NULL;
    if (depth > depth_limit) { *truncated = 1; return NULL; }
    if (*count >= max_nodes) { *truncated = 1; return NULL; }
    question = qt_jstr(raw, "question");
    if (!question || !question[0]) return NULL; /* 丢弃无问题节点 */

    node = cJSON_CreateObject();
    if (!node) return NULL;
    qt_add_clipped(node, "question", question, QT_QUESTION_MAX);
    purpose = qt_jstr(raw, "purpose");
    qt_add_clipped(node, "purpose", purpose ? purpose : "", QT_PURPOSE_MAX);
    basis = qt_jstr(raw, "basis");
    if (!basis || !basis[0]) basis = "待核实";
    qt_add_clipped(node, "basis", basis, QT_BASIS_MAX);
    {
        cJSON* ev = qt_norm_evidence(qt_obj_get(raw, "evidence"));
        if (ev) cJSON_AddItemToObject(node, "evidence", ev);
        else cJSON_AddItemToObject(node, "evidence", cJSON_CreateArray());
    }
    ch_out = cJSON_CreateArray();
    if (ch_out) cJSON_AddItemToObject(node, "children", ch_out);

    (*count)++;
    if (depth > *max_depth_reached) *max_depth_reached = depth;

    ch_src = qt_obj_get(raw, "children");
    if (ch_out && ch_src && cJSON_IsArray(ch_src)) {
        int i, n = cJSON_GetArraySize(ch_src);
        for (i = 0; i < n; i++) {
            cJSON* c = cJSON_GetArrayItem(ch_src, i);
            const char* cq;
            cJSON* cn;
            if (!c || !cJSON_IsObject(c)) continue;
            cq = qt_jstr(c, "question");
            if (!cq || !cq[0]) continue; /* 无问题节点直接丢弃，不占名额 */
            if (depth + 1 > depth_limit || *count >= max_nodes) {
                *truncated = 1;
                break; /* 前序保留，后续同级子节点一并丢弃 */
            }
            cn = qt_norm_node(c, depth + 1, depth_limit, max_nodes, count, max_depth_reached, truncated);
            if (cn) cJSON_AddItemToArray(ch_out, cn);
        }
    }
    return node;
}

/* 规范化模型返回对象并封装为最终契约 JSON；结构不符返回 NULL */
static char* qt_normalize(cJSON* model, const char* topic, int depth_limit, int max_nodes) {
    cJSON* root_src;
    cJSON* out;
    cJSON* tree;
    const char* summary;
    int count = 0, maxd = 0, truncated = 0;
    char* s;
    if (!model || !cJSON_IsObject(model)) return NULL;
    root_src = qt_obj_get(model, "root");
    if (!root_src || !cJSON_IsObject(root_src)) root_src = qt_obj_get(model, "tree");
    if (!root_src || !cJSON_IsObject(root_src)) {
        /* 兼容模型直接输出节点（平铺 question/children） */
        if (qt_jstr(model, "question")) root_src = model;
        else return NULL;
    }
    tree = qt_norm_node(root_src, 1, depth_limit, max_nodes, &count, &maxd, &truncated);
    if (!tree) return NULL;

    out = cJSON_CreateObject();
    if (!out) { cJSON_Delete(tree); return NULL; }
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "tool", QT_TOOL_NAME);
    qt_add_clipped(out, "topic", topic ? topic : "", QT_TOPIC_MAX);
    cJSON_AddItemToObject(out, "tree", tree);
    cJSON_AddNumberToObject(out, "node_count", count);
    cJSON_AddNumberToObject(out, "max_depth", maxd);
    cJSON_AddBoolToObject(out, "truncated", truncated ? 1 : 0);
    summary = qt_jstr(model, "summary");
    qt_add_clipped(out, "summary", summary ? summary : "", QT_SUMMARY_MAX);
    cJSON_AddBoolToObject(out, "requires_human_review", 1);
    s = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    return s;
}

/* ================= 主入口 ================= */

char* XzQuestionTree(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* jtopic;
    const char* topic_raw;
    char* topic = NULL;
    char* context = NULL;
    char case_id[160] = "";
    char* user_prompt = NULL;
    char* model_out = NULL;
    char* result = NULL;
    char llm_err[512] = "";
    char msg[QT_MSG_CAP];
    int depth, max_nodes;

    if (err && err_cap > 0) err[0] = '\0';

    /* 1) 输入校验 */
    if (!req_json || !req_json[0]) {
        return qt_fail("NO_INPUT", "请求为空：未提供追问主题（topic）", err, err_cap);
    }
    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return qt_fail("BAD_REQUEST", "请求体不是合法 JSON 对象", err, err_cap);
    }
    jtopic = qt_obj_get(root, "topic");
    if (!jtopic) {
        cJSON_Delete(root);
        return qt_fail("NO_INPUT", "未提供追问主题（topic），无法生成追问树", err, err_cap);
    }
    if (!cJSON_IsString(jtopic) || !jtopic->valuestring) {
        cJSON_Delete(root);
        return qt_fail("BAD_REQUEST", "追问主题（topic）必须为字符串", err, err_cap);
    }
    topic_raw = jtopic->valuestring;
    topic = qt_trim_new(topic_raw);
    if (!topic || !topic[0]) {
        free(topic);
        cJSON_Delete(root);
        return qt_fail("NO_INPUT", "追问主题（topic）为空，无法生成追问树", err, err_cap);
    }

    {
        const char* cid = qt_jstr(root, "case_id");
        if (cid && cid[0]) {
            size_t n = strlen(cid);
            if (n >= sizeof(case_id)) n = sizeof(case_id) - 1;
            memcpy(case_id, cid, n);
            case_id[n] = '\0';
        }
    }
    {
        /* context 可选：字符串直接使用；对象/数组序列化为文本（提交时再截断） */
        cJSON* jctx = qt_obj_get(root, "context");
        if (jctx && cJSON_IsString(jctx) && jctx->valuestring && jctx->valuestring[0]) {
            context = qt_clip_new(jctx->valuestring, QT_CONTEXT_MAX);
        } else if (jctx && (cJSON_IsObject(jctx) || cJSON_IsArray(jctx))) {
            char* raw = cJSON_PrintUnformatted(jctx);
            if (raw) {
                context = qt_clip_new(raw, QT_CONTEXT_MAX);
                free(raw);
            }
        }
    }
    depth = qt_get_int(root, "depth", QT_DEPTH_DEFAULT);
    max_nodes = qt_get_int(root, "max_nodes", QT_NODES_DEFAULT);
    if (depth < 1) depth = 1;
    if (depth > 3) depth = 3;
    if (max_nodes < 3) max_nodes = 3;
    if (max_nodes > 30) max_nodes = 30;

    /* 2) 模型配置检查：未配置时透明失败，不降级为规则模板 */
    if (!AiHasDeepSeek()) {
        free(context);
        free(topic);
        cJSON_Delete(root);
        return qt_fail("LLM_UNAVAILABLE",
                       "大模型未配置（未配置 DeepSeek API Key），无法生成案件追问树；请在设置中配置大模型后重试",
                       err, err_cap);
    }

    /* 3) 构造 user prompt：仅传精简后的输入 JSON */
    {
        cJSON* u = qt_build_llm_input(topic, context, depth, max_nodes);
        cJSON_Delete(root);
        root = NULL;
        free(context);
        context = NULL;
        if (!u) {
            free(topic);
            return qt_fail("LLM_ERROR", "构造大模型请求失败（内存不足）", err, err_cap);
        }
        user_prompt = cJSON_PrintUnformatted(u);
        cJSON_Delete(u);
        if (!user_prompt) {
            free(topic);
            return qt_fail("LLM_ERROR", "构造大模型请求失败（内存不足）", err, err_cap);
        }
    }

    /* 4) 调用大模型（JSON 模式，role=chat，max_tokens=3000，输出缓冲 64KB） */
    model_out = (char*)malloc(QT_MODEL_OUT_CAP);
    if (!model_out) {
        free(user_prompt);
        free(topic);
        return qt_fail("LLM_ERROR", "内存不足", err, err_cap);
    }
    model_out[0] = '\0';
    if (!AiJsonSimpleRoleMax("chat", case_id, QT_SYSTEM, user_prompt, QT_LLM_MAX_TOKENS,
                             model_out, QT_MODEL_OUT_CAP, llm_err, (int)sizeof(llm_err))) {
        const char* em = llm_err[0] ? llm_err : "未知错误";
        int unavail = (!AiHasDeepSeek()) || strstr(em, "未配置") != NULL || strstr(em, "API Key") != NULL;
        if (unavail) {
            snprintf(msg, sizeof(msg), "大模型未配置：%s（请在设置中配置大模型/DeepSeek 后重试）", em);
        } else {
            snprintf(msg, sizeof(msg), "调用大模型失败：%s（请检查网络连接并在设置中配置大模型后重试）", em);
        }
        free(model_out);
        free(user_prompt);
        free(topic);
        return qt_fail(unavail ? "LLM_UNAVAILABLE" : "LLM_ERROR", msg, err, err_cap);
    }
    free(user_prompt);
    user_prompt = NULL;

    /* 5) 解析模型返回：剥代码块围栏、容错提取 JSON 对象 */
    {
        cJSON* model = qt_extract_json(model_out);
        if (!model || !cJSON_IsObject(model)) {
            char snip[200] = "";
            qt_snippet(model_out, snip, (int)sizeof(snip));
            if (model) cJSON_Delete(model);
            free(model_out);
            snprintf(msg, sizeof(msg),
                     "大模型返回内容不是合法 JSON 对象，无法解析（可能输出被截断或格式不符）；返回摘要：%s",
                     snip[0] ? snip : "（空）");
            free(topic);
            return qt_fail("LLM_INVALID_JSON", msg, err, err_cap);
        }
        result = qt_normalize(model, topic, depth, max_nodes);
        cJSON_Delete(model);
        free(model_out);
        free(topic);
        if (!result) {
            return qt_fail("LLM_INVALID_JSON",
                           "大模型返回的 JSON 缺少有效的 root 追问节点（question 为空或结构不符），无法生成追问树",
                           err, err_cap);
        }
    }
    return result;
}
