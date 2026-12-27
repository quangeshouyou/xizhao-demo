/* xz_fileroute.c - 犀照「证据文件智能分拣与规范命名」核心实现（C99 + cJSON + ai.h）
 *
 * 建议 HTTP 路由：POST /files/route -> XzFileRoute(body, err, sizeof(err))
 *
 * 设计目标：
 *  1) 纯输入 + 大模型：不读 DB、不访问文件/网络（除 ai.c 内部的大模型 HTTP 调用）；
 *     请求：{"case_id":"可选","case_no":"可选","policy":"可选",
 *            "files":[{"id":"可选","name":"...","mime?":"...","size?":123,
 *                      "text?":"OCR/摘要","tags?":["..."]}]}；
 *     files 最多 80 条（超限截断并在 notes 说明）；空 files -> NO_INPUT。
 *  2) 通过 AiJsonSimpleRoleMax("chat", case_id, system, user, 3000, out, 64KB, err, ecap)
 *     调用已配置大模型；system 设定归档助手角色、固定分类集合、命名规则与防编造护栏；
 *     user 只传精简后的输入 JSON（每项 text 截断 ~600 字节）。
 *  3) 解析模型返回（剥离 ```json 围栏、容错截取 {...}）后按输入文件顺序/ID 对齐：
 *     按显式 id 或 1-based 序号匹配并去重；缺失项补默认（category=其他、suggested_name=原文件名
 *     安全化、confidence=0.2、reason=模型未返回该项，请人工确认）；
 *     分类校验（不在固定集合内归入“其他”并在 reason 标注）；
 *     suggested_name 清洗（去 \\ / : * ? " < > | 与控制字符、保留原扩展名、总长 ≤80 字符）；
 *     confidence clamp 到 [0,1]；tags 去重 ≤6；回填 original_name。
 *  4) 失败透明：BAD_REQUEST / NO_INPUT / LLM_UNAVAILABLE / LLM_INVALID_JSON / LLM_ERROR，
 *     不降级为规则模板假装大模型成功。
 *  5) 仅给建议，不修改磁盘文件，须人工确认。
 */
#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "ai.h"
#include "xz_fileroute.h"

#define FR_MODEL_OUT_CAP (64 * 1024)
#define FR_MAX_TOKENS   3000
#define FR_MAX_FILES      80
#define FR_MSG_CAP      1024
#define FR_NAME_MAX_CP    80   /* 建议文件名总长上限（按 Unicode 字符计，含扩展名） */
#define FR_TEXT_MAX_BYTES 600  /* 传给模型的每项摘要截断字节数 */
#define FR_NAME_BUF      ((FR_NAME_MAX_CP * 4) + 64)
#define FR_MAX_SIDE_NOTES 10

/* 固定归档分类集合（模型输出必须落在其中，否则归入“其他”并标注） */
static const char* const FR_CATS[] = {
    "现场照片", "现场音视频", "监控视频", "笔录文书", "鉴定检验材料",
    "书证票证", "财物清单", "电子数据", "痕迹物证", "其他"
};

/* ================= 基础工具 ================= */

static void fr_set_err(char* err, int err_cap, const char* msg) {
    if (err && err_cap > 0) snprintf(err, (size_t)err_cap, "%s", msg ? msg : "");
}

static cJSON* fr_obj_get(cJSON* o, const char* k) {
    if (!o || !cJSON_IsObject(o) || !k) return NULL;
    return cJSON_GetObjectItemCaseSensitive(o, k);
}

static const char* fr_jstr(cJSON* o, const char* k) {
    cJSON* it = fr_obj_get(o, k);
    if (it && cJSON_IsString(it) && it->valuestring) return it->valuestring;
    return NULL;
}

/* 失败契约 JSON：{"ok":false,"tool":"file_route","code":...,"message":...,"error":...} */
static char* fr_fail(const char* code, const char* msg, char* err, int err_cap) {
    cJSON* r;
    char* out;
    fr_set_err(err, err_cap, msg);
    r = cJSON_CreateObject();
    if (!r) {
        char* fb = (char*)malloc(200);
        if (fb) strcpy(fb, "{\"ok\":false,\"tool\":\"file_route\",\"code\":\"LLM_ERROR\",\"message\":\"内存不足\",\"error\":\"内存不足\"}");
        return fb;
    }
    cJSON_AddBoolToObject(r, "ok", 0);
    cJSON_AddStringToObject(r, "tool", "file_route");
    cJSON_AddStringToObject(r, "code", code ? code : "LLM_ERROR");
    cJSON_AddStringToObject(r, "message", msg ? msg : "文件分拣失败");
    cJSON_AddStringToObject(r, "error", msg ? msg : "文件分拣失败");
    out = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return out;
}

/* 按 UTF-8 字符边界截断并复制到新分配的缓冲区（调用者 free） */
static char* fr_clip_new(const char* src, size_t max_bytes) {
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

static void fr_add_clipped(cJSON* obj, const char* key, const char* val, size_t max_bytes) {
    char* tmp;
    if (!obj || !key || !val || !val[0]) return;
    tmp = fr_clip_new(val, max_bytes);
    if (!tmp) return;
    cJSON_AddStringToObject(obj, key, tmp);
    free(tmp);
}

static int fr_is_blank(const char* s) {
    if (!s) return 1;
    while (*s) {
        if (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') { s++; continue; }
        return 0;
    }
    return 1;
}

/* 去除首尾 ASCII 空白后按字节上限（UTF-8 安全）截断复制到 dst */
static void fr_trim_clip(const char* src, char* dst, size_t cap, size_t max_bytes) {
    size_t len, a = 0, b;
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src) return;
    len = strlen(src);
    while (a < len && (src[a] == ' ' || src[a] == '\t' || src[a] == '\r' || src[a] == '\n')) a++;
    b = len;
    while (b > a && (src[b - 1] == ' ' || src[b - 1] == '\t' || src[b - 1] == '\r' || src[b - 1] == '\n')) b--;
    len = b - a;
    if (len > max_bytes) {
        len = max_bytes;
        while (len > 0 && (((unsigned char)src[a + len]) & 0xC0) == 0x80) len--;
    }
    if (len >= cap) {
        len = cap - 1;
        while (len > 0 && (((unsigned char)src[a + len]) & 0xC0) == 0x80) len--;
    }
    if (len > 0) memcpy(dst, src + a, len);
    dst[len] = '\0';
}

/* 清洗字符串摘要用于错误信息展示（去控制字符、修正 UTF-8 尾部） */
static void fr_snippet(const char* src, char* dst, int cap) {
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

/* ================= 文件名清洗（建议文件名规范化） ================= */

static int fr_bad_name_char(unsigned char c) {
    if (c < 0x20 || c == 0x7f) return 1;
    switch (c) {
    case '\\': case '/': case ':': case '*': case '?':
    case '"': case '<': case '>': case '|':
        return 1;
    default:
        return 0;
    }
}

/* 清洗文件名字符：去非法字符/控制字符，去首尾空白 */
static void fr_clean_name_chars(const char* src, char* dst, size_t cap) {
    size_t i = 0, j = 0;
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src) return;
    while (src[i] == ' ' || src[i] == '\t' || src[i] == '\r' || src[i] == '\n' || src[i] == '.') i++;
    for (; src[i] && j + 1 < cap; i++) {
        unsigned char c = (unsigned char)src[i];
        if (fr_bad_name_char(c)) continue;
        dst[j++] = (char)c;
    }
    while (j > 0 && (dst[j - 1] == ' ' || dst[j - 1] == '\t')) j--;
    dst[j] = '\0';
}

static int fr_cp_len(const char* s) {
    int n = 0;
    const unsigned char* p;
    if (!s) return 0;
    for (p = (const unsigned char*)s; *p; p++) {
        if ((*p & 0xC0) != 0x80) n++;
    }
    return n;
}

/* 返回字符串前 max_cp 个 Unicode 字符所占的字节数 */
static size_t fr_prefix_cp_bytes(const char* s, int max_cp) {
    size_t i = 0;
    int n = 0;
    if (!s || max_cp <= 0) return 0;
    while (s[i] && n < max_cp) {
        unsigned char c = (unsigned char)s[i];
        size_t step = 1, k;
        if (c >= 0xF0) step = 4;
        else if (c >= 0xE0) step = 3;
        else if (c >= 0xC0) step = 2;
        k = 1;
        while (k < step && s[i + k]) k++;
        if (k < step) break; /* 不完整的多字节字符不截取 */
        i += step;
        n++;
    }
    return i;
}

static int fr_ends_with_ci(const char* s, const char* suffix) {
    size_t ls, lf;
    if (!s || !suffix) return 0;
    ls = strlen(s);
    lf = strlen(suffix);
    if (lf == 0 || ls < lf) return 0;
    return _stricmp(s + ls - lf, suffix) == 0;
}

/* 查找“像扩展名”的最后一个 '.' 位置：后缀为 1..10 位 ASCII 字母数字，否则返回 -1 */
static int fr_ascii_ext_pos(const char* s) {
    const char* p;
    const char* dot = NULL;
    size_t n;
    if (!s) return -1;
    for (p = s; *p; p++) {
        if (*p == '.') dot = p;
    }
    if (!dot || dot == s) return -1;
    n = strlen(dot + 1);
    if (n < 1 || n > 10) return -1;
    for (p = dot + 1; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) return -1;
    }
    return (int)(dot - s);
}

/* 规范化建议文件名：
 *  - 去除 \\ / : * ? " < > | 及控制字符；
 *  - 保留原文件名扩展名（原文件有扩展名时：建议名缺扩展名则补上；扩展名不同则改为原扩展名）；
 *  - 去掉首尾空格与尾部点；
 *  - 总长（按 Unicode 字符计，含扩展名）≤ 80；
 *  - 结果为空时回退为原文件名的安全化版本（仍为空则“未命名文件”）。
 * raw 可为 NULL/空（表示回退用 orig）。out 至少 FR_NAME_BUF 字节。 */
static void fr_sanitize_name(const char* raw, const char* orig, char* out, size_t out_cap) {
    char ext[24] = "";
    char* buf = NULL;
    size_t rawlen, need;
    int dotpos;

    if (!out || out_cap == 0) return;
    out[0] = '\0';
    if (!raw || fr_is_blank(raw)) raw = orig;
    if (!raw) raw = "";

    /* 原文件名扩展名（含 '.'） */
    if (orig) {
        char obuf[FR_NAME_BUF];
        fr_clean_name_chars(orig, obuf, sizeof(obuf));
        dotpos = fr_ascii_ext_pos(obuf);
        if (dotpos > 0) {
            size_t el = strlen(obuf + dotpos);
            if (el < sizeof(ext)) memcpy(ext, obuf + dotpos, el + 1);
        }
    }

    rawlen = strlen(raw);
    need = rawlen + strlen(ext) + 16;
    buf = (char*)malloc(need);
    if (!buf) {
        fr_clean_name_chars(raw, out, out_cap);
        return;
    }
    fr_clean_name_chars(raw, buf, need);

    /* 去掉尾部点（Windows 文件名不允许以点/空格结尾） */
    {
        size_t bl = strlen(buf);
        while (bl > 0 && (buf[bl - 1] == '.' || buf[bl - 1] == ' ')) bl--;
        buf[bl] = '\0';
    }

    /* 扩展名规则：保留原扩展名 */
    if (ext[0]) {
        if (!fr_ends_with_ci(buf, ext)) {
            int dp = fr_ascii_ext_pos(buf);
            if (dp > 0) buf[dp] = '\0'; /* 去掉模型自拟的不同扩展名 */
            {
                size_t bl = strlen(buf);
                if (bl + strlen(ext) + 2 <= need) {
                    memcpy(buf + bl, ext, strlen(ext) + 1);
                }
            }
        }
    } else {
        /* 原文件无扩展名：不强制补扩展名，但若模型给出的是纯 ASCII 扩展名可保留 */
    }

    /* 总长 ≤ FR_NAME_MAX_CP 个字符：优先压缩主体，保留扩展名 */
    if (fr_cp_len(buf) > FR_NAME_MAX_CP) {
        size_t exlen = ext[0] && fr_ends_with_ci(buf, ext) ? strlen(ext) : 0;
        int extcp = exlen ? fr_cp_len(ext) : 0;
        int keepcp = FR_NAME_MAX_CP - extcp;
        size_t cut;
        char* nb;
        if (keepcp < 1) keepcp = 1;
        nb = (char*)malloc(need);
        if (nb) {
            cut = fr_prefix_cp_bytes(buf, keepcp);
            /* 在主体末尾去空格/点（避免出现 "名称 .jpg" 之类） */
            while (cut > 0 && (buf[cut - 1] == ' ' || buf[cut - 1] == '.')) cut--;
            memcpy(nb, buf, cut);
            if (exlen) memcpy(nb + cut, buf + strlen(buf) - exlen, exlen);
            nb[cut + exlen] = '\0';
            free(buf);
            buf = nb;
        }
    }

    /* 结果为空（或仅剩扩展名）时回退为原文件名安全化 */
    if (buf[0] == '\0' || (ext[0] && fr_ends_with_ci(ext, buf) && strlen(buf) == strlen(ext))) {
        free(buf);
        buf = (char*)malloc(need + 16);
        if (!buf) {
            snprintf(out, out_cap, "%s", "未命名文件");
            return;
        }
        fr_clean_name_chars(orig ? orig : "", buf, need + 16);
        {
            size_t bl = strlen(buf);
            while (bl > 0 && (buf[bl - 1] == '.' || buf[bl - 1] == ' ')) bl--;
            buf[bl] = '\0';
        }
        if (buf[0] == '\0') {
            /* 原名清洗后为空：保留可识别的扩展名（若有） */
            snprintf(buf, need + 16, "%s%s", "未命名文件", ext);
        } else if (fr_cp_len(buf) > FR_NAME_MAX_CP) {
            size_t cut = fr_prefix_cp_bytes(buf, FR_NAME_MAX_CP);
            buf[cut] = '\0';
        }
    }

    /* 复制到输出缓冲区（字节上限安全，兜底保留 UTF-8 边界） */
    {
        size_t bl = strlen(buf);
        if (bl >= out_cap) {
            bl = out_cap - 1;
            while (bl > 0 && (((unsigned char)buf[bl]) & 0xC0) == 0x80) bl--;
        }
        memcpy(out, buf, bl);
        out[bl] = '\0';
    }
    free(buf);
}

/* ================= 系统提示词（角色 + 固定分类 + 命名规则 + 护栏） ================= */

static const char* const FR_SYSTEM =
    "你是「犀照」电子证据归档助手，只给出归档建议，不修改任何文件，所有结果必须由办案人员人工确认后执行。\n"
    "任务：根据用户给出的待归档文件清单（每个文件含 id、文件名 name 及可选的类型 mime、大小 size、OCR/描述摘要 text、标签 tags，以及可选的案号 case_no 与归档偏好 policy），"
    "为每个文件给出：归档分类、规范化建议文件名、标签、证据类型、置信度与中文理由。\n"
    "\n"
    "【真实性护栏（必须严格遵守）】\n"
    "1. 只能依据给定信息判断；不得编造日期、案号、案件名称、人员姓名、编号、时间、地点或证据内容。\n"
    "2. 输入中未提供的日期、案号、编号等，在建议文件名中一律写“待补充”，不得猜造或补全年份。\n"
    "3. 信息不足或名称/摘要含糊时，降低 confidence 并在 reason 中说明“依据不足，请人工确认”。\n"
    "4. 对每个输入文件都必须返回一项，id 必须原样回填输入文件的 id（字符串），不得遗漏、不得新增输入以外的文件。\n"
    "\n"
    "【归档分类（category）】必须严格取以下固定集合之一（不得自造分类）：\n"
    "现场照片 | 现场音视频 | 监控视频 | 笔录文书 | 鉴定检验材料 | 书证票证 | 财物清单 | 电子数据 | 痕迹物证 | 其他\n"
    "分类对应关系参考：图片类现场照片→现场照片；现场录音录像→现场音视频；监控/巡逻录像→监控视频；询问讯问/笔录/文书→笔录文书；鉴定意见/检验报告→鉴定检验材料；票据/合同/证件等书证→书证票证；扣押/财物/物品清单→财物清单；手机备份/电子文件/聊天记录导出/数据包→电子数据；痕迹/指纹/DNA/物证照片或提取记录→痕迹物证；无法判断→其他。\n"
    "\n"
    "【规范化建议文件名（suggested_name）规则】\n"
    "1. 保留原扩展名（小写或原样均可；原文件无扩展名可省略）；主体格式如：<案号或案件标识>_<日期或 待补充>_<类别简称>_<序号或要点简述>.<ext>。\n"
    "   例：A2026-00001_2026-12-22_现场照片_01.jpg；若未提供案号则用“待补充”占位（如 待补充_待补充_现场照片_01.jpg）。\n"
    "2. 去除非法字符 \\ / : * ? \" < > | 及控制字符；不要包含路径。\n"
    "3. 总长度不超过 80 个字符（中文按字符计），中文简洁明了，不超过必要长度。\n"
    "4. 日期只能取自文件名/摘要中明确出现的日期，否则写“待补充”；案号只能取自 case_no 或输入中明确给出的案号，否则写“待补充”。\n"
    "5. 同一批文件的序号可用 01、02… 区分；不确定时保留原文件名核心要点即可。\n"
    "\n"
    "【其他字段】\n"
    "- tags：0~6 个短标签（如 现场、嫌疑车辆、监控、笔录、待补充），每个标签不超过 12 个汉字，去重。\n"
    "- evidence_type：证据类型，如 photo/video/document/image/electronic/trace/property/other，或对应中文（如 照片/视频/文书/电子数据）。\n"
    "- confidence：0 到 1 之间的小数，表示分类与命名的可靠程度。\n"
    "- reason：简短中文理由（建议 ≤60 字），说明依据与不确定点；涉及“待补充”时请说明。\n"
    "- notes：整体说明数组（可为空数组），如批次性不确定点或需人工补录的案号/日期。\n"
    "\n"
    "【输出格式】只输出严格 JSON 对象，必须直接以 { 开头、以 } 结尾；不要 Markdown 代码块围栏，不要任何分析文字或注释：\n"
    "{\"items\":[{\"id\":\"输入文件的 id（或序号1-based字符串）\",\"category\":\"分类之一\",\"suggested_name\":\"...\",\"tags\":[\"...\"],\"evidence_type\":\"...\",\"confidence\":0.8,\"reason\":\"中文理由\"}],\"notes\":[\"如有整体说明\"]}";

/* ================= 用户提示词：只传精简后的输入 JSON ================= */

/* 携带输入文件的 id / 名称 / 元信息（对齐用） */
typedef struct {
    char id[96];
    char name[420];
    int explicit_id;
    int root_idx;
} FrFile;

static cJSON* fr_build_llm_input(cJSON* root, cJSON* jfiles, FrFile* files, int n,
                                 int in_total, const char* case_no, const char* policy) {
    cJSON* u = cJSON_CreateObject();
    cJSON* arr;
    int i;
    if (!u) return NULL;
    if (case_no && case_no[0] && !fr_is_blank(case_no)) fr_add_clipped(u, "case_no", case_no, 120);
    if (policy && policy[0] && !fr_is_blank(policy)) fr_add_clipped(u, "policy", policy, 400);
    if (in_total > FR_MAX_FILES) {
        char nb[200];
        snprintf(nb, sizeof(nb), "输入共 %d 条，已按前 %d 条处理，其余 %d 条未参与分拣",
                 in_total, n, in_total - n);
        cJSON_AddStringToObject(u, "_input_note", nb);
    }
    arr = cJSON_CreateArray();
    if (!arr) { cJSON_Delete(u); return NULL; }
    for (i = 0; i < n; i++) {
        cJSON* src = cJSON_GetArrayItem(jfiles, files[i].root_idx);
        cJSON* fo = cJSON_CreateObject();
        const char* s;
        if (!fo) continue;
        cJSON_AddStringToObject(fo, "id", files[i].id);
        fr_add_clipped(fo, "name", files[i].name, 300);
        s = fr_jstr(src, "mime");
        if (s && s[0] && !fr_is_blank(s)) fr_add_clipped(fo, "mime", s, 100);
        {
            cJSON* sz = fr_obj_get(src, "size");
            if (sz && cJSON_IsNumber(sz)) cJSON_AddNumberToObject(fo, "size", sz->valuedouble);
        }
        s = fr_jstr(src, "text");
        if (s && s[0] && !fr_is_blank(s)) fr_add_clipped(fo, "text", s, FR_TEXT_MAX_BYTES);
        {
            cJSON* tg = fr_obj_get(src, "tags");
            if (tg && cJSON_IsArray(tg)) {
                cJSON* ta = cJSON_CreateArray();
                int k, tn = cJSON_GetArraySize(tg);
                for (k = 0; k < tn && cJSON_GetArraySize(ta) < 12; k++) {
                    cJSON* ti = cJSON_GetArrayItem(tg, k);
                    if (ti && cJSON_IsString(ti) && ti->valuestring && !fr_is_blank(ti->valuestring)) {
                        char* tmp = fr_clip_new(ti->valuestring, 60);
                        if (tmp) {
                            cJSON_AddItemToArray(ta, cJSON_CreateString(tmp));
                            free(tmp);
                        }
                    }
                }
                if (cJSON_GetArraySize(ta) > 0) cJSON_AddItemToObject(fo, "tags", ta);
                else cJSON_Delete(ta);
            }
        }
        cJSON_AddItemToArray(arr, fo);
    }
    cJSON_AddItemToObject(u, "files", arr);
    return u;
}

/* ================= 模型输出解析与规范化 ================= */

/* 容错提取 JSON 对象：跳过可能的 ```json 代码块围栏/前后缀文字，取第一个 { 到最后一个 } */
static cJSON* fr_extract_json(const char* raw) {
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

static int fr_cat_valid(const char* c) {
    int i;
    if (!c || !c[0]) return 0;
    for (i = 0; i < (int)(sizeof(FR_CATS) / sizeof(FR_CATS[0])); i++) {
        if (strcmp(c, FR_CATS[i]) == 0) return 1;
    }
    return 0;
}

/* 分类规范化：不在固定集合内归入“其他”，并通过 note 输出说明 */
static void fr_norm_category(const char* mc, char* out, size_t cap, char* note, size_t ncap) {
    char t[160];
    if (note && ncap > 0) note[0] = '\0';
    if (!out || cap == 0) return;
    out[0] = '\0';
    fr_trim_clip(mc ? mc : "", t, sizeof(t), 120);
    if (t[0] && fr_cat_valid(t)) {
        snprintf(out, cap, "%s", t);
        return;
    }
    snprintf(out, cap, "%s", "其他");
    if (note && ncap > 0) {
        if (t[0]) snprintf(note, ncap, "（模型分类“%s”不在固定集合内，已归入“其他”，请人工确认）", t);
        else snprintf(note, ncap, "（模型未给出有效分类，已归入“其他”，请人工确认）");
    }
}

/* tags 规范化：仅保留非空字符串、去重、每条截断、最多 6 个 */
static cJSON* fr_norm_tags(cJSON* src) {
    cJSON* arr = cJSON_CreateArray();
    int i, n;
    if (!arr) return NULL;
    if (!src || !cJSON_IsArray(src)) return arr;
    n = cJSON_GetArraySize(src);
    for (i = 0; i < n && cJSON_GetArraySize(arr) < 6; i++) {
        cJSON* it = cJSON_GetArrayItem(src, i);
        char t[80];
        int dup = 0, k;
        if (!it || !cJSON_IsString(it) || !it->valuestring) continue;
        fr_trim_clip(it->valuestring, t, sizeof(t), 48);
        if (!t[0]) continue;
        for (k = 0; k < cJSON_GetArraySize(arr); k++) {
            cJSON* e = cJSON_GetArrayItem(arr, k);
            if (e && e->valuestring && strcmp(e->valuestring, t) == 0) { dup = 1; break; }
        }
        if (dup) continue;
        cJSON_AddItemToArray(arr, cJSON_CreateString(t));
    }
    return arr;
}

/* 规范化单个输出项：mi 为模型项（NULL 表示模型缺失该项，补默认值） */
static cJSON* fr_build_item(const FrFile* f, cJSON* mi) {
    cJSON* o = cJSON_CreateObject();
    char sname[FR_NAME_BUF];
    char cat[160];
    char note[260] = "";
    char et[160];
    char rb[700];
    char reason[1100];
    if (!o) return NULL;

    if (!mi) {
        fr_sanitize_name(f->name, f->name, sname, sizeof(sname));
        cJSON_AddStringToObject(o, "file_id", f->id);
        cJSON_AddStringToObject(o, "original_name", f->name);
        cJSON_AddStringToObject(o, "category", "其他");
        cJSON_AddStringToObject(o, "suggested_name", sname);
        cJSON_AddItemToObject(o, "tags", cJSON_CreateArray());
        cJSON_AddStringToObject(o, "evidence_type", "other");
        cJSON_AddNumberToObject(o, "confidence", 0.2);
        cJSON_AddStringToObject(o, "reason", "模型未返回该项，请人工确认");
        return o;
    }

    /* 分类 */
    fr_norm_category(fr_jstr(mi, "category"), cat, sizeof(cat), note, sizeof(note));

    /* 建议文件名 */
    {
        const char* sn = fr_jstr(mi, "suggested_name");
        if (!sn || fr_is_blank(sn)) fr_sanitize_name(f->name, f->name, sname, sizeof(sname));
        else fr_sanitize_name(sn, f->name, sname, sizeof(sname));
    }

    /* 证据类型 */
    {
        const char* ets = fr_jstr(mi, "evidence_type");
        if (ets && !fr_is_blank(ets)) fr_trim_clip(ets, et, sizeof(et), 60);
        else et[0] = '\0';
        if (!et[0]) snprintf(et, sizeof(et), "%s", "other");
    }

    /* 置信度：缺失/非数值按 0，clamp 到 [0,1] */
    {
        cJSON* ci = fr_obj_get(mi, "confidence");
        double conf = 0.0;
        if (ci && cJSON_IsNumber(ci)) conf = ci->valuedouble;
        if (!(conf == conf)) conf = 0.0; /* NaN 保护 */
        if (conf < 0.0) conf = 0.0;
        if (conf > 1.0) conf = 1.0;
        cJSON_AddStringToObject(o, "file_id", f->id);
        cJSON_AddStringToObject(o, "original_name", f->name);
        cJSON_AddStringToObject(o, "category", cat);
        cJSON_AddStringToObject(o, "suggested_name", sname);
        cJSON_AddItemToObject(o, "tags", fr_norm_tags(fr_obj_get(mi, "tags")));
        cJSON_AddStringToObject(o, "evidence_type", et);
        cJSON_AddNumberToObject(o, "confidence", conf);
    }

    /* 理由（附分类修正说明） */
    {
        const char* rs = fr_jstr(mi, "reason");
        if (rs && !fr_is_blank(rs)) fr_trim_clip(rs, rb, sizeof(rb), 600);
        else snprintf(rb, sizeof(rb), "%s", "模型未给出理由，请人工确认");
        snprintf(reason, sizeof(reason), "%s%s", rb, note);
        cJSON_AddStringToObject(o, "reason", reason);
    }
    return o;
}

/* 在输入文件列表中查找模型项对应的槽位：
 *  - 显式 id 精确匹配优先；
 *  - 否则若 id 为 1-based 纯数字序号（1..n）则映射到该序号槽位（已被占用则视为重复项忽略）；
 *  - id 缺失时按模型项位置对应的 1-based 序号回退；
 *  - 非空但无法识别的 id 不做位置猜测（返回 -1，避免错位对齐）。 */
static int fr_find_slot(const FrFile* files, int n, const char* key, const int* used, int pos_fallback) {
    int i;
    if (key && key[0]) {
        for (i = 0; i < n; i++) {
            if (files[i].explicit_id && strcmp(files[i].id, key) == 0) return i;
        }
        {
            char* endp = NULL;
            long v = strtol(key, &endp, 10);
            if (endp && endp != key && *endp == '\0' && v >= 1 && v <= n) {
                return used[v - 1] ? -1 : (int)(v - 1);
            }
        }
        return -1;
    }
    if (pos_fallback >= 1 && pos_fallback <= n && !used[pos_fallback - 1]) return pos_fallback - 1;
    return -1;
}

/* 把模型 item 的 id 转成字符串键（字符串原样；数字转整数/小数文本） */
static void fr_item_id_key(cJSON* mi, char* dst, size_t cap) {
    cJSON* id = fr_obj_get(mi, "id");
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!id) return;
    if (cJSON_IsString(id) && id->valuestring) {
        fr_trim_clip(id->valuestring, dst, cap, 80);
    } else if (cJSON_IsNumber(id)) {
        double d = id->valuedouble;
        if (d == (double)(long long)d) snprintf(dst, cap, "%lld", (long long)d);
        else snprintf(dst, cap, "%.6g", d);
    }
}

/* 规范化模型返回为最终契约 JSON */
static char* fr_normalize(cJSON* model, const FrFile* files, int n, int in_total, int kept) {
    cJSON* items;
    cJSON* out;
    cJSON* out_items;
    cJSON* notes;
    cJSON* mnotes;
    int* used;
    cJSON** got;
    int i, j, mcount;
    char* s;

    if (!model || !cJSON_IsObject(model)) return NULL;
    items = fr_obj_get(model, "items");
    if (!items || !cJSON_IsArray(items)) return NULL;

    used = (int*)calloc((size_t)n, sizeof(int));
    got = (cJSON**)calloc((size_t)n, sizeof(cJSON*));
    if (!used || !got) {
        free(used);
        free(got);
        return NULL;
    }

    mcount = cJSON_GetArraySize(items);
    for (j = 0; j < mcount; j++) {
        cJSON* mi = cJSON_GetArrayItem(items, j);
        char key[96];
        int slot;
        if (!mi || !cJSON_IsObject(mi)) continue;
        fr_item_id_key(mi, key, sizeof(key));
        slot = fr_find_slot(files, n, key, used, j + 1);
        if (slot < 0 || used[slot]) continue; /* 无法对应或重复项：忽略 */
        used[slot] = 1;
        got[slot] = mi;
    }

    out = cJSON_CreateObject();
    out_items = cJSON_CreateArray();
    notes = cJSON_CreateArray();
    if (!out || !out_items || !notes) {
        if (out) cJSON_Delete(out);
        if (out_items) cJSON_Delete(out_items);
        if (notes) cJSON_Delete(notes);
        free(used);
        free(got);
        return NULL;
    }
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "tool", "file_route");
    cJSON_AddNumberToObject(out, "count", n);
    for (i = 0; i < n; i++) {
        cJSON* io = fr_build_item(&files[i], got[i]);
        if (io) cJSON_AddItemToArray(out_items, io);
    }
    cJSON_AddItemToObject(out, "items", out_items);

    /* 整体说明：先列 C 侧截断说明，再列模型 notes（去重/截断/限量） */
    if (in_total > FR_MAX_FILES) {
        char nb[240];
        snprintf(nb, sizeof(nb), "输入文件共 %d 条，超过上限 %d 条，已截断为前 %d 条处理，其余 %d 条未参与分拣",
                 in_total, FR_MAX_FILES, kept, in_total - kept);
        cJSON_AddItemToArray(notes, cJSON_CreateString(nb));
    }
    mnotes = fr_obj_get(model, "notes");
    if (mnotes && cJSON_IsArray(mnotes)) {
        int mn = cJSON_GetArraySize(mnotes);
        for (j = 0; j < mn && cJSON_GetArraySize(notes) < FR_MAX_SIDE_NOTES; j++) {
            cJSON* ni = cJSON_GetArrayItem(mnotes, j);
            char t[460];
            int dup = 0, k;
            if (!ni || !cJSON_IsString(ni) || !ni->valuestring) continue;
            fr_trim_clip(ni->valuestring, t, sizeof(t), 400);
            if (!t[0]) continue;
            for (k = 0; k < cJSON_GetArraySize(notes); k++) {
                cJSON* e = cJSON_GetArrayItem(notes, k);
                if (e && e->valuestring && strcmp(e->valuestring, t) == 0) { dup = 1; break; }
            }
            if (dup) continue;
            cJSON_AddItemToArray(notes, cJSON_CreateString(t));
        }
    }
    cJSON_AddItemToObject(out, "notes", notes);
    cJSON_AddBoolToObject(out, "requires_human_review", 1);

    free(used);
    free(got);
    s = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    return s;
}

/* ================= 主入口 ================= */

char* XzFileRoute(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* jfiles = NULL;
    char case_id[160] = "";
    char case_no[160] = "";
    char policy[420] = "";
    char* user_prompt = NULL;
    char* model_out = NULL;
    char* result = NULL;
    char llm_err[512] = "";
    char msg[FR_MSG_CAP];
    FrFile files[FR_MAX_FILES];
    int in_total, kept = 0, i;

    if (err && err_cap > 0) err[0] = '\0';

    if (!req_json || fr_is_blank(req_json)) {
        return fr_fail("BAD_REQUEST", "请求体为空：请提供 JSON 请求体（至少包含 files 数组）", err, err_cap);
    }
    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return fr_fail("BAD_REQUEST", "请求体不是合法 JSON 对象", err, err_cap);
    }

    /* files 必填：空数组/缺失 -> NO_INPUT */
    jfiles = fr_obj_get(root, "files");
    if (!jfiles || !cJSON_IsArray(jfiles) || cJSON_GetArraySize(jfiles) == 0) {
        cJSON_Delete(root);
        return fr_fail("NO_INPUT", "未提供待归档文件（files 为空），无法给出分拣与命名建议", err, err_cap);
    }
    in_total = cJSON_GetArraySize(jfiles);

    /* 收集输入文件：最多取前 80 条；非对象条目跳过；name 缺失用“未命名文件”占位 */
    memset(files, 0, sizeof(files));
    for (i = 0; i < in_total && i < FR_MAX_FILES; i++) {
        cJSON* it = cJSON_GetArrayItem(jfiles, i);
        const char* nm;
        cJSON* idj;
        FrFile* f;
        if (!it || !cJSON_IsObject(it)) continue;
        f = &files[kept];
        f->root_idx = i;
        nm = fr_jstr(it, "name");
        if (nm && !fr_is_blank(nm)) fr_trim_clip(nm, f->name, sizeof(f->name), 380);
        else snprintf(f->name, sizeof(f->name), "%s", "未命名文件");
        idj = fr_obj_get(it, "id");
        f->explicit_id = 0;
        if (idj) {
            if (cJSON_IsString(idj) && idj->valuestring && !fr_is_blank(idj->valuestring)) {
                fr_trim_clip(idj->valuestring, f->id, sizeof(f->id), 72);
                f->explicit_id = f->id[0] ? 1 : 0;
            } else if (cJSON_IsNumber(idj)) {
                double d = idj->valuedouble;
                if (d == (double)(long long)d) snprintf(f->id, sizeof(f->id), "%lld", (long long)d);
                else snprintf(f->id, sizeof(f->id), "%.6g", d);
                f->explicit_id = f->id[0] ? 1 : 0;
            }
        }
        kept++;
    }
    if (kept == 0) {
        cJSON_Delete(root);
        return fr_fail("NO_INPUT", "files 中没有有效的文件对象，无法给出分拣与命名建议", err, err_cap);
    }
    /* 未显式提供 id 的文件：回填 1-based 序号字符串作为 id；
     * 若与任意显式 id 冲突则顺延到下一个未占用编号，避免模型按 id 回填时错误对齐 */
    for (i = 0; i < kept; i++) {
        int cand = i + 1;
        if (files[i].explicit_id) continue;
        for (;;) {
            char tryId[32];
            int j, clash = 0;
            snprintf(tryId, sizeof(tryId), "%d", cand);
            for (j = 0; j < kept; j++) {
                if (j == i) continue;
                if (files[j].id[0] && strcmp(files[j].id, tryId) == 0) { clash = 1; break; }
            }
            if (!clash) {
                snprintf(files[i].id, sizeof(files[i].id), "%s", tryId);
                break;
            }
            cand++;
        }
    }

    {
        const char* s = fr_jstr(root, "case_id");
        if (s && s[0]) fr_trim_clip(s, case_id, sizeof(case_id), 120);
        s = fr_jstr(root, "case_no");
        if (s && s[0]) fr_trim_clip(s, case_no, sizeof(case_no), 120);
        s = fr_jstr(root, "policy");
        if (s && s[0]) fr_trim_clip(s, policy, sizeof(policy), 400);
    }

    /* 1) 模型配置检查：未配置时透明失败，不降级为规则模板 */
    if (!AiHasDeepSeek()) {
        cJSON_Delete(root);
        return fr_fail("LLM_UNAVAILABLE",
                       "大模型未配置（未配置 DeepSeek API Key），无法给出文件分拣建议；请在设置中配置大模型后重试",
                       err, err_cap);
    }

    /* 2) 构造 user prompt：仅传精简后的输入 JSON（case_no?/policy?/files[]） */
    {
        cJSON* u = fr_build_llm_input(root, jfiles, files, kept, in_total, case_no, policy);
        cJSON_Delete(root);
        root = NULL;
        if (!u) {
            return fr_fail("LLM_ERROR", "构造大模型请求失败（内存不足）", err, err_cap);
        }
        user_prompt = cJSON_PrintUnformatted(u);
        cJSON_Delete(u);
        if (!user_prompt) {
            return fr_fail("LLM_ERROR", "构造大模型请求失败（内存不足）", err, err_cap);
        }
    }

    /* 3) 调用大模型（JSON 模式，role=chat，max_tokens=3000，按案件归属记录用量） */
    model_out = (char*)malloc(FR_MODEL_OUT_CAP);
    if (!model_out) {
        free(user_prompt);
        return fr_fail("LLM_ERROR", "内存不足", err, err_cap);
    }
    model_out[0] = '\0';
    if (!AiJsonSimpleRoleMax("chat", case_id, FR_SYSTEM, user_prompt, FR_MAX_TOKENS,
                             model_out, FR_MODEL_OUT_CAP, llm_err, (int)sizeof(llm_err))) {
        const char* em = llm_err[0] ? llm_err : "未知错误";
        int unavail = (!AiHasDeepSeek()) || strstr(em, "未配置") != NULL || strstr(em, "API Key") != NULL;
        if (unavail) {
            snprintf(msg, sizeof(msg), "大模型未配置：%s（请在设置中配置大模型/DeepSeek 后重试）", em);
        } else {
            snprintf(msg, sizeof(msg), "调用大模型失败：%s（请检查网络连接并在设置中配置大模型后重试）", em);
        }
        free(model_out);
        free(user_prompt);
        return fr_fail(unavail ? "LLM_UNAVAILABLE" : "LLM_ERROR", msg, err, err_cap);
    }
    free(user_prompt);
    user_prompt = NULL;

    /* 4) 解析模型返回：容错截取 JSON 对象并规范化 */
    {
        cJSON* model = fr_extract_json(model_out);
        char snip[200] = "";
        if (!model || !cJSON_IsObject(model)) {
            fr_snippet(model_out, snip, (int)sizeof(snip));
            if (model) cJSON_Delete(model);
            free(model_out);
            snprintf(msg, sizeof(msg),
                     "大模型返回内容不是合法 JSON 对象，无法解析（可能输出被截断或格式不符）；返回摘要：%s",
                     snip[0] ? snip : "（空）");
            return fr_fail("LLM_INVALID_JSON", msg, err, err_cap);
        }
        result = fr_normalize(model, files, kept, in_total, kept);
        if (!result) {
            fr_snippet(model_out, snip, (int)sizeof(snip));
            cJSON_Delete(model);
            free(model_out);
            snprintf(msg, sizeof(msg),
                     "大模型返回的 JSON 缺少 items 数组或结构不符合契约，无法给出分拣建议；返回摘要：%s",
                     snip[0] ? snip : "（空）");
            return fr_fail("LLM_INVALID_JSON", msg, err, err_cap);
        }
        cJSON_Delete(model);
        free(model_out);
    }
    return result;
}
