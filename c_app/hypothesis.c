/* hypothesis.c - 犀照「假设空间与反证分析引擎」核心实现
 *
 * 纯 C + cJSON，不依赖数据库/网络。所有结论均来自输入 JSON 的真实文本：
 *   1. HypothesisGenerate   竞争假设生成（内置中文关键词族 + 替代解释规则 + 兜底假设）
 *   2. HypothesisEvaluate   关键词支持/反驳命中统计、评分、排序（记录真实 id 与原文片段）
 *   3. HypothesisChallengeList 按类型最小核查清单，依据证据描述/类型判断已覆盖/未覆盖
 *
 * 评分公式（按需求固定）：
 *   score = min(1, 0.15 * hits + 0.10 * distinct_sources + 置信修正)
 *   置信修正 = 0.05 * 命中来源平均置信度（时间线事实取 confidence，证据取状态映射，其余 0.5）
 *   net_score = support_score - refute_score
 *   status: strong(net >= 0.6) / plausible(net >= 0.3) / weak(< 0.3)
 */
#define _CRT_SECURE_NO_WARNINGS
#include "hypothesis.h"
#include "cJSON.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ================================================================== */
/* 基础工具                                                            */
/* ================================================================== */

#define HP_MAX_KWS 256
#define HP_MAX_HYP 64
#define HP_ID_MAX 160
#define HP_TEXT_MAX 1024
#define HP_RATIONALE_MAX 1024
#define HP_SNIPPET_MAX 256

static char* HpDup(const char* s) {
    size_t n;
    char* p;
    if (!s) s = "";
    n = strlen(s);
    p = (char*)malloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

static void HpSetErr(char** err_out, const char* msg) {
    if (err_out) *err_out = HpDup(msg);
}

static void HpTrim(char* s) {
    size_t n;
    char* p = s;
    if (!s) return;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) {
        s[--n] = 0;
    }
}

static int HpAsciiLower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

/* ASCII 大小写不敏感子串查找 */
static int HpIContains(const char* hay, const char* needle) {
    size_t i, j;
    if (!hay || !needle || !*needle) return 0;
    for (i = 0; hay[i]; i++) {
        for (j = 0; needle[j]; j++) {
            if (!hay[i + j]) return 0;
            if (HpAsciiLower((unsigned char)hay[i + j]) != HpAsciiLower((unsigned char)needle[j])) break;
        }
        if (!needle[j]) return 1;
    }
    return 0;
}

static const char* HpFindI(const char* hay, const char* needle) {
    size_t i, j;
    if (!hay || !needle || !*needle) return NULL;
    for (i = 0; hay[i]; i++) {
        for (j = 0; needle[j]; j++) {
            if (!hay[i + j]) return NULL;
            if (HpAsciiLower((unsigned char)hay[i + j]) != HpAsciiLower((unsigned char)needle[j])) break;
        }
        if (!needle[j]) return hay + i;
    }
    return NULL;
}

static int HpEqI(const char* a, const char* b) {
    size_t i;
    if (!a || !b) return 0;
    for (i = 0; a[i] && b[i]; i++) {
        if (HpAsciiLower((unsigned char)a[i]) != HpAsciiLower((unsigned char)b[i])) return 0;
    }
    return a[i] == 0 && b[i] == 0;
}

static cJSON* HpGet(cJSON* obj, const char* key) {
    if (!obj || !cJSON_IsObject(obj)) return NULL;
    return cJSON_GetObjectItemCaseSensitive(obj, key);
}

static cJSON* HpArr(cJSON* root, const char* key) {
    cJSON* a = HpGet(root, key);
    if (!a || !cJSON_IsArray(a)) return NULL;
    return a;
}

/* 原始字符串字段指针（不复制，仅当字段为字符串时返回） */
static const char* HpRawStr(cJSON* obj, const char* key) {
    cJSON* v = HpGet(obj, key);
    if (v && cJSON_IsString(v) && v->valuestring) return v->valuestring;
    return NULL;
}

/* 读取字段到缓冲区（字符串/数字/布尔），并去首尾空白 */
static const char* HpGetStr(cJSON* obj, const char* key, char* buf, size_t cap) {
    cJSON* v;
    if (!buf || cap == 0) return "";
    buf[0] = 0;
    if (!obj || !cJSON_IsObject(obj)) return buf;
    v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!v) return buf;
    if (cJSON_IsString(v) && v->valuestring) {
        snprintf(buf, cap, "%s", v->valuestring);
    } else if (cJSON_IsNumber(v)) {
        double d = v->valuedouble;
        if (d == (double)(long long)d) snprintf(buf, cap, "%lld", (long long)d);
        else snprintf(buf, cap, "%g", d);
    } else if (cJSON_IsBool(v)) {
        snprintf(buf, cap, "%s", cJSON_IsTrue(v) ? "true" : "false");
    }
    HpTrim(buf);
    return buf;
}

/* 读取 id，缺省回退 seq（事件以 seq 为真实标识） */
static const char* HpGetId(cJSON* obj, char* buf, size_t cap) {
    cJSON* v;
    if (!buf || cap == 0) return "";
    buf[0] = 0;
    if (!obj || !cJSON_IsObject(obj)) return buf;
    v = cJSON_GetObjectItemCaseSensitive(obj, "id");
    if (!v) v = cJSON_GetObjectItemCaseSensitive(obj, "seq");
    if (v && cJSON_IsString(v) && v->valuestring) {
        snprintf(buf, cap, "%s", v->valuestring);
    } else if (v && cJSON_IsNumber(v)) {
        double d = v->valuedouble;
        if (d == (double)(long long)d) snprintf(buf, cap, "%lld", (long long)d);
        else snprintf(buf, cap, "%g", d);
    }
    HpTrim(buf);
    return buf;
}

static const char* HpCaseId(cJSON* root, char* buf, size_t cap) {
    cJSON* v = HpGet(root, "case_id");
    buf[0] = 0;
    if (v && cJSON_IsString(v) && v->valuestring) snprintf(buf, cap, "%s", v->valuestring);
    else if (v && cJSON_IsNumber(v)) snprintf(buf, cap, "%g", v->valuedouble);
    HpTrim(buf);
    return buf;
}

/* 解析输入 JSON，失败时写 err_out */
static cJSON* HpParseInput(const char* input_json, char** err_out) {
    cJSON* root;
    if (err_out) *err_out = NULL;
    if (!input_json || !*input_json) {
        HpSetErr(err_out, "输入为空：input_json 不能为空字符串或 NULL");
        return NULL;
    }
    root = cJSON_Parse(input_json);
    if (!root) {
        HpSetErr(err_out, "输入不是合法 JSON：解析失败，请检查语法与引号/逗号/括号匹配");
        return NULL;
    }
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        HpSetErr(err_out, "输入顶层必须为 JSON 对象（包含 case/evidence/documents 等字段）");
        return NULL;
    }
    return root;
}

/* UTF-8 安全片段截取：以命中关键词为中心取前后文，内容全部来自原文 */
static void HpMakeSnippet(const char* text, const char* kw, char* out, size_t cap) {
    const char* hit;
    size_t tlen, klen, start, end, off = 0;
    if (!out || cap == 0) return;
    out[0] = 0;
    if (!text) return;
    tlen = strlen(text);
    klen = kw ? strlen(kw) : 0;
    hit = (kw && *kw) ? HpFindI(text, kw) : NULL;
    if (!hit) {
        size_t n = tlen;
        if (n > cap - 1) n = cap - 1;
        while (n > 0 && ((unsigned char)text[n] & 0xC0) == 0x80) n--;
        memcpy(out, text, n);
        out[n] = 0;
        return;
    }
    start = (size_t)(hit - text);
    end = start + klen;
    if (start > 24) start -= 24;
    else start = 0;
    while (start > 0 && ((unsigned char)text[start] & 0xC0) == 0x80) start--;
    end += 48;
    if (end > tlen) end = tlen;
    while (end < tlen && ((unsigned char)text[end] & 0xC0) == 0x80) end++;
    if (start > 0) {
        if (off + 3 < cap) { memcpy(out + off, "…", 3); off += 3; }
    }
    {
        size_t n = end - start;
        if (off + n > cap - 1) n = cap - 1 - off;
        if (n > 0) { memcpy(out + off, text + start, n); off += n; }
    }
    if (end < tlen) {
        if (off + 3 < cap) { memcpy(out + off, "…", 3); off += 3; }
    }
    out[off] = 0;
}

static double HpRound3(double x) {
    double r;
    if (x >= 0) r = (double)((long long)(x * 1000.0 + 0.5));
    else r = (double)((long long)(x * 1000.0 - 0.5));
    return r / 1000.0;
}

/* ================================================================== */
/* 文本语料                                                            */
/* ================================================================== */

typedef struct {
    char* source_type; /* case / evidence / document / utterance / event / timeline_fact */
    char* source_id;
    char* text;        /* 由输入字段拼接（保留原文） */
    char* ev_type;
    char* status;
    double confidence; /* timeline_facts 的 confidence；-1 表示未提供 */
} HpItem;

typedef struct {
    HpItem* items;
    int n;
    int cap;
} HpCorpus;

static void HpCorpusInit(HpCorpus* c) {
    if (c) memset(c, 0, sizeof(*c));
}

static void HpCorpusFree(HpCorpus* c) {
    int i;
    if (!c) return;
    for (i = 0; i < c->n; i++) {
        free(c->items[i].source_type);
        free(c->items[i].source_id);
        free(c->items[i].text);
        free(c->items[i].ev_type);
        free(c->items[i].status);
    }
    free(c->items);
    memset(c, 0, sizeof(*c));
}

static int HpCorpusAdd(HpCorpus* c, const char* stype, const char* sid,
                       const char* f1, const char* f2, const char* f3, const char* f4,
                       const char* evtype, const char* status, double conf) {
    size_t len = 1;
    int k, parts = 0;
    const char* fields[4];
    char* text;
    size_t off = 0;
    HpItem* it;
    if (!c || !sid || !*sid) return 0;
    fields[0] = f1; fields[1] = f2; fields[2] = f3; fields[3] = f4;
    for (k = 0; k < 4; k++) {
        if (fields[k] && *fields[k]) {
            len += strlen(fields[k]) + (parts > 0 ? 3 : 0); /* "；" 3 字节 */
            parts++;
        }
    }
    if (parts == 0) return 0;
    if (c->n >= c->cap) {
        int ncap = c->cap > 0 ? c->cap * 2 : 16;
        HpItem* ni = (HpItem*)realloc(c->items, sizeof(HpItem) * (size_t)ncap);
        if (!ni) return -1;
        c->items = ni;
        c->cap = ncap;
    }
    text = (char*)malloc(len + 1);
    if (!text) return -1;
    text[0] = 0;
    parts = 0;
    for (k = 0; k < 4; k++) {
        const char* f = fields[k];
        size_t fl;
        if (!f || !*f) continue;
        if (parts > 0) { memcpy(text + off, "；", 3); off += 3; }
        fl = strlen(f);
        memcpy(text + off, f, fl);
        off += fl;
        parts++;
    }
    text[off] = 0;
    it = &c->items[c->n];
    memset(it, 0, sizeof(*it));
    it->source_type = HpDup(stype ? stype : "");
    it->source_id = HpDup(sid);
    it->text = text;
    it->ev_type = HpDup(evtype ? evtype : "");
    it->status = HpDup(status ? status : "");
    it->confidence = conf;
    if (!it->source_type || !it->source_id || !it->ev_type || !it->status) return -1;
    c->n++;
    return 0;
}

static int HpBuildCorpus(cJSON* root, HpCorpus* c) {
    char case_id[HP_ID_MAX];
    cJSON* cobj;
    cJSON* arr;
    cJSON* it;
    HpCaseId(root, case_id, sizeof(case_id));
    cobj = HpGet(root, "case");
    if (case_id[0] && cobj && cJSON_IsObject(cobj)) {
        const char* title = HpRawStr(cobj, "title");
        const char* summary = HpRawStr(cobj, "summary");
        const char* occurred = HpRawStr(cobj, "occurred_at");
        if ((title && *title) || (summary && *summary)) {
            if (HpCorpusAdd(c, "case", case_id, title, summary, occurred, NULL, "", "", -1) != 0) return -1;
        }
    }
    arr = HpArr(root, "evidence");
    if (arr) {
        cJSON_ArrayForEach(it, arr) {
            char id[HP_ID_MAX];
            const char* desc;
            const char* etype;
            const char* code;
            const char* status;
            if (!cJSON_IsObject(it)) continue;
            HpGetId(it, id, sizeof(id));
            if (!id[0]) continue;
            desc = HpRawStr(it, "description");
            etype = HpRawStr(it, "type");
            code = HpRawStr(it, "code");
            status = HpRawStr(it, "status");
            if (HpCorpusAdd(c, "evidence", id, desc, etype, code, NULL, etype, status, -1) != 0) return -1;
        }
    }
    arr = HpArr(root, "documents");
    if (arr) {
        cJSON_ArrayForEach(it, arr) {
            char id[HP_ID_MAX];
            const char* title;
            const char* content;
            const char* dtype;
            const char* status;
            if (!cJSON_IsObject(it)) continue;
            HpGetId(it, id, sizeof(id));
            if (!id[0]) continue;
            title = HpRawStr(it, "title");
            content = HpRawStr(it, "content");
            dtype = HpRawStr(it, "type");
            status = HpRawStr(it, "status");
            if (HpCorpusAdd(c, "document", id, title, content, dtype, NULL, dtype, status, -1) != 0) return -1;
        }
    }
    arr = HpArr(root, "utterances");
    if (arr) {
        cJSON_ArrayForEach(it, arr) {
            char id[HP_ID_MAX];
            const char* text;
            const char* speaker;
            if (!cJSON_IsObject(it)) continue;
            HpGetId(it, id, sizeof(id));
            if (!id[0]) continue;
            text = HpRawStr(it, "text");
            speaker = HpRawStr(it, "speaker");
            if (HpCorpusAdd(c, "utterance", id, text, speaker, NULL, NULL, "", "", -1) != 0) return -1;
        }
    }
    arr = HpArr(root, "events");
    if (arr) {
        cJSON_ArrayForEach(it, arr) {
            char id[HP_ID_MAX];
            const char* kind;
            const char* detail;
            if (!cJSON_IsObject(it)) continue;
            HpGetId(it, id, sizeof(id));
            if (!id[0]) continue;
            kind = HpRawStr(it, "kind");
            detail = HpRawStr(it, "detail");
            if (HpCorpusAdd(c, "event", id, kind, detail, NULL, NULL, kind, "", -1) != 0) return -1;
        }
    }
    arr = HpArr(root, "timeline_facts");
    if (arr) {
        cJSON_ArrayForEach(it, arr) {
            char id[HP_ID_MAX];
            const char* subject;
            const char* predicate;
            const char* object;
            double conf = -1;
            cJSON* cv;
            if (!cJSON_IsObject(it)) continue;
            HpGetId(it, id, sizeof(id));
            if (!id[0]) continue;
            subject = HpRawStr(it, "subject");
            predicate = HpRawStr(it, "predicate");
            object = HpRawStr(it, "object");
            cv = HpGet(it, "confidence");
            if (cv && cJSON_IsNumber(cv)) {
                conf = cv->valuedouble;
                if (conf < 0) conf = 0;
                if (conf > 1) conf = 1;
            }
            if (HpCorpusAdd(c, "timeline_fact", id, subject, predicate, object, NULL, "", "", conf) != 0) return -1;
        }
    }
    return 0;
}

static int HpCorpusHasAny(const HpCorpus* c, const char* const* arr, int n) {
    int i, j;
    if (!c) return 0;
    for (i = 0; i < c->n; i++) {
        for (j = 0; j < n; j++) {
            if (HpIContains(c->items[i].text, arr[j])) return 1;
        }
    }
    return 0;
}

static int HpCorpusHasKw(const HpCorpus* c, const char* kw) {
    int i;
    if (!c || !kw || !*kw) return 0;
    for (i = 0; i < c->n; i++) if (HpIContains(c->items[i].text, kw)) return 1;
    return 0;
}

/* ================================================================== */
/* 类型词族与核查清单                                                  */
/* ================================================================== */

enum {
    HT_THEFT = 0,
    HT_FRAUD,
    HT_HOMICIDE,
    HT_ACCIDENT,
    HT_ASSAULT,
    HT_NUISANCE,
    HT_DETENTION,
    HT_EMBEZZLEMENT,
    HT_OTHER,
    HT_COUNT
};

#define HP_KWS(a) ((int)(sizeof(a) / sizeof((a)[0])))

static const char* const kw_theft_sup[] = {
    "盗窃", "被盗", "失窃", "偷窃", "财物", "损失", "撬门", "撬锁", "撬", "门锁",
    "入室", "监控", "现金", "手机", "赃物", "销赃", "破门", "翻窗", "失主"
};
static const char* const kw_theft_ref[] = {
    "未丢失", "没有丢失", "钥匙", "内应", "内部人员", "自己人", "侵占",
    "未破坏", "无破坏", "没有破坏", "无撬", "没有撬", "未发现撬", "未见撬",
    "门锁完好", "遗忘", "借用", "遗留", "自己取回"
};

static const char* const kw_fraud_sup[] = {
    "诈骗", "被骗", "转账", "冒充", "骗", "账户", "汇款", "投资", "理财", "虚假",
    "资金", "客服", "公检法", "冻结", "刷单", "充值", "银行卡", "收款"
};
static const char* const kw_fraud_ref[] = {
    "本人操作", "本人转账", "本人转账记录", "本人办理", "本人消费", "正常交易",
    "正常消费", "自愿", "知情", "真实交易", "亲自", "授权", "民事纠纷", "误操作",
    "归还", "借款"
};

static const char* const kw_homicide_sup[] = {
    "死亡", "尸体", "凶器", "尸检", "杀人", "致命伤", "血迹", "命案", "身亡",
    "遇害", "刀伤", "勒痕", "毒物", "他杀"
};
static const char* const kw_homicide_ref[] = {
    "自然死亡", "疾病", "病逝", "意外", "自杀", "正当防卫", "不在场", "无外伤",
    "排除他杀", "猝死", "老年", "抢救无效"
};

static const char* const kw_accident_sup[] = {
    "事故", "刹车", "碰撞", "超速", "交通肇事", "车辆", "追尾", "行车记录仪",
    "酒驾", "血液", "道路", "肇事", "车速", "轮胎印", "红灯", "撞", "伤亡"
};
static const char* const kw_accident_ref[] = {
    "故意", "伪造现场", "伪造", "蓄意", "人为", "顶包", "谋杀", "故意撞",
    "骗保", "保险诈骗"
};

static const char* const kw_assault_sup[] = {
    "殴打", "受伤", "伤害", "故意伤害", "斗殴", "棍", "拳", "伤情", "轻伤",
    "重伤", "打伤", "持械", "击打", "踢", "诊断", "医院", "骨折", "淤青"
};
static const char* const kw_assault_ref[] = {
    "正当防卫", "自卫", "互殴", "未受伤", "和解", "误伤", "意外", "轻微",
    "无伤", "没有受伤"
};

static const char* const kw_nuisance_sup[] = {
    "寻衅滋事", "滋事", "闹事", "起哄", "挑衅", "随意殴打", "拦截", "辱骂",
    "强拿硬要", "打砸", "公共场所", "无故", "起哄闹事"
};
static const char* const kw_nuisance_ref[] = {
    "事出有因", "纠纷", "债务", "维权", "正当", "调解", "误会", "合理诉求"
};

static const char* const kw_detention_sup[] = {
    "非法拘禁", "拘禁", "关押", "限制人身自由", "人身自由", "控制", "捆绑",
    "锁在", "看守", "扣押", "胁迫", "非法限制", "关起来"
};
static const char* const kw_detention_ref[] = {
    "自愿", "自由离开", "未限制", "合法", "传唤", "留置", "协商", "自行离开"
};

static const char* const kw_embezzle_sup[] = {
    "侵占", "内部人员", "经手", "保管", "职务", "员工", "钥匙", "备用钥匙",
    "内应", "未破坏", "正常进入", "账目", "盘点", "职务侵占", "监守自盗"
};
static const char* const kw_embezzle_ref[] = {
    "外来人员", "撬门", "破坏痕迹", "强行进入", "入侵", "翻窗", "陌生", "陌生人"
};

static const char* const kw_other_sup[] = {
    "其他", "无法判断", "证据不足", "待查", "民事纠纷", "原因不明", "不详", "意外"
};
static const char* const kw_other_ref[] = { "" };

/* ---- 核查清单关键词与建议动作 ---- */
static const char* const ck_theft_lock[] = {"门锁", "锁芯", "撬", "破坏痕迹", "撬痕", "痕迹", "锁具"};
static const char* const ck_theft_cam[] = {"监控", "录像", "视频", "摄像头"};
static const char* const ck_theft_victim[] = {"失主", "被害人陈述", "被害人", "陈述", "报案", "询问笔录", "陈述笔录"};
static const char* const ck_theft_fence[] = {"销赃", "赃物", "二手", "回收", "寄卖", "收购", "转卖"};

static const char* const ck_fraud_flow[] = {"资金流向", "资金", "银行流水", "流水", "转账记录", "转账凭证", "交易明细", "账户交易", "转账"};
static const char* const ck_fraud_comm[] = {"通信记录", "通信", "通话记录", "通话", "聊天记录", "聊天", "微信", "短信", "邮件"};
static const char* const ck_fraud_realname[] = {"账户实名", "实名", "开户", "账户信息", "银行卡", "账户主体", "身份认证", "实名信息"};

static const char* const ck_homicide_autopsy[] = {"尸检报告", "尸检", "法医", "尸表", "解剖", "死亡原因鉴定", "死亡鉴定"};
static const char* const ck_homicide_weapon[] = {"凶器指纹", "凶器", "指纹", "刀具", "作案工具", "指纹提取"};
static const char* const ck_homicide_dna[] = {"DNA", "生物检材", "血迹", "基因", "STR"};
static const char* const ck_homicide_scene[] = {"现场勘验", "现场勘查", "勘验", "现场照片", "现场图", "现场笔录"};

static const char* const ck_accident_vehicle[] = {"车辆检测", "车辆检验", "车检", "制动", "刹车", "转向", "车辆鉴定", "技术检验"};
static const char* const ck_accident_blood[] = {"血液检测", "血液", "酒精", "酒驾", "毒物", "血检"};
static const char* const ck_accident_dashcam[] = {"行车记录仪", "记录仪", "车载视频"};

static const char* const ck_assault_injury[] = {"伤情鉴定", "伤情", "轻伤", "重伤", "法医鉴定", "诊断"};
static const char* const ck_assault_tool[] = {"作案工具", "凶器", "木棍", "棍", "刀", "砖", "工具"};
static const char* const ck_assault_cam[] = {"监控", "录像", "视频"};
static const char* const ck_assault_victim[] = {"被害人陈述", "被害人", "陈述", "报案", "询问"};

static const char* const ck_nuisance_cam[] = {"监控", "录像", "视频"};
static const char* const ck_nuisance_witness[] = {"证人证言", "证人", "证言", "证词", "目击"};
static const char* const ck_nuisance_victim[] = {"被害人陈述", "被害人", "陈述", "报案"};
static const char* const ck_nuisance_injury[] = {"伤情鉴定", "伤情", "轻伤", "重伤"};

static const char* const ck_detention_scene[] = {"拘禁地点", "拘禁", "关押", "现场勘验", "勘验", "现场勘查", "房间"};
static const char* const ck_detention_victim[] = {"被害人陈述", "被害人", "陈述", "询问", "报案"};
static const char* const ck_detention_cam[] = {"监控", "录像", "视频"};
static const char* const ck_detention_phone[] = {"手机定位", "定位", "基站", "轨迹", "手机数据"};

static const char* const ck_emb_insider[] = {"内部人员", "员工", "经手", "保管", "职务", "人员排查", "员工名单"};
static const char* const ck_emb_account[] = {"账目", "账本", "财务", "盘点", "库存", "核对", "账务"};
static const char* const ck_emb_access[] = {"门禁", "出入记录", "刷卡", "进出", "监控"};
static const char* const ck_emb_keys[] = {"钥匙", "门禁卡", "交接", "领用", "管理记录"};

static const char* const ck_other_investigate[] = {"补充调查", "补充取证", "调查", "取证", "核查"};
static const char* const ck_other_source[] = {"来源", "提取", "封存", "固定", "调取"};

typedef struct {
    const char* name;
    const char* action;
    const char* const* kws;
    int n_kws;
} HpCheckDef;

typedef struct {
    const char* key;
    const char* cn;
    const char* const* support;
    int n_support;
    const char* const* refute;
    int n_refute;
    const HpCheckDef* checks;
    int n_checks;
} HpTypeInfo;

static const HpCheckDef checks_theft[] = {
    {"门锁破坏痕迹", "勘验门锁/锁芯并提取撬压痕迹、指纹等物证，制作勘验笔录", ck_theft_lock, HP_KWS(ck_theft_lock)},
    {"监控调取", "调取案发时段及周边监控录像并固定原始载体", ck_theft_cam, HP_KWS(ck_theft_cam)},
    {"失主陈述", "询问失主/被害人并制作陈述笔录，核对损失财物清单", ck_theft_victim, HP_KWS(ck_theft_victim)},
    {"销赃渠道", "排查二手回收、寄卖、销赃渠道及资金流向，查找赃物去向", ck_theft_fence, HP_KWS(ck_theft_fence)}
};
static const HpCheckDef checks_fraud[] = {
    {"资金流向", "调取涉案银行流水、第三方支付记录，梳理资金流向与去向", ck_fraud_flow, HP_KWS(ck_fraud_flow)},
    {"通信记录", "调取涉案通联、聊天、短信及通话记录，固定电子数据", ck_fraud_comm, HP_KWS(ck_fraud_comm)},
    {"账户实名", "核查涉案账户开户实名信息、绑定手机号及实际控制人", ck_fraud_realname, HP_KWS(ck_fraud_realname)}
};
static const HpCheckDef checks_homicide[] = {
    {"尸检报告", "委托法医进行尸检并出具死亡原因鉴定意见", ck_homicide_autopsy, HP_KWS(ck_homicide_autopsy)},
    {"凶器指纹", "查找提取凶器并送检指纹、附着物", ck_homicide_weapon, HP_KWS(ck_homicide_weapon)},
    {"DNA", "提取现场血迹、生物检材并送DNA比对", ck_homicide_dna, HP_KWS(ck_homicide_dna)},
    {"现场勘验", "复勘现场，制作现场勘验笔录、照片与示意图", ck_homicide_scene, HP_KWS(ck_homicide_scene)}
};
static const HpCheckDef checks_accident[] = {
    {"车辆检测", "委托对涉案车辆制动、转向等安全性能进行技术检验", ck_accident_vehicle, HP_KWS(ck_accident_vehicle)},
    {"血液检测", "提取驾驶人血液样本检测酒精及毒物成分", ck_accident_blood, HP_KWS(ck_accident_blood)},
    {"行车记录仪", "调取并固定行车记录仪、车载监控视频", ck_accident_dashcam, HP_KWS(ck_accident_dashcam)}
};
static const HpCheckDef checks_assault[] = {
    {"伤情鉴定", "委托法医对被害人伤情进行鉴定并出具鉴定意见", ck_assault_injury, HP_KWS(ck_assault_injury)},
    {"作案工具", "查找提取涉案工具/凶器并送检", ck_assault_tool, HP_KWS(ck_assault_tool)},
    {"现场监控", "调取案发地点及周边监控录像", ck_assault_cam, HP_KWS(ck_assault_cam)},
    {"被害人陈述", "询问被害人并制作陈述笔录", ck_assault_victim, HP_KWS(ck_assault_victim)}
};
static const HpCheckDef checks_nuisance[] = {
    {"现场监控", "调取案发地点及周边监控录像", ck_nuisance_cam, HP_KWS(ck_nuisance_cam)},
    {"证人证言", "查找并询问目击证人，制作证言笔录", ck_nuisance_witness, HP_KWS(ck_nuisance_witness)},
    {"被害人陈述", "询问被害人并制作陈述笔录", ck_nuisance_victim, HP_KWS(ck_nuisance_victim)},
    {"伤情鉴定", "对受伤人员伤情进行鉴定", ck_nuisance_injury, HP_KWS(ck_nuisance_injury)}
};
static const HpCheckDef checks_detention[] = {
    {"拘禁地点勘验", "对涉嫌拘禁地点进行现场勘验并制作勘验笔录", ck_detention_scene, HP_KWS(ck_detention_scene)},
    {"被害人陈述", "询问被害人并制作陈述笔录", ck_detention_victim, HP_KWS(ck_detention_victim)},
    {"监控调取", "调取拘禁地点及周边监控录像", ck_detention_cam, HP_KWS(ck_detention_cam)},
    {"手机定位", "调取涉案手机定位、基站及轨迹数据", ck_detention_phone, HP_KWS(ck_detention_phone)}
};
static const HpCheckDef checks_embezzle[] = {
    {"内部人员排查", "排查经手、保管、管理岗位及内部人员名单", ck_emb_insider, HP_KWS(ck_emb_insider)},
    {"账目核对", "核对应收应付、库存盘点与财务账目", ck_emb_account, HP_KWS(ck_emb_account)},
    {"门禁记录", "调取门禁、刷卡及出入记录", ck_emb_access, HP_KWS(ck_emb_access)},
    {"钥匙管理记录", "核查钥匙、门禁卡领用交接及管理记录", ck_emb_keys, HP_KWS(ck_emb_keys)}
};
static const HpCheckDef checks_other[] = {
    {"补充调查取证", "围绕案件疑点补充调查取证，核实关键事实", ck_other_investigate, HP_KWS(ck_other_investigate)},
    {"证据来源核实", "核实证据来源、提取与固定过程，确保真实合法", ck_other_source, HP_KWS(ck_other_source)}
};

static const HpTypeInfo g_types[HT_COUNT] = {
    {"theft", "盗窃", kw_theft_sup, HP_KWS(kw_theft_sup), kw_theft_ref, HP_KWS(kw_theft_ref), checks_theft, HP_KWS(checks_theft)},
    {"fraud", "诈骗", kw_fraud_sup, HP_KWS(kw_fraud_sup), kw_fraud_ref, HP_KWS(kw_fraud_ref), checks_fraud, HP_KWS(checks_fraud)},
    {"homicide", "故意杀人", kw_homicide_sup, HP_KWS(kw_homicide_sup), kw_homicide_ref, HP_KWS(kw_homicide_ref), checks_homicide, HP_KWS(checks_homicide)},
    {"accident", "交通肇事/事故", kw_accident_sup, HP_KWS(kw_accident_sup), kw_accident_ref, HP_KWS(kw_accident_ref), checks_accident, HP_KWS(checks_accident)},
    {"assault", "故意伤害", kw_assault_sup, HP_KWS(kw_assault_sup), kw_assault_ref, HP_KWS(kw_assault_ref), checks_assault, HP_KWS(checks_assault)},
    {"nuisance", "寻衅滋事", kw_nuisance_sup, HP_KWS(kw_nuisance_sup), kw_nuisance_ref, HP_KWS(kw_nuisance_ref), checks_nuisance, HP_KWS(checks_nuisance)},
    {"detention", "非法拘禁", kw_detention_sup, HP_KWS(kw_detention_sup), kw_detention_ref, HP_KWS(kw_detention_ref), checks_detention, HP_KWS(checks_detention)},
    {"embezzlement", "侵占/内部人员", kw_embezzle_sup, HP_KWS(kw_embezzle_sup), kw_embezzle_ref, HP_KWS(kw_embezzle_ref), checks_embezzle, HP_KWS(checks_embezzle)},
    {"other", "其他/证据不足", kw_other_sup, HP_KWS(kw_other_sup), kw_other_ref, HP_KWS(kw_other_ref), checks_other, HP_KWS(checks_other)}
};

/* 语义簇：命中任一成员时扩展为整簇词，避免同义表述漏检 */
static const char* const cluster_normal[] = {
    "正常交易", "本人操作", "本人转账", "本人转账记录", "本人办理", "本人消费",
    "自愿", "知情", "真实交易", "民事纠纷", "亲自操作", "授权操作", "误操作"
};
static const char* const cluster_insider[] = {
    "内部人员", "内应", "侵占", "职务侵占", "钥匙", "备用钥匙", "经手", "保管",
    "员工", "监守自盗", "正常进入"
};
static const char* const cluster_staged[] = {
    "故意", "伪造现场", "蓄意", "人为", "故意制造", "顶包"
};
static const char* const cluster_nonhomicide[] = {
    "意外", "自杀", "自然死亡", "猝死", "病逝"
};

static int HpTypeIndex(const char* t) {
    char buf[128];
    int i;
    if (!t || !*t) return -1;
    snprintf(buf, sizeof(buf), "%s", t);
    HpTrim(buf);
    for (i = 0; i < HT_COUNT; i++) if (HpEqI(buf, g_types[i].key)) return i;
    if (strstr(buf, "盗窃") || strstr(buf, "偷窃") || HpIContains(buf, "theft")) return HT_THEFT;
    if (strstr(buf, "诈骗") || strstr(buf, "骗") || HpIContains(buf, "fraud")) return HT_FRAUD;
    if (strstr(buf, "杀人") || strstr(buf, "命案") || HpIContains(buf, "homicide") || HpIContains(buf, "murder")) return HT_HOMICIDE;
    if (strstr(buf, "交通肇事") || strstr(buf, "事故") || HpIContains(buf, "accident")) return HT_ACCIDENT;
    if (strstr(buf, "故意伤害") || strstr(buf, "伤害") || HpIContains(buf, "assault")) return HT_ASSAULT;
    if (strstr(buf, "寻衅滋事") || strstr(buf, "滋事") || HpIContains(buf, "nuisance")) return HT_NUISANCE;
    if (strstr(buf, "非法拘禁") || strstr(buf, "拘禁") || HpIContains(buf, "detention")) return HT_DETENTION;
    if (strstr(buf, "侵占") || strstr(buf, "职务") || strstr(buf, "内部人员") || HpIContains(buf, "embezzle")) return HT_EMBEZZLEMENT;
    if (strstr(buf, "其他") || strstr(buf, "未知") || strstr(buf, "正常交易") || HpIContains(buf, "other") || HpIContains(buf, "normal")) return HT_OTHER;
    return -1;
}

static int HpInferTypeFromText(const char* text) {
    int i, j, best = -1, bestScore = 0;
    if (!text || !*text) return HT_OTHER;
    for (i = 0; i < HT_COUNT; i++) {
        int score = 0;
        if (i == HT_OTHER) continue;
        for (j = 0; j < g_types[i].n_support; j++) {
            if (HpIContains(text, g_types[i].support[j])) score++;
        }
        if (score > bestScore) { bestScore = score; best = i; }
    }
    return best >= 0 ? best : HT_OTHER;
}

/* ================================================================== */
/* 查询词族构造                                                        */
/* ================================================================== */

typedef struct {
    const char* kws[HP_MAX_KWS];
    int n;
} HpKwList;

static void HpKwAdd(HpKwList* l, const char* kw) {
    int i;
    if (!l || !kw || !*kw) return;
    for (i = 0; i < l->n; i++) if (strcmp(l->kws[i], kw) == 0) return;
    if (l->n < HP_MAX_KWS) l->kws[l->n++] = kw;
}

static int HpKwHas(const HpKwList* l, const char* kw) {
    int i;
    if (!l || !kw) return 0;
    for (i = 0; i < l->n; i++) if (strcmp(l->kws[i], kw) == 0) return 1;
    return 0;
}

static void HpKwAddArr(HpKwList* l, const char* const* arr, int n) {
    int i;
    for (i = 0; i < n; i++) HpKwAdd(l, arr[i]);
}

/* 判断 text 中是否存在 kw 的非否定提及（如“不构成诈骗”不算支持“诈骗”） */
static int HpPositiveMention(const char* text, const char* kw) {
    const char* p = text;
    size_t klen;
    if (!text || !kw || !*kw) return 0;
    klen = strlen(kw);
    while ((p = HpFindI(p, kw)) != NULL) {
        size_t pos = (size_t)(p - text);
        size_t start = pos > 9 ? pos - 9 : 0;
        char ctx[32];
        size_t len = pos - start;
        int neg = 0;
        memcpy(ctx, text + start, len);
        ctx[len] = 0;
        if (HpIContains(ctx, "不构成") || HpIContains(ctx, "不是") || HpIContains(ctx, "并非") ||
            HpIContains(ctx, "排除") || HpIContains(ctx, "不属于") || HpIContains(ctx, "没有") ||
            HpIContains(ctx, "未") || HpIContains(ctx, "无") || HpIContains(ctx, "非")) {
            neg = 1;
        }
        if (!neg) return 1;
        p += klen;
        if (!*p) break;
    }
    return 0;
}

static void HpAddClusterIfText(HpKwList* l, const char* text, const char* const* cluster, int n) {
    int i, found = 0;
    if (!text) return;
    for (i = 0; i < n; i++) if (HpIContains(text, cluster[i])) { found = 1; break; }
    if (found) for (i = 0; i < n; i++) HpKwAdd(l, cluster[i]);
}

static void HpAddClusterIfList(HpKwList* l, const char* const* cluster, int n) {
    int i, found = 0;
    for (i = 0; i < n; i++) if (HpKwHas(l, cluster[i])) { found = 1; break; }
    if (found) for (i = 0; i < n; i++) HpKwAdd(l, cluster[i]);
}

static void HpDeriveTextKeywords(HpKwList* l, const char* text) {
    int i, j;
    if (!text || !*text) return;
    for (i = 0; i < HT_COUNT; i++) {
        for (j = 0; j < g_types[i].n_support; j++) {
            const char* kw = g_types[i].support[j];
            if (HpPositiveMention(text, kw)) HpKwAdd(l, kw);
        }
        for (j = 0; j < g_types[i].n_refute; j++) {
            const char* kw = g_types[i].refute[j];
            if (HpPositiveMention(text, kw)) HpKwAdd(l, kw);
        }
    }
    HpAddClusterIfText(l, text, cluster_normal, HP_KWS(cluster_normal));
    HpAddClusterIfText(l, text, cluster_insider, HP_KWS(cluster_insider));
    HpAddClusterIfText(l, text, cluster_staged, HP_KWS(cluster_staged));
    HpAddClusterIfText(l, text, cluster_nonhomicide, HP_KWS(cluster_nonhomicide));
}

static void HpBuildSupportKws(const char* typeKey, const char* text, HpKwList* out) {
    int idx = HpTypeIndex(typeKey);
    if (idx < 0) idx = HpInferTypeFromText(text);
    if (idx >= 0) HpKwAddArr(out, g_types[idx].support, g_types[idx].n_support);
    HpDeriveTextKeywords(out, text);
}

static void HpBuildRefuteKws(const char* typeKey, HpKwList* out) {
    int idx = HpTypeIndex(typeKey);
    if (idx < 0) return;
    HpKwAddArr(out, g_types[idx].refute, g_types[idx].n_refute);
    HpAddClusterIfList(out, cluster_normal, HP_KWS(cluster_normal));
    HpAddClusterIfList(out, cluster_insider, HP_KWS(cluster_insider));
    HpAddClusterIfList(out, cluster_staged, HP_KWS(cluster_staged));
    HpAddClusterIfList(out, cluster_nonhomicide, HP_KWS(cluster_nonhomicide));
}

/* ================================================================== */
/* 假设仓库与生成                                                      */
/* ================================================================== */

typedef struct {
    char id[HP_ID_MAX];
    char text[HP_TEXT_MAX];
    char type[32];
    int source_input; /* 1 = input, 0 = generated */
    char rationale[HP_RATIONALE_MAX];
} HpDef;

typedef struct {
    HpDef* v;
    int n;
    int cap;
} HpRepo;

static void HpRepoInit(HpRepo* r) { if (r) memset(r, 0, sizeof(*r)); }

static void HpRepoFree(HpRepo* r) {
    if (!r) return;
    free(r->v);
    memset(r, 0, sizeof(*r));
}

static int HpRepoPush(HpRepo* r, const char* id, const char* text, const char* type,
                      int source_input, const char* rationale) {
    HpDef* d;
    if (!r || r->n >= HP_MAX_HYP) return 0;
    if (r->n >= r->cap) {
        int ncap = r->cap > 0 ? r->cap * 2 : 8;
        HpDef* nv = (HpDef*)realloc(r->v, sizeof(HpDef) * (size_t)ncap);
        if (!nv) return -1;
        r->v = nv;
        r->cap = ncap;
    }
    d = &r->v[r->n];
    memset(d, 0, sizeof(*d));
    snprintf(d->id, sizeof(d->id), "%s", id ? id : "");
    snprintf(d->text, sizeof(d->text), "%s", text ? text : "");
    snprintf(d->type, sizeof(d->type), "%s", type ? type : "other");
    d->source_input = source_input ? 1 : 0;
    snprintf(d->rationale, sizeof(d->rationale), "%s", rationale ? rationale : "");
    r->n++;
    return 0;
}

static int HpRepoHasId(const HpRepo* r, const char* id) {
    int i;
    for (i = 0; i < r->n; i++) if (strcmp(r->v[i].id, id) == 0) return 1;
    return 0;
}

static int HpRepoHasType(const HpRepo* r, const char* type) {
    int i;
    for (i = 0; i < r->n; i++) if (strcmp(r->v[i].type, type) == 0) return 1;
    return 0;
}

static void HpNextGenId(const HpRepo* r, int* counter, char* out, size_t cap) {
    for (;;) {
        snprintf(out, cap, "H-GEN-%d", (*counter)++);
        if (!HpRepoHasId(r, out)) return;
    }
}

static int HpAddGenerated(HpRepo* r, int* genCounter, const char* text, const char* type,
                          const char* rationale) {
    char id[HP_ID_MAX];
    HpNextGenId(r, genCounter, id, sizeof(id));
    return HpRepoPush(r, id, text, type, 0, rationale);
}

static const char* HpTypeTemplate(int t) {
    switch (t) {
        case HT_THEFT:
            return "案件系盗窃性质：行为人以非法占有为目的，秘密窃取他人财物";
        case HT_FRAUD:
            return "案件系诈骗性质：行为人虚构事实、隐瞒真相，骗取被害人财物";
        case HT_HOMICIDE:
            return "案件系故意杀人性质：存在非法剥夺他人生命的行为与死亡后果";
        case HT_ACCIDENT:
            return "案件系交通肇事或意外事故：因车辆操作、道路环境等因素造成损害";
        case HT_ASSAULT:
            return "案件系故意伤害性质：行为人故意殴打、伤害他人身体";
        case HT_NUISANCE:
            return "案件系寻衅滋事性质：行为人在公共场所无事生非、随意滋扰或殴打他人";
        case HT_DETENTION:
            return "案件系非法拘禁性质：行为人非法限制他人人身自由";
        case HT_EMBEZZLEMENT:
            return "案件系侵占或内部人员作案：经手、保管人员利用便利占有财物";
        default:
            return "案件性质尚不明确，现有证据不足以排除其他可能（证据不足/其他）";
    }
}

typedef struct {
    int t;
    int hits;
    int distinct_kw;
    int distinct_src;
    int score;
    const char* matched[64];
    int nmatched;
} HpGenScore;

static void HpScoreTypes(const HpCorpus* corpus, HpGenScore scores[HT_COUNT]) {
    int t, i, j;
    for (t = 0; t < HT_COUNT; t++) {
        HpGenScore* s = &scores[t];
        memset(s, 0, sizeof(*s));
        s->t = t;
        for (i = 0; i < corpus->n; i++) {
            int itemHit = 0;
            const char* text = corpus->items[i].text;
            for (j = 0; j < g_types[t].n_support; j++) {
                const char* kw = g_types[t].support[j];
                if (HpPositiveMention(text, kw)) {
                    int k, dup = 0;
                    s->hits++;
                    itemHit = 1;
                    for (k = 0; k < s->nmatched; k++) if (strcmp(s->matched[k], kw) == 0) { dup = 1; break; }
                    if (!dup && s->nmatched < 64) s->matched[s->nmatched++] = kw;
                }
            }
            if (itemHit) s->distinct_src++;
        }
        s->distinct_kw = s->nmatched;
        s->score = s->distinct_kw * 3 + s->distinct_src * 2 + s->hits;
    }
}

/* ---- 替代解释信号 ---- */
static const char* const sig_loss[] = {"被盗", "失窃", "财物损失", "损失", "现金", "手机", "财物", "赃物"};
static const char* const sig_no_forced[] = {
    "无撬", "未撬", "没有撬", "无破坏", "未破坏", "没有破坏", "无强行", "未强行",
    "无入侵", "未发现入侵", "无破坏痕迹", "门锁完好", "未发现撬", "未见撬"
};
static const char* const sig_forced[] = {
    "撬门", "撬锁", "撬开", "破门", "强行进入", "翻窗", "破坏门锁", "门锁被撬", "入侵"
};
static const char* const sig_insider_strong[] = {
    "内部人员", "内应", "侵占", "职务侵占", "经手", "保管", "监守自盗", "员工"
};
static const char* const sig_fraud_normal[] = {
    "本人操作", "本人转账", "本人转账记录", "本人办理", "本人消费", "正常交易",
    "正常消费", "自愿", "知情", "民事纠纷", "真实交易", "误操作", "借款", "归还"
};
static const char* const sig_staged[] = {"故意", "伪造现场", "伪造", "蓄意", "人为", "顶包", "故意制造"};
static const char* const sig_nonhomicide[] = {"意外", "自杀", "自然死亡", "猝死", "病逝", "抢救无效"};
static const char* const sig_defense[] = {"正当防卫", "自卫", "互殴", "防卫过当"};

static int HpShouldAddEmbezzleAlt(const HpCorpus* c) {
    int hasLoss, negated, forced, insiderStrong, keySignal;
    hasLoss = HpCorpusHasAny(c, sig_loss, HP_KWS(sig_loss));
    if (!hasLoss) return 0;
    negated = HpCorpusHasAny(c, sig_no_forced, HP_KWS(sig_no_forced));
    forced = HpCorpusHasAny(c, sig_forced, HP_KWS(sig_forced)) && !negated;
    insiderStrong = HpCorpusHasAny(c, sig_insider_strong, HP_KWS(sig_insider_strong));
    keySignal = HpCorpusHasKw(c, "钥匙");
    if (insiderStrong) return 1;
    if (negated) return 1;
    if (!forced && keySignal) return 1;
    return 0;
}

/* autoMin=2 表示输入假设不足 2 条即自动补全（Generate 语义）；
 * autoMin=0 表示仅在完全没有输入假设时才自动生成（Evaluate/Challenge 尊重调用方输入）。 */
static int HpBuildHypotheses(cJSON* root, const HpCorpus* corpus, HpRepo* repo, int autoMin) {
    cJSON* harr;
    cJSON* it;
    int inputCount;
    int inputLimit = 3;
    int maxNew;
    int threshold;
    int genCounter = 1;
    HpGenScore scores[HT_COUNT];
    int order[HT_COUNT];
    int i, j;
    int addedCandidates = 0;
    int hasRealSignal = 0;
    int dominant = -1;

    HpRepoInit(repo);

    /* 1. 读取调用方输入假设并规范化类型 */
    harr = HpArr(root, "hypotheses");
    if (harr) {
        int idx = 0;
        cJSON_ArrayForEach(it, harr) {
            char text[HP_TEXT_MAX];
            char idbuf[HP_ID_MAX];
            char typebuf[64];
            char rationale[HP_RATIONALE_MAX];
            int tidx;
            int inferred = 0;
            if (!cJSON_IsObject(it)) continue;
            idx++;
            HpGetStr(it, "text", text, sizeof(text));
            if (!text[0]) continue;
            HpGetId(it, idbuf, sizeof(idbuf));
            if (!idbuf[0]) snprintf(idbuf, sizeof(idbuf), "H-INPUT-%d", idx);
            HpGetStr(it, "type", typebuf, sizeof(typebuf));
            tidx = typebuf[0] ? HpTypeIndex(typebuf) : -1;
            if (tidx < 0) {
                tidx = HpInferTypeFromText(text);
                inferred = 1;
            }
            if (!typebuf[0]) {
                snprintf(rationale, sizeof(rationale),
                         "来自调用方输入；未提供类型，依据假设文本关键词推断为 %s", g_types[tidx].key);
            } else if (inferred) {
                snprintf(rationale, sizeof(rationale),
                         "来自调用方输入；类型“%s”未识别，依据假设文本关键词映射为 %s", typebuf, g_types[tidx].key);
            } else {
                snprintf(rationale, sizeof(rationale), "来自调用方输入（保留原始假设与类型）");
            }
            if (HpRepoPush(repo, idbuf, text, g_types[tidx].key, 1, rationale) != 0) return -1;
        }
    }
    inputCount = repo->n;
    threshold = (autoMin >= 2) ? 2 : (inputCount > 0 ? 1 : 2);
    if (inputCount >= threshold) return 0;

    /* 2. 真实数据评分：统计每个类型词族在语料各来源的命中 */
    HpScoreTypes(corpus, scores);
    for (i = 0; i < HT_COUNT; i++) order[i] = i;
    for (i = 0; i < HT_COUNT; i++) {
        for (j = i + 1; j < HT_COUNT; j++) {
            if (scores[order[j]].score > scores[order[i]].score) {
                int tmp = order[i]; order[i] = order[j]; order[j] = tmp;
            }
        }
    }
    for (i = 0; i < HT_COUNT; i++) {
        if (order[i] != HT_OTHER && scores[order[i]].score > 0) { hasRealSignal = 1; dominant = order[i]; break; }
    }
    if (dominant < 0 && inputCount > 0) {
        int tidx = HpTypeIndex(repo->v[0].type);
        if (tidx >= 0) dominant = tidx;
    }

    /* 3. 根据命中排名生成 1-3 个候选假设（跳过输入已有类型） */
    maxNew = inputLimit - inputCount;
    if (maxNew < 1) maxNew = 1;
    for (i = 0; i < HT_COUNT && addedCandidates < maxNew; i++) {
        int t = order[i];
        HpGenScore* s = &scores[t];
        char rationale[HP_RATIONALE_MAX];
        size_t off = 0;
        int shown;
        if (t == HT_OTHER && hasRealSignal) continue;
        if (s->score <= 0) continue;
        if (HpRepoHasType(repo, g_types[t].key)) continue;
        off = (size_t)snprintf(rationale, sizeof(rationale), "基于输入文本真实命中关键词：");
        shown = s->nmatched < 6 ? s->nmatched : 6;
        for (j = 0; j < shown; j++) {
            off += (size_t)snprintf(rationale + off, sizeof(rationale) - off, "%s%s",
                                    j > 0 ? "、" : "", s->matched[j]);
            if (off >= sizeof(rationale)) { off = sizeof(rationale) - 1; break; }
        }
        snprintf(rationale + off, sizeof(rationale) - off,
                 "（共命中 %d 次，涉及 %d 条来源）", s->hits, s->distinct_src);
        if (t == HT_EMBEZZLEMENT && dominant == HT_THEFT && HpShouldAddEmbezzleAlt(corpus)) {
            snprintf(rationale, sizeof(rationale),
                     "防确认偏差：输入同时出现财物损失与无强制入侵/钥匙/内部人员等信号，生成侵占/内部人员替代解释");
        }
        if (HpAddGenerated(repo, &genCounter, HpTypeTemplate(t), g_types[t].key, rationale) != 0) return -1;
        addedCandidates++;
    }

    /* 4. 替代解释：防止过早锁定单一性质 */
    if (dominant == HT_THEFT && !HpRepoHasType(repo, "embezzlement") &&
        HpShouldAddEmbezzleAlt(corpus)) {
        if (HpAddGenerated(repo, &genCounter,
                           "替代解释：财物损失可能系侵占或内部人员利用经手、保管便利占有，需排查无强制入侵痕迹与内部人员因素",
                           "embezzlement",
                           "防确认偏差：输入同时出现财物损失与无强制入侵/钥匙/内部人员等信号，生成侵占/内部人员替代解释") != 0) return -1;
    } else if (dominant == HT_FRAUD && !HpRepoHasType(repo, "other") &&
               HpCorpusHasAny(corpus, sig_fraud_normal, HP_KWS(sig_fraud_normal))) {
        if (HpAddGenerated(repo, &genCounter,
                           "替代解释：涉案资金往来可能系本人操作、本人转账或正常交易，属于民事纠纷，不构成诈骗",
                           "other",
                           "防确认偏差：输入出现本人操作/本人转账/正常交易/自愿等信号，生成非诈骗替代解释") != 0) return -1;
    } else if (dominant == HT_ACCIDENT && !HpRepoHasType(repo, "homicide") &&
               HpCorpusHasAny(corpus, sig_staged, HP_KWS(sig_staged))) {
        if (HpAddGenerated(repo, &genCounter,
                           "替代解释：事故可能系故意制造或伪造现场，应审查是否构成故意犯罪",
                           "homicide",
                           "防确认偏差：输入出现故意/伪造现场/蓄意/人为等信号，生成故意犯罪替代解释") != 0) return -1;
    } else if (dominant == HT_HOMICIDE && !HpRepoHasType(repo, "other") &&
               HpCorpusHasAny(corpus, sig_nonhomicide, HP_KWS(sig_nonhomicide))) {
        if (HpAddGenerated(repo, &genCounter,
                           "替代解释：死亡可能系意外、自杀或自然死亡，应结合尸检排除他杀",
                           "other",
                           "防确认偏差：输入出现意外/自杀/自然死亡等信号，生成非他杀替代解释") != 0) return -1;
    } else if (dominant == HT_ASSAULT && !HpRepoHasType(repo, "other") &&
               HpCorpusHasAny(corpus, sig_defense, HP_KWS(sig_defense))) {
        if (HpAddGenerated(repo, &genCounter,
                           "替代解释：可能系正当防卫、自卫或互殴，需审查主观故意",
                           "other",
                           "防确认偏差：输入出现正当防卫/自卫/互殴等信号，生成防卫或互殴替代解释") != 0) return -1;
    }

    /* 5. 数据不足兜底：至少 2 条假设（Generate/空输入） */
    while (repo->n < threshold) {
        if (repo->n == 0) {
            if (HpAddGenerated(repo, &genCounter,
                               "现有材料不足以确定案件主要性质，暂列“其他/原因不明”为主假设，需补充证据后修正",
                               "other",
                               "输入数据不足：案件信息、证据、文书、转写与事件中未命中可判定的类型关键词，生成兜底主假设（证据不足/其他）") != 0) return -1;
        } else {
            if (HpAddGenerated(repo, &genCounter,
                               "证据不足假设：现有证据不足以排除其他可能，不排除意外、民事纠纷或其他原因",
                               "other",
                               "作为竞争性对照假设：当前证据不足，提示不得仅凭有限材料排除其他可能，须人工核实") != 0) return -1;
        }
    }
    return 0;
}

/* ================================================================== */
/* 反证/核查覆盖判断                                                   */
/* ================================================================== */

/* 判定某类型最小核查清单的覆盖情况：
 *   coveredArr / unmetArr 可为 NULL；missingNames 若提供则追加未覆盖检查项名称字符串。 */
static void HpCoverageForType(cJSON* root, int tidx, cJSON* coveredArr, cJSON* unmetArr,
                              cJSON* missingNames) {
    cJSON* evArr;
    const HpTypeInfo* ti;
    int ci;
    if (tidx < 0 || tidx >= HT_COUNT) tidx = HT_OTHER;
    ti = &g_types[tidx];
    evArr = HpArr(root, "evidence");
    for (ci = 0; ci < ti->n_checks; ci++) {
        const HpCheckDef* ck = &ti->checks[ci];
        cJSON* ids = cJSON_CreateArray();
        int matched = 0;
        if (evArr) {
            cJSON* ev;
            cJSON_ArrayForEach(ev, evArr) {
                char idbuf[HP_ID_MAX];
                const char* desc;
                const char* etype;
                const char* code;
                int k, hit = 0;
                if (!cJSON_IsObject(ev)) continue;
                HpGetId(ev, idbuf, sizeof(idbuf));
                if (!idbuf[0]) continue;
                desc = HpRawStr(ev, "description");
                etype = HpRawStr(ev, "type");
                code = HpRawStr(ev, "code");
                for (k = 0; k < ck->n_kws; k++) {
                    const char* kw = ck->kws[k];
                    if (HpIContains(desc, kw) || HpIContains(etype, kw) || HpIContains(code, kw)) {
                        hit = 1;
                        break;
                    }
                }
                if (hit) {
                    int dup = 0, idx = 0;
                    cJSON* existing;
                    cJSON_ArrayForEach(existing, ids) {
                        if (cJSON_IsString(existing) && strcmp(existing->valuestring, idbuf) == 0) { dup = 1; break; }
                        idx++;
                    }
                    (void)idx;
                    if (!dup) cJSON_AddItemToArray(ids, cJSON_CreateString(idbuf));
                    matched++;
                }
            }
        }
        if (matched > 0) {
            if (coveredArr) {
                cJSON* co = cJSON_CreateObject();
                cJSON_AddStringToObject(co, "check", ck->name);
                cJSON_AddItemToObject(co, "evidence_ids", ids);
                cJSON_AddItemToArray(coveredArr, co);
            } else {
                cJSON_Delete(ids);
            }
        } else {
            cJSON_Delete(ids);
            if (unmetArr) {
                cJSON* uo = cJSON_CreateObject();
                cJSON_AddStringToObject(uo, "check", ck->name);
                cJSON_AddStringToObject(uo, "suggested_action", ck->action);
                cJSON_AddItemToArray(unmetArr, uo);
            }
            if (missingNames) cJSON_AddItemToArray(missingNames, cJSON_CreateString(ck->name));
        }
    }
}

/* ================================================================== */
/* 证据扫描与评分                                                      */
/* ================================================================== */

static double HpItemConf(const HpItem* it) {
    if (!it) return 0;
    if (it->confidence >= 0.0 && it->confidence <= 1.0) return it->confidence;
    if (strcmp(it->source_type, "evidence") == 0) {
        const char* st = it->status ? it->status : "";
        if (strstr(st, "已封存") || strstr(st, "已固定") || strstr(st, "已提取") ||
            strstr(st, "已鉴定") || strstr(st, "已校验") || strstr(st, "已核实")) return 1.0;
        if (strstr(st, "待") || strstr(st, "未封存") || strstr(st, "在检")) return 0.4;
        return 0.6;
    }
    if (strcmp(it->source_type, "document") == 0) {
        const char* st = it->status ? it->status : "";
        if (strstr(st, "已签发") || strstr(st, "已送达") || strstr(st, "已制作") || strstr(st, "已生效")) return 0.8;
        return 0.5;
    }
    return 0.5;
}

/* 扫描一个关键词集合，生成命中的证据引用数组，并返回命中数、来源数、置信度总和 */
static void HpScanKeywords(const HpCorpus* corpus, const HpKwList* kws,
                           cJSON* itemsArr, int* outHits, int* outDistinct, double* outConfSum) {
    int hits = 0, distinct = 0;
    double confSum = 0;
    int i, k;
    for (i = 0; i < corpus->n; i++) {
        const HpItem* item = &corpus->items[i];
        int itemHit = 0;
        for (k = 0; k < kws->n; k++) {
            const char* kw = kws->kws[k];
            if (HpPositiveMention(item->text, kw)) {
                char snippet[HP_SNIPPET_MAX];
                cJSON* obj;
                HpMakeSnippet(item->text, kw, snippet, sizeof(snippet));
                obj = cJSON_CreateObject();
                cJSON_AddStringToObject(obj, "source_type", item->source_type);
                cJSON_AddStringToObject(obj, "source_id", item->source_id);
                cJSON_AddStringToObject(obj, "keyword", kw);
                cJSON_AddStringToObject(obj, "snippet", snippet);
                cJSON_AddItemToArray(itemsArr, obj);
                hits++;
                itemHit = 1;
            }
        }
        if (itemHit) {
            distinct++;
            confSum += HpItemConf(item);
        }
    }
    if (outHits) *outHits = hits;
    if (outDistinct) *outDistinct = distinct;
    if (outConfSum) *outConfSum = confSum;
}

static double HpCalcScore(int hits, int distinct, double confSum) {
    double avg = distinct > 0 ? confSum / (double)distinct : 0.0;
    double s = 0.15 * (double)hits + 0.10 * (double)distinct + 0.05 * avg;
    if (s > 1.0) s = 1.0;
    if (s < 0.0) s = 0.0;
    return HpRound3(s);
}

/* 评估单个假设，追加到 hypotheses 数组，并回传排序所需指标 */
static int HpEvalOne(cJSON* root, const HpCorpus* corpus, const HpDef* def,
                     cJSON* hypothesesArr, double* outSupport, double* outRefute,
                     double* outNet) {
    int tidx = HpTypeIndex(def->type);
    HpKwList supKws, refKws;
    cJSON* supItems;
    cJSON* refItems;
    cJSON* missArr;
    int supHits = 0, supDistinct = 0;
    int refHits = 0, refDistinct = 0;
    double supConf = 0, refConf = 0;
    double supScore, refScore, netScore;
    const char* status;
    cJSON* h;

    memset(&supKws, 0, sizeof(supKws));
    memset(&refKws, 0, sizeof(refKws));
    if (tidx < 0) tidx = HpInferTypeFromText(def->text);
    HpBuildSupportKws(g_types[tidx].key, def->text, &supKws);
    HpBuildRefuteKws(g_types[tidx].key, &refKws);

    supItems = cJSON_CreateArray();
    refItems = cJSON_CreateArray();
    missArr = cJSON_CreateArray();
    HpScanKeywords(corpus, &supKws, supItems, &supHits, &supDistinct, &supConf);
    HpScanKeywords(corpus, &refKws, refItems, &refHits, &refDistinct, &refConf);

    supScore = HpCalcScore(supHits, supDistinct, supConf);
    refScore = HpCalcScore(refHits, refDistinct, refConf);
    netScore = HpRound3(supScore - refScore);
    if (netScore >= 0.6) status = "strong";
    else if (netScore >= 0.3) status = "plausible";
    else status = "weak";

    HpCoverageForType(root, tidx, NULL, NULL, missArr);

    h = cJSON_CreateObject();
    cJSON_AddStringToObject(h, "id", def->id);
    cJSON_AddStringToObject(h, "text", def->text);
    cJSON_AddStringToObject(h, "type", g_types[tidx].key);
    cJSON_AddStringToObject(h, "source", def->source_input ? "input" : "generated");
    cJSON_AddNumberToObject(h, "support_score", supScore);
    cJSON_AddNumberToObject(h, "refute_score", refScore);
    cJSON_AddNumberToObject(h, "net_score", netScore);
    cJSON_AddStringToObject(h, "status", status);
    cJSON_AddNumberToObject(h, "support_hits", supHits);
    cJSON_AddNumberToObject(h, "refute_hits", refHits);
    cJSON_AddNumberToObject(h, "support_sources", supDistinct);
    cJSON_AddNumberToObject(h, "refute_sources", refDistinct);
    cJSON_AddItemToObject(h, "support_items", supItems);
    cJSON_AddItemToObject(h, "refute_items", refItems);
    cJSON_AddItemToObject(h, "missing_checks", missArr);
    cJSON_AddItemToArray(hypothesesArr, h);

    if (outSupport) *outSupport = supScore;
    if (outRefute) *outRefute = refScore;
    if (outNet) *outNet = netScore;
    return 0;
}

/* ================================================================== */
/* 公共 API                                                            */
/* ================================================================== */

static cJSON* HpParseAndCorpus(const char* input_json, char** err_out, HpCorpus* corpus,
                               char* case_id, size_t caseCap) {
    cJSON* root = HpParseInput(input_json, err_out);
    if (!root) return NULL;
    HpCaseId(root, case_id, caseCap);
    HpCorpusInit(corpus);
    if (HpBuildCorpus(root, corpus) != 0) {
        HpCorpusFree(corpus);
        cJSON_Delete(root);
        HpSetErr(err_out, "内存分配失败：构建输入语料时出错");
        return NULL;
    }
    return root;
}

static char* HpSerialize(cJSON* result, char** err_out) {
    char* text = cJSON_PrintUnformatted(result);
    cJSON_Delete(result);
    if (!text) {
        HpSetErr(err_out, "结果序列化失败");
        return NULL;
    }
    return text;
}

char* HypothesisGenerate(const char* input_json, char** err_out) {
    HpCorpus corpus;
    HpRepo repo;
    cJSON* root;
    cJSON* result;
    cJSON* arr;
    char case_id[HP_ID_MAX];
    int i;

    root = HpParseAndCorpus(input_json, err_out, &corpus, case_id, sizeof(case_id));
    if (!root) return NULL;
    if (HpBuildHypotheses(root, &corpus, &repo, 2) != 0) {
        HpRepoFree(&repo);
        HpCorpusFree(&corpus);
        cJSON_Delete(root);
        HpSetErr(err_out, "内存分配失败：生成假设时出错");
        return NULL;
    }
    result = cJSON_CreateObject();
    if (!result) {
        HpRepoFree(&repo);
        HpCorpusFree(&corpus);
        cJSON_Delete(root);
        HpSetErr(err_out, "内存分配失败：创建结果对象失败");
        return NULL;
    }
    cJSON_AddBoolToObject(result, "ok", 1);
    cJSON_AddStringToObject(result, "case_id", case_id);
    arr = cJSON_CreateArray();
    for (i = 0; i < repo.n; i++) {
        cJSON* h = cJSON_CreateObject();
        cJSON_AddStringToObject(h, "id", repo.v[i].id);
        cJSON_AddStringToObject(h, "text", repo.v[i].text);
        cJSON_AddStringToObject(h, "type", repo.v[i].type);
        cJSON_AddStringToObject(h, "source", repo.v[i].source_input ? "input" : "generated");
        cJSON_AddStringToObject(h, "rationale", repo.v[i].rationale);
        cJSON_AddItemToArray(arr, h);
    }
    cJSON_AddItemToObject(result, "hypotheses", arr);
    {
        cJSON* dis = cJSON_CreateArray();
        cJSON_AddItemToArray(dis, cJSON_CreateString("本结果仅供侦查分析参考，不构成事实认定，须人工核实"));
        cJSON_AddItemToObject(result, "disclaimers", dis);
    }
    HpRepoFree(&repo);
    HpCorpusFree(&corpus);
    cJSON_Delete(root);
    return HpSerialize(result, err_out);
}

char* HypothesisEvaluate(const char* input_json, char** err_out) {
    HpCorpus corpus;
    HpRepo repo;
    cJSON* root;
    cJSON* result;
    cJSON* hypArr;
    cJSON* ranking;
    char case_id[HP_ID_MAX];
    char primary[HP_ID_MAX];
    int i, j;
    double* nets = NULL;
    double* sups = NULL;

    root = HpParseAndCorpus(input_json, err_out, &corpus, case_id, sizeof(case_id));
    if (!root) return NULL;
    if (HpBuildHypotheses(root, &corpus, &repo, 0) != 0) {
        HpRepoFree(&repo);
        HpCorpusFree(&corpus);
        cJSON_Delete(root);
        HpSetErr(err_out, "内存分配失败：构建假设时出错");
        return NULL;
    }
    nets = (double*)calloc((size_t)(repo.n > 0 ? repo.n : 1), sizeof(double));
    sups = (double*)calloc((size_t)(repo.n > 0 ? repo.n : 1), sizeof(double));
    if (!nets || !sups) {
        free(nets); free(sups);
        HpRepoFree(&repo);
        HpCorpusFree(&corpus);
        cJSON_Delete(root);
        HpSetErr(err_out, "内存分配失败：评分缓冲分配失败");
        return NULL;
    }

    result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", 1);
    cJSON_AddStringToObject(result, "case_id", case_id);
    hypArr = cJSON_CreateArray();
    cJSON_AddItemToObject(result, "hypotheses", hypArr);

    for (i = 0; i < repo.n; i++) {
        double ref = 0;
        HpEvalOne(root, &corpus, &repo.v[i], hypArr, &sups[i], &ref, &nets[i]);
    }

    /* 排序：net 降序 -> support 降序 -> 原始顺序 */
    primary[0] = 0;
    ranking = cJSON_CreateArray();
    {
        int* order = (int*)malloc(sizeof(int) * (size_t)(repo.n > 0 ? repo.n : 1));
        if (order) {
            for (i = 0; i < repo.n; i++) order[i] = i;
            for (i = 0; i < repo.n; i++) {
                for (j = i + 1; j < repo.n; j++) {
                    int a = order[i], b = order[j];
                    int swap = 0;
                    if (nets[b] > nets[a]) swap = 1;
                    else if (nets[b] == nets[a] && sups[b] > sups[a]) swap = 1;
                    if (swap) { int tmp = order[i]; order[i] = order[j]; order[j] = tmp; }
                }
            }
            for (i = 0; i < repo.n; i++) {
                cJSON_AddItemToArray(ranking, cJSON_CreateString(repo.v[order[i]].id));
            }
            if (repo.n > 0) snprintf(primary, sizeof(primary), "%s", repo.v[order[0]].id);
            free(order);
        } else {
            for (i = 0; i < repo.n; i++) cJSON_AddItemToArray(ranking, cJSON_CreateString(repo.v[i].id));
            if (repo.n > 0) snprintf(primary, sizeof(primary), "%s", repo.v[0].id);
        }
    }
    cJSON_AddStringToObject(result, "primary_hypothesis_id", primary);
    cJSON_AddItemToObject(result, "ranking", ranking);
    {
        cJSON* dis = cJSON_CreateArray();
        cJSON_AddItemToArray(dis, cJSON_CreateString("本结果仅供侦查分析参考，不构成事实认定，须人工核实"));
        cJSON_AddItemToObject(result, "disclaimers", dis);
    }

    free(nets);
    free(sups);
    HpRepoFree(&repo);
    HpCorpusFree(&corpus);
    cJSON_Delete(root);
    return HpSerialize(result, err_out);
}

char* HypothesisChallengeList(const char* input_json, char** err_out) {
    HpCorpus corpus;
    HpRepo repo;
    cJSON* root;
    cJSON* result;
    cJSON* hypArr;
    char case_id[HP_ID_MAX];
    int i;

    root = HpParseAndCorpus(input_json, err_out, &corpus, case_id, sizeof(case_id));
    if (!root) return NULL;
    if (HpBuildHypotheses(root, &corpus, &repo, 0) != 0) {
        HpRepoFree(&repo);
        HpCorpusFree(&corpus);
        cJSON_Delete(root);
        HpSetErr(err_out, "内存分配失败：构建假设时出错");
        return NULL;
    }

    result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", 1);
    cJSON_AddStringToObject(result, "case_id", case_id);
    hypArr = cJSON_CreateArray();
    cJSON_AddItemToObject(result, "hypotheses", hypArr);

    for (i = 0; i < repo.n; i++) {
        int tidx = HpTypeIndex(repo.v[i].type);
        cJSON* covered = cJSON_CreateArray();
        cJSON* unmet = cJSON_CreateArray();
        cJSON* h = cJSON_CreateObject();
        if (tidx < 0) tidx = HpInferTypeFromText(repo.v[i].text);
        HpCoverageForType(root, tidx, covered, unmet, NULL);
        cJSON_AddStringToObject(h, "hypothesis_id", repo.v[i].id);
        cJSON_AddStringToObject(h, "text", repo.v[i].text);
        cJSON_AddStringToObject(h, "type", g_types[tidx].key);
        cJSON_AddItemToObject(h, "covered_checks", covered);
        cJSON_AddItemToObject(h, "unmet_checks", unmet);
        cJSON_AddItemToArray(hypArr, h);
    }
    {
        cJSON* dis = cJSON_CreateArray();
        cJSON_AddItemToArray(dis, cJSON_CreateString("本结果仅供侦查分析参考，不构成事实认定，须人工核实"));
        cJSON_AddItemToObject(result, "disclaimers", dis);
    }

    HpRepoFree(&repo);
    HpCorpusFree(&corpus);
    cJSON_Delete(root);
    return HpSerialize(result, err_out);
}

void HypothesisFree(void* p) {
    free(p);
}

const char* HypothesisVersion(void) {
    return "hypothesis-v1";
}
