/* xz_signlang.c - 犀照「手语句子级 3D 数字人引擎」后端：中文句子 → 大模型手语语序 gloss
 *
 * 入口：char* XzSignLang(const char* req_json, char* err, int err_cap);
 * 建议路由（主线程 agent_api.c 接入）：POST /sign/lang（只读计算，不写 DB）
 * 详见 xz_signlang.h 顶部说明。
 *
 * 兼容：C99 / OHOS clang（不出现多字节字符常量，仅普通 UTF-8 字符串字面量；
 *       不使用 Windows-only API；除入口外全部 static；不 include db.h，不做任何 SQL）。 */

#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "ai.h"
#include "xz_signlang.h"

#define MODEL_OUT_CAP    (64 * 1024)
#define MSG_CAP          1024
#define MAX_TEXT_BYTES   1000
#define MAX_GLOSS        40
#define MAX_UNSUP        10
#define DEFAULT_MAXTOK   4096
#define MIN_MAXTOK       512
#define MAX_MAXTOK       8192
#define RETRY_MAXTOK     8192

/* 解析出的单条 gloss（规范化后） */
typedef struct {
    char word[80];
    char source[140];
    char type[16];
    char emotion[16];
    char note[180];
} GlossItem;

/* 清洗结果汇总 */
typedef struct {
    GlossItem items[MAX_GLOSS];
    int n;
    char expression[16];
    char summary[400];
    char unsup[MAX_UNSUP][140];
    int n_unsup;
    int n_filtered;    /* word 为空/纯标点，被过滤 */
    int n_truncated;   /* 超过 MAX_GLOSS 被截断 */
    int n_src_cleared; /* source 不在原文，被清空 */
    int n_type_fixed;  /* 非法 type 归一为 sign */
    int n_emo_fixed;   /* 非法 emotion 归一为 neutral */
} GlossResult;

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
    cJSON_AddStringToObject(r, "tool", "sign_lang");
    cJSON_AddStringToObject(r, "code", code ? code : "LLM_ERROR");
    cJSON_AddStringToObject(r, "message", msg ? msg : "未知错误");
    out = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return out;
}

static cJSON* obj_get(cJSON* o, const char* k) {
    return (o && cJSON_IsObject(o)) ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
}

static const char* jstr(cJSON* o, const char* k) {
    cJSON* v = obj_get(o, k);
    if (v && cJSON_IsString(v) && v->valuestring) return v->valuestring;
    return "";
}

/* UTF-8 安全截断 + 控制字符清洗：最多写 max_bytes 字节（不切坏汉字） */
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

/* 去除首尾空白，UTF-8 安全截断；返回 1 表示结果非空 */
static int trim_copy(char* dst, size_t cap, const char* src, size_t max_bytes) {
    char tmp[4096];
    char* p;
    size_t n;
    if (!dst || cap == 0) return 0;
    dst[0] = '\0';
    if (!src) return 0;
    clip_utf8(tmp, sizeof(tmp), src, max_bytes < sizeof(tmp) - 1 ? max_bytes : sizeof(tmp) - 1);
    p = tmp;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    n = strlen(p);
    while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t' || p[n - 1] == '\r' || p[n - 1] == '\n')) p[--n] = '\0';
    if (!n) return 0;
    snprintf(dst, cap, "%s", p);
    return dst[0] ? 1 : 0;
}

/* 是否为纯空白（空串视为纯空白） */
static int is_blank(const char* s) {
    if (!s) return 1;
    while (*s) {
        if (*s != ' ' && *s != '\t' && *s != '\r' && *s != '\n') return 0;
        s++;
    }
    return 1;
}

static void lower_copy(char* dst, size_t cap, const char* src) {
    size_t i = 0;
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src) return;
    while (src[i] && i + 1 < cap) {
        char c = src[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        dst[i] = c;
        i++;
    }
    dst[i] = '\0';
}

/* ================= UTF-8 码点 / 纯标点判定 ================= */
/* 解码一个 UTF-8 码点；返回字节长度 1..4（非法字节返回 1 且 cp=0xFFFFFFFF） */
static int utf8_next(const char* s, unsigned int* cpout) {
    unsigned char c = (unsigned char)s[0];
    unsigned int cp;
    int need, i;
    if (!c) { *cpout = 0; return 0; }
    if (c < 0x80) { *cpout = c; return 1; }
    if ((c & 0xE0) == 0xC0) { cp = (unsigned int)(c & 0x1F); need = 1; }
    else if ((c & 0xF0) == 0xE0) { cp = (unsigned int)(c & 0x0F); need = 2; }
    else if ((c & 0xF8) == 0xF0) { cp = (unsigned int)(c & 0x07); need = 3; }
    else { *cpout = 0xFFFFFFFFu; return 1; }
    for (i = 1; i <= need; i++) {
        unsigned char cc = (unsigned char)s[i];
        if (cc == 0 || (cc & 0xC0) != 0x80) { *cpout = 0xFFFFFFFFu; return 1; }
        cp = (cp << 6) | (unsigned int)(cc & 0x3F);
    }
    *cpout = cp;
    return need + 1;
}

static int is_punct_cp(unsigned int cp) {
    if (cp == ' ' || cp == '\t' || cp == '\r' || cp == '\n') return 1;
    if (cp >= 0x21 && cp <= 0x2F) return 1;              /* ! " # $ % & ' ( ) * + , - . / */
    if (cp >= 0x3A && cp <= 0x40) return 1;              /* : ; < = > ? @ */
    if (cp >= 0x5B && cp <= 0x60) return 1;              /* [ \ ] ^ _ ` */
    if (cp >= 0x7B && cp <= 0x7E) return 1;              /* { | } ~ */
    if (cp == 0x00B7) return 1;                          /* 中点 */
    if (cp >= 0x2000 && cp <= 0x206F) return 1;          /* 通用标点 */
    if (cp >= 0x3000 && cp <= 0x303F) return 1;          /* CJK 标点（。、《》等） */
    if (cp >= 0xFF01 && cp <= 0xFF0F) return 1;          /* 全角 ！＂＃...／ */
    if (cp >= 0xFF1A && cp <= 0xFF20) return 1;          /* ：；＜＝＞？＠ */
    if (cp >= 0xFF3B && cp <= 0xFF40) return 1;          /* ［＼］＾＿｀ */
    if (cp >= 0xFF5B && cp <= 0xFF65) return 1;          /* ｛｜｝～ 等 */
    return 0;
}

/* 1 表示仅由空白/标点组成（或为空） */
static int is_punct_only(const char* s) {
    int i = 0;
    if (!s || !s[0]) return 1;
    while (s[i]) {
        unsigned int cp = 0;
        int len = utf8_next(s + i, &cp);
        if (len <= 0) break;
        if (cp == 0xFFFFFFFFu) return 0;
        if (!is_punct_cp(cp)) return 0;
        i += len;
    }
    return 1;
}

/* ================= 提示词 ================= */
static const char* const SYS_PROMPT =
    "你是「犀照」手语翻译助手。任务：把输入的现代汉语文本转换为【中国通用手语语序】的 gloss（手语词）序列，"
    "供 3D 数字人按顺序演示；仅作辅助参考，不替代专业手语翻译。\n"
    "你会收到 JSON：{\"text\":\"待转写的中文原文\",\"limit\":40}。\n"
    "硬性规则（必须遵守）：\n"
    "- 语序：按中国通用手语语序重排——时间、地点等话题成分前置；基本结构为主语-宾语-动词（SOV）；"
    "省略“的、地、得、了、着、过、吗、呢、吧、啊”等虚词及无实义的系词“是”（需要判断/强调时才保留“是”）。\n"
    "- 表情标记：疑问句不靠语气词，把疑问词（什么/谁/哪里/多少/怎么/为什么）放句末并令顶层 expression=question；"
    "否定用“不/没/不是/不要/没有”等手语词并令 expression=negation；强烈祈使/提醒用 emphasis；其余 neutral。\n"
    "- word 用简洁的标准手语词（一般 1~4 个汉字），不要把整句塞进一个 word；不要编造不存在的复合词；不要遗漏原意，不要添加原文没有的内容。\n"
    "- 人名、地名、机构名等专有名词：有约定手语词用 type=sign；无对应手语词或不确定时保留原词语，type=fingerspell（按拼音指语演示）；"
    "可确定是专名时也可用 type=name。\n"
    "- 数字归一化：时间/数量中的数字写成阿拉伯数字，type=number（如“九点”写为{\"word\":\"9\",\"type\":\"number\"}与{\"word\":\"点\",\"type\":\"sign\"}）；"
    "“明天/今天”等时间词用 type=sign。\n"
    "- 每一项必须给出 source：必须是原文中连续逐字出现的片段（不改写、不拼接不连续文字）；找不到对应原文时 source 留空字符串 \"\"。\n"
    "- 无法用手语表达或语义含糊的内容列入 unsupported（原文片段），不要硬编造；确实找不到对应手语词的项 type=unknown。\n"
    "- gloss 按演示顺序排列，最多 40 项；每项格式："
    "{\"word\":\"手语词\",\"source\":\"原文片段\",\"type\":\"sign|fingerspell|number|name|unknown\","
    "\"emotion\":\"neutral|question|negation|emphasis\",\"note\":\"可选简短说明\"}。\n"
    "- 顶层 expression 取 neutral|question|negation|emphasis 之一；summary 用一句话中文说明。\n"
    "输出必须是且仅是一个严格 JSON 对象（不要 Markdown 代码块，不要思考过程，不要注释，不要英文解释，直接以 { 开头）；"
    "必须紧凑输出（不要缩进与多余换行），确保 JSON 完整闭合。schema：\n"
    "{\"gloss\":[{\"word\":\"手语词\",\"source\":\"原文片段\",\"type\":\"sign\",\"emotion\":\"neutral\",\"note\":\"\"}],"
    "\"expression\":\"neutral|question|negation|emphasis\",\"summary\":\"一句话说明\",\"unsupported\":[\"无法手语表达的原文片段\"]}\n";

/* 重试用的压缩提示（max_tokens=8192 时配合使用） */
static const char* const SYS_PROMPT_COMPACT =
    "你是手语翻译助手。把输入 JSON 的 text（现代汉语）转换为中国通用手语语序 gloss："
    "时间/地点前置，主语-宾语-动词，省略虚词（的/了/吗等）；疑问/否定用 expression 标记。"
    "人名地名无对应手语词用 type=fingerspell，数字用 type=number（阿拉伯数字），无法表达放 unsupported，"
    "source 必须是原文连续逐字片段（否则留空），不得编造。gloss 最多 20 项。"
    "仅输出严格紧凑 JSON（无 Markdown/无解释），schema："
    "{\"gloss\":[{\"word\":\"\",\"source\":\"\",\"type\":\"sign|fingerspell|number|name|unknown\","
    "\"emotion\":\"neutral|question|negation|emphasis\",\"note\":\"\"}],"
    "\"expression\":\"neutral|question|negation|emphasis\",\"summary\":\"\",\"unsupported\":[]}";

static char* build_user_prompt(const char* text) {
    cJSON* u = cJSON_CreateObject();
    char* s;
    if (!u) return NULL;
    cJSON_AddStringToObject(u, "text", text ? text : "");
    cJSON_AddNumberToObject(u, "limit", MAX_GLOSS);
    s = cJSON_PrintUnformatted(u);
    cJSON_Delete(u);
    return s;
}

/* ================= 模型输出清洗/校验 ================= */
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
        else p = p + 3;
        p = trim_ws(p);
        {
            size_t n = strlen(p);
            if (n >= 3 && strcmp(p + n - 3, "```") == 0) {
                p[n - 3] = '\0';
                p = trim_ws(p);
            } else {
                char* last = NULL;
                char* q = p;
                while ((q = strstr(q, "```")) != NULL) { last = q; q += 3; }
                if (last) { *last = '\0'; p = trim_ws(p); }
            }
        }
    }
    return p;
}

/* 容错解析：先直接解析，失败则提取首 { 到末 } 的子串再解析 */
static cJSON* parse_model_json(char* cleaned) {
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

/* type 白名单归一：sign|fingerspell|number|name|unknown；非法 -> sign，返回 1 表示被归一 */
static int norm_type(const char* in, char* out, int cap) {
    char t[32];
    char* p;
    size_t n;
    lower_copy(t, sizeof(t), in);
    p = t;
    while (*p == ' ' || *p == '\t') p++;
    n = strlen(p);
    while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t')) p[--n] = '\0';
    if (!strcmp(p, "sign") || !strcmp(p, "fingerspell") || !strcmp(p, "number") ||
        !strcmp(p, "name") || !strcmp(p, "unknown")) {
        snprintf(out, (size_t)cap, "%s", p);
        return 0;
    }
    snprintf(out, (size_t)cap, "sign");
    return 1;
}

/* emotion 白名单归一：neutral|question|negation|emphasis；非法 -> neutral，返回 1 表示被归一 */
static int norm_emotion(const char* in, char* out, int cap) {
    char t[32];
    char* p;
    size_t n;
    lower_copy(t, sizeof(t), in);
    p = t;
    while (*p == ' ' || *p == '\t') p++;
    n = strlen(p);
    while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t')) p[--n] = '\0';
    if (!strcmp(p, "neutral") || !strcmp(p, "question") || !strcmp(p, "negation") ||
        !strcmp(p, "emphasis")) {
        snprintf(out, (size_t)cap, "%s", p);
        return 0;
    }
    snprintf(out, (size_t)cap, "neutral");
    return 1;
}

/* 清洗模型返回的 JSON；返回 1 表示有至少一条有效 gloss（或模型认定为有效对象） */
static int sanitize_model(cJSON* model, const char* text, GlossResult* R) {
    cJSON* jg = obj_get(model, "gloss");
    cJSON* ju;
    int arr_cnt, i;
    int have_expr = 0;
    memset(R, 0, sizeof(*R));
    if (!jg || !cJSON_IsArray(jg)) return 0;
    arr_cnt = cJSON_GetArraySize(jg);
    if (arr_cnt <= 0) return 0;

    for (i = 0; i < arr_cnt; i++) {
        cJSON* it = cJSON_GetArrayItem(jg, i);
        char wtmp[80];
        GlossItem* g;
        const char* rawtype;
        const char* rawemo;
        char rawemo_norm[16];
        if (!it || !cJSON_IsObject(it)) { R->n_filtered++; continue; }
        if (!trim_copy(wtmp, sizeof(wtmp), jstr(it, "word"), 64)) { R->n_filtered++; continue; }
        if (is_punct_only(wtmp)) { R->n_filtered++; continue; }
        if (R->n >= MAX_GLOSS) { R->n_truncated++; continue; }
        g = &R->items[R->n];
        memset(g, 0, sizeof(*g));
        snprintf(g->word, sizeof(g->word), "%s", wtmp);
        /* source：trim + 截断；非空但不在原文中则清空 */
        if (trim_copy(g->source, sizeof(g->source), jstr(it, "source"), 120)) {
            if (!strstr(text, g->source)) {
                g->source[0] = '\0';
                R->n_src_cleared++;
            }
        }
        rawtype = jstr(it, "type");
        if (norm_type(rawtype, g->type, (int)sizeof(g->type))) R->n_type_fixed++;
        rawemo = jstr(it, "emotion");
        if (norm_emotion(rawemo, rawemo_norm, (int)sizeof(rawemo_norm))) R->n_emo_fixed++;
        snprintf(g->emotion, sizeof(g->emotion), "%s", rawemo_norm);
        trim_copy(g->note, sizeof(g->note), jstr(it, "note"), 160);
        R->n++;
    }
    if (R->n <= 0) return 0;

    /* 顶层 expression：归一；缺失/非法时取首个非 neutral 的项 emotion，再退回 neutral */
    {
        char ex[16];
        const char* raw = jstr(model, "expression");
        int fixed = norm_emotion(raw, ex, (int)sizeof(ex));
        if (raw && raw[0] && fixed == 0) have_expr = 1;
        if (have_expr) {
            snprintf(R->expression, sizeof(R->expression), "%s", ex);
        } else {
            int k;
            snprintf(R->expression, sizeof(R->expression), "neutral");
            for (k = 0; k < R->n; k++) {
                if (strcmp(R->items[k].emotion, "neutral") != 0) {
                    snprintf(R->expression, sizeof(R->expression), "%s", R->items[k].emotion);
                    break;
                }
            }
        }
    }
    trim_copy(R->summary, sizeof(R->summary), jstr(model, "summary"), 300);

    ju = obj_get(model, "unsupported");
    if (ju && cJSON_IsArray(ju)) {
        int uc = cJSON_GetArraySize(ju);
        for (i = 0; i < uc && R->n_unsup < MAX_UNSUP; i++) {
            cJSON* uv = cJSON_GetArrayItem(ju, i);
            if (!uv || !cJSON_IsString(uv) || !uv->valuestring) continue;
            if (!trim_copy(R->unsup[R->n_unsup], sizeof(R->unsup[0]), uv->valuestring, 120)) continue;
            R->n_unsup++;
        }
    }
    return 1;
}

/* 组装成功响应（调用方已确认 R 有效） */
static char* build_response(const char* text, const GlossResult* R, int retried) {
    cJSON* out = cJSON_CreateObject();
    cJSON* jg = cJSON_CreateArray();
    cJSON* junsup = cJSON_CreateArray();
    cJSON* jwarn = cJSON_CreateArray();
    char* result = NULL;
    int i, sign_count = 0, fs_count = 0, unknown_count = 0;
    int warn_n = 0;
    if (!out || !jg || !junsup || !jwarn) goto fail;

    for (i = 0; i < R->n; i++) {
        const GlossItem* g = &R->items[i];
        cJSON* o = cJSON_CreateObject();
        if (!o) continue;
        cJSON_AddStringToObject(o, "word", g->word);
        cJSON_AddStringToObject(o, "source", g->source);
        cJSON_AddStringToObject(o, "type", g->type);
        cJSON_AddStringToObject(o, "emotion", g->emotion);
        cJSON_AddStringToObject(o, "note", g->note);
        cJSON_AddItemToArray(jg, o);
        if (strcmp(g->type, "sign") == 0) sign_count++;
        else if (strcmp(g->type, "fingerspell") == 0) fs_count++;
        else if (strcmp(g->type, "unknown") == 0) unknown_count++;
    }
    for (i = 0; i < R->n_unsup; i++) {
        cJSON* s = cJSON_CreateString(R->unsup[i]);
        if (s) cJSON_AddItemToArray(junsup, s);
    }

    if (retried) {
        cJSON_AddItemToArray(jwarn, cJSON_CreateString("模型首次返回无法解析或不完整，已使用 max_tokens=8192 与压缩提示重试 1 次"));
        warn_n++;
    }
    if (R->n_truncated > 0) {
        char wb[160];
        snprintf(wb, sizeof(wb), "gloss 超过 %d 项，已截断 %d 项", MAX_GLOSS, R->n_truncated);
        cJSON_AddItemToArray(jwarn, cJSON_CreateString(wb));
        warn_n++;
    }
    if (R->n_filtered > 0) {
        char wb[160];
        snprintf(wb, sizeof(wb), "有 %d 项 word 为空或仅为标点，已过滤", R->n_filtered);
        cJSON_AddItemToArray(jwarn, cJSON_CreateString(wb));
        warn_n++;
    }
    if (R->n_src_cleared > 0) {
        char wb[160];
        snprintf(wb, sizeof(wb), "有 %d 项 source 未在原文中找到，已清空（仅保留 gloss）", R->n_src_cleared);
        cJSON_AddItemToArray(jwarn, cJSON_CreateString(wb));
        warn_n++;
    }
    if (R->n_type_fixed > 0) {
        char wb[160];
        snprintf(wb, sizeof(wb), "有 %d 项 type 非法，已归一为 sign", R->n_type_fixed);
        cJSON_AddItemToArray(jwarn, cJSON_CreateString(wb));
        warn_n++;
    }
    if (R->n_emo_fixed > 0) {
        char wb[160];
        snprintf(wb, sizeof(wb), "有 %d 项 emotion 非法，已归一为 neutral", R->n_emo_fixed);
        cJSON_AddItemToArray(jwarn, cJSON_CreateString(wb));
        warn_n++;
    }

    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "tool", "sign_lang");
    cJSON_AddStringToObject(out, "text", text);
    cJSON_AddItemToObject(out, "gloss", jg);
    jg = NULL;
    cJSON_AddStringToObject(out, "expression", R->expression[0] ? R->expression : "neutral");
    cJSON_AddNumberToObject(out, "word_count", R->n);
    cJSON_AddNumberToObject(out, "sign_count", sign_count);
    cJSON_AddNumberToObject(out, "fingerspell_count", fs_count);
    cJSON_AddStringToObject(out, "summary", R->summary);
    cJSON_AddItemToObject(out, "unsupported", junsup);
    junsup = NULL;
    cJSON_AddItemToObject(out, "warnings", jwarn);
    jwarn = NULL;
    cJSON_AddBoolToObject(out, "ai_enhanced", 1);
    cJSON_AddStringToObject(out, "note", "手语译写为辅助参考，须以通用手语规范为准");
    cJSON_AddBoolToObject(out, "requires_human_review",
                          (R->n_unsup > 0 || unknown_count > 0 || warn_n > 0) ? 1 : 0);

    result = cJSON_PrintUnformatted(out);
fail:
    if (out) cJSON_Delete(out);
    if (jg) cJSON_Delete(jg);
    if (junsup) cJSON_Delete(junsup);
    if (jwarn) cJSON_Delete(jwarn);
    return result;
}

/* 尝试解析一次模型输出：成功填充 R 返回 1；否则返回 0（不写 err） */
static int try_build(char* model_out, const char* text, GlossResult* R, char** out_json) {
    char* cleaned;
    cJSON* parsed;
    *out_json = NULL;
    if (!model_out || !model_out[0]) return 0;
    cleaned = strip_code_fence(model_out);
    if (!cleaned[0]) return 0;
    parsed = parse_model_json(cleaned);
    if (!parsed) return 0;
    if (!sanitize_model(parsed, text, R)) {
        cJSON_Delete(parsed);
        return 0;
    }
    cJSON_Delete(parsed);
    *out_json = build_response(text, R, 0);
    return *out_json ? 1 : 0;
}

/* ================= 入口 ================= */
char* XzSignLang(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* jtext = NULL;
    cJSON* jcase = NULL;
    cJSON* jopts = NULL;
    char case_id[136] = "";
    char text[1100] = "";
    char* user_prompt = NULL;
    char* model_out = NULL;
    char* result = NULL;
    char merr[512] = "";
    char msg[MSG_CAP];
    int max_tokens = DEFAULT_MAXTOK;
    int i;

    if (err && err_cap > 0) err[0] = '\0';
    if (!req_json || !req_json[0])
        return err_json("BAD_REQUEST", "请求体为空", err, err_cap);
    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return err_json("BAD_REQUEST", "请求体不是合法 JSON 对象", err, err_cap);
    }

    /* text：必填字符串 */
    jtext = obj_get(root, "text");
    if (!jtext || cJSON_IsNull(jtext)) {
        cJSON_Delete(root);
        return err_json("BAD_REQUEST", "缺少必填字段 text（中文句子/段落）", err, err_cap);
    }
    if (!cJSON_IsString(jtext) || !jtext->valuestring) {
        cJSON_Delete(root);
        return err_json("BAD_REQUEST", "text 必须为字符串", err, err_cap);
    }
    if (is_blank(jtext->valuestring)) {
        cJSON_Delete(root);
        return err_json("NO_INPUT", "输入文本为空：请提供需要转写为手语 gloss 的中文句子或段落", err, err_cap);
    }
    if (strlen(jtext->valuestring) > (size_t)MAX_TEXT_BYTES) {
        snprintf(msg, sizeof(msg), "text 过长（UTF-8 上限 %d 字节，当前 %d 字节）；请缩短后重试",
                 MAX_TEXT_BYTES, (int)strlen(jtext->valuestring));
        cJSON_Delete(root);
        return err_json("BAD_REQUEST", msg, err, err_cap);
    }
    if (!trim_copy(text, sizeof(text), jtext->valuestring, MAX_TEXT_BYTES)) {
        cJSON_Delete(root);
        return err_json("NO_INPUT", "输入文本为空：请提供需要转写为手语 gloss 的中文句子或段落", err, err_cap);
    }

    /* case_id：可选字符串（非字符串 -> BAD_REQUEST，与 /actions/suggest 一致） */
    jcase = obj_get(root, "case_id");
    if (jcase && !cJSON_IsNull(jcase)) {
        if (!cJSON_IsString(jcase)) {
            cJSON_Delete(root);
            return err_json("BAD_REQUEST", "case_id 必须为字符串", err, err_cap);
        }
        if (jcase->valuestring && jcase->valuestring[0]) {
            trim_copy(case_id, sizeof(case_id), jcase->valuestring, 128);
        }
    }

    /* options.max_tokens：可选数字，夹取 [512, 8192]，缺省 4096 */
    jopts = obj_get(root, "options");
    if (jopts && cJSON_IsObject(jopts)) {
        cJSON* jmt = obj_get(jopts, "max_tokens");
        if (jmt && cJSON_IsNumber(jmt)) {
            int v = (int)jmt->valuedouble;
            if (v < MIN_MAXTOK) v = MIN_MAXTOK;
            if (v > MAX_MAXTOK) v = MAX_MAXTOK;
            max_tokens = v;
        }
    }

    /* 模型配置检查：未配置直接透明失败，不降级编造 */
    if (!AiHasDeepSeek()) {
        cJSON_Delete(root);
        return err_json("LLM_UNAVAILABLE",
                        "大模型未配置：未配置 DeepSeek API Key，请在设置中配置大模型/DeepSeek 后重试。",
                        err, err_cap);
    }

    user_prompt = build_user_prompt(text);
    if (!user_prompt) {
        cJSON_Delete(root);
        return err_json("LLM_ERROR", "构造大模型请求失败（内存不足）", err, err_cap);
    }
    model_out = (char*)malloc(MODEL_OUT_CAP);
    if (!model_out) {
        free(user_prompt);
        cJSON_Delete(root);
        return err_json("LLM_ERROR", "内存不足", err, err_cap);
    }

    /* 第 1 次调用 */
    model_out[0] = '\0';
    merr[0] = '\0';
    i = AiJsonSimpleRoleMax("chat", case_id, SYS_PROMPT, user_prompt,
                            max_tokens, model_out, MODEL_OUT_CAP, merr, (int)sizeof(merr));
    if (!i) {
        if (!AiHasDeepSeek() || strstr(merr, "未配置")) {
            snprintf(msg, sizeof(msg),
                     "大模型未配置：%s（请在设置中配置大模型/DeepSeek 后重试）",
                     merr[0] ? merr : "未配置 DeepSeek API Key");
            free(model_out); free(user_prompt); cJSON_Delete(root);
            return err_json("LLM_UNAVAILABLE", msg, err, err_cap);
        }
        snprintf(msg, sizeof(msg),
                 "调用大模型失败：%s（请检查网络连接，并在设置中配置大模型/DeepSeek 后重试）",
                 merr[0] ? merr : "未知错误");
        free(model_out); free(user_prompt); cJSON_Delete(root);
        return err_json("LLM_ERROR", msg, err, err_cap);
    }

    {
        GlossResult* R = (GlossResult*)calloc(1, sizeof(GlossResult));
        int ok1;
        if (!R) {
            free(model_out); free(user_prompt); cJSON_Delete(root);
            return err_json("LLM_ERROR", "内存不足", err, err_cap);
        }
        ok1 = try_build(model_out, text, R, &result);
        if (!ok1) {
            /* 第 2 次调用：max_tokens=8192 + 压缩提示，重试 1 次 */
            model_out[0] = '\0';
            merr[0] = '\0';
            i = AiJsonSimpleRoleMax("chat", case_id, SYS_PROMPT_COMPACT, user_prompt,
                                    RETRY_MAXTOK, model_out, MODEL_OUT_CAP, merr, (int)sizeof(merr));
            if (!i) {
                if (!AiHasDeepSeek() || strstr(merr, "未配置")) {
                    snprintf(msg, sizeof(msg),
                             "大模型未配置：%s（请在设置中配置大模型/DeepSeek 后重试）",
                             merr[0] ? merr : "未配置 DeepSeek API Key");
                    free(R); free(model_out); free(user_prompt); cJSON_Delete(root);
                    return err_json("LLM_UNAVAILABLE", msg, err, err_cap);
                }
                snprintf(msg, sizeof(msg),
                         "调用大模型失败（重试）：%s（请检查网络连接，并在设置中配置大模型/DeepSeek 后重试）",
                         merr[0] ? merr : "未知错误");
                free(R); free(model_out); free(user_prompt); cJSON_Delete(root);
                return err_json("LLM_ERROR", msg, err, err_cap);
            }
            if (try_build(model_out, text, R, &result)) {
                /* 重试成功：重建响应以记录 retried=1 */
                free(result);
                result = build_response(text, R, 1);
            }
            if (!result) {
                char snip[220] = "";
                char* cleaned = strip_code_fence(model_out);
                clip_utf8(snip, sizeof(snip), cleaned, 180);
                snprintf(msg, sizeof(msg),
                         "大模型返回内容不是合法 JSON 或缺少有效 gloss 数组（重试 1 次后仍失败，可能被截断或格式不符）；"
                         "请确认大模型/DeepSeek 可用。返回摘要：%s",
                         snip[0] ? snip : "（空）");
                free(R); free(model_out); free(user_prompt); cJSON_Delete(root);
                return err_json("LLM_INVALID_JSON", msg, err, err_cap);
            }
        }
        free(R);
    }

    free(model_out);
    free(user_prompt);
    cJSON_Delete(root);
    if (!result)
        return err_json("LLM_ERROR", "手语 gloss 结果序列化失败（内存不足）", err, err_cap);
    return result;
}
