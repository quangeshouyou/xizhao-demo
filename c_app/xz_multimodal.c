/* xz_multimodal.c - 犀照「多模态语义融合中心」核心实现（C99 + cJSON + ai.h）
 *
 * 设计目标（真实，不编造）：
 *  1) 程序只做确定性结构整理：解析各模态输入事件，按 t 排序生成 timeline，
 *     汇总 modalities_present，生成规范化输入 JSON（原文字段 + 基础事件列表）；
 *  2) 语义理解全部交给大模型：通过 AiJsonSimpleRole("chat", case_id, system, user, ...)
 *     输出 meanings / conflicts / keywords / entities / notes / accessible / summary；
 *     本文件不含任何规则词典、关键词极性、模板应答或规则冲突判定；
 *  3) 校验并补全模型输出的缺省字段后，与程序侧确定的 timeline / modalities_present 合并；
 *  4) 失败透明：模型未配置 / 调用失败 / 返回非法 JSON 时返回 ok:false + code + 中文 message，
 *     绝不用规则生成语义假装成功；
 *  5) requires_human_review 恒为 true；结果仅作辅助。
 */
#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "cJSON.h"
#include "ai.h"
#include "xz_multimodal.h"

#define MM_MAX_EVENTS 256
#define MM_LLM_OUT_CAP 65536

typedef struct {
    double t;
    int has_t;
    int seq;
    char modality[12];   /* text / speech / gesture / sign / lip / face */
    char event[40];
    char value[480];
    double conf;
    char region[64];     /* 仅 face 使用 */
    double strength;     /* 仅 face 使用 */
    int has_strength;
} MmEv;

typedef struct {
    MmEv ev[MM_MAX_EVENTS];
    int n;
    char text[1024];
    int has_text;
    char speech[1024];
    int has_speech;
    double speech_energy;
    int has_energy;
    double speech_t0;
    int has_speech_t0;
    double speech_t1;
    int has_speech_t1;
    double speech_conf;
    int has_speech_conf;
    int audio_silence;
    char nlu_intent[96];
    char case_id[96];
} MmCtx;

/* ================= 基础字符串工具 ================= */

static void mm_copy(char* dst, size_t cap, const char* src) {
    size_t len;
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = 0; return; }
    len = strlen(src);
    if (len >= cap) {
        len = cap - 1;
        /* 防止截断在 UTF-8 多字节字符中间 */
        while (len > 0 && (((unsigned char)src[len]) & 0xC0) == 0x80) len--;
    }
    memcpy(dst, src, len);
    dst[len] = 0;
}

static void mm_trim_copy(char* dst, size_t cap, const char* src) {
    const char* s;
    const char* e;
    size_t len;
    if (!dst || cap == 0) return;
    dst[0] = 0;
    if (!src) return;
    s = src;
    while (*s && ((unsigned char)*s <= ' ')) s++;
    e = s + strlen(s);
    while (e > s && ((unsigned char)e[-1] <= ' ')) e--;
    len = (size_t)(e - s);
    if (len >= cap) {
        len = cap - 1;
        while (len > 0 && (((unsigned char)s[len]) & 0xC0) == 0x80) len--;
    }
    memcpy(dst, s, len);
    dst[len] = 0;
}

static double mm_round2(double v) {
    if (v < 0) return 0;
    if (v > 1) v = 1;
    return floor(v * 100.0 + 0.5) / 100.0;
}

static const char* mm_jstr(cJSON* obj, const char* key) {
    cJSON* it;
    if (!obj) return NULL;
    it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (it && cJSON_IsString(it) && it->valuestring) return it->valuestring;
    return NULL;
}

static int mm_jnum(cJSON* obj, const char* key, double* out) {
    cJSON* it;
    if (!obj || !out) return 0;
    it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (it && cJSON_IsNumber(it)) { *out = it->valuedouble; return 1; }
    return 0;
}

static int mm_jbool(cJSON* obj, const char* key) {
    cJSON* it;
    if (!obj) return 0;
    it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (it && cJSON_IsBool(it)) return cJSON_IsTrue(it) ? 1 : 0;
    return 0;
}

static void mm_add_unique(cJSON* arr, const char* s) {
    cJSON* it;
    if (!arr || !s || !*s) return;
    for (it = arr->child; it; it = it->next) {
        if (cJSON_IsString(it) && it->valuestring && strcmp(it->valuestring, s) == 0) return;
    }
    cJSON_AddItemToArray(arr, cJSON_CreateString(s));
}

/* ================= 事件解析（确定性结构，不做语义） ================= */

static MmEv* mm_new_event(MmCtx* c, const char* modality, const char* event_name,
                          const char* value, double conf, double t, int has_t) {
    MmEv* e;
    if (!c || c->n >= MM_MAX_EVENTS) return NULL;
    e = &c->ev[c->n];
    memset(e, 0, sizeof(*e));
    mm_copy(e->modality, sizeof(e->modality), modality);
    mm_copy(e->event, sizeof(e->event), event_name);
    mm_copy(e->value, sizeof(e->value), value ? value : "");
    e->conf = mm_round2(conf);
    e->t = t;
    e->has_t = has_t;
    e->seq = c->n;
    c->n++;
    return e;
}

static int mm_ev_cmp(const void* a, const void* b) {
    const MmEv* x = (const MmEv*)a;
    const MmEv* y = (const MmEv*)b;
    if (x->t < y->t) return -1;
    if (x->t > y->t) return 1;
    if (x->seq < y->seq) return -1;
    if (x->seq > y->seq) return 1;
    return 0;
}

/* 解析单个模态数组（signs / lip / gestures）：仅转为基础事件 */
static void mm_parse_word_array(MmCtx* c, cJSON* arr, const char* modality,
                                const char* event_name, const char* word_keys[], double def_conf) {
    cJSON* it;
    if (!arr || !cJSON_IsArray(arr)) return;
    cJSON_ArrayForEach(it, arr) {
        const char* w = NULL;
        double conf = def_conf, t = 0;
        int has_t = 0, k;
        char tmp[128];
        if (cJSON_IsString(it) && it->valuestring) {
            w = it->valuestring;
        } else if (cJSON_IsObject(it)) {
            for (k = 0; word_keys[k]; k++) {
                const char* v = mm_jstr(it, word_keys[k]);
                if (v && *v) { w = v; break; }
            }
            if (!mm_jnum(it, "confidence", &conf)) conf = def_conf;
            if (mm_jnum(it, "t0", &t)) has_t = 1;
            else if (mm_jnum(it, "t1", &t)) has_t = 1;
            else if (mm_jnum(it, "t", &t)) has_t = 1;
        }
        if (!w) continue;
        mm_trim_copy(tmp, sizeof(tmp), w);
        if (!tmp[0]) continue;
        mm_new_event(c, modality, event_name, tmp, conf, has_t ? t : 0.0, has_t);
    }
}

static void mm_parse_request(MmCtx* c, cJSON* root) {
    cJSON* speech;
    cJSON* arr;
    cJSON* nlu;
    const char* s;
    char tmp[1024];

    /* 文本 */
    s = mm_jstr(root, "text");
    if (s) {
        mm_trim_copy(tmp, sizeof(tmp), s);
        if (tmp[0]) {
            mm_copy(c->text, sizeof(c->text), tmp);
            c->has_text = 1;
            mm_new_event(c, "text", "text", c->text, 0.9, 0.0, 0);
        }
    }

    /* 语音 */
    speech = cJSON_GetObjectItemCaseSensitive(root, "speech");
    if (speech && cJSON_IsObject(speech)) {
        double v;
        if (mm_jnum(speech, "energy", &v)) { c->speech_energy = v; c->has_energy = 1; }
        if (mm_jnum(speech, "t0", &v)) { c->speech_t0 = v; c->has_speech_t0 = 1; }
        if (mm_jnum(speech, "t1", &v)) { c->speech_t1 = v; c->has_speech_t1 = 1; }
        c->speech_conf = 0.8;
        if (mm_jnum(speech, "confidence", &v)) { c->speech_conf = v; c->has_speech_conf = 1; }
        s = mm_jstr(speech, "transcript");
        if (!s) s = mm_jstr(speech, "text");
        if (s) {
            mm_trim_copy(tmp, sizeof(tmp), s);
            if (tmp[0]) {
                mm_copy(c->speech, sizeof(c->speech), tmp);
                c->has_speech = 1;
                mm_new_event(c, "speech", "transcript", c->speech, c->speech_conf,
                             c->has_speech_t0 ? c->speech_t0 : 0.0, c->has_speech_t0);
            }
        }
    }

    /* 手势 */
    arr = cJSON_GetObjectItemCaseSensitive(root, "gestures");
    if (arr && cJSON_IsArray(arr)) {
        static const char* keys[] = { "label", "name", "gesture", "word", NULL };
        cJSON* it;
        cJSON_ArrayForEach(it, arr) {
            const char* lab = NULL;
            double conf = 0.8, t = 0;
            int has_t = 0, k;
            if (cJSON_IsString(it) && it->valuestring) lab = it->valuestring;
            else if (cJSON_IsObject(it)) {
                for (k = 0; keys[k]; k++) {
                    const char* v = mm_jstr(it, keys[k]);
                    if (v && *v) { lab = v; break; }
                }
                if (!mm_jnum(it, "confidence", &conf)) conf = 0.8;
                if (mm_jnum(it, "t", &t)) has_t = 1;
                else if (mm_jnum(it, "t0", &t)) has_t = 1;
            }
            if (lab) {
                mm_trim_copy(tmp, sizeof(tmp), lab);
                if (tmp[0]) mm_new_event(c, "gesture", "gesture", tmp, conf, has_t ? t : 0.0, has_t);
            }
        }
    }

    /* 手语 */
    arr = cJSON_GetObjectItemCaseSensitive(root, "signs");
    {
        static const char* keys[] = { "word", "label", "text", "sign", NULL };
        mm_parse_word_array(c, arr, "sign", "word", keys, 0.8);
    }

    /* 唇语 */
    arr = cJSON_GetObjectItemCaseSensitive(root, "lip");
    {
        static const char* keys[] = { "word", "label", "text", NULL };
        mm_parse_word_array(c, arr, "lip", "word", keys, 0.6);
    }

    /* 微表情线索：仅作为并列观察事件 */
    arr = cJSON_GetObjectItemCaseSensitive(root, "faceEvents");
    if (arr && cJSON_IsArray(arr)) {
        cJSON* it;
        cJSON_ArrayForEach(it, arr) {
            const char* type = NULL;
            const char* region = NULL;
            char region_tmp[64];
            double strength = 0, conf = 0.5, t = 0;
            int has_t = 0, has_strength = 0;
            MmEv* e;
            if (!cJSON_IsObject(it)) continue;
            type = mm_jstr(it, "type");
            region = mm_jstr(it, "region");
            mm_trim_copy(region_tmp, sizeof(region_tmp), region ? region : "");
            if (mm_jnum(it, "strength", &strength)) has_strength = 1;
            if (!mm_jnum(it, "confidence", &conf)) conf = 0.5;
            if (mm_jnum(it, "t", &t)) has_t = 1;
            e = mm_new_event(c, "face", (type && *type) ? type : "micro_expression_candidate",
                             region_tmp[0] ? region_tmp : ((type && *type) ? type : "face"),
                             conf, has_t ? t : 0.0, has_t);
            if (e) {
                mm_copy(e->region, sizeof(e->region), region_tmp);
                e->strength = strength;
                e->has_strength = has_strength;
            }
        }
    }

    /* 静音标记 */
    c->audio_silence = mm_jbool(root, "audioSilence");

    /* 上游 NLU 意图（可选，仅作原文附带信息） */
    nlu = cJSON_GetObjectItemCaseSensitive(root, "nlu");
    if (nlu && cJSON_IsObject(nlu)) {
        cJSON* intent = cJSON_GetObjectItemCaseSensitive(nlu, "intent");
        if (intent && cJSON_IsObject(intent)) {
            const char* id = mm_jstr(intent, "id");
            if (id) mm_trim_copy(c->nlu_intent, sizeof(c->nlu_intent), id);
        } else if (intent && cJSON_IsString(intent) && intent->valuestring) {
            mm_trim_copy(c->nlu_intent, sizeof(c->nlu_intent), intent->valuestring);
        }
    }

    /* 案件 id（用于角色模型路由与用量统计） */
    s = mm_jstr(root, "case_id");
    if (s) mm_trim_copy(c->case_id, sizeof(c->case_id), s);
}

static int mm_has_input(const MmCtx* c) {
    return c->n > 0 || c->has_text || c->has_speech;
}

/* 构建程序侧确定的 timeline 与 modalities_present */
static cJSON* mm_build_present(const MmCtx* c) {
    static const char* order[] = { "text", "speech", "gesture", "sign", "lip", "face", NULL };
    cJSON* present = cJSON_CreateArray();
    int k, i;
    for (k = 0; order[k]; k++) {
        for (i = 0; i < c->n; i++) {
            if (strcmp(c->ev[i].modality, order[k]) == 0) {
                cJSON_AddItemToArray(present, cJSON_CreateString(order[k]));
                break;
            }
        }
    }
    return present;
}

static cJSON* mm_build_timeline(const MmCtx* c) {
    cJSON* timeline = cJSON_CreateArray();
    int i;
    for (i = 0; i < c->n; i++) {
        cJSON* eo = cJSON_CreateObject();
        cJSON_AddNumberToObject(eo, "t", c->ev[i].t);
        cJSON_AddStringToObject(eo, "modality", c->ev[i].modality);
        cJSON_AddStringToObject(eo, "event", c->ev[i].event);
        cJSON_AddStringToObject(eo, "value", c->ev[i].value);
        cJSON_AddNumberToObject(eo, "confidence", c->ev[i].conf);
        if (strcmp(c->ev[i].modality, "face") == 0) {
            if (c->ev[i].region[0]) cJSON_AddStringToObject(eo, "region", c->ev[i].region);
            if (c->ev[i].has_strength) cJSON_AddNumberToObject(eo, "strength", mm_round2(c->ev[i].strength));
        }
        cJSON_AddItemToArray(timeline, eo);
    }
    return timeline;
}

/* 规范化输入对象（交给大模型的 user 内容）：原文字段 + 程序整理的基础事件列表 */
static cJSON* mm_build_llm_input(const MmCtx* c, cJSON* present, cJSON* timeline) {
    cJSON* in = cJSON_CreateObject();
    cJSON* sp;
    if (c->case_id[0]) cJSON_AddStringToObject(in, "case_id", c->case_id);
    if (c->has_text) cJSON_AddStringToObject(in, "text", c->text);
    if (c->has_speech || c->has_energy || c->has_speech_t0 || c->has_speech_t1 || c->has_speech_conf) {
        sp = cJSON_CreateObject();
        if (c->has_speech) cJSON_AddStringToObject(sp, "transcript", c->speech);
        if (c->has_energy) cJSON_AddNumberToObject(sp, "energy", c->speech_energy);
        if (c->has_speech_t0) cJSON_AddNumberToObject(sp, "t0", c->speech_t0);
        if (c->has_speech_t1) cJSON_AddNumberToObject(sp, "t1", c->speech_t1);
        if (c->has_speech_conf) cJSON_AddNumberToObject(sp, "confidence", mm_round2(c->speech_conf));
        cJSON_AddItemToObject(in, "speech", sp);
    }
    cJSON_AddBoolToObject(in, "audioSilence", c->audio_silence ? 1 : 0);
    if (c->nlu_intent[0]) cJSON_AddStringToObject(in, "nlu_intent", c->nlu_intent);
    cJSON_AddItemToObject(in, "modalities_present", cJSON_Duplicate(present, 1));
    cJSON_AddItemToObject(in, "timeline", cJSON_Duplicate(timeline, 1));
    return in;
}

/* ================= 系统提示词 ================= */

static const char* MM_LLM_SYSTEM =
    "你是「犀照」刑侦全流程智能体的多模态语义理解层，服务案件询问、笔录整理与无障碍沟通场景。"
    "程序只负责确定性的时间对齐与事件整理；所有语义理解由你完成：识别陈述、指令、紧急求助、无障碍表达与辅助线索，发现跨模态矛盾，抽取关键词与实体，生成无障碍应答建议与中文摘要。\n"
    "输入是一个 JSON 对象，包含原文字段（text、speech、audioSilence 等）以及程序按时间排序的 timeline 基础事件列表（modality 为 text/speech/gesture/sign/lip/face，含 t、event、value、confidence 等）。\n"
    "只输出一个 JSON 对象，不要输出任何解释文字、前后缀或 Markdown 代码块标记。JSON 结构必须为：\n"
    "{\"meanings\":[{\"kind\":\"utterance|command|emergency|assistive|note\",\"text\":\"...\",\"confidence\":0.0,\"evidence\":[\"...\"]}],"
    "\"conflicts\":[{\"type\":\"...\",\"a\":\"...\",\"b\":\"...\",\"explanation\":\"...\",\"severity\":\"low|medium|high\"}],"
    "\"keywords\":[\"...\"],"
    "\"entities\":{\"person\":[],\"place\":[],\"time\":[],\"quantity\":[]},"
    "\"notes\":[\"...\"],"
    "\"accessible\":{\"reply_text\":\"...\",\"tts_text\":\"...\",\"large_text\":\"...\"},"
    "\"summary\":\"...\"}\n"
    "要求：\n"
    "1. 上述字段必须齐全，没有内容时使用空数组或空字符串；不要增加多余字段。\n"
    "2. meanings 的 kind 只能取 utterance（陈述）、command（指令）、emergency（紧急求助）、assistive（手语/唇语等无障碍表达）、note（辅助线索/观察）；evidence 必须引用输入中真实存在的事件，格式如 \"speech:没有\"、\"lip:是\"、\"sign:帮助\"、\"gesture:swipe_left\"、\"face:mouth\"、\"text:...\"。\n"
    "3. conflicts 用于记录信息之间的矛盾或不一致（包括跨模态之间、语音与文本之间、静音/低能量与语音转写之间等），a 与 b 必须保留双方原文，explanation 说明原因，severity 取 low/medium/high；没有矛盾时为空数组。\n"
    "4. 表情、微表情、手势线索只能作为客观观察线索（可写入 note 或 notes），不得据此推断“说谎”“紧张”“情绪”或真伪等结论。\n"
    "5. 涉及紧急求助时，accessible.reply_text 必须提示将由人工核实、说明不会自动报警，并建议必要时拨打 110/120；不得声称已自动报警或已通知警方。\n"
    "6. accessible 的 reply_text/tts_text/large_text 是面向当事人或沟通对象的简短、尊重、无障碍友好的应答建议，三者可以相同；不确定时措辞留有余地并请对方确认。\n"
    "7. keywords 与 entities（person/place/time/quantity）只能来自输入中真实出现的内容，没有则保持空数组。\n"
    "8. notes 为给办案人员的客观观察备注，每条可注明模态来源（如 speech/sign/lip/gesture/face）。\n"
    "9. summary 用中文概括参与的模态、事件数、主要语义与冲突，并注明结果仅作辅助、需人工复核。\n"
    "10. 不得编造事件中不存在的信息；无法判断时保守返回空数组或较低置信度。\n"
    "11. 置信度 confidence 为 0 到 1 之间的数值。\n"
    "12. 输出务必精简以控制长度：meanings 最多 4 条（每条 text 不超过 30 字），conflicts 最多 3 条（explanation 不超过 40 字），notes 最多 3 条（每条不超过 30 字），summary 不超过 60 字，accessible 的 tts_text 与 large_text 可直接填与 reply_text 相同的简短文本，keywords/entities 去重；JSON 必须完整闭合，不要展开解释。";

/* ================= 模型输出解析与校验 ================= */

/* 从模型文本中提取 JSON：剥离 ```json 代码块或前后缀文字，容错 */
static cJSON* mm_extract_json(const char* raw) {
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
    end = NULL;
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
    buf[len] = 0;
    root = cJSON_Parse(buf);
    free(buf);
    return root;
}

static cJSON* mm_norm_str_array(cJSON* src) {
    cJSON* arr = cJSON_CreateArray();
    cJSON* it;
    if (src && cJSON_IsArray(src)) {
        cJSON_ArrayForEach(it, src) {
            if (cJSON_IsString(it) && it->valuestring && it->valuestring[0]) mm_add_unique(arr, it->valuestring);
        }
    }
    return arr;
}

static const char* mm_valid_kind(const char* k) {
    if (!k) return NULL;
    if (strcmp(k, "utterance") == 0 || strcmp(k, "command") == 0 ||
        strcmp(k, "emergency") == 0 || strcmp(k, "assistive") == 0 ||
        strcmp(k, "note") == 0) return k;
    return NULL;
}

static const char* mm_valid_sev(const char* s) {
    if (!s) return NULL;
    if (strcmp(s, "low") == 0 || strcmp(s, "medium") == 0 || strcmp(s, "high") == 0) return s;
    return NULL;
}

static cJSON* mm_norm_meanings(cJSON* src) {
    cJSON* arr = cJSON_CreateArray();
    cJSON* it;
    if (!src || !cJSON_IsArray(src)) return arr;
    cJSON_ArrayForEach(it, src) {
        const char* kind;
        const char* text;
        double conf = 0.5;
        cJSON* o;
        if (!cJSON_IsObject(it)) continue;
        kind = mm_valid_kind(mm_jstr(it, "kind"));
        if (!kind) kind = "note";
        text = mm_jstr(it, "text");
        if (!text || !text[0]) continue;
        if (!mm_jnum(it, "confidence", &conf)) conf = 0.5;
        o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "kind", kind);
        cJSON_AddStringToObject(o, "text", text);
        cJSON_AddNumberToObject(o, "confidence", mm_round2(conf));
        cJSON_AddItemToObject(o, "evidence", mm_norm_str_array(cJSON_GetObjectItemCaseSensitive(it, "evidence")));
        cJSON_AddItemToArray(arr, o);
    }
    return arr;
}

static cJSON* mm_norm_conflicts(cJSON* src) {
    cJSON* arr = cJSON_CreateArray();
    cJSON* it;
    if (!src || !cJSON_IsArray(src)) return arr;
    cJSON_ArrayForEach(it, src) {
        const char* type;
        const char* a;
        const char* b;
        const char* ex;
        const char* sev;
        cJSON* o;
        if (!cJSON_IsObject(it)) continue;
        type = mm_jstr(it, "type");
        a = mm_jstr(it, "a");
        b = mm_jstr(it, "b");
        ex = mm_jstr(it, "explanation");
        sev = mm_valid_sev(mm_jstr(it, "severity"));
        if (!type || !*type) type = "other";
        if (!a) a = "";
        if (!b) b = "";
        if (!ex) ex = "";
        if (!sev) sev = "medium";
        o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "type", type);
        cJSON_AddStringToObject(o, "a", a);
        cJSON_AddStringToObject(o, "b", b);
        cJSON_AddStringToObject(o, "explanation", ex);
        cJSON_AddStringToObject(o, "severity", sev);
        cJSON_AddItemToArray(arr, o);
    }
    return arr;
}

static cJSON* mm_norm_entities(cJSON* src) {
    cJSON* ent = cJSON_CreateObject();
    cJSON_AddItemToObject(ent, "person", mm_norm_str_array(src ? cJSON_GetObjectItemCaseSensitive(src, "person") : NULL));
    cJSON_AddItemToObject(ent, "place", mm_norm_str_array(src ? cJSON_GetObjectItemCaseSensitive(src, "place") : NULL));
    cJSON_AddItemToObject(ent, "time", mm_norm_str_array(src ? cJSON_GetObjectItemCaseSensitive(src, "time") : NULL));
    cJSON_AddItemToObject(ent, "quantity", mm_norm_str_array(src ? cJSON_GetObjectItemCaseSensitive(src, "quantity") : NULL));
    return ent;
}

static cJSON* mm_norm_accessible(cJSON* src, const char* summary) {
    cJSON* acc = cJSON_CreateObject();
    const char* reply = NULL;
    const char* tts = NULL;
    const char* large = NULL;
    if (src && cJSON_IsObject(src)) {
        reply = mm_jstr(src, "reply_text");
        tts = mm_jstr(src, "tts_text");
        large = mm_jstr(src, "large_text");
    }
    if (!reply || !reply[0]) reply = (tts && tts[0]) ? tts : ((large && large[0]) ? large : NULL);
    if (!tts || !tts[0]) tts = reply;
    if (!large || !large[0]) large = reply;
    if (!reply || !reply[0]) {
        reply = (summary && summary[0]) ? summary : "暂无可用的应答建议，请人工确认。";
        tts = reply;
        large = reply;
    }
    cJSON_AddStringToObject(acc, "reply_text", reply);
    cJSON_AddStringToObject(acc, "tts_text", tts);
    cJSON_AddStringToObject(acc, "large_text", large);
    return acc;
}

/* ================= 失败响应（失败透明） ================= */

static char* mm_fail(char* err, int err_cap, const char* code, const char* message) {
    cJSON* out = cJSON_CreateObject();
    char* s;
    if (err && err_cap > 0) mm_copy(err, (size_t)err_cap, message ? message : "多模态语义理解失败");
    if (!out) return NULL;
    cJSON_AddBoolToObject(out, "ok", 0);
    cJSON_AddStringToObject(out, "tool", "multimodal_understand");
    cJSON_AddStringToObject(out, "code", code ? code : "LLM_ERROR");
    cJSON_AddStringToObject(out, "message", message ? message : "多模态语义理解失败");
    s = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    if (!s) {
        char* fallback = (char*)malloc(96);
        if (fallback) strcpy(fallback, "{\"ok\":false,\"tool\":\"multimodal_understand\",\"code\":\"LLM_ERROR\",\"message\":\"内存不足\"}");
        return fallback;
    }
    return s;
}

/* ================= 主入口 ================= */

char* XzMultimodalUnderstand(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    MmCtx* c = NULL;
    cJSON* present = NULL;
    cJSON* timeline = NULL;
    cJSON* llm_in = NULL;
    cJSON* model = NULL;
    cJSON* out = NULL;
    char* llm_user = NULL;
    char* llm_out = NULL;
    char* result = NULL;
    char llm_err[512];
    char msg[640];
    int i;

    if (err && err_cap > 0) err[0] = 0;
    if (!req_json || !req_json[0]) {
        return mm_fail(err, err_cap, "NO_INPUT", "请求为空：未提供任何模态输入");
    }
    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return mm_fail(err, err_cap, "INVALID_JSON", "请求 JSON 解析失败或不是对象");
    }

    c = (MmCtx*)calloc(1, sizeof(MmCtx));
    if (!c) {
        cJSON_Delete(root);
        return mm_fail(err, err_cap, "NO_MEM", "内存不足");
    }
    mm_parse_request(c, root);
    cJSON_Delete(root);
    root = NULL;

    if (!mm_has_input(c)) {
        free(c);
        return mm_fail(err, err_cap, "NO_INPUT",
                       "未提供任何模态事件（text/speech/signs/lip/gestures/faceEvents 均为空），无法进行语义理解");
    }

    /* 时间对齐排序（确定性结构） */
    if (c->n > 1) qsort(c->ev, (size_t)c->n, sizeof(MmEv), mm_ev_cmp);

    present = mm_build_present(c);
    timeline = mm_build_timeline(c);
    llm_in = mm_build_llm_input(c, present, timeline);
    llm_user = llm_in ? cJSON_PrintUnformatted(llm_in) : NULL;
    if (!llm_user) {
        cJSON_Delete(llm_in);
        cJSON_Delete(present);
        cJSON_Delete(timeline);
        free(c);
        return mm_fail(err, err_cap, "NO_MEM", "规范化输入 JSON 生成失败");
    }
    cJSON_Delete(llm_in);
    llm_in = NULL;

    /* 调用大模型（语义理解全部由模型完成） */
    if (!AiHasDeepSeek()) {
        free(llm_user);
        cJSON_Delete(present);
        cJSON_Delete(timeline);
        free(c);
        return mm_fail(err, err_cap, "LLM_UNAVAILABLE",
                       "大模型未配置（未配置 DeepSeek API Key），无法进行多模态语义理解");
    }
    llm_out = (char*)malloc(MM_LLM_OUT_CAP);
    if (!llm_out) {
        free(llm_user);
        cJSON_Delete(present);
        cJSON_Delete(timeline);
        free(c);
        return mm_fail(err, err_cap, "NO_MEM", "内存不足");
    }
    llm_err[0] = 0;
    llm_out[0] = 0;
    if (!AiJsonSimpleRoleMax("chat", c->case_id, MM_LLM_SYSTEM, llm_user, 2800, llm_out, MM_LLM_OUT_CAP,
                          llm_err, (int)sizeof(llm_err))) {
        const char* em = llm_err[0] ? llm_err : "未知错误";
        const char* code = (strstr(em, "未配置") || strstr(em, "API Key")) ? "LLM_UNAVAILABLE" : "LLM_ERROR";
        snprintf(msg, sizeof(msg), "大模型调用失败：%s", em);
        free(llm_out);
        free(llm_user);
        cJSON_Delete(present);
        cJSON_Delete(timeline);
        free(c);
        return mm_fail(err, err_cap, code, msg);
    }
    free(llm_user);
    llm_user = NULL;
    /* 可选调试：设置环境变量 XZ_MM_DUMP_LLM 指向文件路径时原样落盘模型回复，便于排查解析失败 */
    {
        const char* dbg = getenv("XZ_MM_DUMP_LLM");
        if (dbg && *dbg) {
            FILE* df = fopen(dbg, "wb");
            if (df) { fwrite(llm_out, 1, strlen(llm_out), df); fclose(df); }
        }
    }

    /* 解析模型输出 JSON（剥离代码块，容错） */
    model = mm_extract_json(llm_out);
    free(llm_out);
    llm_out = NULL;
    if (!model || !cJSON_IsObject(model)) {
        if (model) cJSON_Delete(model);
        cJSON_Delete(present);
        cJSON_Delete(timeline);
        free(c);
        return mm_fail(err, err_cap, "LLM_INVALID_JSON",
                       "大模型返回内容不是有效 JSON 对象，未生成语义结果");
    }

    /* 合并：程序确定的 timeline / modalities_present + 模型语义字段（校验补全） */
    out = cJSON_CreateObject();
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "tool", "multimodal_understand");
    cJSON_AddItemToObject(out, "modalities_present", present);
    present = NULL;
    cJSON_AddItemToObject(out, "timeline", timeline);
    timeline = NULL;

    {
        cJSON* meanings = mm_norm_meanings(cJSON_GetObjectItemCaseSensitive(model, "meanings"));
        cJSON* conflicts = mm_norm_conflicts(cJSON_GetObjectItemCaseSensitive(model, "conflicts"));
        cJSON* keywords = mm_norm_str_array(cJSON_GetObjectItemCaseSensitive(model, "keywords"));
        cJSON* entities = mm_norm_entities(cJSON_GetObjectItemCaseSensitive(model, "entities"));
        cJSON* notes = mm_norm_str_array(cJSON_GetObjectItemCaseSensitive(model, "notes"));
        const char* summary = mm_jstr(model, "summary");
        cJSON* accessible;
        cJSON* cf;

        /* 结构化补充：冲突条目追加到 notes（确定性格式，不改写模型语义） */
        cJSON_ArrayForEach(cf, conflicts) {
            const char* t = mm_jstr(cf, "type");
            const char* a = mm_jstr(cf, "a");
            const char* b = mm_jstr(cf, "b");
            const char* ex = mm_jstr(cf, "explanation");
            char nb[640];
            snprintf(nb, sizeof(nb), "conflict[%s]：%s ↔ %s；%s",
                     t ? t : "other", a ? a : "", b ? b : "", ex ? ex : "");
            cJSON_AddItemToArray(notes, cJSON_CreateString(nb));
        }

        /* 摘要缺省时由程序按结构统计补全（不含语义判断） */
        if (!summary || !summary[0]) {
            char buf[256];
            snprintf(buf, sizeof(buf),
                     "融合 %d 类模态、%d 个事件，识别 %d 条语义与 %d 项冲突；结果仅作辅助，需人工复核。",
                     cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(out, "modalities_present")),
                     c->n, cJSON_GetArraySize(meanings), cJSON_GetArraySize(conflicts));
            cJSON_AddStringToObject(out, "summary", buf);
        } else {
            cJSON_AddStringToObject(out, "summary", summary);
        }
        accessible = mm_norm_accessible(cJSON_GetObjectItemCaseSensitive(model, "accessible"),
                                        mm_jstr(out, "summary"));

        cJSON_AddItemToObject(out, "meanings", meanings);
        cJSON_AddItemToObject(out, "conflicts", conflicts);
        cJSON_AddItemToObject(out, "keywords", keywords);
        cJSON_AddItemToObject(out, "entities", entities);
        cJSON_AddItemToObject(out, "notes", notes);
        cJSON_AddItemToObject(out, "accessible", accessible);
        cJSON_AddBoolToObject(out, "requires_human_review", 1);
    }
    (void)i;

    cJSON_Delete(model);
    free(c);

    result = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    if (!result) {
        return mm_fail(err, err_cap, "NO_MEM", "输出 JSON 生成失败");
    }
    return result;
}
