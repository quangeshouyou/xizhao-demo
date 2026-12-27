#define _CRT_SECURE_NO_WARNINGS
#include "vision_ai.h"
#include "db.h"
#include "ai.h"
#include "httpjson.h"
#include "cJSON.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* 视觉服务响应缓冲区大小：800 tokens 的文本 + JSON 包装，64KB 足够；
 * 同时也能容纳错误页以便截取前 300 字提示给调用方。 */
#define VISION_RESP_CAP (64 * 1024)

/* ---------- 通用小工具 ---------- */

static void SetErr(char* err, int ecap, const char* msg) {
    if (err && ecap > 0) snprintf(err, ecap, "%s", msg ? msg : "");
}

/* 安全拷贝：snprintf 自动截断并保证以 0 结尾 */
static void CopyStr(char* dst, int cap, const char* src) {
    if (!dst || cap <= 0) return;
    if (!src) { dst[0] = 0; return; }
    snprintf(dst, cap, "%s", src);
}

/* 大小写不敏感的后缀判断 */
static int EndsWithCI(const char* s, const char* suffix) {
    size_t n, m;
    if (!s || !suffix) return 0;
    n = strlen(s);
    m = strlen(suffix);
    if (n < m) return 0;
    return _stricmp(s + n - m, suffix) == 0;
}

/* 取响应前 300 字作为错误提示，换行制表符替换为空格 */
static void Snippet(const char* s, char* out, int cap) {
    int i, j = 0;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!s) return;
    for (i = 0; s[i] && j < cap - 1 && j < 300; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        out[j++] = (char)c;
    }
    out[j] = 0;
}

/* ---------- 提示词 ---------- */

static const char* PROMPT_SCENE =
    "你是刑侦现场图像分析助手。请仅依据图片中可见的内容进行描述，使用简体中文，"
    "不得臆测人物身份、动机或案件结论。请按以下要点组织：\n"
    "1. 现场或画面所处环境（室内外、场所类型、光线、天气等可见信息）；\n"
    "2. 可见人物的数量、位置与动作（只描述看得见的动作，不推断情绪或身份）；\n"
    "3. 可见物品及其大致位置、状态；\n"
    "4. 画面中可辨认的文字、标语、标识（逐字引用，看不清要注明）；\n"
    "5. 对侦查可能有帮助的可见线索（如痕迹、容器、工具、车辆特征等）。\n"
    "看不清或无法确认的内容必须明确写“无法确认”，不要编造。";

static const char* PROMPT_SUSPECT =
    "你是刑侦现场嫌疑人衣着与动作再现分析助手。仅依据图片中可见内容，使用简体中文，不得推断身份、姓名或犯罪动机。"
    "请只输出一个 JSON 对象（不要代码块、不要多余文字），字段如下："
    "{\"clothing\":[{\"item\":\"上装/下装/鞋帽/配饰\",\"color\":\"颜色\",\"detail\":\"款式或图案细节\"}],"
    "\"primary_color\":\"#RRGGBB 或常见色名\",\"secondary_color\":\"#RRGGBB 或常见色名\","
    "\"posture\":\"可见体态/站姿说明\",\"actions\":[\"可见或推断合理的动作要点\"],"
    "\"steps\":[\"供现场模拟人分步再现的动作指引\"],\"evidence_note\":\"对侦查有用的可见特征\"}。"
    "看不清的内容写“无法确认”，不要编造。";

static const char* PROMPT_OCR =
    "你是 OCR 文字提取助手。请仅提取图片中真实可见的文字，使用简体中文输出，要求：\n"
    "1. 逐字提取，尽量保留原有换行与先后顺序；\n"
    "2. 不要翻译、不要改写、不要补全看不清的内容；模糊或残缺的字用“□”或注明“（模糊）”；\n"
    "3. 不同区域或栏目的文字可用简短标签区分；\n"
    "4. 若图中没有任何可识别文字，必须明确输出“未识别到文字”。\n"
    "不要依据常识猜测缺失的文字。";

static const char* PROMPT_FACE =
    "你是人脸图像可见特征描述助手。请仅描述图片中可见的外貌特征，使用简体中文，"
    "包括但不限于：发型与发色、衣着样式与颜色、面部遮挡物（口罩、眼镜、帽子等）、"
    "姿态与朝向、可见佩戴物（饰品、背包等）以及其他明显可见的外部特征。\n"
    "严格禁止：推断或猜测人物身份、姓名、年龄定论、民族、职业、情绪定论、犯罪倾向"
    "或任何评价性结论；不得将描述用于身份认定。\n"
    "请在结果末尾明确注明：“以上仅为可见特征描述，不能用于身份认定。”";

static const char* PROMPT_DOCUMENT =
    "你是文书图像识别助手。请仅依据图片中可见的内容，使用简体中文识别并输出：\n"
    "1. 文书类型（能判断则给出，否则注明“无法确定”）；\n"
    "2. 文书编号或文号（逐字提取）；\n"
    "3. 出具机关或单位名称；\n"
    "4. 日期（逐字提取，保留原格式）；\n"
    "5. 关键字段与正文要点（如当事人、事项、金额、期限、签章等）；\n"
    "6. 缺项或看不清的部分（明确列出“缺失/看不清”的字段）。\n"
    "不要补充图片中不存在的内容，不要臆测文书真伪。";

/* 监控帧结构化理解：仅输出 JSON，供监控视频智能关联案件分析聚合使用 */
static const char* PROMPT_SURVEIL =
    "你是监控视频图像智能分析助手。仅依据单帧画面中真实可见的内容，使用简体中文分析，"
    "严禁推断人物身份、姓名、犯罪动机，看不清或无法确认的必须写“无法确认”，禁止编造。"
    "请只输出一个合法 JSON 对象（不要代码块、不要 markdown、不要任何多余文字），字段如下："
    "{\"scene_type\":\"场所类型（如街道/仓库/商铺/小区门口/室内等）\","
    "\"environment\":\"室内外、光线、天气等可见环境信息\","
    "\"time_cue\":\"画面中可辨认的时间戳文字或白天/夜晚等时间线索（无法确认则空字符串）\","
    "\"location_cue\":\"地点、门牌、招牌或机位线索（无法确认则空字符串）\","
    "\"person_count\":0,"
    "\"persons\":[{\"clothing\":[{\"item\":\"上装/下装/鞋帽/配饰\",\"color\":\"颜色\",\"detail\":\"款式图案\"}],"
    "\"features\":[\"发型/身高体态/口罩/眼镜/背包等可见外貌特征\"],\"actions\":[\"可见动作\"]}],"
    "\"vehicle_count\":0,"
    "\"vehicles\":[{\"type\":\"轿车/SUV/面包车/货车/电动车/自行车等\",\"color\":\"颜色\","
    "\"plate\":\"车牌号（仅当画面中文字清晰可读时逐字填写，否则空字符串）\",\"features\":[\"可见车辆特征\"]}],"
    "\"objects\":[\"可见物品及其位置/状态\"],"
    "\"anomalies\":[\"可疑行为、异常物品、异常事件（没有则空数组，不得臆测）\"],"
    "\"visible_text\":[\"画面中可辨认的文字/时间戳/招牌（逐字引用）\"],"
    "\"evidence_notes\":[\"对侦查可能有帮助的可见线索\"],"
    "\"confidence\":0.0}";

/* 监控多帧拼图：一张网格图内含 N 格（按从左到右、从上到下编号 1..N），一次请求返回每格结构化结果 */
static const char* PROMPT_SURVEIL_GRID =
    "你是监控视频图像智能分析助手。这张图是把同一段监控视频按时间顺序抽取的多个关键帧拼成的网格拼图，"
    "每格左上角有白色数字格号（按从左到右、从上到下的阅读顺序为 1、2、3…），格与格之间由细线分隔。"
    "请分别严格依据每一格中真实可见的内容分析，不要跨格推断或把一格的内容算到另一格；"
    "看不清或无法确认的必须写“无法确认”，严禁编造人物身份、车牌、时间。使用简体中文。"
    "请只输出一个合法 JSON 对象（不要代码块、不要 markdown、不要任何多余文字），结构如下："
    "{\"grid_summary\":\"整组画面的简要概述\","
    "\"frames\":[{\"cell\":1,\"scene_type\":\"场所类型\",\"environment\":\"室内外/光线/天气\","
    "\"time_cue\":\"画面中可辨认的时间戳文字或时间线索（没有则空字符串）\","
    "\"location_cue\":\"地点/门牌/招牌/机位线索（没有则空字符串）\","
    "\"person_count\":0,\"persons\":[{\"clothing\":[{\"item\":\"上装/下装/鞋帽/配饰\",\"color\":\"颜色\",\"detail\":\"款式图案\"}],"
    "\"features\":[\"可见外貌特征\"],\"actions\":[\"可见动作\"]}],"
    "\"vehicle_count\":0,\"vehicles\":[{\"type\":\"车辆类型\",\"color\":\"颜色\",\"plate\":\"车牌（仅清晰可读时逐字填写，否则空字符串）\",\"features\":[\"特征\"]}],"
    "\"objects\":[\"可见物品\"],\"anomalies\":[\"可疑/异常行为（没有则空数组，不得臆测）\"],"
    "\"visible_text\":[\"画面中可辨认的文字/时间戳（逐字引用）\"],"
    "\"evidence_notes\":[\"对侦查有帮助的可见线索\"],\"confidence\":0.0}]}。"
    "frames 数组必须恰好包含与图中格数相同数量的元素，cell 从 1 开始依次对应每格；格号缺失或画面不可辨时该格 confidence 写 0.1 并在 environment 中说明“无法确认”。";
static const char* PromptForMode(const char* mode) {
    if (mode && _stricmp(mode, "ocr") == 0) return PROMPT_OCR;
    if (mode && _stricmp(mode, "face") == 0) return PROMPT_FACE;
    if (mode && _stricmp(mode, "document") == 0) return PROMPT_DOCUMENT;
    if (mode && _stricmp(mode, "suspect") == 0) return PROMPT_SUSPECT;
    if (mode && _stricmp(mode, "surveil") == 0) return PROMPT_SURVEIL;
    if (mode && _stricmp(mode, "surveil_grid") == 0) return PROMPT_SURVEIL_GRID;
    /* scene 及未知模式默认按现场描述处理 */
    return PROMPT_SCENE;
}

/* 视口地址：完整 .../chat/completions 直接使用，否则按 base 自动补全 */
static void BuildChatUrl(const char* base, char* out, int cap) {
    size_t n;
    if (!out || cap <= 0) return;
    if (!base) base = "";
    n = strlen(base);
    if (EndsWithCI(base, "/chat/completions") || EndsWithCI(base, "chat/completions")) {
        snprintf(out, cap, "%s", base);
    } else if (n > 0 && base[n - 1] == '/') {
        snprintf(out, cap, "%schat/completions", base);
    } else {
        snprintf(out, cap, "%s/chat/completions", base);
    }
}

/* ---------- evidence_analysis 表 ---------- */

static void EnsureAnalysisTable(void) {
    DbRun("CREATE TABLE IF NOT EXISTS evidence_analysis("
          "id TEXT PRIMARY KEY, evidence_id TEXT, kind TEXT, result TEXT, created_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_evidence_analysis_ev ON evidence_analysis(evidence_id)", NULL, 0);
}

/* ---------- 视觉理解 ---------- */

int VisionAnalyze(const char* image_b64, const char* mime, const char* mode,
                  char* out, int cap, char* err, int ecap) {
    char base[1024];
    char key[1024];
    char model[128];
    char url[1200];
    char headers[1200];
    char respbuf[VISION_RESP_CAP];
    const char* prompt;
    cJSON* body = NULL;
    cJSON* messages = NULL;
    cJSON* msg = NULL;
    cJSON* content = NULL;
    cJSON* part = NULL;
    cJSON* image_url = NULL;
    char* data_url = NULL;
    char* payload = NULL;
    size_t data_url_len;
    int st;

    if (out && cap > 0) out[0] = 0;
    SetErr(err, ecap, "");

    if (!image_b64 || !image_b64[0]) {
        SetErr(err, ecap, "图片数据为空");
        return 0;
    }
    if (!mime || !mime[0]) mime = "image/jpeg";

    base[0] = 0;
    key[0] = 0;
    model[0] = 0;

    /* 配置校验：优先 vision_base + 可解密 vision_key；未单独配置或视觉密钥不可用
     *（如移植/换机后旧平台 DPAPI 密文无法解密）时回退复用 DeepSeek 配置（OpenAI 兼容多模态接口）。
     * 两者都不可用才诚实报未配置，绝不伪造。 */
    if (AiGetSetting("vision_base", base, sizeof(base)) && base[0] &&
        AiGetSecret("vision_key", key, sizeof(key)) && key[0]) {
        if (!AiGetSetting("vision_model", model, sizeof(model)) || !model[0]) {
            CopyStr(model, sizeof(model), "deepseek-flash");
        }
    } else {
        base[0] = 0; key[0] = 0; model[0] = 0;
        if (AiGetSetting("ds_base", base, sizeof(base)) && base[0] &&
            AiGetSecret("ds_key", key, sizeof(key)) && key[0]) {
            if (!AiGetSetting("ds_model", model, sizeof(model)) || !model[0]) {
                CopyStr(model, sizeof(model), "deepseek-flash");
            }
        } else {
            SetErr(err, ecap, "未配置视觉服务（vision_base/vision_key）");
            return 0;
        }
    }

    prompt = PromptForMode(mode);

    /* 构造 OpenAI 兼容的多模态请求体 */
    body = cJSON_CreateObject();
    if (!body) {
        SetErr(err, ecap, "内存不足");
        return 0;
    }
    cJSON_AddStringToObject(body, "model", model);

    messages = cJSON_CreateArray();
    msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "role", "user");
    content = cJSON_CreateArray();

    /* 文本部分 */
    part = cJSON_CreateObject();
    cJSON_AddStringToObject(part, "type", "text");
    cJSON_AddStringToObject(part, "text", prompt);
    cJSON_AddItemToArray(content, part);

    /* 图片部分：dataURL（base64 本身无特殊字符，无需再转义） */
    data_url_len = strlen("data:") + strlen(mime) + strlen(";base64,") + strlen(image_b64) + 1;
    data_url = (char*)malloc(data_url_len);
    if (!data_url) {
        cJSON_Delete(body);
        SetErr(err, ecap, "内存不足");
        return 0;
    }
    snprintf(data_url, data_url_len, "data:%s;base64,%s", mime, image_b64);

    part = cJSON_CreateObject();
    cJSON_AddStringToObject(part, "type", "image_url");
    image_url = cJSON_CreateObject();
    cJSON_AddStringToObject(image_url, "url", data_url);
    cJSON_AddItemToObject(part, "image_url", image_url);
    cJSON_AddItemToArray(content, part);
    free(data_url);
    data_url = NULL;

    cJSON_AddItemToObject(msg, "content", content);
    content = NULL;
    cJSON_AddItemToArray(messages, msg);
    msg = NULL;
    cJSON_AddItemToObject(body, "messages", messages);
    messages = NULL;
    /* 监控帧结构化 JSON（surveil）字段较多，放宽到 3200 tokens，避免输出被截断导致 JSON 不完整 */
    cJSON_AddNumberToObject(body, "max_tokens",
        (mode && _stricmp(mode, "surveil_grid") == 0) ? 8000 :
        ((mode && _stricmp(mode, "surveil") == 0) ? 3200 : 1200));
    cJSON_AddNumberToObject(body, "temperature", 0.2);

    payload = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    body = NULL;
    if (!payload) {
        SetErr(err, ecap, "请求构造失败");
        return 0;
    }

    BuildChatUrl(base, url, sizeof(url));
    snprintf(headers, sizeof(headers),
             "Content-Type: application/json\r\nAuthorization: Bearer %s\r\n", key);

    respbuf[0] = 0;
    st = HttpJsonPost(url, headers, payload, respbuf, sizeof(respbuf), err, ecap);
    free(payload);
    payload = NULL;

    if (st != 200) {
        char snip[301];
        Snippet(respbuf, snip, sizeof(snip));
        if (st < 0) {
            /* 传输层失败：保留 HttpJsonPost 给出的原因 */
            if (err && ecap > 0 && !err[0]) SetErr(err, ecap, "视觉服务请求失败");
            return 0;
        }
        if (err && ecap > 0) {
            snprintf(err, ecap, "视觉服务返回 HTTP %d：%s", st, snip);
        }
        return 0;
    }

    {
        cJSON* root = cJSON_Parse(respbuf);
        cJSON* choices;
        cJSON* c0;
        cJSON* message;
        cJSON* answer;
        if (!root) {
            SetErr(err, ecap, "视觉服务响应解析失败");
            return 0;
        }
        choices = cJSON_GetObjectItem(root, "choices");
        c0 = choices ? cJSON_GetArrayItem(choices, 0) : NULL;
        message = c0 ? cJSON_GetObjectItem(c0, "message") : NULL;
        answer = message ? cJSON_GetObjectItem(message, "content") : NULL;
        if (answer && cJSON_IsString(answer) && answer->valuestring && answer->valuestring[0]) {
            CopyStr(out, cap, answer->valuestring);
            cJSON_Delete(root);
            return 1;
        }
        {
            cJSON* rc = message ? cJSON_GetObjectItem(message, "reasoning_content") : NULL;
            if (rc && cJSON_IsString(rc) && rc->valuestring && rc->valuestring[0]) {
                CopyStr(out, cap, rc->valuestring);
                cJSON_Delete(root);
                return 1;
            }
        }
        cJSON_Delete(root);
        SetErr(err, ecap, "视觉服务无有效回复");
        return 0;
    }
}

/* ---------- 分析结果入库 ---------- */

int VisionStoreAnalysis(const char* evidence_id, const char* kind, const char* result,
                        char* err, int ecap) {
    char id[64];
    char at[32];
    const char* ps[5];

    SetErr(err, ecap, "");
    if (!evidence_id || !evidence_id[0]) {
        SetErr(err, ecap, "证据 ID 为空");
        return 0;
    }

    EnsureAnalysisTable();

    NewId("vsa", id, sizeof(id));
    NowStr(at, sizeof(at));
    ps[0] = id;
    ps[1] = evidence_id;
    ps[2] = kind ? kind : "";
    ps[3] = result ? result : "";
    ps[4] = at;

    if (!DbRun("INSERT INTO evidence_analysis(id,evidence_id,kind,result,created_at) VALUES(?,?,?,?,?)", ps, 5)) {
        SetErr(err, ecap, "写入分析结果失败");
        return 0;
    }

    Audit("admin", "VISION_ANALYSIS", "evidence", evidence_id, kind ? kind : "");
    return 1;
}

char* VisionAnalysesJson(const char* evidence_id) {
    cJSON* arr = cJSON_CreateArray();
    char* out;

    if (!arr) return _strdup("[]");

    EnsureAnalysisTable();

    if (evidence_id && evidence_id[0]) {
        sqlite3_stmt* st = NULL;
        const char* ps[1];
        ps[0] = evidence_id;
        DbLock();
        if (S.prepare_v2(g_db,
                "SELECT id,kind,result,created_at FROM evidence_analysis "
                "WHERE evidence_id=? ORDER BY created_at ASC, rowid ASC",
                -1, &st, NULL) == SQLITE_OK) {
            while (st && S.step(st) == SQLITE_ROW) {
                const char* v_id = (const char*)S.column_text(st, 0);
                const char* v_kind = (const char*)S.column_text(st, 1);
                const char* v_result = (const char*)S.column_text(st, 2);
                const char* v_at = (const char*)S.column_text(st, 3);
                cJSON* o = cJSON_CreateObject();
                if (!o) break;
                cJSON_AddStringToObject(o, "id", v_id ? v_id : "");
                cJSON_AddStringToObject(o, "kind", v_kind ? v_kind : "");
                cJSON_AddStringToObject(o, "result", v_result ? v_result : "");
                cJSON_AddStringToObject(o, "created_at", v_at ? v_at : "");
                cJSON_AddItemToArray(arr, o);
            }
            S.finalize(st);
        }
        DbUnlock();
    }

    out = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    if (!out) return _strdup("[]");
    return out;
}

/* ---------- 人脸服务客户端 ---------- */

int FaceServiceCall(const char* payload_json, char* out, int cap, char* err, int ecap) {
    char base[1024];
    char key[1024];
    char headers[1200];
    char respbuf[VISION_RESP_CAP];
    int st;

    if (out && cap > 0) out[0] = 0;
    SetErr(err, ecap, "");

    if (!payload_json || !payload_json[0]) {
        SetErr(err, ecap, "请求载荷为空");
        return 0;
    }

    base[0] = 0;
    key[0] = 0;
    if (!AiGetSetting("face_base", base, sizeof(base)) || !base[0] ||
        !AiGetSecret("face_key", key, sizeof(key)) || !key[0]) {
        /* 未单独配置人脸服务：回退到统一多模态视觉（VisionAnalyze 会自动复用 DeepSeek 配置） */
        cJSON* pr = cJSON_Parse(payload_json);
        const char* img = pr ? (cJSON_GetObjectItem(pr, "image") && cJSON_IsString(cJSON_GetObjectItem(pr, "image")) ? cJSON_GetObjectItem(pr, "image")->valuestring : "") : "";
        const char* mim = pr ? (cJSON_GetObjectItem(pr, "mime") && cJSON_IsString(cJSON_GetObjectItem(pr, "mime")) ? cJSON_GetObjectItem(pr, "mime")->valuestring : "") : "";
        if (img && img[0]) {
            int okv = VisionAnalyze(img, mim && mim[0] ? mim : "image/jpeg", "face", out, cap, err, ecap);
            if (pr) cJSON_Delete(pr);
            return okv;
        }
        if (pr) cJSON_Delete(pr);
        SetErr(err, ecap, "未配置人脸服务（face_base/face_key）");
        return 0;
    }

    snprintf(headers, sizeof(headers),
             "Content-Type: application/json\r\nAuthorization: Bearer %s\r\n", key);

    /* face_base 由调用方配置成完整端点（如 .../analyze 或 .../compare），原样 POST */
    respbuf[0] = 0;
    st = HttpJsonPost(base, headers, payload_json, respbuf, sizeof(respbuf), err, ecap);

    if (st != 200) {
        char snip[301];
        Snippet(respbuf, snip, sizeof(snip));
        if (st < 0) {
            if (err && ecap > 0 && !err[0]) SetErr(err, ecap, "人脸服务请求失败");
            return 0;
        }
        if (err && ecap > 0) {
            snprintf(err, ecap, "人脸服务返回 HTTP %d：%s", st, snip);
        }
        return 0;
    }

    /* 解析校验：响应必须是合法 JSON，原样交给调用方；不生成任何本地分数 */
    {
        cJSON* root = cJSON_Parse(respbuf);
        if (!root) {
            SetErr(err, ecap, "人脸服务响应解析失败");
            return 0;
        }
        cJSON_Delete(root);
    }

    CopyStr(out, cap, respbuf);
    return 1;
}
