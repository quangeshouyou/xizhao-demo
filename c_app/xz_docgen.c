/* xz_docgen.c - 犀照「大模型公安/刑侦文书草稿生成」核心实现（C99 + cJSON + ai.h）
 *
 * 建议 HTTP 路由：POST /docgen/draft -> XzDocDraft(body, err, sizeof(err))
 *
 * 设计目标：
 *  1) 纯输入 + 大模型：不读 DB、不访问文件/网络（除 ai.c 内部的大模型 HTTP 调用）；
 *     请求 JSON：{"case_id":"可选","doc_type":"...","title":"可选","material":"...","case_context":{...} 可选}；
 *  2) 通过 AiJsonSimpleRoleMax("chat", case_id, system, user, 3000, out, 64KB, err, ecap)
 *     同步调用已配置大模型；system 设定角色、严格 JSON 输出契约与合法合规护栏；
 *     user 只传（精简/截断后的）输入 JSON；
 *  3) 解析模型返回（剥离 ```json 代码块、容错截取 {...}）后做结构规范化：
 *     doc_type 缺省用请求值、title 缺省生成、content_markdown 必填（缺失按 LLM_INVALID_JSON）、
 *     补 placeholders/reminders 数组、强制标准 disclaimer 与 requires_human_review:true；
 *     询问/讯问笔录类草稿强制包含权利义务/严禁刑讯逼供等提醒；
 *  4) 失败透明：BAD_REQUEST / NO_INPUT / LLM_UNAVAILABLE / LLM_INVALID_JSON / LLM_ERROR，
 *     绝不降级为本地模板假装大模型生成成功；
 *  5) 仅作办案文书草稿辅助，须由办案人员核实事实并签名/盖章后才具效力。
 */
#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "ai.h"
#include "xz_docgen.h"

#define DG_MODEL_OUT_CAP (64 * 1024)
#define DG_MAX_TOKENS   3000
#define DG_MSG_CAP       1024

/* 强制免责声明（规范化时恒写入结果） */
static const char* const DG_DISCLAIMER =
    "本文件为 AI 草稿，须由办案人员核实事实并签名/盖章后才具效力";

/* 询问/讯问类草稿强制提醒 */
static const char* const DG_INTERROG_REMINDER =
    "询问/讯问类草稿：应依法告知当事人权利义务，如实记录其陈述；严禁刑讯逼供、诱供、威胁、欺骗；"
    "同步录音录像、律师在场、监护人/合适成年人到场等程序要求按当地规范执行（待核实）。";

/* ================= 基础工具 ================= */

static void dg_set_err(char* err, int err_cap, const char* msg) {
    if (err && err_cap > 0) snprintf(err, (size_t)err_cap, "%s", msg ? msg : "");
}

static cJSON* dg_obj_get(cJSON* o, const char* k) {
    if (!o || !cJSON_IsObject(o) || !k) return NULL;
    return cJSON_GetObjectItemCaseSensitive(o, k);
}

static const char* dg_jstr(cJSON* o, const char* k) {
    cJSON* it = dg_obj_get(o, k);
    if (it && cJSON_IsString(it) && it->valuestring) return it->valuestring;
    return NULL;
}

/* 失败契约 JSON：{"ok":false,"tool":"docgen_draft","code":...,"message":...,"error":...} */
static char* dg_fail(const char* code, const char* msg, char* err, int err_cap) {
    cJSON* r;
    char* out;
    dg_set_err(err, err_cap, msg);
    r = cJSON_CreateObject();
    if (!r) {
        char* fb = (char*)malloc(200);
        if (fb) strcpy(fb, "{\"ok\":false,\"tool\":\"docgen_draft\",\"code\":\"LLM_ERROR\",\"message\":\"内存不足\",\"error\":\"内存不足\"}");
        return fb;
    }
    cJSON_AddBoolToObject(r, "ok", 0);
    cJSON_AddStringToObject(r, "tool", "docgen_draft");
    cJSON_AddStringToObject(r, "code", code ? code : "LLM_ERROR");
    cJSON_AddStringToObject(r, "message", msg ? msg : "文书草稿生成失败");
    cJSON_AddStringToObject(r, "error", msg ? msg : "文书草稿生成失败");
    out = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return out;
}

/* 按 UTF-8 字符边界截断并复制到新分配的缓冲区（调用者 free），绝不切坏多字节汉字 */
static char* dg_clip_new(const char* src, size_t max_bytes) {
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

static void dg_add_clipped(cJSON* obj, const char* key, const char* val, size_t max_bytes) {
    char* tmp;
    if (!obj || !key || !val || !val[0]) return;
    tmp = dg_clip_new(val, max_bytes);
    if (!tmp) return;
    cJSON_AddStringToObject(obj, key, tmp);
    free(tmp);
}

/* 判断字符串是否全为空白（含中英文空白字节） */
static int dg_is_blank(const char* s) {
    unsigned char c;
    if (!s) return 1;
    while (*s) {
        c = (unsigned char)*s;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { s++; continue; }
        return 0;
    }
    return 1;
}

/* 清洗字符串摘要用于错误信息展示（去控制字符、修正 UTF-8 尾部） */
static void dg_snippet(const char* src, char* dst, int cap) {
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

static const char* const DG_SYSTEM =
    "你是「犀照」办案文书草稿辅助生成器，仅作办案辅助，所有生成内容均为草稿，须由办案人员核实事实并签名/盖章后才具效力。\n"
    "你的任务：根据用户提供的文书类型、标题、素材/事实/证言/线索文本与案件背景，"
    "按中国公安/刑侦常用文书格式生成结构化、规范、可人工补全的文书草稿。\n"
    "\n"
    "【合法合规与真实性护栏（必须严格遵守）】\n"
    "1. 只基于给定素材（material 与 case_context）撰写，不得编造事实、日期、时间、人名、地名、单位名称、证据编号、法条编号、签名、印章或伪造程序记录。\n"
    "2. 输入未提供的信息一律写“（待补充）”，并逐条列入 placeholders；不得用臆测内容填满。表述只基于给定素材，可在关键事实后标注“据提供材料（待核实）”。\n"
    "3. 不得生成有罪推定、量刑建议、鉴定结论、案件定性结论或任何承诺性表述（如“必定破案”“从轻处理”）；不得代替侦查机关作出事实认定或法律认定。\n"
    "4. 询问笔录/讯问笔录类草稿：在 reminders 中必须提醒“应依法告知权利义务、如实记录、严禁刑讯逼供/诱供/威胁/欺骗，同步录音录像等按当地规范执行（待核实）”；"
    "笔录正文按一问一答（提纲式草稿）组织，并标注起止时间、地点、人员等未提供项为“（待补充）”。\n"
    "5. 不得输出任何违法、侵权、歧视或诱导性内容；不得虚构证据来源或鉴定意见。\n"
    "6. 只输出严格 JSON 对象；不要输出 Markdown 代码块围栏、不要输出 JSON 以外的任何文字、不要注释。\n"
    "\n"
    "【输出格式】必须为且仅为一个严格 JSON 对象：\n"
    "{\"doc_type\":\"文书类型\",\"title\":\"文书标题\",\"fields\":{},\n"
    " \"content_markdown\":\"规范中文草稿全文（Markdown）\",\n"
    " \"placeholders\":[\"需补充/核对处（如：询问时间：待补充）\"],\n"
    " \"reminders\":[\"合规/填写提醒\"],\n"
    " \"disclaimer\":\"本文件为 AI 草稿，须由办案人员核实事实并签名/盖章后才具效力\",\n"
    " \"requires_human_review\":true}\n"
    "\n"
    "【字段要求】\n"
    "1. doc_type 与请求中的文书类型一致；title 为规范文书标题（未提供标题时按文书类型与案件主题拟定，不含虚构信息）。\n"
    "2. fields 为文书结构化要素（如制作机关、文书编号、时间、地点、当事人、办案人、案由等），未提供的值写“（待补充）”。\n"
    "3. content_markdown 为完整草稿正文（Markdown 标题/段落/列表，必要时表格）；涉及签名、盖章、日期处写“（待补充）”，不得生成虚假签名或印章。\n"
    "4. placeholders：列出草稿中所有“（待补充）/待核实”事项；reminders：列出合规与填写提醒（询问/讯问类必须包含权利义务告知与严禁刑讯逼供等提醒）。\n"
    "5. disclaimer 必须为：“本文件为 AI 草稿，须由办案人员核实事实并签名/盖章后才具效力”；requires_human_review 必须为 true。\n"
    "6. 草稿须紧凑、规范、可编辑，确保 JSON 括号完整闭合、不超长。";

/* ================= 用户提示词：只传精简后的输入 JSON ================= */

/* 截断式复制数组：字符串条目截断；对象/数组条目序列化后截断为文本 */
static cJSON* dg_clip_array(cJSON* src, int max_items, size_t max_item) {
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
            tmp = dg_clip_new(it->valuestring, max_item);
        } else if (cJSON_IsObject(it) || cJSON_IsArray(it)) {
            char* raw = cJSON_PrintUnformatted(it);
            if (raw) {
                tmp = dg_clip_new(raw, max_item);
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

static cJSON* dg_build_llm_input(cJSON* root, const char* doc_type, const char* title, const char* material) {
    cJSON* u = cJSON_CreateObject();
    cJSON* ctx = dg_obj_get(root, "case_context");
    const char* s;
    if (!u) return NULL;

    s = dg_jstr(root, "case_id");
    if (s && s[0]) dg_add_clipped(u, "case_id", s, 128);
    if (doc_type && doc_type[0]) dg_add_clipped(u, "doc_type", doc_type, 100);
    if (title && title[0]) dg_add_clipped(u, "title", title, 300);
    if (material && material[0]) dg_add_clipped(u, "material", material, 12000);
    if (ctx && cJSON_IsObject(ctx)) {
        cJSON* co = cJSON_CreateObject();
        if (co) {
            s = dg_jstr(ctx, "case_no");
            if (s && s[0]) dg_add_clipped(co, "case_no", s, 120);
            s = dg_jstr(ctx, "title");
            if (s && s[0]) dg_add_clipped(co, "title", s, 300);
            s = dg_jstr(ctx, "summary");
            if (s && s[0]) dg_add_clipped(co, "summary", s, 3000);
            {
                static const char* const arr_keys[] = { "facts", "evidence", "persons", "clues", "conflicts" };
                int i;
                for (i = 0; i < (int)(sizeof(arr_keys) / sizeof(arr_keys[0])); i++) {
                    cJSON* src = dg_obj_get(ctx, arr_keys[i]);
                    if (src && cJSON_IsArray(src)) {
                        cJSON* a = dg_clip_array(src, 40, 600);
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
static cJSON* dg_extract_json(const char* raw) {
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
static cJSON* dg_norm_str_array(cJSON* src, int max_items, size_t max_len) {
    cJSON* arr = cJSON_CreateArray();
    int i, n;
    if (!arr) return NULL;
    if (!src || !cJSON_IsArray(src)) return arr;
    n = cJSON_GetArraySize(src);
    for (i = 0; i < n && cJSON_GetArraySize(arr) < max_items; i++) {
        cJSON* it = cJSON_GetArrayItem(src, i);
        char* tmp;
        if (!it || !cJSON_IsString(it) || !it->valuestring || dg_is_blank(it->valuestring)) continue;
        tmp = dg_clip_new(it->valuestring, max_len);
        if (!tmp) continue;
        cJSON_AddItemToArray(arr, cJSON_CreateString(tmp));
        free(tmp);
    }
    return arr;
}

/* 数组中是否已有包含某子串的条目 */
static int dg_arr_has_substr(cJSON* arr, const char* needle) {
    int i;
    if (!arr || !cJSON_IsArray(arr) || !needle) return 0;
    for (i = 0; i < cJSON_GetArraySize(arr); i++) {
        cJSON* it = cJSON_GetArrayItem(arr, i);
        if (it && cJSON_IsString(it) && it->valuestring && strstr(it->valuestring, needle)) return 1;
    }
    return 0;
}

/* 规范化模型返回对象并封装为最终契约 JSON */
static char* dg_normalize(cJSON* model, const char* req_doc_type, const char* req_title,
                          const char* req_case_title) {
    cJSON* out;
    const char* content;
    const char* doc_type;
    const char* title = NULL;
    cJSON* placeholders;
    cJSON* reminders;
    cJSON* fields;
    char title_buf[420];
    char* s;

    if (!model || !cJSON_IsObject(model)) return NULL;

    /* content_markdown 必填：缺失/为空/非字符串 -> 交由调用方报 LLM_INVALID_JSON */
    content = dg_jstr(model, "content_markdown");
    if (!content || dg_is_blank(content)) return NULL;

    /* doc_type：模型给出非空值则保留，否则用请求值 */
    doc_type = dg_jstr(model, "doc_type");
    if (!doc_type || dg_is_blank(doc_type)) doc_type = req_doc_type;

    /* title：模型给出非空值则保留；否则用请求标题；再否则按文书类型生成 */
    {
        const char* mt = dg_jstr(model, "title");
        if (mt && !dg_is_blank(mt)) title = mt;
        else if (req_title && !dg_is_blank(req_title)) title = req_title;
    }
    if (!title) {
        if (req_case_title && !dg_is_blank(req_case_title)) {
            snprintf(title_buf, sizeof(title_buf), "%s（%s草稿·待人工核对）", req_case_title, doc_type ? doc_type : "文书");
        } else {
            snprintf(title_buf, sizeof(title_buf), "%s（草稿·待人工核对）", doc_type ? doc_type : "文书");
        }
        title = title_buf;
    }

    /* fields：保留模型对象（缺省补空对象） */
    fields = dg_obj_get(model, "fields");
    if (!fields || !cJSON_IsObject(fields)) fields = NULL;

    /* placeholders / reminders：规范为字符串数组 */
    placeholders = dg_norm_str_array(dg_obj_get(model, "placeholders"), 60, 400);
    reminders = dg_norm_str_array(dg_obj_get(model, "reminders"), 40, 600);
    if (!placeholders || !reminders) {
        if (placeholders) cJSON_Delete(placeholders);
        if (reminders) cJSON_Delete(reminders);
        return NULL;
    }

    /* 若正文含“待补充”但 placeholders 为空，补一条通用占位提醒 */
    if (cJSON_GetArraySize(placeholders) == 0 && strstr(content, "待补充") != NULL) {
        cJSON_AddItemToArray(placeholders, cJSON_CreateString("草稿正文中含（待补充）/待核实处，需逐项补充完整并核对"));
    }

    /* 询问/讯问类草稿强制包含权利义务与严禁刑讯逼供等合规提醒 */
    if (doc_type && (strstr(doc_type, "询问笔录") != NULL || strstr(doc_type, "讯问笔录") != NULL)) {
        if (!dg_arr_has_substr(reminders, "刑讯逼供")) {
            cJSON_AddItemToArray(reminders, cJSON_CreateString(DG_INTERROG_REMINDER));
        }
    }

    out = cJSON_CreateObject();
    if (!out) {
        cJSON_Delete(placeholders);
        cJSON_Delete(reminders);
        return NULL;
    }
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "tool", "docgen_draft");
    cJSON_AddStringToObject(out, "doc_type", doc_type ? doc_type : "");
    cJSON_AddStringToObject(out, "title", title ? title : "");
    if (fields) cJSON_AddItemToObject(out, "fields", cJSON_Duplicate(fields, 1));
    else cJSON_AddItemToObject(out, "fields", cJSON_CreateObject());
    cJSON_AddStringToObject(out, "content_markdown", content);
    cJSON_AddItemToObject(out, "placeholders", placeholders);
    cJSON_AddItemToObject(out, "reminders", reminders);
    /* 强制标准 disclaimer 与 requires_human_review:true */
    cJSON_AddStringToObject(out, "disclaimer", DG_DISCLAIMER);
    cJSON_AddBoolToObject(out, "requires_human_review", 1);

    s = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    return s;
}

/* ================= 主入口 ================= */

char* XzDocDraft(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* jctx = NULL;
    const char* doc_type = NULL;
    const char* title = NULL;
    const char* material = NULL;
    char case_id[160] = "";
    char doc_type_buf[128] = "";
    char title_buf[320] = "";
    char ctx_title_buf[320] = "";
    char* user_prompt = NULL;
    char* model_out = NULL;
    char* result = NULL;
    char llm_err[512] = "";
    char msg[DG_MSG_CAP];
    int has_ctx = 0;
    const char* req_case_title = NULL;

    if (err && err_cap > 0) err[0] = '\0';

    if (!req_json || dg_is_blank(req_json)) {
        return dg_fail("BAD_REQUEST", "请求体为空：请提供 JSON 请求体（至少包含 doc_type 与素材/背景）", err, err_cap);
    }
    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return dg_fail("BAD_REQUEST", "请求体不是合法 JSON 对象", err, err_cap);
    }

    /* doc_type 必填（类型缺失返回 BAD_REQUEST） */
    doc_type = dg_jstr(root, "doc_type");
    if (!doc_type || dg_is_blank(doc_type)) {
        cJSON_Delete(root);
        return dg_fail("BAD_REQUEST",
                       "缺少 doc_type（文书类型）：可填 询问笔录/讯问笔录/案件小结/工作情况汇报/受案登记表/呈请报告/其他(自定义)",
                       err, err_cap);
    }
    title = dg_jstr(root, "title");
    material = dg_jstr(root, "material");
    jctx = dg_obj_get(root, "case_context");
    if (jctx && cJSON_IsObject(jctx) && cJSON_GetArraySize(jctx) > 0) {
        has_ctx = 1;
        req_case_title = dg_jstr(jctx, "title");
    }
    if (!jctx || !cJSON_IsObject(jctx)) jctx = NULL;

    /* 素材/背景/标题全部为空 -> NO_INPUT */
    if ((!material || dg_is_blank(material)) && !has_ctx && (!title || dg_is_blank(title))) {
        cJSON_Delete(root);
        return dg_fail("NO_INPUT",
                       "未提供任何素材/案件背景/标题（material 与 case_context 均为空且无 title），无法生成文书草稿",
                       err, err_cap);
    }
    if (material && dg_is_blank(material)) material = NULL;
    if (title && dg_is_blank(title)) title = NULL;
    {
        const char* cid = dg_jstr(root, "case_id");
        if (cid && cid[0]) {
            size_t n = strlen(cid);
            if (n >= sizeof(case_id)) n = sizeof(case_id) - 1;
            memcpy(case_id, cid, n);
            case_id[n] = '\0';
        }
    }
    /* 复制 doc_type / title / case_context.title 到本地缓冲区：root 在调用大模型前会被释放，
     * 后续规范化（模型缺省回退）必须使用独立副本，避免悬空指针。 */
    {
        size_t n;
        if (doc_type) {
            n = strlen(doc_type);
            if (n >= sizeof(doc_type_buf)) n = sizeof(doc_type_buf) - 1;
            while (n > 0 && (((unsigned char)doc_type[n]) & 0xC0) == 0x80) n--;
            memcpy(doc_type_buf, doc_type, n);
            doc_type_buf[n] = '\0';
        }
        if (title) {
            n = strlen(title);
            if (n >= sizeof(title_buf)) n = sizeof(title_buf) - 1;
            while (n > 0 && (((unsigned char)title[n]) & 0xC0) == 0x80) n--;
            memcpy(title_buf, title, n);
            title_buf[n] = '\0';
        }
        if (req_case_title) {
            n = strlen(req_case_title);
            if (n >= sizeof(ctx_title_buf)) n = sizeof(ctx_title_buf) - 1;
            while (n > 0 && (((unsigned char)req_case_title[n]) & 0xC0) == 0x80) n--;
            memcpy(ctx_title_buf, req_case_title, n);
            ctx_title_buf[n] = '\0';
        }
    }

    /* 1) 模型配置检查：未配置时透明失败，不降级为模板 */
    if (!AiHasDeepSeek()) {
        cJSON_Delete(root);
        return dg_fail("LLM_UNAVAILABLE",
                       "大模型未配置（未配置 DeepSeek API Key），无法生成文书草稿；请在设置中配置大模型后重试",
                       err, err_cap);
    }

    /* 2) 构造 user prompt：仅传精简后的输入 JSON */
    {
        cJSON* u = dg_build_llm_input(root, doc_type, title, material);
        const char* t = req_case_title;
        if (u && t && t[0]) dg_add_clipped(u, "case_title", t, 300);
        cJSON_Delete(root);
        root = NULL;
        if (!u) {
            return dg_fail("LLM_ERROR", "构造大模型请求失败（内存不足）", err, err_cap);
        }
        user_prompt = cJSON_PrintUnformatted(u);
        cJSON_Delete(u);
        if (!user_prompt) {
            return dg_fail("LLM_ERROR", "构造大模型请求失败（内存不足）", err, err_cap);
        }
    }

    /* 3) 调用大模型（JSON 模式，role=chat，max_tokens=3000，按案件归属记录用量） */
    model_out = (char*)malloc(DG_MODEL_OUT_CAP);
    if (!model_out) {
        free(user_prompt);
        return dg_fail("LLM_ERROR", "内存不足", err, err_cap);
    }
    model_out[0] = '\0';
    if (!AiJsonSimpleRoleMax("chat", case_id, DG_SYSTEM, user_prompt, DG_MAX_TOKENS,
                             model_out, DG_MODEL_OUT_CAP, llm_err, (int)sizeof(llm_err))) {
        const char* em = llm_err[0] ? llm_err : "未知错误";
        int unavail = (!AiHasDeepSeek()) || strstr(em, "未配置") != NULL || strstr(em, "API Key") != NULL;
        if (unavail) {
            snprintf(msg, sizeof(msg), "大模型未配置：%s（请在设置中配置大模型/DeepSeek 后重试）", em);
        } else {
            snprintf(msg, sizeof(msg), "调用大模型失败：%s（请检查网络连接并在设置中配置大模型后重试）", em);
        }
        free(model_out);
        free(user_prompt);
        return dg_fail(unavail ? "LLM_UNAVAILABLE" : "LLM_ERROR", msg, err, err_cap);
    }
    free(user_prompt);
    user_prompt = NULL;

    /* 4) 解析模型返回：容错截取 JSON 对象 */
    {
        cJSON* model = dg_extract_json(model_out);
        if (!model || !cJSON_IsObject(model)) {
            char snip[200] = "";
            dg_snippet(model_out, snip, (int)sizeof(snip));
            if (model) cJSON_Delete(model);
            free(model_out);
            snprintf(msg, sizeof(msg),
                     "大模型返回内容不是合法 JSON 对象，无法解析（可能输出被截断或格式不符）；返回摘要：%s",
                     snip[0] ? snip : "（空）");
            return dg_fail("LLM_INVALID_JSON", msg, err, err_cap);
        }
        result = dg_normalize(model, doc_type_buf, title_buf, ctx_title_buf);
        cJSON_Delete(model);
        free(model_out);
        if (!result) {
            return dg_fail("LLM_INVALID_JSON",
                           "大模型返回的 JSON 缺少必填字段 content_markdown 或结构不符合契约，无法生成文书草稿", err, err_cap);
        }
    }
    return result;
}
